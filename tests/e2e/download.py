#!/usr/bin/env python3
"""离线下载端到端测试（HTTP 直链引擎 + 暂停/续传/取消/删除）。

流程：
  1. 本进程内起一个支持 Range 的假 HTTP 文件服务器（慢速端点用于暂停/续传）；
  2. 用临时配置启动 linas-web（[Download] enable=true，roots=@private）；
  3. 管理员登录 → 查询目标位置 → 新建直链任务；
  4. 断言：完成落点、内容校验、私有空间落点、暂停/继续（Range 续传）、
     取消清理、删除数据、BT 未启用时返回 503。

用法（ctest 自动调用）：
  python3 tests/e2e/download.py --web build/Linas/bin/linas-web --conf conf/linas.conf
"""
import argparse
import base64
import hashlib
import http.server
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request

PAYLOAD = bytes((i * 37 + 11) % 256 for i in range(1024 * 1024))
PAYLOAD_SHA = hashlib.sha256(PAYLOAD).hexdigest()
# 1x1 PNG：用于验证「下载完成后自动入库（媒体）」
PNG_PAYLOAD = base64.b64decode(
    "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAE"
    "hQGAhKmMIQAAAABJRU5ErkJggg==")


def bencode(value):
    if isinstance(value, int):
        return b"i" + str(value).encode() + b"e"
    if isinstance(value, bytes):
        return str(len(value)).encode() + b":" + value
    if isinstance(value, str):
        return bencode(value.encode())
    if isinstance(value, dict):
        out = b"d"
        for key in sorted(value):
            out += bencode(key) + bencode(value[key])
        return out + b"e"
    if isinstance(value, (list, tuple)):
        return b"l" + b"".join(bencode(item) for item in value) + b"e"
    raise TypeError(type(value))


def make_torrent(name, data, piece_length=16384, announce=None):
    """构造最小单文件种子（可选 announce，用于本地做种器联调）。"""
    pieces = b"".join(hashlib.sha1(data[offset:offset + piece_length]).digest()
                      for offset in range(0, len(data), piece_length))
    root = {"info": {"length": len(data), "name": name,
                     "piece length": piece_length, "pieces": pieces}}
    if announce:
        root["announce"] = announce
    return bencode(root)


def patch_web_listen(conf, port):
    start = conf.find("[Web]")
    if start < 0:
        raise RuntimeError("配置缺少 [Web] 段")
    end = conf.find("\n[", start + 1)
    if end < 0:
        end = len(conf)
    block = conf[start:end]
    block = re.sub(r"(?m)^host=.*$", "host=127.0.0.1", block)
    block = re.sub(r"(?m)^port=\d+.*$", "port=%d" % port, block, count=1)
    return conf[:start] + block + conf[end:]


def patch_section_setting(conf, section, key, value):
    match = re.search(r"(?m)^\s*\[" + re.escape(section) + r"\]\s*$", conf)
    if match is None:
        raise RuntimeError("配置缺少 [%s] 段" % section)
    start = match.start()
    end = conf.find("\n[", start + 1)
    if end < 0:
        end = len(conf)
    block = conf[start:end]
    pattern = re.compile(r"(?m)^" + re.escape(key) + r"=.*$")
    line = "%s=%s" % (key, value)
    if pattern.search(block):
        block = pattern.sub(line, block, count=1)
    else:
        insert = block.find("\n")
        block = block[:insert + 1] + line + "\n" + block[insert + 1:]
    return conf[:start] + block + conf[end:]


def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def wait_port(port, timeout=20):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=1):
                return True
        except OSError:
            time.sleep(0.2)
    return False


class FileHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    flaky_hits = 0
    flaky_lock = threading.Lock()

    def _send_headers(self, status, length, extra=None):
        self.send_response(status)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(length))
        self.send_header("Accept-Ranges", "bytes")
        for key, value in (extra or {}).items():
            self.send_header(key, value)
        self.end_headers()

    def do_GET(self):                                    # noqa: N802
        path = self.path.split("?")[0]
        if path == "/redirect":
            self.send_response(302)
            self.send_header("Location", "/file.bin")
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        if path == "/missing":
            self._send_headers(404, 0)
            return
        if path == "/flaky":
            # 首次 500（用于验证失败重试），之后正常提供 file.bin
            with FileHandler.flaky_lock:
                FileHandler.flaky_hits += 1
                first = FileHandler.flaky_hits == 1
            if first:
                self._send_headers(500, 0)
                return
        if path == "/ua.bin":
            # 仅当 UA/Referer 与请求一致时才提供内容（验证按任务设置的头）
            if (self.headers.get("User-Agent") != "LinasTest/1.0"
                    or self.headers.get("Referer") != "http://ref.example/page"):
                self._send_headers(403, 0)
                return
            payload = PAYLOAD
        elif path == "/pic.png":
            payload = PNG_PAYLOAD
        elif path in ("/file.bin", "/slow.bin", "/flaky"):
            payload = PAYLOAD
        else:
            self._send_headers(404, 0)
            return

        total = len(payload)
        start = 0
        rng = self.headers.get("Range")
        if rng and rng.startswith("bytes="):
            try:
                start = int(rng[6:].split("-")[0])
            except ValueError:
                start = 0
            if start >= total:
                self._send_headers(416, 0, {"Content-Range": "bytes */%d" % total})
                return
            self._send_headers(206, total - start,
                               {"Content-Range": "bytes %d-%d/%d" % (start, total - 1, total)})
        else:
            self._send_headers(200, total)

        chunk = 64 * 1024
        slow = path == "/slow.bin"
        if slow:
            chunk = 16 * 1024
        try:
            for offset in range(start, total, chunk):
                self.wfile.write(payload[offset:offset + chunk])
                self.wfile.flush()
                if slow:
                    time.sleep(0.15)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def log_message(self, *args):                        # noqa: D401
        pass


class WebhookHandler(http.server.BaseHTTPRequestHandler):
    """捕获 [Notify] webhook 推送，用于断言完成/失败通知。"""

    protocol_version = "HTTP/1.1"
    events = []
    lock = threading.Lock()

    def do_POST(self):                                   # noqa: N802
        length = int(self.headers.get("Content-Length", "0") or 0)
        raw = self.rfile.read(length) if length else b""
        try:
            payload = json.loads(raw.decode("utf-8", "replace"))
        except ValueError:
            payload = {"raw": raw.decode("utf-8", "replace")}
        with WebhookHandler.lock:
            WebhookHandler.events.append(payload)
        body = b"ok"
        self.send_response(200)
        self.send_header("Content-Type", "text/plain")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):                        # noqa: D401
        pass


class TrackerHandler(http.server.BaseHTTPRequestHandler):
    """最小 HTTP tracker（BEP 3 announce），只为本地做种器/下载器交换 peer。"""
    protocol_version = "HTTP/1.1"
    peers = {}

    def do_GET(self):                                    # noqa: N802
        if not self.path.startswith("/announce"):
            self._reply(404, b"")
            return
        query = urllib.parse.urlparse(self.path).query
        params = urllib.parse.parse_qs(query)
        port = int(params.get("port", ["0"])[0] or 0)
        ip = self.client_address[0]
        if port > 0:
            TrackerHandler.peers[port] = ip
        peers = [{"ip": addr, "port": peer_port}
                 for peer_port, addr in TrackerHandler.peers.items()
                 if peer_port != port]
        self._reply(200, bencode({"interval": 2, "min interval": 1,
                                  "peers": peers}))

    def _reply(self, status, body):
        self.send_response(status)
        self.send_header("Content-Type", "text/plain")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *args):                        # noqa: D401
        pass


def api_http(method, url, data=None, token=None, timeout=20):
    headers = {}
    if data is not None:
        headers["Content-Type"] = "application/json"
    if token:
        headers["Authorization"] = "Bearer " + token
    req = urllib.request.Request(
        url, data=json.dumps(data).encode() if data is not None else None,
        headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return resp.status, resp.read().decode(errors="replace")
    except urllib.error.HTTPError as exc:
        return exc.code, exc.read().decode(errors="replace")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--web", required=True)
    ap.add_argument("--conf", required=True, help="conf/linas.conf 模板")
    ap.add_argument("--www", default="", help="静态前端目录（可选）")
    ap.add_argument("--keep-logs", action="store_true", help="成功后也保留临时目录")
    args = ap.parse_args()

    failures = []

    def check(cond, what):
        print(("  [ok]   " if cond else "  [FAIL] ") + what, flush=True)
        if not cond:
            failures.append(what)

    file_port = free_port()
    web_port = free_port()
    server = http.server.ThreadingHTTPServer(("127.0.0.1", file_port), FileHandler)
    server.daemon_threads = True
    threading.Thread(target=server.serve_forever, daemon=True).start()
    check(wait_port(file_port), "假 HTTP 文件服务器已监听")

    webhook = http.server.ThreadingHTTPServer(("127.0.0.1", 0), WebhookHandler)
    webhook.daemon_threads = True
    threading.Thread(target=webhook.serve_forever, daemon=True).start()
    webhook_url = "http://127.0.0.1:%d/hook" % webhook.server_address[1]

    work = tempfile.mkdtemp(prefix="linas_download_")
    files_root = os.path.join(work, "files")
    os.makedirs(files_root, exist_ok=True)
    conf_path = os.path.join(work, "linas.conf")

    conf = open(args.conf, encoding="utf-8").read()
    replacements = [
        ("file=./data/linas.db", "backend=sqlite\nfile=%s/linas.db" % work),
        ("scanDir=./photos", "scanDir=%s/photos" % work),
        ("thumbDir=./data/thumbs", "thumbDir=%s/thumbs" % work),
        ("root=./files", "root=%s" % files_root),
        ("ftpPort=2121", "ftpPort=0"), ("webdavPort=8081", "webdavPort=0"),
        ("sftpPort=2022", "sftpPort=0"), ("smbPort=1445", "smbPort=0"),
        ("adminPassword=", "adminPassword=Download12345"),
        ("metricSampleInterval=300", "metricSampleInterval=0"),
    ]
    for old, new in replacements:
        conf = conf.replace(old, new)
    # 不启动 rdesk（信令/中继端口固定，可能与宿主机上已运行的实例冲突）
    conf = patch_section_setting(conf, "Core", "modules", "storage,fs,auth,media,video,backup,share,mount,download,webapi")
    conf = patch_section_setting(conf, "Download", "enable", "true")
    conf = patch_section_setting(conf, "Download", "roots", "@private")
    conf = patch_section_setting(conf, "Download", "maxActive", "2")
    conf = patch_section_setting(conf, "Download", "maxActivePerUser", "2")
    bt_port = free_port()
    conf = patch_section_setting(conf, "Download", "listenPort", str(bt_port))
    conf = patch_section_setting(conf, "Download", "listenPortMax", str(bt_port))
    conf = patch_section_setting(conf, "Download", "dataDir",
                                 os.path.join(work, "downloads"))
    # 媒体根指向用户网盘：下载完成的媒体文件应被立即索引
    # （[Download] autoIndexMedia，见 doc/download_design.md）
    conf = patch_section_setting(conf, "Media", "scanDir",
                             os.path.join(files_root, ".users", "admin"))
    conf = patch_section_setting(conf, "Notify", "webhook", webhook_url)
    conf = patch_section_setting(conf, "Notify", "silenceSec", "0")
    conf = patch_web_listen(conf, web_port)
    # rdesk 端口固定，与本机已运行的服务冲突时模块初始化会直接退出；
    # 测试统一改用临时端口。
    conf = patch_section_setting(conf, "RDesk", "port", str(free_port()))
    conf = patch_section_setting(conf, "RDesk", "relayPort", str(free_port()))
    conf = patch_section_setting(conf, "RDesk", "apiPort", "0")

    if args.www:
        conf = conf.replace("staticDir=./www", "staticDir=" + os.path.abspath(args.www))
    os.makedirs(os.path.join(work, "photos"), exist_ok=True)
    open(conf_path, "w", encoding="utf-8").write(conf)

    log = open(os.path.join(work, "web.log"), "w")

    def start_web():
        return subprocess.Popen(
            [args.web, "--config", conf_path, "--log-config",
             os.path.join(os.path.abspath(args.conf).rsplit("/", 1)[0],
                          "uvlogplus.properties")],
            stdout=log, stderr=subprocess.STDOUT)

    proc = start_web()
    base = "http://127.0.0.1:%d" % web_port
    source_base = "http://127.0.0.1:%d" % file_port

    def wait_task(task_id, statuses, timeout=40):
        deadline = time.time() + timeout
        last = {}
        while time.time() < deadline:
            code, body = api_http("GET", base + "/api/downloads/%d" % task_id,
                                  token=token)
            if code == 200:
                last = json.loads(body)
                if last.get("status") in statuses:
                    return last
            time.sleep(0.2)
        print("    最后状态: %s" % json.dumps(last, ensure_ascii=False))
        return None

    def wait_webhook(keyword, timeout=20):
        deadline = time.time() + timeout
        while time.time() < deadline:
            with WebhookHandler.lock:
                for event in WebhookHandler.events:
                    if keyword in (event.get("title") or ""):
                        return event
            time.sleep(0.2)
        return None

    def media_indexed(name, timeout=15):
        """轮询 sqlite 的 media 表，确认文件已被媒体库索引。"""
        import sqlite3
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                conn = sqlite3.connect(os.path.join(work, "linas.db"))
                try:
                    row = conn.execute(
                        "SELECT COUNT(*) FROM media WHERE path LIKE ?",
                        ("%" + name,)).fetchone()
                finally:
                    conn.close()
                if row and row[0] > 0:
                    return True
            except sqlite3.Error:
                pass
            time.sleep(0.3)
        return False

    def wait_bytes(task_id, minimum, timeout=20):
        deadline = time.time() + timeout
        while time.time() < deadline:
            code, body = api_http("GET", base + "/api/downloads/%d" % task_id,
                                  token=token)
            if code == 200:
                task = json.loads(body)
                if task.get("downloadedBytes", 0) >= minimum:
                    return task
            time.sleep(0.1)
        return None

    seeder = None
    tracker = None

    try:
        check(wait_port(web_port), "linas-web 已监听")
        time.sleep(0.5)
        _, body = api_http("POST", base + "/api/login",
                           {"username": "admin", "password": "Download12345"})
        token = json.loads(body)["token"]

        code, body = api_http("GET", base + "/api/downloads/roots", token=token)
        roots = json.loads(body).get("roots", []) if code == 200 else []
        keys = [item.get("key") for item in roots]
        check(code == 200 and "@private" in keys,
              "目标位置白名单（@private）")

        # ---- 直链下载 → 完成落点 ----
        code, body = api_http("POST", base + "/api/downloads", token=token, data={
            "kind": "http", "source": source_base + "/file.bin",
            "dest": {"root": "@private", "path": "incoming"},
        })
        check(code == 201, "创建 HTTP 直链任务")
        task_id = json.loads(body)["id"]
        task = wait_task(task_id, {"done", "failed"})
        check(task is not None and task.get("status") == "done", "任务完成")
        final_path = (task or {}).get("finalPath", "")
        check(os.path.exists(final_path), "文件已落位")
        if os.path.exists(final_path):
            digest = hashlib.sha256(open(final_path, "rb").read()).hexdigest()
            check(digest == PAYLOAD_SHA, "下载内容校验一致")
        check((task or {}).get("destRoot") == "@private"
              and (task or {}).get("destPath") == "incoming", "目标位置记录正确")

        code, body = api_http("GET", base + "/api/files?share=@files&path=incoming",
                              token=token)
        listed = json.loads(body).get("entries", []) if code == 200 else []
        check(code == 200 and any(item.get("name") == "file.bin" for item in listed),
              "文件页可见下载结果")
        try:
            import sqlite3
            db = sqlite3.connect(os.path.join(work, "linas.db"))
            rows = db.execute(
                "SELECT rel_path FROM fs_entries WHERE root='@private' AND owner='admin' "
                "AND rel_path='incoming/file.bin' AND deleted=0").fetchall()
            db.close()
            check(bool(rows), "下载结果已写入文件索引")
        except Exception as exc:          # 缺少 sqlite3 模块不应阻塞主流程
            check(False, "下载结果已写入文件索引（%s）" % exc)

        # ---- 完成通知（[Notify] webhook） ----
        event = wait_webhook("完成", timeout=15)
        check(event is not None, "完成通知已发送")
        check(event is not None and (event.get("level") == "info")
              and ("file.bin" in (event.get("title") or ""))
              and ("incoming" in (event.get("body") or "")),
              "完成通知内容正确")

        # ---- 302 重定向 ----
        code, body = api_http("POST", base + "/api/downloads", token=token, data={
            "kind": "http", "source": source_base + "/redirect",
            "dest": {"root": "@private", "path": "redirect"},
        })
        check(code == 201, "创建重定向任务")
        redirect_id = json.loads(body)["id"] if code == 201 else 0
        task = wait_task(redirect_id, {"done", "failed"})
        check(task is not None and task.get("status") == "done", "重定向后下载完成")
        redirect_path = (task or {}).get("finalPath", "")
        if redirect_path and os.path.exists(redirect_path):
            digest = hashlib.sha256(open(redirect_path, "rb").read()).hexdigest()
            check(digest == PAYLOAD_SHA, "重定向下载内容一致")
        else:
            check(False, "重定向下载文件存在")

        # ---- 单任务下载限速（uvnetplus 客户端令牌桶）----
        started = time.time()
        code, body = api_http("POST", base + "/api/downloads", token=token, data={
            "kind": "http", "source": source_base + "/file.bin",
            "dest": {"root": "@private", "path": "limited"},
            "options": {"downloadLimit": 256 * 1024},
        })
        check(code == 201, "创建限速任务")
        limited_id = json.loads(body)["id"] if code == 201 else 0
        task = wait_task(limited_id, {"done", "failed"})
        elapsed = time.time() - started
        check(task is not None and task.get("status") == "done", "限速任务完成")
        check(elapsed >= 2.5, "HTTP 下载限速生效（%.1fs）" % elapsed)
        limited_path = (task or {}).get("finalPath", "")
        if limited_path and os.path.exists(limited_path):
            digest = hashlib.sha256(open(limited_path, "rb").read()).hexdigest()
            check(digest == PAYLOAD_SHA, "限速任务内容一致")
        code, _ = api_http("POST", base + "/api/downloads", token=token, data={
            "kind": "http", "source": source_base + "/file.bin",
            "dest": {"root": "@private", "path": "limited"},
            "options": {"seedRatioLimit": -1},
        })
        check(code == 400, "负做种上限被拒绝")

        # ---- 单任务限速 API：回显 + 运行时调整 ----
        code, body = api_http("POST", base + "/api/downloads", token=token, data={
            "kind": "http", "source": source_base + "/slow.bin",
            "dest": {"root": "@private", "path": "limits"},
            "options": {"downloadLimit": 128 * 1024, "uploadLimit": 32 * 1024},
        })
        check(code == 201, "创建限速调整任务")
        limit_id = json.loads(body)["id"] if code == 201 else 0
        code, body = api_http("GET", base + "/api/downloads/%d" % limit_id, token=token)
        detail = json.loads(body) if code == 200 else {}
        check(code == 200 and detail.get("downloadLimit") == 128 * 1024
              and detail.get("uploadLimit") == 32 * 1024, "任务详情回显限速")
        code, _ = api_http("POST", base + "/api/downloads/%d/limits" % limit_id,
                           token=token, data={"downloadLimit": 0, "uploadLimit": 0})
        check(code == 200, "运行时调整限速")
        code, body = api_http("GET", base + "/api/downloads/%d" % limit_id, token=token)
        detail = json.loads(body) if code == 200 else {}
        check(detail.get("downloadLimit") == 0 and detail.get("uploadLimit") == 0,
              "限速调整已持久化")
        code, _ = api_http("POST", base + "/api/downloads/%d/cancel" % limit_id,
                           token=token, data={})
        check(code == 200, "取消限速调整任务")

        # ---- 失败重试（/flaky 首次 500，重试后成功） ----
        code, body = api_http("POST", base + "/api/downloads", token=token, data={
            "kind": "http", "source": source_base + "/flaky",
            "dest": {"root": "@private", "path": "retry"},
        })
        check(code == 201, "创建可重试任务")
        retry_id = json.loads(body)["id"] if code == 201 else 0
        task = wait_task(retry_id, {"failed", "done"})
        check(task is not None and task.get("status") == "failed", "首次下载失败")
        check(bool((task or {}).get("error")), "失败任务带错误信息")
        code, _ = api_http("POST", base + "/api/downloads/%d/retry" % retry_id,
                           token=token, data={})
        check(code == 200, "失败任务重试")
        task = wait_task(retry_id, {"done", "failed"})
        check(task is not None and task.get("status") == "done", "重试后下载完成")
        retry_path = (task or {}).get("finalPath", "")
        if retry_path and os.path.exists(retry_path):
            digest = hashlib.sha256(open(retry_path, "rb").read()).hexdigest()
            check(digest == PAYLOAD_SHA, "重试后内容一致")
        else:
            check(False, "重试后结果文件存在")
        code, _ = api_http("POST", base + "/api/downloads/%d/retry" % retry_id,
                           token=token, data={})
        check(code == 409, "非失败任务重试被拒绝（409）")
        code, body = api_http("GET",
                              base + "/api/files?share=@files&path=incoming",
                              token=token)
        check(code == 200 and ".linas-downloads" not in body,
              "暂存目录不出现在文件页")

        # ---- 私有空间 ----
        code, body = api_http("POST", base + "/api/downloads", token=token, data={
            "kind": "http", "source": source_base + "/file.bin",
            "dest": {"root": "@private", "path": ""},
        })
        check(code == 201, "创建到私人空间的任务")
        private_id = json.loads(body)["id"]
        task = wait_task(private_id, {"done", "failed"})
        private_path = (task or {}).get("finalPath", "")
        check(task is not None and task.get("status") == "done"
              and private_path.startswith(os.path.join(files_root, ".users", "admin")),
              "私人空间落点正确")
        try:
            db = sqlite3.connect(os.path.join(work, "linas.db"))
            rows = db.execute(
                "SELECT rel_path FROM fs_entries WHERE root='@private' "
                "AND owner='admin' AND rel_path='file.bin' AND deleted=0").fetchall()
            db.close()
            check(bool(rows), "私人空间下载结果已写入索引")
        except Exception as exc:
            check(False, "私人空间下载结果已写入索引（%s）" % exc)

        # ---- 暂停 / 继续（Range 续传） ----
        code, body = api_http("POST", base + "/api/downloads", token=token, data={
            "kind": "http", "source": source_base + "/slow.bin",
            "dest": {"root": "@private", "path": "resume"},
        })
        check(code == 201, "创建慢速任务（用于暂停）")
        slow_id = json.loads(body)["id"]
        check(wait_bytes(slow_id, 128 * 1024) is not None, "慢速任务开始接收数据")
        code, _ = api_http("POST", base + "/api/downloads/%d/pause" % slow_id,
                           token=token, data={})
        check(code == 200, "暂停任务")
        paused = wait_task(slow_id, {"paused"})
        check(paused is not None, "状态为 paused")
        paused_bytes = (paused or {}).get("downloadedBytes", 0)
        check(0 < paused_bytes < len(PAYLOAD), "暂停保留了部分进度")
        resumed_from = paused_bytes
        time.sleep(1.2)
        code, body = api_http("GET", base + "/api/downloads/%d" % slow_id, token=token)
        still = json.loads(body).get("downloadedBytes", 0) if code == 200 else -1
        check(still == resumed_from, "暂停后不再增长")

        code, _ = api_http("POST", base + "/api/downloads/%d/resume" % slow_id,
                           token=token, data={})
        check(code == 200, "继续任务")
        task = wait_task(slow_id, {"done", "failed"})
        check(task is not None and task.get("status") == "done", "续传后完成")
        slow_path = (task or {}).get("finalPath", "")
        if os.path.exists(slow_path):
            digest = hashlib.sha256(open(slow_path, "rb").read()).hexdigest()
            check(digest == PAYLOAD_SHA, "续传内容校验一致")
        else:
            check(False, "续传结果文件存在")

        # ---- 重启恢复：慢速任务下载中重启 linas-web，靠 .part + Range 续传 ----
        code, body = api_http("POST", base + "/api/downloads", token=token, data={
            "kind": "http", "source": source_base + "/slow.bin",
            "dest": {"root": "@private", "path": "restart"},
        })
        check(code == 201, "创建重启恢复任务")
        restart_id = json.loads(body)["id"]
        check(wait_bytes(restart_id, 64 * 1024) is not None, "重启前已接收数据")
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except Exception:                                # noqa: BLE001
            proc.kill()
        proc = start_web()
        check(wait_port(web_port, 20), "linas-web 重启完成")
        _, body = api_http("POST", base + "/api/login",
                          {"username": "admin", "password": "Download12345"})
        token = json.loads(body)["token"]
        task = wait_task(restart_id, {"done", "failed"}, timeout=90)
        check(task is not None and task.get("status") == "done", "重启后自动续传完成")
        restart_final = (task or {}).get("finalPath", "")
        if os.path.exists(restart_final):
            digest = hashlib.sha256(open(restart_final, "rb").read()).hexdigest()
            check(digest == PAYLOAD_SHA, "重启续传内容校验一致")
        else:
            check(False, "重启续传结果文件存在")
        code, _ = api_http("DELETE",
                           base + "/api/downloads/%d?deleteData=1" % restart_id,
                           token=token)

        # ---- 取消（清理暂存） ----
        code, body = api_http("POST", base + "/api/downloads", token=token, data={
            "kind": "http", "source": source_base + "/slow.bin",
            "dest": {"root": "@private", "path": "cancel"},
        })
        cancel_id = json.loads(body)["id"]
        check(wait_bytes(cancel_id, 64 * 1024) is not None, "取消前的任务已开始")
        code, _ = api_http("POST", base + "/api/downloads/%d/cancel" % cancel_id,
                           token=token, data={})
        check(code == 200, "取消任务")
        cancelled = wait_task(cancel_id, {"cancelled"})
        check(cancelled is not None, "状态为 cancelled")
        staging = (cancelled or {}).get("stagingPath", "")
        check(not staging or not os.path.exists(staging), "取消后暂存目录已清理")

        # ---- 删除任务（含数据） ----
        code, _ = api_http("DELETE",
                           base + "/api/downloads/%d?deleteData=1" % task_id,
                           token=token)
        check(code == 200, "删除任务并清理数据")
        code, _ = api_http("GET", base + "/api/downloads/%d" % task_id, token=token)
        check(code == 404, "任务记录已删除")
        check(not os.path.exists(final_path), "下载数据已删除")

        # ---- 未完成/非法请求 ----
        code, _ = api_http("POST", base + "/api/downloads", token=token, data={
            "kind": "http", "source": "ftp://example.com/a.bin",
            "dest": {"root": "@private", "path": ""},
        })
        check(code == 400, "非 http(s) 直链被拒绝（400）")
        code, _ = api_http("POST", base + "/api/downloads", token=token, data={
            "kind": "http", "source": source_base + "/missing",
            "dest": {"root": "share:nope", "path": ""},
        })
        check(code == 403, "白名单外目标位置被拒绝（403）")
        code, _ = api_http("POST", base + "/api/downloads", token=token, data={
            "kind": "bt", "source": "magnet:?xt=urn:btih:0123456789abcdef",
            "dest": {"root": "@private", "path": ""},
        })
        check(code == 400, "非法磁力链接被拒绝（400）")

        # ---- BT：全局 session + 磁力任务（无外网，仅验证创建/状态/取消） ----
        code, body = api_http("GET", base + "/api/downloads/session", token=token)
        session = json.loads(body) if code == 200 else {}
        check(code == 200 and session.get("available") is True
              and session.get("listenPort", 0) > 0, "BT session 已监听")

        magnet = "magnet:?xt=urn:btih:" + "0123456789abcdef0123456789abcdef01234567" \
                 + "&dn=linas-e2e-magnet"
        code, body = api_http("POST", base + "/api/downloads", token=token, data={
            "kind": "bt", "source": magnet,
            "dest": {"root": "@private", "path": "bt"},
        })
        check(code == 201, "创建磁力任务")
        magnet_id = json.loads(body)["id"] if code == 201 else 0
        if magnet_id:
            task = wait_task(magnet_id, {"queued", "fetching_metadata", "downloading",
                                         "paused", "failed"})
            check(task is not None
                  and task.get("status") in ("queued", "fetching_metadata"),
                  "磁力任务等待元数据")
            code, _ = api_http("POST",
                               base + "/api/downloads/%d/cancel" % magnet_id,
                               token=token, data={})
            check(code == 200, "取消磁力任务")
            code, _ = api_http("DELETE", base + "/api/downloads/%d" % magnet_id,
                               token=token)
            check(code == 200, "删除磁力任务")

        # ---- BT：上传 .torrent（本地构造，验证解析/命名/文件清单/取消） ----
        torrent_data = make_torrent("linas-e2e.bin", PAYLOAD)
        code, body = api_http("POST", base + "/api/downloads", token=token, data={
            "kind": "bt", "source": "",
            "torrent": base64.b64encode(torrent_data).decode(),
            "dest": {"root": "@private", "path": "bt-torrent"},
        })
        check(code == 201, "创建种子文件任务")
        seed_id = json.loads(body)["id"] if code == 201 else 0
        if seed_id:
            task = None
            deadline = time.time() + 15
            while time.time() < deadline:
                c, b = api_http("GET", base + "/api/downloads/%d" % seed_id, token=token)
                if c == 200:
                    task = json.loads(b)
                    if task.get("status") in ("downloading", "failed") \
                       and (task.get("files") or task.get("status") == "failed"):
                        break
                time.sleep(0.2)
            check(task is not None and task.get("status") == "downloading",
                  "种子文件元数据已解析")
            check((task or {}).get("name") == "linas-e2e.bin"
                  and len((task or {}).get("infoHash", "")) == 40,
                  "种子名称与 info-hash 正确")
            check(bool((task or {}).get("files")), "种子文件清单已落库")
            code, _ = api_http("POST", base + "/api/downloads", token=token, data={
                "kind": "bt", "source": "",
                "torrent": base64.b64encode(torrent_data).decode(),
                "dest": {"root": "@private", "path": "bt-torrent-dup"},
            })
            check(code == 409, "重复种子任务被拒绝（409）")
            code, _ = api_http("POST",
                               base + "/api/downloads/%d/files" % seed_id,
                               token=token, data={"selected": [0]})
            check(code == 200, "保存 BT 文件选择")
            code, _ = api_http("POST", base + "/api/downloads/%d/cancel" % seed_id,
                               token=token, data={})
            check(code == 200, "取消种子文件任务")
            code, _ = api_http("DELETE", base + "/api/downloads/%d" % seed_id,
                               token=token)
            check(code == 200, "删除种子文件任务")

        # ---- BT：本地 tracker + 做种器，验证真实下载与完成落位 ----
        seeder_path = os.path.join(os.path.dirname(os.path.abspath(args.web)),
                                   "linas-bt-seed")
        if os.path.exists(seeder_path):
            tracker = http.server.ThreadingHTTPServer(("127.0.0.1", 0), TrackerHandler)
            tracker.daemon_threads = True
            threading.Thread(target=tracker.serve_forever, daemon=True).start()
            tracker_port = tracker.server_address[1]
            tracker_url = "http://127.0.0.1:%d/announce" % tracker_port

            seed_dir = os.path.join(work, "seed")
            os.makedirs(seed_dir, exist_ok=True)
            open(os.path.join(seed_dir, "bt-seed.bin"), "wb").write(PAYLOAD)
            bt_torrent = make_torrent("bt-seed.bin", PAYLOAD, announce=tracker_url)

            seed_port = free_port()
            torrent_file = os.path.join(work, "seed.torrent")
            open(torrent_file, "wb").write(bt_torrent)
            seeder = subprocess.Popen(
                [seeder_path, "--torrent", torrent_file, "--save", seed_dir,
                 "--port", str(seed_port), "--seconds", "120"],
                stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
            check(wait_port(seed_port, 20), "本地做种器已监听")

            code, body = api_http("POST", base + "/api/downloads", token=token, data={
                "kind": "bt",
                "torrent": base64.b64encode(bt_torrent).decode(),
                "dest": {"root": "@private", "path": "bt-download"},
            })
            check(code == 201, "创建做种下载任务")
            bt_id = json.loads(body)["id"] if code == 201 else 0
            task = wait_task(bt_id, {"done", "failed"}, timeout=90) if bt_id else None
            check(task is not None and task.get("status") == "done",
                  "BT 任务下载完成")
            bt_final = (task or {}).get("finalPath", "")
            check(bool(bt_final) and os.path.isfile(bt_final), "BT 文件已落位")
            if bt_final and os.path.isfile(bt_final):
                digest = hashlib.sha256(open(bt_final, "rb").read()).hexdigest()
                check(digest == PAYLOAD_SHA, "BT 下载内容校验一致")
            if bt_id:
                code, _ = api_http("DELETE",
                                   base + "/api/downloads/%d?deleteData=1" % bt_id,
                                   token=token)
                check(code == 200, "删除 BT 任务与数据")
            seeder.terminate()
            try:
                seeder.wait(timeout=5)
            except Exception:                            # noqa: BLE001
                seeder.kill()
            tracker.shutdown()
        else:
            print("  [skip] 未找到 linas-bt-seed，跳过 BT 传输用例", flush=True)

        # ---- 用户配额：超限的离线下载失败并给出原因 ----
        code, _ = api_http("POST", base + "/api/users", token=token, data={
            "username": "dlquota", "password": "Download12345", "role": "user"})
        check(code == 201, "创建配额测试用户")
        code, _ = api_http("POST", base + "/api/users/quota", token=token, data={
            "username": "dlquota", "quota": 1024})
        check(code == 200, "设置配额测试用户配额")
        code, body = api_http("POST", base + "/api/login",
                              {"username": "dlquota", "password": "Download12345"})
        quota_token = json.loads(body).get("token", "") if code == 200 else ""
        check(bool(quota_token), "配额测试用户登录")
        code, body = api_http("POST", base + "/api/downloads", token=quota_token, data={
            "kind": "http", "source": source_base + "/file.bin",
            "dest": {"root": "@private", "path": ""},
        })
        quota_id = json.loads(body).get("id", 0) if code == 201 else 0
        task = wait_task(quota_id, {"failed", "done"}) if quota_id else None
        check(task is not None and task.get("status") == "failed", "超配额下载置 failed")
        check("配额" in ((task or {}).get("error") or ""), "超配额失败原因明确")
        if quota_id:
            api_http("DELETE", base + "/api/downloads/%d" % quota_id, token=token)
        api_http("DELETE", base + "/api/users?name=dlquota", token=token)

        # ---- 404 直链 → failed（不影响服务） ----
        code, body = api_http("POST", base + "/api/downloads", token=token, data={
            "kind": "http", "source": source_base + "/missing",
            "dest": {"root": "@private", "path": "errors"},
        })
        missing_id = json.loads(body)["id"]
        task = wait_task(missing_id, {"failed", "done"})
        check(task is not None and task.get("status") == "failed", "404 直链任务置 failed")
        check(bool((task or {}).get("error")), "失败任务带错误信息")
        event = wait_webhook("missing", timeout=15)
        check(event is not None, "失败通知已发送")
        check(event is not None and (event.get("level") == "warn")
              and ("HTTP 404" in (event.get("body") or "")),
              "失败通知内容正确")

        # ---- HTTP 高级选项：按任务 User-Agent / Referer ----
        code, body = api_http("POST", base + "/api/downloads", token=token, data={
            "kind": "http", "source": source_base + "/ua.bin",
            "userAgent": "LinasTest/1.0",
            "referer": "http://ref.example/page",
            "dest": {"root": "@private", "path": "headers"},
        })
        ua_id = json.loads(body).get("id", 0) if code == 201 else 0
        check(code == 201 and ua_id > 0, "创建带 UA/Referer 的任务")
        task = wait_task(ua_id, {"done", "failed"}) if ua_id else None
        check(task is not None and task.get("status") == "done",
              "自定义 UA/Referer 下载成功")
        if ua_id:
            api_http("DELETE", base + "/api/downloads/%d?deleteData=1" % ua_id,
                     token=token)

        code, body = api_http("POST", base + "/api/downloads", token=token, data={
            "kind": "http", "source": source_base + "/ua.bin",
            "dest": {"root": "@private", "path": "headers"},
        })
        plain_id = json.loads(body).get("id", 0) if code == 201 else 0
        task = wait_task(plain_id, {"done", "failed"}) if plain_id else None
        check(task is not None and task.get("status") == "failed",
              "未设置 UA/Referer 时服务端拒绝（403）")
        if plain_id:
            api_http("DELETE", base + "/api/downloads/%d" % plain_id, token=token)

        code, _ = api_http("POST", base + "/api/downloads", token=token, data={
            "kind": "http", "source": source_base + "/file.bin",
            "userAgent": "Linas\r\nX-Evil: 1",
            "dest": {"root": "@private", "path": "headers"},
        })
        check(code == 400, "UA 含换行被拒绝（头注入防护）")

        # ---- 完整性校验：SHA-256 ----
        code, body = api_http("POST", base + "/api/downloads", token=token, data={
            "kind": "http", "source": source_base + "/file.bin",
            "sha256": PAYLOAD_SHA,
            "dest": {"root": "@private", "path": "digest"},
        })
        ok_id = json.loads(body).get("id", 0) if code == 201 else 0
        task = wait_task(ok_id, {"done", "failed"}) if ok_id else None
        check(task is not None and task.get("status") == "done",
              "SHA-256 匹配时校验通过")
        if ok_id:
            api_http("DELETE", base + "/api/downloads/%d?deleteData=1" % ok_id,
                     token=token)

        code, body = api_http("POST", base + "/api/downloads", token=token, data={
            "kind": "http", "source": source_base + "/file.bin",
            "sha256": "0" * 64,
            "dest": {"root": "@private", "path": "digest"},
        })
        bad_id = json.loads(body).get("id", 0) if code == 201 else 0
        task = wait_task(bad_id, {"done", "failed"}) if bad_id else None
        check(task is not None and task.get("status") == "failed",
              "SHA-256 不匹配置 failed")
        check("SHA-256" in ((task or {}).get("error") or ""),
              "校验失败原因明确")
        if bad_id:
            api_http("DELETE", base + "/api/downloads/%d?deleteData=1" % bad_id,
                     token=token)

        code, _ = api_http("POST", base + "/api/downloads", token=token, data={
            "kind": "http", "source": source_base + "/file.bin",
            "sha256": "not-a-digest",
            "dest": {"root": "@private", "path": "digest"},
        })
        check(code == 400, "非法 sha256 参数被拒绝")

        # ---- 媒体自动入库：下载完成的图片直接出现在相册索引 ----
        code, body = api_http("POST", base + "/api/downloads", token=token, data={
            "kind": "http", "source": source_base + "/pic.png",
            "dest": {"root": "@private", "path": "photos"},
        })
        media_id = json.loads(body).get("id", 0) if code == 201 else 0
        check(code == 201 and media_id > 0, "创建媒体下载任务")
        task = wait_task(media_id, {"done", "failed"}) if media_id else None
        check(task is not None and task.get("status") == "done", "媒体文件下载完成")
        check(media_indexed("pic.png"), "下载完成后自动入库（媒体）")
        if media_id:
            api_http("DELETE", base + "/api/downloads/%d?deleteData=1" % media_id,
                     token=token)

        # ---- 任务列表：排序 / 分页 / 总数 ----
        list_ids = []
        for idx in range(3):
            code, body = api_http("POST", base + "/api/downloads", token=token, data={
                "kind": "http", "source": source_base + "/slow.bin",
                "paused": True,
                "dest": {"root": "@private", "path": "list-%d" % idx},
            })
            check(code == 201, "创建列表测试任务 %d" % idx)
            if code == 201:
                list_ids.append(json.loads(body)["id"])

        code, body = api_http(
            "GET", base + "/api/downloads?sort=id&order=asc&limit=2&offset=0",
            token=token)
        page1 = json.loads(body) if code == 200 else {}
        check(code == 200, "任务列表按 id 升序")
        check(page1.get("limit") == 2 and page1.get("offset") == 0,
              "列表回显分页参数")
        check(int(page1.get("total") or 0) >= 3, "列表返回过滤后总数")
        tasks1 = page1.get("tasks") or []
        check(len(tasks1) == 2, "limit 生效")
        check([t["id"] for t in tasks1] == sorted(t["id"] for t in tasks1),
              "升序排序生效")

        code, body = api_http(
            "GET", base + "/api/downloads?sort=id&order=asc&limit=2&offset=2",
            token=token)
        page2 = json.loads(body) if code == 200 else {}
        tasks2 = page2.get("tasks") or []
        expect2 = max(0, min(2, int(page1.get("total") or 0) - 2))
        check(code == 200 and len(tasks2) == expect2, "offset 翻页生效")
        check(not ({t["id"] for t in tasks1} & {t["id"] for t in tasks2}),
              "两页任务不重叠")

        code, body = api_http(
            "GET", base + "/api/downloads?sort=id%3B%20DROP%20TABLE&order=odd",
            token=token)
        check(code == 200 and len((json.loads(body).get("tasks") or [])) >= 3,
              "非法排序参数回退默认")

        code, body = api_http("GET", base + "/api/downloads?status=paused",
                              token=token)
        filtered = json.loads(body).get("tasks") or [] if code == 200 else []
        check(code == 200 and filtered
              and all(t["status"] == "paused" for t in filtered),
              "状态筛选生效")

        # ---- 批量操作：pause / resume / clear ----
        code, body = api_http("POST", base + "/api/downloads/batch", token=token,
                              data={"action": "resume"})
        check(code == 200 and int(json.loads(body).get("affected") or 0) >= 3,
              "批量继续任务")

        code, body = api_http("POST", base + "/api/downloads/batch", token=token,
                              data={"action": "pause"})
        check(code == 200 and int(json.loads(body).get("affected") or 0) >= 3,
              "批量暂停任务")
        code, body = api_http("GET", base + "/api/downloads?status=paused",
                              token=token)
        paused_now = [t for t in (json.loads(body).get("tasks") or [])
                      if t["id"] in list_ids]
        check(len(paused_now) == len(list_ids), "批量暂停后状态为 paused")

        for task_id in list_ids[:2]:
            code, _ = api_http("POST", base + "/api/downloads/%d/cancel" % task_id,
                               token=token)
            check(code == 200, "取消批量清理测试任务")
        code, body = api_http("POST", base + "/api/downloads/batch", token=token,
                              data={"action": "clear", "status": "cancelled"})
        check(code == 200 and int(json.loads(body).get("affected") or 0) >= 2,
              "批量清空已取消任务")
        code, _ = api_http("GET", base + "/api/downloads/%d" % list_ids[0],
                           token=token)
        check(code == 404, "批量清空后任务已删除")

        if len(list_ids) > 2:
            api_http("DELETE",
                     base + "/api/downloads/%d?deleteData=1" % list_ids[2],
                     token=token)

        # ---- 删除失败任务 + 暂存根目录回收 ----
        code, _ = api_http("DELETE", base + "/api/downloads/%d" % missing_id,
                           token=token)
        check(code == 200, "删除失败任务")
        check(not os.path.exists(os.path.join(files_root, ".users", "admin", ".linas-downloads")),
              "空暂存根目录已回收")

        return 0 if not failures else 1
    finally:
        try:
            proc.terminate()
            proc.wait(timeout=10)
        except Exception:                                # noqa: BLE001
            proc.kill()
        if seeder is not None and seeder.poll() is None:
            seeder.terminate()
            try:
                seeder.wait(timeout=5)
            except Exception:                            # noqa: BLE001
                seeder.kill()
        if tracker is not None:
            tracker.shutdown()
        log.close()
        webhook.shutdown()
        server.shutdown()
        if failures:
            print("\n---- web.log (tail) ----")
            print(open(os.path.join(work, "web.log"), encoding="utf-8",
                       errors="replace").read()[-3000:])
            print("临时目录: " + work)
        elif not args.keep_logs:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())

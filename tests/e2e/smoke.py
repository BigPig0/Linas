#!/usr/bin/env python3
"""Linas 端到端冒烟测试。

真实起停 FTP/SFTP/SMB 独立服务 + linas-web，用 HTTP/FTP 客户端验证主要能力：
  * 21 个 API 端点返回 200
  * 媒体原文件 Range（206）
  * 文件管理器：建目录 / 上传 / 下载 / 重命名 / 删除
  * 回收站：列出 / 还原 / 清空
  * 分享链接：匿名访问与下载
  * 自助改密
  * FTP 登录（可选）与 删除入回收站

用法：
  python3 tests/e2e/smoke.py --web build/Linas/bin/linas-web \
      --ftp build/Linas/bin/linas-ftp --sftp build/Linas/bin/linas-sftp --smb build/Linas/bin/linas-smb \
      --conf conf/linas.conf --www www
  # 可选：--keep-logs 保留临时目录；--skip-ftp 跳过 FTP 段

仅使用 Python 标准库；失败时打印服务日志尾部并以非 0 退出。
"""
import argparse
import base64
import ftplib
import hashlib
import io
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

FAILED = []


def log(msg):
    print("  " + msg, flush=True)


def check(cond, what):
    if cond:
        print("  [ok]   " + what, flush=True)
    else:
        print("  [FAIL] " + what, flush=True)
        FAILED.append(what)


def patch_section_setting(conf, section, key, value):
    """替换指定 section 的某个键；不存在则插到段首。"""
    match = re.search(r"(?m)^[ \t]*\[" + re.escape(section) + r"\][ \t]*$", conf)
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


def patch_web_setting(conf, key, value):
    return patch_section_setting(conf, "Web", key, value)


def patch_web_listen(conf, port):
    """把 [Web] 的 host/port 改为测试用回环地址，不依赖模板里的当前端口。"""
    conf = patch_web_setting(conf, "host", "127.0.0.1")
    return patch_web_setting(conf, "port", str(port))

_USED_PORTS = set()


def free_port():
    """分配一个本次运行内不重复的空闲端口。

    仅 bind(0) 后立即关闭时，内核可能连续返回同一个端口（曾导致 web 与 SMB
    拿到同一端口，web 绑定失败而测试误判为已监听），因此这里记录已用端口。
    """
    for _ in range(100):
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
            s.bind(("127.0.0.1", 0))
            port = s.getsockname()[1]
        if port not in _USED_PORTS:
            _USED_PORTS.add(port)
            return port
    raise RuntimeError("无法分配不重复的空闲端口")


class MiniWs:
    """最小 WebSocket 客户端（仅文本帧，测试用）。"""

    def __init__(self, sock, buffer=b""):
        self.sock = sock
        self.buffer = buffer

    def _take(self, n, timeout):
        self.sock.settimeout(timeout)
        while len(self.buffer) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                return None
            self.buffer += chunk
        data, self.buffer = self.buffer[:n], self.buffer[n:]
        return data

    def read_text(self, timeout=5):
        try:
            header = self._take(2, timeout)
            if header is None:
                return None
            length = header[1] & 0x7f
            if length == 126:
                ext = self._take(2, timeout)
                length = int.from_bytes(ext, "big") if ext else 0
            elif length == 127:
                ext = self._take(8, timeout)
                length = int.from_bytes(ext, "big") if ext else 0
            payload = self._take(length, timeout) if length else b""
            return payload.decode(errors="replace") if payload is not None else None
        except OSError:
            return None

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass


def ws_connect(port, path):
    """完成 WebSocket 握手；返回 MiniWs（失败返回 None）。"""
    try:
        sock = socket.create_connection(("127.0.0.1", port), timeout=5)
        key = base64.b64encode(os.urandom(16)).decode()
        req = ("GET %s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nUpgrade: websocket\r\n"
               "Connection: Upgrade\r\nSec-WebSocket-Key: %s\r\n"
               "Sec-WebSocket-Version: 13\r\n\r\n") % (path, port, key)
        sock.sendall(req.encode())
        resp = sock.recv(65536)
        if b" 101 " not in resp.split(b"\r\n")[0]:
            sock.close()
            return None
        # 握手应答与首个帧可能在同一包里到达
        split = resp.find(b"\r\n\r\n")
        leftover = resp[split + 4:] if split >= 0 else b""
        return MiniWs(sock, leftover)
    except OSError:
        return None


def wait_port(port, timeout=20):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=1):
                return True
        except OSError:
            time.sleep(0.2)
    return False


def http(method, url, data=None, token=None, headers=None, raw=False, timeout=30):
    h = dict(headers or {})
    if data is not None and "Content-Type" not in h:
        h["Content-Type"] = "application/json"
    if token:
        h["Authorization"] = "Bearer " + token
    body = None
    if data is not None:
        body = data if isinstance(data, (bytes, bytearray)) else json.dumps(data).encode()
    req = urllib.request.Request(url, data=body, headers=h, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            payload = resp.read()
            return resp.status, (payload if raw else payload.decode(errors="replace")), dict(resp.headers)
    except urllib.error.HTTPError as e:
        payload = e.read()
        return e.code, (payload if raw else payload.decode(errors="replace")), dict(e.headers)


# ---------------- 本地 mock provider（按真实 TMDB 响应格式）----------------


class MockTmdbProvider:
    """按真实 TMDB v3 响应格式提供搜索/详情/海报，用于校验刮削的解析与流程。

    真实字段名（results[].title/overview/vote_average/poster_path、
    genres[].name 等）原样返回，避免 mock 与真实结构不一致导致「假通过」。
    """

    def __init__(self, poster_bytes):
        from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
        import threading

        self.hits = []

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *args):
                pass

            def _send(self, body, ctype):
                self.send_response(200)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def do_GET(self):
                self.server.hits.append(self.path)
                path = self.path.split("?")[0]
                if path.startswith("/3/search/movie"):
                    body = json.dumps({
                        "page": 1,
                        "total_results": 1,
                        "total_pages": 1,
                        "results": [{
                            "id": 424242,
                            "title": "Mock 电影",
                            "original_title": "Mock Movie",
                            "release_date": "2019-05-01",
                            "overview": "",
                            "vote_average": 7.5,
                            "genre_ids": [18, 28],
                            "poster_path": "/mockposter.jpg",
                        }],
                    }, ensure_ascii=False).encode("utf-8")
                    self._send(body, "application/json")
                elif path.startswith("/3/search/tv"):
                    body = json.dumps({
                        "page": 1,
                        "total_results": 1,
                        "results": [{
                            "id": 434343,
                            "name": "Mock 剧集",
                            "original_name": "Mock Show",
                            "first_air_date": "2020-03-01",
                            "overview": "",
                            "vote_average": 7.9,
                            "genre_ids": [18],
                            "poster_path": "/mockposter.jpg",
                        }],
                    }, ensure_ascii=False).encode("utf-8")
                    self._send(body, "application/json")
                elif path.startswith("/3/tv/"):
                    body = json.dumps({
                        "id": 434343,
                        "name": "Mock 剧集",
                        "first_air_date": "2020-03-01",
                        "overview": "这是 mock 返回的剧集简介",
                        "vote_average": 7.9,
                        "genres": [{"id": 18, "name": "剧情"}],
                        "poster_path": "/mockposter.jpg",
                    }, ensure_ascii=False).encode("utf-8")
                    self._send(body, "application/json")
                elif path.startswith("/3/movie/"):
                    body = json.dumps({
                        "id": 424242,
                        "title": "Mock 电影",
                        "original_title": "Mock Movie",
                        "release_date": "2019-05-01",
                        "overview": "这是 mock 返回的简介",
                        "vote_average": 8.2,
                        "genres": [{"id": 18, "name": "剧情"},
                                   {"id": 28, "name": "动作"}],
                        "poster_path": "/mockposter.jpg",
                    }, ensure_ascii=False).encode("utf-8")
                    self._send(body, "application/json")
                elif "/w500" in path:
                    self._send(self.server.poster, "image/jpeg")
                else:
                    self.send_response(404)
                    self.send_header("Content-Length", "0")
                    self.end_headers()

        self.httpd = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.httpd.daemon_threads = True
        self.httpd.hits = self.hits
        self.httpd.poster = poster_bytes
        self.port = self.httpd.server_address[1]
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()

    def stop(self):
        try:
            self.httpd.shutdown()
            self.httpd.server_close()
        except Exception:
            pass


class MockHttpProxy:
    """最小 HTTP 正向代理：验证绝对 URI、Basic 认证与转发（不处理 CONNECT）。"""

    def __init__(self):
        from http.client import HTTPConnection
        from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
        import threading

        self.hits = []
        self.auth = []
        self._HTTPConnection = HTTPConnection

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *args):
                pass

            def do_GET(self):
                if not self.path.startswith("http://"):
                    self.send_response(400)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                self.server.hits.append(self.path)
                self.server.auth.append(self.headers.get("Proxy-Authorization", ""))
                parsed = urllib.parse.urlsplit(self.path)
                target_path = parsed.path or "/"
                if parsed.query:
                    target_path += "?" + parsed.query
                headers = {}
                for key, value in self.headers.items():
                    if key.lower() in ("proxy-authorization", "proxy-connection",
                                       "connection", "host", "content-length"):
                        continue
                    headers[key] = value
                headers["Host"] = parsed.netloc
                try:
                    conn = self.server.HTTPConnection(parsed.hostname, parsed.port or 80, timeout=10)
                    conn.request("GET", target_path, headers=headers)
                    resp = conn.getresponse()
                    body = resp.read()
                    self.send_response(resp.status, resp.reason)
                    for key, value in resp.getheaders():
                        if key.lower() in ("content-length", "connection",
                                           "transfer-encoding"):
                            continue
                        self.send_header(key, value)
                    self.send_header("Content-Length", str(len(body)))
                    self.send_header("Connection", "close")
                    self.end_headers()
                    self.wfile.write(body)
                    conn.close()
                except Exception as exc:  # noqa: BLE001
                    self.send_response(502)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    self.server.errors.append(str(exc))
                self.close_connection = True

            def do_CONNECT(self):
                self.send_response(501)
                self.send_header("Content-Length", "0")
                self.end_headers()
                self.close_connection = True

        self.httpd = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.httpd.daemon_threads = True
        self.httpd.hits = self.hits
        self.httpd.auth = self.auth
        self.httpd.errors = []
        self.httpd.HTTPConnection = HTTPConnection
        self.port = self.httpd.server_address[1]
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()

    def stop(self):
        try:
            self.httpd.shutdown()
            self.httpd.server_close()
        except Exception:  # noqa: BLE001
            pass


class MockAliyunDrive:
    """最小阿里云盘 OpenAPI 模拟：token/list/get/download/create+part+complete/
    recycle/update/move。用于 e2e 验证云盘驱动（无需真实账号）。"""

    def __init__(self):
        self.lock = threading.Lock()
        self.nodes = {
            "root": {"name": "/", "type": "folder", "parent": "", "data": b""},
            "f-docs": {"name": "docs", "type": "folder", "parent": "root", "data": b""},
            "f-readme": {"name": "readme.txt", "type": "file", "parent": "f-docs",
                         "data": b"hello\n"},
            "f-pic": {"name": "pic.jpg", "type": "file", "parent": "root",
                      "data": bytes.fromhex("ffd8ffe000104a4649460001") + b"x" * 64},
        }
        self.next_id = 1

    def _new_id(self, prefix="f"):
        with self.lock:
            self.next_id += 1
            return "%s-%d" % (prefix, self.next_id)

    def node_json(self, node_id, node):
        return {"file_id": node_id, "name": node["name"], "type": node["type"],
                "size": len(node["data"]),
                "updated_at": "2026-01-02T03:04:05.000Z"}

    def start(self):
        import json
        from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
        outer = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"
            server_version = "MockAliyun/1.0"

            def log_message(self, *args):
                pass

            def _send(self, body=b"", status=200, ctype="application/json", extra=None):
                if isinstance(body, (dict, list)):
                    body = json.dumps(body).encode("utf-8")
                self.send_response(status)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(body)))
                for k, v in (extra or {}).items():
                    self.send_header(k, v)
                self.end_headers()
                try:
                    self.wfile.write(body)
                except Exception:
                    pass

            def _json_body(self):
                n = int(self.headers.get("Content-Length") or 0)
                raw = self.rfile.read(n) if n else b"{}"
                try:
                    return json.loads(raw.decode("utf-8") or "{}")
                except Exception:
                    return {}

            def do_GET(self):
                path = self.path.split("?")[0]
                if path == "/adrive/v1.0/user/getDriveInfo":
                    return self._send({"resource_drive_id": "d1"})
                if path.startswith("/dl/"):
                    nid = path.rsplit("/", 1)[-1]
                    with outer.lock:
                        node = outer.nodes.get(nid)
                        data = node["data"] if node else None
                    if data is None:
                        return self._send({"error": "not found"}, 404)
                    rng = self.headers.get("Range")
                    if rng and rng.startswith("bytes="):
                        spec = rng[6:]
                        a, _, b = spec.partition("-")
                        start = int(a or 0)
                        end = int(b) if b else len(data) - 1
                        end = min(end, len(data) - 1)
                        chunk = data[start:end + 1]
                        return self._send(chunk, 206, "application/octet-stream",
                                          {"Content-Range":
                                           "bytes %d-%d/%d" % (start, end, len(data))})
                    return self._send(data, 200, "application/octet-stream")
                return self._send({"error": "not found"}, 404)

            def do_POST(self):
                path = self.path.split("?")[0]
                body = self._json_body()
                if path == "/oauth/access_token":
                    return self._send({"access_token": "mock-access",
                                       "refresh_token": "mock-refresh",
                                       "expires_in": 7200})
                auth = self.headers.get("Authorization") or ""
                if not auth.startswith("Bearer "):
                    return self._send({"code": "AccessTokenInvalid"}, 401)
                if path == "/adrive/v1.0/user/getDriveInfo":
                    return self._send({"resource_drive_id": "d1"})
                if path == "/adrive/v1.0/openFile/list":
                    parent = body.get("parent_file_id", "root")
                    with outer.lock:
                        items = [outer.node_json(i, n) for i, n in outer.nodes.items()
                                 if n["parent"] == parent]
                    return self._send({"items": items, "next_marker": ""})
                if path == "/adrive/v1.0/openFile/get":
                    with outer.lock:
                        n = outer.nodes.get(body.get("file_id"))
                    if not n:
                        return self._send({"code": "NotFound"}, 404)
                    return self._send(outer.node_json(body["file_id"], n))
                if path == "/adrive/v1.0/openFile/getDownloadUrl":
                    nid = body.get("file_id")
                    return self._send({"url": outer.base + "/dl/" + nid})
                if path == "/adrive/v1.0/openFile/create":
                    nid = outer._new_id()          # 先取 id（_new_id 自己加锁）
                    with outer.lock:
                        name = body.get("name")
                        parent = body.get("parent_file_id", "root")
                        # overwrite 同名文件
                        for i, n in list(outer.nodes.items()):
                            if n["name"] == name and n["parent"] == parent:
                                if body.get("check_name_mode") == "overwrite":
                                    outer.nodes.pop(i, None)
                                else:
                                    return self._send({"code": "AlreadyExists"}, 409)
                        if body.get("type") == "folder":
                            outer.nodes[nid] = {"name": name, "type": "folder",
                                                "parent": parent, "data": b""}
                            return self._send({"file_id": nid, "type": "folder"})
                        outer.nodes[nid] = {"name": name, "type": "file",
                                            "parent": parent, "data": b"",
                                            "uploading": True}
                    size = int(body.get("size") or 0)
                    nparts = max(1, (size + 4 * 1024 * 1024 - 1) // (4 * 1024 * 1024))
                    return self._send({
                        "file_id": nid, "upload_id": "up-" + nid,
                        "part_info_list": [{
                            "part_number": i + 1,
                            "upload_url": "%s/upload/%s/%d" % (outer.base, nid, i + 1),
                        } for i in range(nparts)],
                    })
                if path == "/adrive/v1.0/openFile/complete":
                    with outer.lock:
                        n = outer.nodes.get(body.get("file_id"))
                        if n:
                            n["uploading"] = False
                    return self._send({"file_id": body.get("file_id")})
                if path == "/adrive/v1.0/openFile/recycle":
                    with outer.lock:
                        outer.nodes.pop(body.get("file_id"), None)
                    return self._send({})
                if path == "/adrive/v1.0/openFile/update":
                    with outer.lock:
                        n = outer.nodes.get(body.get("file_id"))
                        if n and body.get("name"):
                            n["name"] = body["name"]
                    return self._send({})
                if path == "/adrive/v1.0/openFile/move":
                    with outer.lock:
                        n = outer.nodes.get(body.get("file_id"))
                        if n:
                            n["parent"] = body.get("to_parent_file_id", n["parent"])
                            if body.get("new_name"):
                                n["name"] = body["new_name"]
                    return self._send({})
                return self._send({"error": "not found"}, 404)

            def do_PUT(self):
                path = self.path.split("?")[0]
                n = int(self.headers.get("Content-Length") or 0)
                data = self.rfile.read(n) if n else b""
                if path.startswith("/upload/"):
                    parts = path.strip("/").split("/")
                    nid = parts[1]
                    with outer.lock:
                        node = outer.nodes.get(nid)
                        if node:
                            node["data"] += data
                    return self._send({}, 200)
                return self._send({"error": "not found"}, 404)

        self.httpd = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.httpd.daemon_threads = True
        self.port = self.httpd.server_address[1]
        self.base = "http://127.0.0.1:%d" % self.port
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()
        return self

    def stop(self):
        try:
            self.httpd.shutdown()
            self.httpd.server_close()
        except Exception:  # noqa: BLE001
            pass


class MockOneDrive:
    """最小 OneDrive Graph 模拟（v1.0/me/drive）：列表/下载(Range)/上传/
    createUploadSession/建目录/删除/PATCH 改名或移动。"""

    def __init__(self):
        self.lock = threading.Lock()
        self.nodes = {
            "/": {"folder": True, "data": b""},
            "/docs": {"folder": True, "data": b""},
            "/docs/readme.txt": {"folder": False, "data": b"hello\n"},
            "/pic.jpg": {"folder": False,
                         "data": bytes.fromhex("ffd8ffe000104a4649460001") + b"x" * 64},
        }
        self.next_upload = 1
        self.uploads = {}   # session id -> target path

    def _children(self, folder):
        prefix = "/" if folder == "/" else folder + "/"
        out = []
        for path, node in self.nodes.items():
            if path == folder or not path.startswith(prefix):
                continue
            rest = path[len(prefix):]
            if "/" in rest:
                continue
            out.append({"id": path, "name": rest,
                        "size": 0 if node["folder"] else len(node["data"]),
                        "lastModifiedDateTime": "2026-01-02T03:04:05Z",
                        "folder": {} if node["folder"] else None,
                        "file": None if node["folder"] else {}})
        return out

    def _item(self, path):
        node = self.nodes.get(path)
        if node is None:
            return None
        name = path.rsplit("/", 1)[-1] or "/"
        item = {"id": path, "name": name,
                "size": 0 if node["folder"] else len(node["data"]),
                "lastModifiedDateTime": "2026-01-02T03:04:05Z",
                "folder": {} if node["folder"] else None,
                "file": None if node["folder"] else {}}
        if not node["folder"]:
            item["@microsoft.graph.downloadUrl"] = self.base + "/dl" + path
        return item

    def start(self):
        import json
        from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
        outer = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"
            server_version = "MockOneDrive/1.0"

            def log_message(self, *args):
                pass

            def _send(self, body=b"", status=200, ctype="application/json", extra=None):
                if isinstance(body, (dict, list)):
                    body = json.dumps(body).encode("utf-8")
                self.send_response(status)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(body)))
                for k, v in (extra or {}).items():
                    self.send_header(k, v)
                self.end_headers()
                try:
                    self.wfile.write(body)
                except Exception:
                    pass

            def _item_path(self):
                path = self.path.split("?")[0]
                prefix = "/v1.0/me/drive/root:"
                if not path.startswith(prefix):
                    return None
                rest = path[len(prefix):]
                if rest.endswith(":/content"):
                    rest = rest[:-len(":/content")]
                elif rest.endswith(":/children"):
                    rest = rest[:-len(":/children")]
                elif rest.endswith(":/createUploadSession"):
                    rest = rest[:-len(":/createUploadSession")]
                elif rest.endswith(":"):
                    rest = rest[:-1]
                rest = urllib.parse.unquote(rest)
                return rest if rest else "/"

            def do_POST(self):
                path = self.path.split("?")[0]
                n = int(self.headers.get("Content-Length") or 0)
                raw = self.rfile.read(n) if n else b""
                if path.endswith("/oauth/token"):
                    return self._send({"access_token": "mock-od",
                                       "refresh_token": "mock-od-refresh",
                                       "expires_in": 3600})
                if not (self.headers.get("Authorization") or "").startswith("Bearer "):
                    return self._send({"error": "unauthorized"}, 401)
                try:
                    body = json.loads(raw.decode("utf-8") or "{}")
                except Exception:
                    body = {}
                if path == "/v1.0/me/drive/root/children" \
                   or path.endswith(":/children"):
                    parent = "/" if path == "/v1.0/me/drive/root/children" \
                             else self._item_path()
                    name = body.get("name") or ""
                    target = (parent.rstrip("/") + "/" + name) if parent != "/" \
                             else "/" + name
                    with outer.lock:
                        outer.nodes[target] = {"folder": "folder" in body, "data": b""}
                    return self._send(outer._item(target), 201)
                if path.endswith(":/createUploadSession"):
                    target = self._item_path()
                    with outer.lock:
                        sid = "s%d" % outer.next_upload
                        outer.next_upload += 1
                        outer.uploads[sid] = target
                    return self._send({"uploadUrl": outer.base + "/upload/" + sid})
                return self._send({}, 200)

            def do_GET(self):
                path = self.path.split("?")[0]
                if path.startswith("/dl/"):
                    npath = "/" + urllib.parse.unquote(path[len("/dl/"):]).lstrip("/")
                    with outer.lock:
                        node = outer.nodes.get(npath)
                    if node is None:
                        return self._send({"error": "not found"}, 404)
                    data = node["data"]
                    rng = self.headers.get("Range")
                    if rng and rng.startswith("bytes="):
                        a, _, b = rng[6:].partition("-")
                        start = int(a or 0)
                        end = int(b) if b else len(data) - 1
                        end = min(end, len(data) - 1)
                        return self._send(data[start:end + 1], 206,
                                          "application/octet-stream",
                                          {"Content-Range": "bytes %d-%d/%d"
                                           % (start, end, len(data))})
                    return self._send(data, 200, "application/octet-stream")
                if not (self.headers.get("Authorization") or "").startswith("Bearer "):
                    return self._send({"error": "unauthorized"}, 401)
                if path == "/v1.0/me/drive/root/children":
                    return self._send({"value": outer._children("/")})
                if path.endswith(":/children"):
                    parent = self._item_path()
                    return self._send({"value": outer._children(parent)})
                item = None
                ipath = self._item_path()
                if ipath is not None:
                    with outer.lock:
                        item = outer._item(ipath)
                if item is None:
                    return self._send({"error": "not found"}, 404)
                return self._send(item)

            def do_PUT(self):
                path = self.path.split("?")[0]
                n = int(self.headers.get("Content-Length") or 0)
                data = self.rfile.read(n) if n else b""
                if path.startswith("/upload/"):
                    sid = path.rsplit("/", 1)[-1]
                    rng = self.headers.get("Content-Range") or ""
                    with outer.lock:
                        target = outer.uploads.get(sid)
                        if target is None:
                            return self._send({"error": "not found"}, 404)
                        node = outer.nodes.get(target) or {"folder": False, "data": b""}
                        node["data"] += data
                        outer.nodes[target] = node
                        total = rng.split("/")[-1] if "/" in rng else ""
                        if total.isdigit() and len(node["data"]) >= int(total):
                            outer.uploads.pop(sid, None)
                    return self._send(outer._item(target), 200)
                ipath = self._item_path()
                if ipath is None:
                    return self._send({"error": "not found"}, 404)
                with outer.lock:
                    outer.nodes[ipath] = {"folder": False, "data": data}
                return self._send(outer._item(ipath), 201)

            def do_DELETE(self):
                ipath = self._item_path()
                with outer.lock:
                    for p in list(outer.nodes):
                        if p == ipath or p.startswith(ipath + "/"):
                            outer.nodes.pop(p, None)
                return self._send({}, 204)

            def do_PATCH(self):
                n = int(self.headers.get("Content-Length") or 0)
                raw = self.rfile.read(n) if n else b"{}"
                try:
                    body = json.loads(raw.decode("utf-8") or "{}")
                except Exception:
                    body = {}
                ipath = self._item_path()
                with outer.lock:
                    node = outer.nodes.pop(ipath, None)
                    if node is None:
                        return self._send({"error": "not found"}, 404)
                    parent = body.get("parentReference", {}).get("id") or \
                             (ipath.rsplit("/", 1)[0] or "/")
                    name = body.get("name") or ipath.rsplit("/", 1)[-1]
                    target = (parent.rstrip("/") + "/" + name) if parent != "/" \
                             else "/" + name
                    outer.nodes[target] = node
                return self._send(outer._item(target), 200)

        self.httpd = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.httpd.daemon_threads = True
        self.port = self.httpd.server_address[1]
        self.base = "http://127.0.0.1:%d" % self.port
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()
        return self

    def stop(self):
        try:
            self.httpd.shutdown()
            self.httpd.server_close()
        except Exception:  # noqa: BLE001
            pass


class MockGoogleDrive:
    """最小 Google Drive v3 模拟：OAuth/查询/下载(Range)/multipart 上传/
    建目录/删除/PATCH 改名与移动。"""

    FOLDER = "application/vnd.google-apps.folder"

    def __init__(self):
        self.lock = threading.Lock()
        self.nodes = {
            "root": {"name": "root", "mime": self.FOLDER, "parent": "", "data": b""},
            "g-docs": {"name": "docs", "mime": self.FOLDER, "parent": "root",
                       "data": b""},
            "g-readme": {"name": "readme.txt", "mime": "text/plain",
                         "parent": "g-docs", "data": b"hello\n"},
            "g-pic": {"name": "pic.jpg", "mime": "image/jpeg", "parent": "root",
                      "data": bytes.fromhex("ffd8ffe000104a4649460001") + b"x" * 64},
        }
        self.next_id = 100

    def _new_id(self):
        with self.lock:
            self.next_id += 1
            return "g-%d" % self.next_id

    def _item(self, nid):
        n = self.nodes.get(nid)
        if n is None:
            return None
        item = {"id": nid, "name": n["name"], "mimeType": n["mime"],
                "modifiedTime": "2026-01-02T03:04:05Z"}
        if n["mime"] != self.FOLDER:
            item["size"] = str(len(n["data"]))
        return item

    def start(self):
        import json
        from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
        outer = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"
            server_version = "MockGoogle/1.0"

            def log_message(self, *args):
                pass

            def _send(self, body=b"", status=200, ctype="application/json", extra=None):
                if isinstance(body, (dict, list)):
                    body = json.dumps(body).encode("utf-8")
                self.send_response(status)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(body)))
                for k, v in (extra or {}).items():
                    self.send_header(k, v)
                self.end_headers()
                try:
                    self.wfile.write(body)
                except Exception:
                    pass

            def _json_body(self):
                n = int(self.headers.get("Content-Length") or 0)
                raw = self.rfile.read(n) if n else b"{}"
                try:
                    return json.loads(raw.decode("utf-8") or "{}")
                except Exception:
                    return {}

            def do_GET(self):
                parsed = urllib.parse.urlparse(self.path)
                path = parsed.path
                qs = urllib.parse.parse_qs(parsed.query)
                if path.startswith("/dl/"):
                    nid = path.rsplit("/", 1)[-1]
                    with outer.lock:
                        node = outer.nodes.get(nid)
                    if node is None:
                        return self._send({"error": "not found"}, 404)
                    data = node["data"]
                    rng = self.headers.get("Range")
                    if rng and rng.startswith("bytes="):
                        a, _, b = rng[6:].partition("-")
                        start = int(a or 0)
                        end = int(b) if b else len(data) - 1
                        end = min(end, len(data) - 1)
                        return self._send(data[start:end + 1], 206,
                                          "application/octet-stream",
                                          {"Content-Range": "bytes %d-%d/%d"
                                           % (start, end, len(data))})
                    return self._send(data, 200, "application/octet-stream")
                if not (self.headers.get("Authorization") or "").startswith("Bearer "):
                    return self._send({"error": "unauthorized"}, 401)
                if path == "/drive/v3/files":
                    q = (qs.get("q") or [""])[0]
                    import re as _re
                    name_m = _re.search(r"name='([^']*)'", q)
                    parent_m = _re.search(r"'([^']+)' in parents", q)
                    parent = parent_m.group(1) if parent_m else None
                    name = name_m.group(1) if name_m else None
                    with outer.lock:
                        ids = []
                        for nid, n in outer.nodes.items():
                            if nid == "root":
                                continue
                            if parent and n["parent"] != parent:
                                continue
                            if name is not None and n["name"] != name:
                                continue
                            ids.append(nid)
                        files = [outer._item(i) for i in ids]
                    return self._send({"files": files})
                if path.startswith("/drive/v3/files/"):
                    nid = path.rsplit("/", 1)[-1]
                    with outer.lock:
                        node = outer.nodes.get(nid)
                    if node is None:
                        return self._send({"error": "not found"}, 404)
                    if (qs.get("alt") or [""])[0] == "media":
                        data = node["data"]
                        rng = self.headers.get("Range")
                        if rng and rng.startswith("bytes="):
                            a, _, b = rng[6:].partition("-")
                            start = int(a or 0)
                            end = int(b) if b else len(data) - 1
                            end = min(end, len(data) - 1)
                            return self._send(data[start:end + 1], 206,
                                              "application/octet-stream",
                                              {"Content-Range": "bytes %d-%d/%d"
                                               % (start, end, len(data))})
                        return self._send(data, 200, "application/octet-stream")
                    if "parents" in (qs.get("fields") or [""])[0]:
                        return self._send({"parents": [node["parent"]]})
                    return self._send(outer._item(nid))
                return self._send({"error": "not found"}, 404)

            def do_POST(self):
                parsed = urllib.parse.urlparse(self.path)
                path = parsed.path
                if path == "/oauth/token":
                    n = int(self.headers.get("Content-Length") or 0)
                    if n:
                        self.rfile.read(n)
                    return self._send({"access_token": "mock-g",
                                       "expires_in": 3600})
                if path.startswith("/upload/drive/v3/files"):
                    qs = urllib.parse.parse_qs(parsed.query)
                    if (qs.get("uploadType") or [""])[0] == "resumable":
                        body = self._json_body()
                        nid = outer._new_id()
                        with outer.lock:
                            outer.nodes[nid] = {"name": body.get("name", "file"),
                                                "mime": "application/octet-stream",
                                                "parent": (body.get("parents") or ["root"])[0],
                                                "data": b"", "session": True}
                        return self._send({}, 200,
                                          extra={"Location": outer.base +
                                                 "/upload/session/" + nid,
                                                 "X-Upload-Id": nid})
                    # multipart
                    n = int(self.headers.get("Content-Length") or 0)
                    raw = self.rfile.read(n) if n else b""
                    ctype = self.headers.get("Content-Type") or ""
                    boundary = ctype.split("boundary=")[-1].encode()
                    parts = raw.split(b"--" + boundary)
                    meta = {}
                    data = b""
                    for part in parts:
                        if b"Content-Type: application/json" in part:
                            body = part.split(b"\r\n\r\n", 1)[-1].strip()
                            try:
                                meta = json.loads(body.decode("utf-8"))
                            except Exception:
                                meta = {}
                        elif b"Content-Type: application/octet-stream" in part:
                            data = part.split(b"\r\n\r\n", 1)[-1]
                            if data.endswith(b"\r\n"):
                                data = data[:-2]
                    nid = outer._new_id()
                    with outer.lock:
                        outer.nodes[nid] = {"name": meta.get("name", "file"),
                                            "mime": "application/octet-stream",
                                            "parent": (meta.get("parents") or ["root"])[0],
                                            "data": data}
                    return self._send(outer._item(nid), 200)
                if path == "/drive/v3/files":
                    body = self._json_body()
                    nid = outer._new_id()
                    with outer.lock:
                        outer.nodes[nid] = {"name": body.get("name", "dir"),
                                            "mime": body.get("mimeType", outer.FOLDER),
                                            "parent": (body.get("parents") or ["root"])[0],
                                            "data": b""}
                    return self._send(outer._item(nid), 200)
                return self._send({"error": "not found"}, 404)

            def do_PUT(self):
                parsed = urllib.parse.urlparse(self.path)
                path = parsed.path
                n = int(self.headers.get("Content-Length") or 0)
                data = self.rfile.read(n) if n else b""
                if path.startswith("/upload/session/"):
                    nid = path.rsplit("/", 1)[-1]
                    with outer.lock:
                        node = outer.nodes.get(nid)
                        if node is not None:
                            node["data"] += data
                            item = outer._item(nid)
                            rng = self.headers.get("Content-Range") or ""
                            if rng and rng.split("/")[-1].isdigit():
                                total = int(rng.split("/")[-1])
                                if len(node["data"]) >= total:
                                    node.pop("session", None)
                                    return self._send(item, 200)
                    return self._send({}, 308)
                return self._send({"error": "not found"}, 404)

            def do_DELETE(self):
                path = urllib.parse.urlparse(self.path).path
                if path.startswith("/drive/v3/files/"):
                    nid = path.rsplit("/", 1)[-1]
                    with outer.lock:
                        for i in list(outer.nodes):
                            if i == nid or outer.nodes[i]["parent"] == nid:
                                outer.nodes.pop(i, None)
                    return self._send({}, 204)
                return self._send({"error": "not found"}, 404)

            def do_PATCH(self):
                parsed = urllib.parse.urlparse(self.path)
                path = parsed.path
                qs = urllib.parse.parse_qs(parsed.query)
                nid = path.rsplit("/", 1)[-1]
                body = self._json_body()
                with outer.lock:
                    node = outer.nodes.get(nid)
                    if node is None:
                        return self._send({"error": "not found"}, 404)
                    if body.get("name"):
                        node["name"] = body["name"]
                    add = (qs.get("addParents") or [""])[0]
                    if add:
                        node["parent"] = add
                return self._send(outer._item(nid), 200)

        self.httpd = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.httpd.daemon_threads = True
        self.port = self.httpd.server_address[1]
        self.base = "http://127.0.0.1:%d" % self.port
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()
        return self

    def stop(self):
        try:
            self.httpd.shutdown()
            self.httpd.server_close()
        except Exception:  # noqa: BLE001
            pass


class MockBaiduPan:
    """最小百度网盘 xpan 模拟：列表 / filemetas+dlink / precreate+superfile2+
    create 分片上传 / filemanager（delete/rename/move）。"""

    def __init__(self):
        self.lock = threading.Lock()
        self.nodes = {
            "/": {"fs_id": 0, "isdir": 1, "data": b"", "mtime": 1767323045},
            "/docs": {"fs_id": 1, "isdir": 1, "data": b"", "mtime": 1767323045},
            "/docs/readme.txt": {"fs_id": 2, "isdir": 0, "data": b"hello\n",
                                 "mtime": 1767323045},
            "/pic.jpg": {"fs_id": 3, "isdir": 0,
                         "data": bytes.fromhex("ffd8ffe000104a4649460001") + b"x" * 64,
                         "mtime": 1767323045},
        }
        self.uploads = {}
        self.next_id = 100
        self.next_upload = 1

    def _new_id(self):
        # 调用方通常已持有 self.lock；这里不再加锁，避免重入死锁
        self.next_id += 1
        return self.next_id

    def _children(self, path):
        prefix = "/" if path == "/" else path.rstrip("/") + "/"
        out = []
        for p, n in self.nodes.items():
            if p == path or not p.startswith(prefix):
                continue
            rest = p[len(prefix):]
            if "/" in rest:
                continue
            item = {"fs_id": n["fs_id"], "server_filename": rest,
                    "isdir": n["isdir"], "size": len(n["data"]),
                    "server_mtime": n["mtime"], "path": p}
            out.append(item)
        return out

    def _by_id(self, fs_id):
        for p, n in self.nodes.items():
            if n["fs_id"] == fs_id:
                return p, n
        return None, None

    def start(self):
        import json
        from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
        outer = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"
            server_version = "MockBaidu/1.0"

            def log_message(self, *args):
                pass

            def _send(self, body=b"", status=200, ctype="application/json"):
                if isinstance(body, (dict, list)):
                    body = json.dumps(body).encode("utf-8")
                self.send_response(status)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                try:
                    self.wfile.write(body)
                except Exception:
                    pass

            def _form(self):
                n = int(self.headers.get("Content-Length") or 0)
                raw = self.rfile.read(n) if n else b""
                text = raw.decode("utf-8", "replace")
                out = {}
                for part in text.split("&"):
                    if not part:
                        continue
                    k, _, v = part.partition("=")
                    out[urllib.parse.unquote_plus(k)] = urllib.parse.unquote_plus(v)
                return out

            def do_GET(self):
                parsed = urllib.parse.urlparse(self.path)
                path = parsed.path
                qs = urllib.parse.parse_qs(parsed.query)
                if path == "/oauth/2.0/token":
                    return self._send({"access_token": "mock-bd",
                                       "refresh_token": "mock-bd-refresh",
                                       "expires_in": 2592000})
                if path.startswith("/dl/"):
                    try:
                        fs_id = int(path.rsplit("/", 1)[-1])
                    except ValueError:
                        return self._send({"error": "bad"}, 400)
                    _, node = outer._by_id(fs_id)
                    if node is None:
                        return self._send({"error": "not found"}, 404)
                    data = node["data"]
                    rng = self.headers.get("Range")
                    if rng and rng.startswith("bytes="):
                        a, _, b = rng[6:].partition("-")
                        start = int(a or 0)
                        end = int(b) if b else len(data) - 1
                        end = min(end, len(data) - 1)
                        return self._send(data[start:end + 1], 206,
                                          "application/octet-stream")
                    return self._send(data, 200, "application/octet-stream")
                if path == "/rest/2.0/xpan/file":
                    method = (qs.get("method") or [""])[0]
                    if method == "list":
                        d = (qs.get("dir") or ["/"])[0]
                        start = int((qs.get("start") or ["0"])[0])
                        limit = int((qs.get("limit") or ["1000"])[0])
                        items = outer._children(d)
                        return self._send({"errno": 0,
                                           "list": items[start:start + limit]})
                    return self._send({"errno": -1, "errmsg": "unsupported"}, 400)
                if path == "/rest/2.0/xpan/multimedia":
                    method = (qs.get("method") or [""])[0]
                    if method == "filemetas":
                        ids = (qs.get("fsids") or ["[]"])[0]
                        try:
                            arr = json.loads(ids)
                        except Exception:
                            arr = []
                        items = []
                        for fs_id in arr:
                            p, node = outer._by_id(int(fs_id))
                            if node is None:
                                continue
                            item = {"fs_id": int(fs_id), "size": len(node["data"]),
                                    "server_mtime": node["mtime"]}
                            if (qs.get("dlink") or ["0"])[0] == "1":
                                item["dlink"] = outer.base + "/dl/" + str(fs_id)
                            items.append(item)
                        return self._send({"errno": 0, "list": items})
                return self._send({"errno": -1, "errmsg": "not found"}, 404)

            def do_POST(self):
                parsed = urllib.parse.urlparse(self.path)
                path = parsed.path
                qs = urllib.parse.parse_qs(parsed.query)
                if path == "/rest/2.0/xpan/file":
                    form = self._form()
                    method = (qs.get("method") or [""])[0]
                    if method == "precreate":
                        with outer.lock:
                            uid = "up-%d" % outer.next_upload
                            outer.next_upload += 1
                            outer.uploads[uid] = {"path": form.get("path", ""),
                                                  "parts": {}}
                        return self._send({"errno": 0, "uploadid": uid,
                                           "return_type": 1})
                    if method == "create":
                        if form.get("isdir") == "1":
                            p = form.get("path", "/")
                            with outer.lock:
                                outer.nodes[p] = {"fs_id": outer._new_id(),
                                                  "isdir": 1, "data": b"",
                                                  "mtime": 1767323045}
                            return self._send({"errno": 0,
                                               "fs_id": outer.nodes[p]["fs_id"]})
                        uid = form.get("uploadid", "")
                        with outer.lock:
                            up = outer.uploads.pop(uid, None)
                            p = form.get("path") or (up["path"] if up else "")
                            parts = up["parts"] if up else {}
                            data = b"".join(parts[i] for i in sorted(parts))
                            outer.nodes[p] = {"fs_id": outer._new_id(),
                                              "isdir": 0, "data": data,
                                              "mtime": 1767323045}
                        return self._send({"errno": 0,
                                           "fs_id": outer.nodes[p]["fs_id"]})
                    if method == "filemanager":
                        opera = (qs.get("opera") or [""])[0]
                        try:
                            files = json.loads(form.get("filelist", "[]"))
                        except Exception:
                            files = []
                        with outer.lock:
                            if opera == "delete":
                                for f in files:
                                    target = f if isinstance(f, str) else f.get("path")
                                    for p in list(outer.nodes):
                                        if p == target or p.startswith(target + "/"):
                                            outer.nodes.pop(p, None)
                            elif opera == "rename":
                                for f in files:
                                    p = f.get("path")
                                    node = outer.nodes.pop(p, None)
                                    if node is not None:
                                        parent = p.rsplit("/", 1)[0] or "/"
                                        newp = (parent.rstrip("/") + "/" +
                                                f.get("newname", "")) if parent != "/" \
                                               else "/" + f.get("newname", "")
                                        outer.nodes[newp] = node
                            elif opera == "move":
                                for f in files:
                                    p = f.get("path")
                                    node = outer.nodes.pop(p, None)
                                    if node is not None:
                                        dest = f.get("dest", "/")
                                        newp = (dest.rstrip("/") + "/" +
                                                f.get("newname", "")) if dest != "/" \
                                               else "/" + f.get("newname", "")
                                        outer.nodes[newp] = node
                        return self._send({"errno": 0})
                    return self._send({"errno": -1}, 400)
                if path == "/rest/2.0/pcs/superfile2":
                    uid = (qs.get("uploadid") or [""])[0]
                    partseq = int((qs.get("partseq") or ["0"])[0])
                    n = int(self.headers.get("Content-Length") or 0)
                    raw = self.rfile.read(n) if n else b""
                    marker = b"\r\n\r\n"
                    idx = raw.find(marker)
                    data = raw[idx + 4:] if idx >= 0 else b""
                    end = data.rfind(b"\r\n--")
                    if end >= 0:
                        data = data[:end]
                    with outer.lock:
                        up = outer.uploads.get(uid)
                        if up is not None:
                            up["parts"][partseq] = data
                    return self._send({"md5": "mock"})
                return self._send({"errno": -1}, 404)

        self.httpd = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.httpd.daemon_threads = True
        self.port = self.httpd.server_address[1]
        self.base = "http://127.0.0.1:%d" % self.port
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()
        return self

    def stop(self):
        try:
            self.httpd.shutdown()
            self.httpd.server_close()
        except Exception:  # noqa: BLE001
            pass


class Mock123Pan:
    """最小 123pan web API 模拟：登录 / file/list/new / download_info / dl /
    upload_request(mkdir/上传) / S3 PUT / upload_complete / rename / mod_pid /
    trash。忽略 auth-key 签名与 S3 签名校验。"""

    def __init__(self):
        self.lock = threading.Lock()
        self.nodes = {
            "0": {"name": "/", "type": 1, "parent": "", "data": b"", "etag": "",
                  "s3": ""},
            "1": {"name": "docs", "type": 1, "parent": "0", "data": b"", "etag": "",
                  "s3": ""},
            "2": {"name": "readme.txt", "type": 0, "parent": "1", "data": b"hello\n",
                  "etag": "e2", "s3": "s2"},
            "3": {"name": "pic.jpg", "type": 0, "parent": "0",
                  "data": bytes.fromhex("ffd8ffe000104a4649460001") + b"x" * 64,
                  "etag": "e3", "s3": "s3"},
        }
        self.next_id = 100
        self.s3keys = {}   # S3 object key -> fileId

    def _new_id(self):
        self.next_id += 1
        return str(self.next_id)

    def _item(self, nid):
        n = self.nodes[nid]
        return {"fileId": nid, "fileName": n["name"], "type": n["type"],
                "size": len(n["data"]), "updateAt": 1767323045000,
                "etag": n["etag"], "s3KeyFlag": n["s3"]}

    def start(self):
        import json
        from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
        outer = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *args):
                pass

            def _send(self, body=b"", status=200, ctype="application/json"):
                if isinstance(body, (dict, list)):
                    body = json.dumps(body).encode("utf-8")
                self.send_response(status)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                try:
                    self.wfile.write(body)
                except Exception:
                    pass

            def do_GET(self):
                parsed = urllib.parse.urlparse(self.path)
                qs = urllib.parse.parse_qs(parsed.query)
                if parsed.path.startswith("/dl/"):
                    nid = parsed.path.rsplit("/", 1)[-1]
                    with outer.lock:
                        node = outer.nodes.get(nid)
                    if node is None:
                        return self._send({"code": 1, "message": "not found"}, 404)
                    data = node["data"]
                    rng = self.headers.get("Range")
                    if rng and rng.startswith("bytes="):
                        a, _, b = rng[6:].partition("-")
                        start = int(a or 0)
                        end = int(b) if b else len(data) - 1
                        end = min(end, len(data) - 1)
                        return self._send(data[start:end + 1], 206,
                                          "application/octet-stream")
                    return self._send(data, 200, "application/octet-stream")
                if parsed.path.endswith("/file/list/new"):
                    parent = (qs.get("parentFileId") or ["0"])[0]
                    with outer.lock:
                        items = [outer._item(i) for i, n in outer.nodes.items()
                                 if n["parent"] == parent]
                    return self._send({"code": 0,
                                       "data": {"InfoList": items, "Next": "-1",
                                                "Total": len(items)}})
                return self._send({"code": 1, "message": "not found"}, 404)

            def do_PUT(self):
                parsed = urllib.parse.urlparse(self.path)
                n = int(self.headers.get("Content-Length") or 0)
                raw = self.rfile.read(n) if n else b""
                # path-style: /s3/<bucket>/<key...>
                parts = parsed.path.split("/", 3)
                key = parts[3] if len(parts) > 3 else ""
                with outer.lock:
                    nid = outer.s3keys.get(key)
                    if nid is not None:
                        outer.nodes[nid]["data"] = raw
                        outer.nodes[nid]["etag"] = hashlib.md5(raw).hexdigest()
                if nid is None:
                    return self._send({"code": 1, "message": "no key"}, 404)
                return self._send(b"", 200, "application/xml")

            def do_POST(self):
                parsed = urllib.parse.urlparse(self.path)
                n = int(self.headers.get("Content-Length") or 0)
                raw = self.rfile.read(n) if n else b"{}"
                try:
                    body = json.loads(raw.decode("utf-8") or "{}")
                except Exception:
                    body = {}
                if parsed.path.endswith("/user/sign_in"):
                    return self._send({"code": 0, "data": {"token": "mock-123"}})
                if parsed.path.endswith("/file/download_info"):
                    nid = body.get("fileId")
                    return self._send({"code": 0,
                                       "data": {"DownloadUrl":
                                                outer.base + "/dl/" + str(nid)}})
                if parsed.path.endswith("/file/upload_request"):
                    if body.get("type") == 1:
                        with outer.lock:
                            nid = outer._new_id()
                            outer.nodes[nid] = {"name": body.get("fileName", ""),
                                                "type": 1,
                                                "parent": body.get("parentFileId", "0"),
                                                "data": b"", "etag": "", "s3": ""}
                        return self._send({"code": 0, "data": {"fileId": nid}})
                    with outer.lock:
                        nid = outer._new_id()
                        key = "uploads/%s.bin" % nid
                        outer.nodes[nid] = {"name": body.get("fileName", ""),
                                            "type": 0,
                                            "parent": body.get("parentFileId", "0"),
                                            "data": b"", "etag": body.get("etag", ""),
                                            "s3": key}
                        outer.s3keys[key] = nid
                    return self._send({"code": 0, "data": {
                        "Reuse": False, "FileId": nid, "Key": key,
                        "AccessKeyId": "mock-ak", "SecretAccessKey": "mock-sk",
                        "SessionToken": "mock-token",
                        "EndPoint": outer.base + "/s3", "Bucket": "bucket"}})
                if parsed.path.endswith("/file/upload_complete"):
                    return self._send({"code": 0, "data": {}})
                if parsed.path.endswith("/file/rename"):
                    nid = body.get("fileId")
                    with outer.lock:
                        if nid in outer.nodes and body.get("fileName"):
                            outer.nodes[nid]["name"] = body["fileName"]
                    return self._send({"code": 0, "data": {}})
                if parsed.path.endswith("/file/mod_pid"):
                    with outer.lock:
                        for f in body.get("fileIdList") or []:
                            nid = f.get("FileId")
                            if nid in outer.nodes:
                                outer.nodes[nid]["parent"] = body.get("parentFileId", "0")
                    return self._send({"code": 0, "data": {}})
                if parsed.path.endswith("/file/trash"):
                    with outer.lock:
                        for f in body.get("fileTrashInfoList") or []:
                            nid = f.get("fileId")
                            for i in list(outer.nodes):
                                if i == nid or outer.nodes[i]["parent"] == nid:
                                    outer.nodes.pop(i, None)
                    return self._send({"code": 0, "data": {}})
                return self._send({"code": 1, "message": "not found"}, 404)

        self.httpd = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.httpd.daemon_threads = True
        self.port = self.httpd.server_address[1]
        self.base = "http://127.0.0.1:%d" % self.port
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()
        return self

    def stop(self):
        try:
            self.httpd.shutdown()
            self.httpd.server_close()
        except Exception:  # noqa: BLE001
            pass


class MockQuark:
    """最小夸克网盘模拟：file/sort / file/download / file(mkdir) /
    file/rename / file/move / file/delete；上传走 upload/pre +
    upload/auth + OSS 分片 PUT + multipart commit + upload/finish。
    忽略 Cookie 与 OSS 签名校验。"""

    def __init__(self):
        self.lock = threading.Lock()
        self.nodes = {
            "0": {"name": "/", "dir": True, "parent": "", "data": b""},
            "1": {"name": "docs", "dir": True, "parent": "0", "data": b""},
            "2": {"name": "readme.txt", "dir": False, "parent": "1", "data": b"hello\n"},
            "3": {"name": "pic.jpg", "dir": False, "parent": "0",
                  "data": bytes.fromhex("ffd8ffe000104a4649460001") + b"x" * 64},
        }
        self.next_id = 100
        self.uploads = {}  # upload_id -> {fid, obj, parts:{n: bytes}}

    def _new_id(self):
        self.next_id += 1
        return str(self.next_id)

    def _item(self, fid):
        n = self.nodes[fid]
        return {"fid": fid, "file_name": n["name"], "dir": n["dir"],
                "size": len(n["data"]), "updated_at": 1767323045000}

    def _open_item(self, fid, n):
        return {"fid": fid, "file_name": n["name"],
                "file_type": "0" if n["dir"] else "1",
                "size": len(n["data"]), "updated_at": 1767323045000}

    def start(self):
        import json
        from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
        outer = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *args):
                pass

            def _send(self, body=b"", status=200, ctype="application/json",
                      extra=None):
                if isinstance(body, (dict, list)):
                    body = json.dumps(body).encode("utf-8")
                self.send_response(status)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(body)))
                for k, v in (extra or {}).items():
                    self.send_header(k, v)
                self.end_headers()
                try:
                    self.wfile.write(body)
                except Exception:
                    pass

            def _body(self):
                n = int(self.headers.get("Content-Length") or 0)
                raw = self.rfile.read(n) if n else b"{}"
                try:
                    return json.loads(raw.decode("utf-8") or "{}")
                except Exception:
                    return {}

            def do_GET(self):
                parsed = urllib.parse.urlparse(self.path)
                qs = urllib.parse.parse_qs(parsed.query)
                if parsed.path.startswith("/dl/"):
                    fid = parsed.path.rsplit("/", 1)[-1]
                    with outer.lock:
                        node = outer.nodes.get(fid)
                    if node is None:
                        return self._send({"status": 404, "message": "not found"}, 404)
                    data = node["data"]
                    rng = self.headers.get("Range")
                    if rng and rng.startswith("bytes="):
                        a, _, b = rng[6:].partition("-")
                        start = int(a or 0)
                        end = int(b) if b else len(data) - 1
                        end = min(end, len(data) - 1)
                        return self._send(data[start:end + 1], 206,
                                          "application/octet-stream")
                    return self._send(data, 200, "application/octet-stream")
                if parsed.path.endswith("/open/v1/oauth/token"):
                    return self._send({"status": 200, "code": 0, "data": {
                        "access_token": "mock-access", "refresh_token": "mock-refresh",
                        "expires_in": 3600}})
                if parsed.path.endswith("/file/sort"):
                    parent = (qs.get("pdir_fid") or ["0"])[0]
                    with outer.lock:
                        items = [outer._item(i) for i, n in outer.nodes.items()
                                 if n["parent"] == parent]
                    return self._send({"status": 200, "code": 0,
                                       "data": {"list": items,
                                                "metadata": {"_total": len(items)}}})
                return self._send({"status": 404, "message": "not found"}, 404)

            def do_PUT(self):
                parsed = urllib.parse.urlparse(self.path)
                qs = urllib.parse.parse_qs(parsed.query)
                n = int(self.headers.get("Content-Length") or 0)
                raw = self.rfile.read(n) if n else b""
                if not parsed.path.startswith("/oss/"):
                    return self._send({"status": 404, "message": "not found"}, 404)
                uid = (qs.get("uploadId") or [""])[0]
                part = (qs.get("partNumber") or ["0"])[0]
                with outer.lock:
                    up = outer.uploads.get(uid)
                    if up is not None:
                        up["parts"][int(part)] = raw
                if up is None:
                    return self._send({"status": 404, "message": "no upload"}, 404)
                return self._send(b"", 200, "application/xml",
                                  {"ETag": '"etag-%s"' % part})

            def do_POST(self):
                parsed = urllib.parse.urlparse(self.path)
                qs = urllib.parse.parse_qs(parsed.query)
                body = self._body()
                path = parsed.path
                if path.startswith("/oss/"):
                    uid = (qs.get("uploadId") or [""])[0]
                    up = outer.uploads.get(uid)
                    if up is None:
                        return self._send({"status": 404, "message": "no upload"}, 404)
                    with outer.lock:
                        data = b"".join(up["parts"][k]
                                        for k in sorted(up["parts"]))
                        outer.nodes[up["fid"]]["data"] = data
                    return self._send(b"<CompleteMultipartUploadResult/>", 200,
                                      "application/xml")
                if path.endswith("/open/v1/file/list"):
                    parent = body.get("parent_fid", "0")
                    with outer.lock:
                        items = [outer._open_item(i, n) for i, n in outer.nodes.items()
                                 if n["parent"] == parent]
                    return self._send({"status": 200, "code": 0,
                                       "data": {"file_list": items, "last_page": True}})
                if path.endswith("/open/v1/file/get_download_url"):
                    fid = body.get("fid")
                    return self._send({"status": 200, "code": 0,
                                       "data": {"download_url":
                                                outer.base + "/dl/" + str(fid)}})
                if path.endswith("/open/v1/dir"):
                    fid = outer._new_id()
                    with outer.lock:
                        outer.nodes[fid] = {"name": body.get("dir_path", ""), "dir": True,
                                            "parent": body.get("pdir_fid", "0"),
                                            "data": b""}
                    return self._send({"status": 200, "code": 0, "data": {"fid": fid}})
                if path.endswith("/open/v1/file/rename"):
                    fid = body.get("fid")
                    with outer.lock:
                        if fid in outer.nodes and body.get("file_name"):
                            outer.nodes[fid]["name"] = body["file_name"]
                    return self._send({"status": 200, "code": 0, "data": {}})
                if path.endswith("/open/v1/file/move"):
                    with outer.lock:
                        for fid in body.get("fid_list") or []:
                            if fid in outer.nodes:
                                outer.nodes[fid]["parent"] = body.get("to_pdir_fid", "0")
                    return self._send({"status": 200, "code": 0, "data": {}})
                if path.endswith("/open/v1/file/delete"):
                    with outer.lock:
                        for fid in body.get("fid_list") or []:
                            for i in list(outer.nodes):
                                if i == fid or outer.nodes[i]["parent"] == fid:
                                    outer.nodes.pop(i, None)
                    return self._send({"status": 200, "code": 0, "data": {}})
                if path.endswith("/file/upload/pre"):
                    fid = outer._new_id()
                    obj = "mock/%s.bin" % fid
                    uid = "up-" + fid
                    with outer.lock:
                        outer.nodes[fid] = {"name": body.get("file_name", ""),
                                            "dir": False,
                                            "parent": body.get("pdir_fid", "0"),
                                            "data": b""}
                        outer.uploads[uid] = {"fid": fid, "obj": obj, "parts": {}}
                    return self._send({"status": 200, "code": 0, "data": {
                        "task_id": "task-" + fid, "finish": False,
                        "upload_id": uid, "obj_key": obj,
                        "upload_url": outer.base + "/oss",
                        "fid": fid, "bucket": "bucket",
                        "auth_info": "mock-auth-info",
                        "callback": {"callbackUrl": "https://pan.quark.cn/cb",
                                     "callbackBody": "{}"}},
                        "metadata": {"part_size": 1048576}})
                if path.endswith("/file/upload/auth"):
                    return self._send({"status": 200, "code": 0,
                                       "data": {"auth_key": "mock-auth-key"}})
                if path.endswith("/file/upload/finish"):
                    return self._send({"status": 200, "code": 0, "data": {}})
                if path.endswith("/file/download"):
                    fids = body.get("fids") or []
                    return self._send({"status": 200, "data": [
                        {"fid": f, "download_url": outer.base + "/dl/" + str(f)}
                        for f in fids]})
                if path.endswith("/file/rename"):
                    fid = body.get("fid")
                    with outer.lock:
                        if fid in outer.nodes and body.get("file_name"):
                            outer.nodes[fid]["name"] = body["file_name"]
                    return self._send({"status": 200, "data": {}})
                if path.endswith("/file/move"):
                    with outer.lock:
                        for fid in body.get("file_ids") or []:
                            if fid in outer.nodes:
                                outer.nodes[fid]["parent"] = body.get("to_pdir_fid", "0")
                    return self._send({"status": 200, "data": {}})
                if path.endswith("/file/delete"):
                    with outer.lock:
                        for fid in body.get("fids") or []:
                            for i in list(outer.nodes):
                                if i == fid or outer.nodes[i]["parent"] == fid:
                                    outer.nodes.pop(i, None)
                    return self._send({"status": 200, "data": {}})
                if path.endswith("/file"):
                    with outer.lock:
                        fid = outer._new_id()
                        outer.nodes[fid] = {"name": body.get("file_name", ""),
                                            "dir": True,
                                            "parent": body.get("pdir_fid", "0"),
                                            "data": b""}
                    return self._send({"status": 200, "data": {"fid": fid}})
                return self._send({"status": 404, "message": "not found"}, 404)

        self.httpd = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.httpd.daemon_threads = True
        self.port = self.httpd.server_address[1]
        self.base = "http://127.0.0.1:%d" % self.port
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()
        return self

    def stop(self):
        try:
            self.httpd.shutdown()
            self.httpd.server_close()
        except Exception:  # noqa: BLE001
            pass


class Mock115:
    """最小 115 开放平台模拟：ufile/files、ufile/downurl、folder/add、
    ufile/update、ufile/move、ufile/delete、upload/init、upload/get_token、
    OSS PutObject(callback)。忽略 Bearer 与 OSS 签名校验。"""

    def __init__(self):
        self.lock = threading.Lock()
        self.nodes = {
            "0": {"name": "/", "dir": True, "parent": "", "data": b"", "pc": ""},
            "1": {"name": "docs", "dir": True, "parent": "0", "data": b"", "pc": ""},
            "2": {"name": "readme.txt", "dir": False, "parent": "1",
                  "data": b"hello\n", "pc": "pc2"},
            "3": {"name": "pic.jpg", "dir": False, "parent": "0",
                  "data": bytes.fromhex("ffd8ffe000104a4649460001") + b"x" * 64,
                  "pc": "pc3"},
        }
        self.next_id = 100
        self.objects = {}   # object key -> fid
        self.sha1s = {}     # sha1 -> fid (秒传)

    def _new_id(self):
        self.next_id += 1
        return str(self.next_id)

    def _item(self, fid):
        n = self.nodes[fid]
        return {"fid": fid, "pid": n["parent"], "fc": "0" if n["dir"] else "1",
                "fn": n["name"], "pc": n["pc"], "fs": len(n["data"]),
                "upt": 1767323045,
                "sha1": hashlib.sha1(n["data"]).hexdigest().upper()}

    def start(self):
        import json
        from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
        outer = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *args):
                pass

            def _send(self, body=b"", status=200, ctype="application/json"):
                if isinstance(body, (dict, list)):
                    body = json.dumps(body).encode("utf-8")
                self.send_response(status)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                try:
                    self.wfile.write(body)
                except Exception:
                    pass

            def _form(self):
                n = int(self.headers.get("Content-Length") or 0)
                raw = self.rfile.read(n).decode("utf-8") if n else ""
                return {k: v[0] for k, v in urllib.parse.parse_qs(raw).items()}

            def do_GET(self):
                parsed = urllib.parse.urlparse(self.path)
                qs = urllib.parse.parse_qs(parsed.query)
                if parsed.path.startswith("/dl/"):
                    fid = parsed.path.rsplit("/", 1)[-1]
                    with outer.lock:
                        node = outer.nodes.get(fid)
                    if node is None:
                        return self._send({"state": False}, 404)
                    data = node["data"]
                    rng = self.headers.get("Range")
                    if rng and rng.startswith("bytes="):
                        a, _, b = rng[6:].partition("-")
                        start = int(a or 0)
                        end = int(b) if b else len(data) - 1
                        end = min(end, len(data) - 1)
                        return self._send(data[start:end + 1], 206,
                                          "application/octet-stream")
                    return self._send(data, 200, "application/octet-stream")
                if parsed.path.endswith("/open/ufile/files"):
                    parent = (qs.get("cid") or ["0"])[0]
                    with outer.lock:
                        items = [outer._item(i) for i, n in outer.nodes.items()
                                 if n["parent"] == parent]
                    return self._send({"state": True, "code": 0, "data": items,
                                       "count": len(items)})
                if parsed.path.endswith("/open/upload/get_token"):
                    return self._send({"state": True, "code": 0, "data": {
                        "endpoint": outer.base + "/oss",
                        "AccessKeyId": "mock-ak",
                        "AccessKeySecret": "mock-sk",
                        "SecurityToken": "mock-st",
                        "expiration": "2030-01-01T00:00:00Z"}})
                return self._send({"state": False, "code": 404}, 404)

            def do_PUT(self):
                parsed = urllib.parse.urlparse(self.path)
                n = int(self.headers.get("Content-Length") or 0)
                raw = self.rfile.read(n) if n else b""
                parts = parsed.path.split("/", 3)
                key = parts[3] if len(parts) > 3 else ""   # /bucket/<object>
                with outer.lock:
                    fid = outer.objects.get(key)
                    if fid is not None:
                        outer.nodes[fid]["data"] = raw
                        outer.sha1s[hashlib.sha1(raw).hexdigest().upper()] = fid
                if fid is None:
                    return self._send({"state": False}, 404)
                return self._send({"state": True,
                                   "data": {"file_id": fid}}, 200)

            def do_POST(self):
                parsed = urllib.parse.urlparse(self.path)
                path = parsed.path
                form = self._form()
                if path.endswith("/open/refreshToken"):
                    return self._send({"state": True, "code": 0,
                                       "data": {"access_token": "mock-token-2",
                                                "refresh_token": "mock-refresh",
                                                "expires_in": 3600}})
                if path.endswith("/open/ufile/downurl"):
                    pc = form.get("pick_code", "")
                    with outer.lock:
                        fid = next((i for i, n in outer.nodes.items()
                                    if n["pc"] == pc), None)
                    if fid is None:
                        return self._send({"state": False, "code": 404}, 404)
                    return self._send({"state": True, "code": 0, "data": {
                        fid: {"file_name": outer.nodes[fid]["name"],
                              "file_size": len(outer.nodes[fid]["data"]),
                              "pick_code": pc,
                              "url": {"url": outer.base + "/dl/" + fid}}}})
                if path.endswith("/open/folder/add"):
                    with outer.lock:
                        fid = outer._new_id()
                        outer.nodes[fid] = {"name": form.get("file_name", ""),
                                            "dir": True,
                                            "parent": form.get("pid", "0"),
                                            "data": b"", "pc": "pc" + fid}
                    return self._send({"state": True, "code": 0,
                                       "data": {"file_id": fid,
                                                "file_name": form.get("file_name", "")}})
                if path.endswith("/open/ufile/update"):
                    fid = form.get("file_id")
                    with outer.lock:
                        if fid in outer.nodes and form.get("file_name"):
                            outer.nodes[fid]["name"] = form["file_name"]
                    return self._send({"state": True, "code": 0, "data": {}})
                if path.endswith("/open/ufile/move"):
                    with outer.lock:
                        for fid in (form.get("file_ids") or "").split(","):
                            if fid in outer.nodes:
                                outer.nodes[fid]["parent"] = form.get("to_cid", "0")
                    return self._send({"state": True, "code": 0, "data": {}})
                if path.endswith("/open/ufile/delete"):
                    with outer.lock:
                        for fid in (form.get("file_ids") or "").split(","):
                            for i in list(outer.nodes):
                                if i == fid or outer.nodes[i]["parent"] == fid:
                                    outer.nodes.pop(i, None)
                    return self._send({"state": True, "code": 0, "data": []})
                if path.endswith("/open/upload/init"):
                    sha1 = form.get("fileid", "")
                    with outer.lock:
                        old = outer.sha1s.get(sha1)
                    if old is not None:
                        return self._send({"state": True, "code": 0,
                                           "data": {"status": 2, "file_id": old}})
                    with outer.lock:
                        fid = outer._new_id()
                        outer.nodes[fid] = {"name": form.get("file_name", ""),
                                            "dir": False,
                                            "parent": (form.get("target", "U_1_0")
                                                       .replace("U_1_", "")),
                                            "data": b"", "pc": "pc" + fid}
                        obj = "obj/%s.bin" % fid
                        outer.objects[obj] = fid
                    return self._send({"state": True, "code": 0, "data": {
                        "status": 1, "file_id": fid,
                        "bucket": "bucket", "object": obj,
                        "callback": {"callback": "{}", "callback_var": "{}"}}})
                if path.endswith("/open/upload/get_token"):
                    return self._send({"state": True, "code": 0, "data": {
                        "endpoint": outer.base + "/oss",
                        "AccessKeyId": "mock-ak",
                        "AccessKeySecret": "mock-sk",
                        "SecurityToken": "mock-st",
                        "expiration": "2030-01-01T00:00:00Z"}})
                return self._send({"state": False, "code": 404}, 404)

        self.httpd = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.httpd.daemon_threads = True
        self.port = self.httpd.server_address[1]
        self.base = "http://127.0.0.1:%d" % self.port
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()
        return self

    def stop(self):
        try:
            self.httpd.shutdown()
            self.httpd.server_close()
        except Exception:  # noqa: BLE001
            pass


class MockFileServer:
    """极简 HTTP 文件服务：/file.bin 返回固定内容（离线下载测试用），
    /big.bin 返回 6MB 数据（流式离线下载测试用）。"""

    BIG_PAYLOAD = bytes((i * 97) % 251 for i in range(6 * 1024 * 1024 + 37))

    def __init__(self, data=b"offline-data-12345"):
        self.data = data
        self.big = MockFileServer.BIG_PAYLOAD

    def start(self):
        from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
        outer = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *args):
                pass

            def do_GET(self):
                payload = outer.big if self.path.startswith("/big.bin") else outer.data
                self.send_response(200)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                try:
                    self.wfile.write(payload)
                except Exception:
                    pass

        self.httpd = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.httpd.daemon_threads = True
        self.port = self.httpd.server_address[1]
        self.base = "http://127.0.0.1:%d" % self.port
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()
        return self

    def stop(self):
        try:
            self.httpd.shutdown()
            self.httpd.server_close()
        except Exception:  # noqa: BLE001
            pass


class MockS3:
    """最小 S3 兼容服务（path-style，bucket=test）：ListObjectsV2 / GET / PUT /
    HEAD / DELETE，忽略签名校验。"""

    def __init__(self):
        self.lock = threading.Lock()
        self.objects = {
            "docs/readme.txt": b"hello\n",
            "pic.jpg": bytes.fromhex("ffd8ffe000104a4649460001") + b"x" * 64,
        }

    def start(self):
        from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
        import email.utils
        outer = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"
            server_version = "MockS3/1.0"

            def log_message(self, *args):
                pass

            def _send(self, body=b"", status=200, ctype="application/xml", extra=None):
                if isinstance(body, str):
                    body = body.encode("utf-8")
                self.send_response(status)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(len(body)))
                for k, v in (extra or {}).items():
                    self.send_header(k, v)
                self.end_headers()
                try:
                    self.wfile.write(body)
                except Exception:
                    pass

            def _key(self):
                path = urllib.parse.urlparse(self.path).path
                prefix = "/test/"
                if not path.startswith(prefix):
                    if path == "/test":
                        return ""
                    return None
                return urllib.parse.unquote(path[len(prefix):])

            def do_GET(self):
                parsed = urllib.parse.urlparse(self.path)
                qs = urllib.parse.parse_qs(parsed.query)
                if qs.get("list-type") == ["2"]:
                    prefix = (qs.get("prefix") or [""])[0]
                    delim = (qs.get("delimiter") or [""])[0]
                    contents = []
                    prefixes = set()
                    with outer.lock:
                        for k, data in outer.objects.items():
                            if not k.startswith(prefix):
                                continue
                            rest = k[len(prefix):]
                            if not rest:
                                if k.endswith("/"):
                                    continue
                                contents.append((k, data))
                                continue
                            if delim and delim in rest:
                                prefixes.add(prefix + rest.split(delim)[0] + delim)
                            else:
                                contents.append((k, data))
                    xml = ['<?xml version="1.0" encoding="UTF-8"?>',
                           '<ListBucketResult xmlns="http://s3.amazonaws.com/doc/2006-03-01/">',
                           '<Name>test</Name><IsTruncated>false</IsTruncated>']
                    for p in sorted(prefixes):
                        xml.append("<CommonPrefixes><Prefix>%s</Prefix></CommonPrefixes>"
                                   % html_escape(p))
                    for k, data in sorted(contents):
                        xml.append("<Contents><Key>%s</Key><Size>%d</Size>"
                                   "<LastModified>2026-01-02T03:04:05.000Z</LastModified>"
                                   "</Contents>" % (html_escape(k), len(data)))
                    xml.append("</ListBucketResult>")
                    return self._send("".join(xml))
                key = self._key()
                if key is None:
                    return self._send("<Error>not found</Error>", 404)
                with outer.lock:
                    data = outer.objects.get(key)
                if data is None:
                    return self._send("<Error>NoSuchKey</Error>", 404)
                rng = self.headers.get("Range")
                if rng and rng.startswith("bytes="):
                    a, _, b = rng[6:].partition("-")
                    start = int(a or 0)
                    end = int(b) if b else len(data) - 1
                    end = min(end, len(data) - 1)
                    return self._send(data[start:end + 1], 206,
                                      "application/octet-stream",
                                      {"Content-Range": "bytes %d-%d/%d"
                                       % (start, end, len(data))})
                return self._send(data, 200, "application/octet-stream")

            def do_HEAD(self):
                key = self._key()
                with outer.lock:
                    data = outer.objects.get(key) if key is not None else None
                if data is None:
                    return self._send(b"", 404)
                return self._send(b"", 200, "application/octet-stream",
                                  {"Content-Length": str(len(data)),
                                   "Last-Modified": "Fri, 02 Jan 2026 03:04:05 GMT"})

            def do_PUT(self):
                key = self._key()
                n = int(self.headers.get("Content-Length") or 0)
                data = self.rfile.read(n) if n else b""
                if key is None:
                    return self._send("<Error>bad</Error>", 400)
                with outer.lock:
                    outer.objects[key] = data
                return self._send(b"", 200)

            def do_DELETE(self):
                key = self._key()
                with outer.lock:
                    outer.objects.pop(key, None)
                return self._send(b"", 204)

        self.httpd = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.httpd.daemon_threads = True
        self.port = self.httpd.server_address[1]
        self.base = "http://127.0.0.1:%d" % self.port
        self.thread = threading.Thread(target=self.httpd.serve_forever, daemon=True)
        self.thread.start()
        return self

    def stop(self):
        try:
            self.httpd.shutdown()
            self.httpd.server_close()
        except Exception:  # noqa: BLE001
            pass


def html_escape(text):
    return (text.replace("&", "&amp;").replace("<", "&lt;")
                .replace(">", "&gt;"))


def mp4_top_boxes(data):
    """解析 MP4 顶层 box：返回 [(类型, 起始, 长度)]"""
    import struct
    out = []
    off = 0
    while off + 8 <= len(data):
        size = struct.unpack(">I", data[off:off + 4])[0]
        typ = data[off + 4:off + 8].decode("latin1")
        if size == 0:
            size = len(data) - off
        if size < 8:
            break
        out.append((typ, off, size))
        off += size
    return out


def mp4_track_size(data):
    """从 tkhd 取轨道宽高（16.16 定点）"""
    import struct
    for typ, off, size in mp4_top_boxes(data):
        if typ != "moov":
            continue
        pos = off + 8
        while pos + 8 <= off + size:
            bsize = struct.unpack(">I", data[pos:pos + 4])[0]
            btyp = data[pos + 4:pos + 8].decode("latin1")
            if bsize < 8:
                break
            if btyp == "trak":
                tpos = pos + 8
                while tpos + 8 <= pos + bsize:
                    tsize = struct.unpack(">I", data[tpos:tpos + 4])[0]
                    ttyp = data[tpos + 4:tpos + 8].decode("latin1")
                    if tsize < 8:
                        break
                    if ttyp == "tkhd":
                        w = struct.unpack(">I", data[tpos + 8 + 76:tpos + 8 + 80])[0] >> 16
                        h = struct.unpack(">I", data[tpos + 8 + 80:tpos + 8 + 84])[0] >> 16
                        if w and h:
                            return w, h
                    tpos += tsize
            pos += bsize
    return 0, 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--web", required=True, help="linas-web 可执行文件")
    ap.add_argument("--ftp", required=True, help="linas-ftp 可执行文件")
    ap.add_argument("--sftp", required=True, help="linas-sftp 可执行文件")
    ap.add_argument("--smb", required=True, help="linas-smb 可执行文件")
    ap.add_argument("--conf", required=True, help="配置模板（conf/linas.conf）")
    ap.add_argument("--www", required=True, help="静态前端目录（www）")
    ap.add_argument("--keep-logs", action="store_true")
    ap.add_argument("--skip-ftp", action="store_true")
    ap.add_argument("--db-backend", default="sqlite", choices=["sqlite", "mysql"],
                    help="元数据库后端（mysql 需真实 MySQL/MariaDB）")
    ap.add_argument("--db-host", default="127.0.0.1")
    ap.add_argument("--db-port", type=int, default=3306)
    ap.add_argument("--db-name", default="linas")
    ap.add_argument("--db-user", default="linas")
    ap.add_argument("--db-password", default="")
    args = ap.parse_args()

    work = tempfile.mkdtemp(prefix="linas_e2e_")
    media = os.path.join(work, "media")
    data_dir = os.path.join(work, "data")
    os.makedirs(media, exist_ok=True)
    os.makedirs(data_dir, exist_ok=True)

    fixtures_dir = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "fixtures")
    # 外部图库：管理员登记的一个只读目录
    external = os.path.join(work, "external-photos")
    os.makedirs(external, exist_ok=True)

    # 存储挂载：本地目录（OpenList 式挂载）
    mount_dir = os.path.join(work, "mountlocal")
    os.makedirs(mount_dir, exist_ok=True)
    with open(os.path.join(mount_dir, "hello.txt"), "w", encoding="utf-8") as fh:
        fh.write("mount-hello\n")

    # 只开放给 FTP 的共享：验证 WebDAV 不能按路径猜测绕过服务白名单
    restricted = os.path.join(work, "restricted")
    os.makedirs(restricted, exist_ok=True)
    with open(os.path.join(restricted, "secret.txt"), "w", encoding="utf-8") as fh:
        fh.write("restricted\n")

    # 影视库：临时目录 + 固定样张（电影 / 剧集 / 字幕）
    videos = os.path.join(work, "videos")
    audio_dir = os.path.join(work, "audio")
    video_fixture = os.path.join(fixtures_dir, "sample.mp4")
    os.makedirs(os.path.join(videos, "Movie (2019)"), exist_ok=True)
    shutil.copy(video_fixture, os.path.join(videos, "Movie (2019)", "Movie.2019.1080p.mp4"))
    tv_season = os.path.join(videos, "Show", "第1季")
    os.makedirs(tv_season, exist_ok=True)
    for ep in (1, 2):
        shutil.copy(video_fixture, os.path.join(tv_season, "Show第1季第%d集.mp4" % ep))
    with open(os.path.join(tv_season, "Show第1季第1集.srt"), "w", encoding="utf-8") as fh:
        fh.write("1\n00:00:01,000 --> 00:00:02,000\n你好\n")

    # 音乐库：Artist/Album/NN - Title.wav（自行生成最小 WAV，不依赖系统测试音频）
    import struct
    import wave
    audio_album = os.path.join(audio_dir, "Test Artist", "Test Album")
    os.makedirs(audio_album, exist_ok=True)
    for idx, name in ((1, "01 - First Song.wav"), (2, "02 - Second Song.wav")):
        with wave.open(os.path.join(audio_album, name), "wb") as wf:
            wf.setnchannels(1)
            wf.setsampwidth(2)
            wf.setframerate(8000)
            wf.writeframes(b"".join(struct.pack("<h", 0) for _ in range(800)))


    web_port = free_port()
    ftp_port = free_port()
    dav_port = free_port()
    sftp_port = free_port()
    smb_port = free_port()
    conf_path = os.path.join(work, "linas.conf")

    template = open(args.conf, encoding="utf-8").read()
    conf = template
    replacements = [
        ("file=./data/linas.db", "backend=sqlite\nfile=%s/linas.db" % data_dir),
        ("scanDir=./photos", "scanDir=" + media),
        ("thumbDir=./data/thumbs", "thumbDir=%s/thumbs" % data_dir),
        ("staticDir=./www", "staticDir=" + os.path.abspath(args.www)),
        ("ftpPort=2121", "ftpPort=%d" % ftp_port),
        ("sftpPort=2022", "sftpPort=%d" % sftp_port),
        ("uploadQueue=./data/media-queue.txt", "uploadQueue=%s/media-queue.txt" % work),
        ("scanInterval=300", "scanInterval=3600"),
        ("smbPort=1445", "smbPort=%d" % smb_port),
        ("shares=public,inbox", "shares=public,inbox,ftppub,smbpub,sftppub,restricted"),
        ("root=./files", "root=%s/files" % work),
        ("[Audio]\n; 音乐库根目录（可多个，逗号分隔）。目录结构建议 Artist/Album/NN - Title.ext；\n"
         "; 有标签（mp3/flac/m4a 的 title/artist/album）时以标签为准，内嵌封面自动抽取。\nroots=\n",
         "[Audio]\nroots=%s\n" % audio_dir),
        ("roots=\n", "roots=%s\n" % videos),
        ("posterDir=./data/posters", "posterDir=%s/posters" % work),
        ("inboxDir=./inbox", "inboxDir=%s/inbox" % work),
        ("path=./inbox", "path=%s/inbox" % work),
        # 模板 public（WebDAV）指向媒体目录，并放开 admin 读写供测试
        ("[Share.public]\npath=./share/public\nprotocol=webdav\nreadGroups=user",
         "[Share.public]\npath=%s\nprotocol=webdav\nreadGroups=admin,user\nwriteGroups=admin,user" % media),
    ]
    for old, new in replacements:
        conf = conf.replace(old, new)
    conf = patch_section_setting(
        conf, "Share", "shares", "public,inbox,ftppub,smbpub,sftppub,restricted")
    # 模板不再内置共享定义（已迁到数据库），e2e 需要 public（WebDAV）与 inbox
    if "[Share.public]" not in conf:
        conf += ("\n[Share.public]\npath=%s\nprotocol=webdav\n"
                 "readGroups=admin,user\nwriteGroups=admin,user\n" % media)
    if "[Share.inbox]" not in conf:
        conf += ("\n[Share.inbox]\npath=%s\nprotocol=webdav\n"
                 "readGroups=admin,user\nwriteGroups=admin,user\n"
                 % os.path.join(work, "inbox"))
    # 自动刮削由专门用例显式开启；基线扫描不自动改标题/封面
    conf = conf.replace("autoScrape=true", "autoScrape=false", 1)
    conf = patch_web_listen(conf, web_port)
    # rdesk 端口固定，与本机已运行的服务冲突时模块初始化会直接退出；
    # 测试统一改用临时端口。
    conf = patch_section_setting(conf, "RDesk", "port", str(free_port()))
    conf = patch_section_setting(conf, "RDesk", "relayPort", str(free_port()))
    conf = patch_section_setting(conf, "RDesk", "apiPort", "0")

    conf = patch_section_setting(conf, "Share", "webdavPort", str(dav_port))
    # 数据库后端：sqlite（默认）或 mysql/mariadb
    if args.db_backend == "mysql":
        conf = conf.replace("backend=sqlite", "backend=mysql", 1)
        conf = conf.replace("port=3306", "port=%d" % args.db_port, 1)
        conf = conf.replace("dbname=linas", "dbname=%s" % args.db_name, 1)
        conf = conf.replace("user=linas", "user=%s" % args.db_user, 1)
        conf = conf.replace("password=\n", "password=%s\n" % args.db_password, 1)
    # ---- 元数据刮削：本地 mock provider（真实 TMDB 响应格式）----
    mock = None
    proxy = None
    poster_bytes = b""
    poster_fixture = os.path.join(fixtures_dir, "exif_gps.jpg")
    if os.path.exists(poster_fixture):
        poster_bytes = open(poster_fixture, "rb").read()
    if poster_bytes:
        mock = MockTmdbProvider(poster_bytes)
        proxy = MockHttpProxy()
        conf = conf.replace("provider=off", "provider=tmdb", 1)
        conf = conf.replace("proxy=auto",
                            "proxy=http://user:pass@127.0.0.1:%d" % proxy.port, 1)
        conf = conf.replace("tmdbApiBase=https://api.themoviedb.org/3",
                            "tmdbApiBase=http://127.0.0.1:%d/3" % mock.port, 1)
        conf = conf.replace("tmdbImageBase=https://image.tmdb.org/t/p",
                            "tmdbImageBase=http://127.0.0.1:%d/t/p" % mock.port, 1)
        conf = conf.replace("tmdbApiKey=", "tmdbApiKey=test-key", 1)

    # 测试共享：每个协议一个独立共享（同一目录允许以不同协议分别共享）；
    # restricted 只开 FTP —— WebDAV 端即使知道路径也必须拒绝。
    conf += ("\n[Share.ftppub]\npath=%s\nprotocol=ftp\nreadGroups=admin\nwriteGroups=admin\n"
             % media)
    conf += ("\n[Share.smbpub]\npath=%s\nprotocol=smb\nreadGroups=admin\nwriteGroups=admin\n"
             "smbEncrypt=false\n" % media)
    conf += ("\n[Share.sftppub]\npath=%s\nprotocol=sftp\nreadGroups=admin\nwriteGroups=admin\n"
             % media)
    conf += ("\n[Share.restricted]\npath=%s\nprotocol=ftp\nreadGroups=admin\nwriteGroups=admin\n"
             % restricted)
    open(conf_path, "w", encoding="utf-8").write(conf)

    # 一份 4KB 的 JPEG 头 + 填充，用于媒体/文件测试
    with open(os.path.join(media, "pic.jpg"), "wb") as f:
        f.write(bytes.fromhex("ffd8ffe000104a4649460001") + b"\x00" * 4096)
    # 重复检测只覆盖媒体库内的文件（按媒体类型识别），因此用两张完全相同的 JPEG
    dup_bytes = bytes.fromhex("ffd8ffe000104a4649460001") + b"\x00" * 2048
    for name in ("dup_a.jpg", "dup_b.jpg"):
        with open(os.path.join(media, name), "wb") as f:
            f.write(dup_bytes)
    # 同尺寸、首尾相同、中间不同：快速哈希预筛会放行，但整文件 SHA1 必须区分开
    head = b"\x00" * (256 * 1024)
    tail = b"\x00" * (256 * 1024)
    for name, mid in (("mid_a.jpg", b"\x11"), ("mid_b.jpg", b"\x22")):
        with open(os.path.join(media, name), "wb") as f:
            f.write(bytes.fromhex("ffd8ffe000104a4649460001") + head + mid * 4096 + tail)
    fixtures_dir = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "fixtures")
    exif_fixture = os.path.join(fixtures_dir, "exif_gps.jpg")
    if os.path.exists(exif_fixture):
        shutil.copy(exif_fixture, os.path.join(media, "exif_gps.jpg"))
    fixture = os.path.join(fixtures_dir, "sample.mp4")
    if os.path.exists(fixture):
        shutil.copy(fixture, os.path.join(media, "remux_src.mp4"))
    if os.path.exists(os.path.join(fixtures_dir, "exif_gps.jpg")):
        shutil.copy(os.path.join(fixtures_dir, "exif_gps.jpg"),
                    os.path.join(external, "external.jpg"))

    os.makedirs(os.path.join(media, "docs"), exist_ok=True)
    open(os.path.join(media, "docs", "readme.txt"), "w").write("hello\n")

    env = dict(os.environ)
    log_config = os.path.join(os.path.abspath(args.conf).rsplit("/", 1)[0],
                              "uvlogplus.properties")
    ftp_log = open(os.path.join(work, "ftp.log"), "w")
    sftp_log = open(os.path.join(work, "sftp.log"), "w")
    smb_log = open(os.path.join(work, "smb.log"), "w")
    web_log = open(os.path.join(work, "web.log"), "w")
    procs = []
    try:
        log_dir = os.path.join(os.path.dirname(os.path.abspath(args.conf)), "..", "log")
        for exe, log in ((args.ftp, ftp_log), (args.sftp, sftp_log),
                         (args.smb, smb_log)):
            procs.append(subprocess.Popen(
                [exe, "--config", conf_path, "--log-config", log_config],
                stdout=log, stderr=subprocess.STDOUT, env=env))
        procs.append(subprocess.Popen(
            [args.web, "--config", conf_path, "--log-config", log_config],
            stdout=web_log, stderr=subprocess.STDOUT, env=env))

        base = "http://127.0.0.1:%d" % web_port
        check(wait_port(web_port), "linas-web 监听 %d" % web_port)
        if not args.skip_ftp:
            check(wait_port(ftp_port), "linas-ftp 监听 %d" % ftp_port)
            check(wait_port(sftp_port), "linas-sftp 监听 %d" % sftp_port)
            check(wait_port(smb_port), "linas-smb 监听 %d" % smb_port)
        if FAILED:
            return 1

        # ---- 首次引导（默认 conf 的 adminPassword 为空 → 走引导）----
        time.sleep(0.5)
        current_password = "admin"
        code, body, _ = http("GET", base + "/api/bootstrap")
        check(code == 200, "查询引导状态")
        needed = json.loads(body).get("needed")
        check(isinstance(needed, bool), "引导状态含 needed 字段")
        if needed:
            current_password = "Admin12345"
            code, body, _ = http("POST", base + "/api/bootstrap",
                                 {"username": "admin", "password": current_password})
            check(code == 201, "首次引导创建管理员")
            code, _, _ = http("POST", base + "/api/bootstrap",
                              {"username": "x", "password": "Xyz123456"})
            check(code == 409, "已初始化后引导关闭（409）")

        # ---- 登录 ----
        code, body, _ = http("POST", base + "/api/login",
                             {"username": "admin", "password": current_password})
        check(code == 200, "管理员登录")
        token = json.loads(body)["token"]

        # ---- 本地文件夹：管理员登记本机已有目录（外部图库，只给指定用户读） ----
        code, _, _ = http("POST", base + "/api/mounts", token=token,
                          data={"name": "external-photos",
                                "mountPath": "/local/external-photos",
                                "driver": "local",
                                "config": json.dumps({"root": external}),
                                "enabled": 1})
        check(code == 201, "管理员登记本地文件夹（external-photos）")

        # ---- 端点冒烟 ----
        endpoints = [
            "/api/health", "/api/system", "/api/disks", "/api/storage/health",
            "/api/shares",
            "/api/media?limit=5", "/api/media/albums", "/api/media/file?path=" + media + "/pic.jpg",
            "/api/files?share=public&path=", "/api/files/download?share=public&path=docs/readme.txt",
            "/api/trash?share=public", "/api/share-links", "/api/backup/tasks",
            "/api/backup/history", "/api/users", "/api/audit?limit=3", "/api/settings",
            "/api/profile", "/api/logs?lines=3",
        ]
        bad = [(p, http("GET", base + p, token=token)[0]) for p in endpoints
               if http("GET", base + p, token=token)[0] != 200]
        check(not bad, "19 个 API 端点全部 200" + ("" if not bad else " -> %s" % bad))

        # ---- 嵌入式 WebDAV：与 Web 同端口 /dav ----
        basic = "Basic " + base64.b64encode(
            ("admin:" + current_password).encode()).decode()
        code, body, _ = http("PROPFIND", base + "/dav/",
                             headers={"Authorization": basic, "Depth": "0"})
        check(code == 207 and "/dav/" in body,
              "WebDAV PROPFIND /dav（同端口，href 带前缀）")
        code, body, _ = http("GET", base + "/dav/", headers={"Authorization": basic})
        check(code == 200 and "Index of" in body,
              "WebDAV 集合 GET 返回目录页（浏览器登录后不再 404）")
        code, body, _ = http("PROPFIND", base + "/webdav/",
                             headers={"Authorization": basic, "Depth": "0"})
        check(code == 207, "WebDAV /webdav 别名可用")
        check(http("PROPFIND", base + "/dav/", headers={"Depth": "0"})[0] == 401,
              "WebDAV 无凭据 -> 401")
        code, _, _ = http("PUT", base + "/dav/inbox/e2e-dav.txt", data=b"dav-e2e",
                          headers={"Authorization": basic, "Content-Type": "text/plain"},
                          raw=True)
        check(code in (201, 204), "WebDAV PUT 同端口写入")
        code, body, _ = http("GET", base + "/dav/inbox/e2e-dav.txt",
                             headers={"Authorization": basic}, raw=True)
        check(code == 200 and body == b"dav-e2e", "WebDAV GET 同端口读取")
        code, _, _ = http("DELETE", base + "/dav/inbox/e2e-dav.txt",
                          headers={"Authorization": basic})
        check(code == 204, "WebDAV DELETE 同端口清理")
        # 删除默认进共享回收站；清空回收站，避免影响后续收件箱归档测试
        check(http("POST", base + "/api/trash/purge?share=inbox",
                   token=token, data={})[0] == 200, "清理 WebDAV 测试回收站")

        # ---- 用户组 / 功能权限 / 影视路径 ACL ----
        code, body, _ = http("GET", base + "/api/groups", token=token)
        group_names = [g["name"] for g in json.loads(body)] if code == 200 else []
        check(all(g in group_names for g in ("admin", "user", "child", "guest")),
              "默认用户组 admin/user/child/guest")
        code, body, _ = http("POST", base + "/api/groups", token=token,
                             data={"name": "e2e_group", "description": "e2e"})
        check(code == 201, "新增用户组")
        code, _, _ = http("GET", base + "/api/groups", token=token)
        check(code == 200, "用户组列表")

        code, _, _ = http("POST", base + "/api/users", token=token,
                          data={"username": "e2e_child", "password": "Child12345",
                                "role": "child"})
        check(code == 201, "创建儿童用户")
        code, body, _ = http("POST", base + "/api/login",
                             {"username": "e2e_child", "password": "Child12345"})
        child_token = json.loads(body).get("token", "") if code == 200 else ""
        check(bool(child_token), "儿童用户登录")

        # 功能 ACL：只允许 admin 组访问影视；儿童用户应 403
        code, _, _ = http("POST", base + "/api/permissions", token=token,
                          data={"feature": "video", "groups": ["admin"], "users": []})
        check(code == 200, "配置影视功能权限")
        code, _, _ = http("GET", base + "/api/videos?kind=movie&limit=5", token=child_token)
        check(code == 403, "儿童用户被影视功能权限拒绝")
        code, _, _ = http("POST", base + "/api/permissions", token=token,
                          data={"feature": "video", "groups": [], "users": []})
        check(code == 200, "清除影视功能权限")

        # 路径 ACL：儿童用户看不到受限影视根，但接口本身可访问
        code, _, _ = http("POST", base + "/api/permissions/resource", token=token,
                          data={"feature": "video", "resource": videos,
                                "groups": ["admin"], "users": []})
        check(code == 200, "配置影视路径权限")
        code, body, _ = http("GET", base + "/api/videos?kind=movie&limit=5", token=child_token)
        child_items = json.loads(body).get("items", []) if code == 200 else []
        check(code == 200 and not child_items, "儿童用户看不到受限影视路径")
        http("POST", base + "/api/permissions/resource", token=token,
             data={"feature": "video", "resource": videos, "groups": [], "users": []})

        # TMDB Key 可通过设置接口在线配置
        code, body, _ = http("GET", base + "/api/settings", token=token)
        settings_md = json.loads(body).get("metadata", {}) if code == 200 else {}
        check("tmdbApiKey" in settings_md and "tmdbAccessToken" in settings_md
              and "autoScrape" in settings_md,
              "设置接口暴露 TMDB 令牌/Key/自动刮削配置")
        code, _, _ = http("POST", base + "/api/settings", token=token,
                          data={"provider": "tmdb", "tmdbApiKey": "e2e-tmdb-key",
                                "tmdbLanguage": "zh-CN", "autoScrape": 1})
        check(code == 200, "在线保存 TMDB Key")
        code, body, _ = http("GET", base + "/api/settings", token=token)
        check(json.loads(body).get("metadata", {}).get("tmdbApiKey") == "e2e-tmdb-key",
              "TMDB Key 已生效")
        code, _, _ = http("POST", base + "/api/settings", token=token,
                          data={"tmdbAccessToken": "e2e-tmdb-token"})
        check(code == 200, "在线保存 TMDB 访问令牌")
        code, body, _ = http("GET", base + "/api/settings", token=token)
        check(json.loads(body).get("metadata", {}).get("tmdbAccessToken") == "e2e-tmdb-token",
              "TMDB 访问令牌已生效")
        http("POST", base + "/api/settings", token=token,
             data={"tmdbAccessToken": ""})
        # 恢复测试模板的 TMDB mock 配置（后续刮削用例需要 provider/key）
        http("POST", base + "/api/settings", token=token,
             data={"provider": "tmdb", "tmdbApiKey": "test-key",
                   "tmdbLanguage": "zh-CN", "autoScrape": 0})

        # 清理测试用户/组
        http("DELETE", base + "/api/users?name=e2e_child", token=token)
        http("DELETE", base + "/api/groups?name=e2e_group", token=token)

        # ---- EXIF（拍摄时间 + GPS 被扫描进媒体库）----
        media_list = json.loads(http("GET", base + "/api/media?limit=100", token=token)[1])
        exif_item = next((m for m in media_list if m["name"] == "exif_gps.jpg"), None)
        check(exif_item is not None, "EXIF 样本已入媒体库")
        if exif_item:
            check(exif_item.get("taken"), "EXIF 拍摄时间已解析（%s）" % exif_item.get("taken"))
            lat_val = exif_item.get("latitude") or 0.0
            lon_val = exif_item.get("longitude") or 0.0
            check(abs(lat_val - 31.23) < 0.02 and abs(lon_val - 121.47) < 0.02,
                  "EXIF GPS 已解析（%.2f, %.2f）" % (exif_item.get("latitude") or 0,
                                                    exif_item.get("longitude") or 0))

        # ---- 相册按路径分组 ----
        code, body, _ = http("GET", base + "/api/media/albums?by=path", token=token)
        path_albums = json.loads(body) if code == 200 else []
        media_root = os.path.abspath(media)
        check(any(a.get("key") == media_root for a in path_albums),
              "相册按路径分类")
        code, body, _ = http("GET", base + "/api/media?dir=" +
                             urllib.parse.quote(media_root) + "&limit=20", token=token)
        check(code == 200 and isinstance(json.loads(body), list), "相册按路径过滤")
        # ---- 媒体批量操作（多选：收藏/标签；逐项校验权限）----
        batch_paths = [m["path"] for m in media_list if m.get("path")][:2]
        check(len(batch_paths) == 2, "媒体列表可用于批量操作")
        if len(batch_paths) == 2:
            code, body, _ = http("POST", base + "/api/media/batch", token=token,
                                 data={"action": "favorite", "paths": batch_paths})
            r = json.loads(body)
            check(code == 200 and r.get("updated") == 2 and not r.get("failed"),
                  "批量收藏 2 项")
            favs = json.loads(http("GET", base + "/api/media?fav=1&limit=100", token=token)[1])
            fav_set = {f["path"] for f in favs}
            check(all(p in fav_set for p in batch_paths), "批量收藏已生效")
            code, body, _ = http("POST", base + "/api/media/batch", token=token,
                                 data={"action": "favorite", "paths": batch_paths,
                                       "tags": ["e2e", "batch"]})
            check(code == 200 and json.loads(body).get("updated") == 2, "批量收藏带标签")
            tagged = json.loads(http("GET", base + "/api/media/favorites?tag=e2e",
                                     token=token)[1]).get("entries", [])
            tagged_set = {f["path"] for f in tagged}
            check(all(p in tagged_set for p in batch_paths), "批量标签可筛选")
            code, body, _ = http("POST", base + "/api/media/batch", token=token,
                                 data={"action": "favorite", "paths": batch_paths,
                                       "tags": []})
            check(code == 200 and json.loads(body).get("updated") == 2, "批量清空标签")
            code, body, _ = http("POST", base + "/api/media/batch", token=token,
                                 data={"action": "unfavorite", "paths": batch_paths})
            check(code == 200 and json.loads(body).get("updated") == 2, "批量取消收藏")
        code, body, _ = http("POST", base + "/api/media/batch", token=token,
                             data={"action": "favorite",
                                   "paths": [os.path.join(media, "missing.jpg")]})
        r = json.loads(body)
        check(code == 200 and r.get("updated") == 0 and len(r.get("failed", [])) == 1,
              "不存在的路径计入失败")
        check(http("POST", base + "/api/media/batch", token=token,
                   data={"action": "nope", "paths": batch_paths})[0] == 400,
              "未知批量操作被拒")
        check(http("POST", base + "/api/media/batch", token=token,
                   data={"action": "favorite", "paths": []})[0] == 400,
              "空路径列表被拒")

        # ---- 媒体 Range ----
        code, _, hdr = http("GET", base + "/api/media/file?path=" + media + "/pic.jpg",
                            token=token, raw=True, headers={"Range": "bytes=0-3"})
        check(code == 206 and hdr.get("Content-Range", "").startswith("bytes 0-3/"),
              "媒体原文件 Range -> 206")

        # ---- 文件管理器 ----
        check(http("POST", base + "/api/files/mkdir?share=public&path=e2e", token=token,
                   data={})[0] == 201, "新建目录")
        payload = b"x" * 100000
        code, body, _ = http("PUT", base + "/api/files/upload?share=public&path=e2e/up.bin",
                             data=payload, token=token,
                             headers={"Content-Type": "application/octet-stream"})
        check(code == 201, "上传 100KB")
        check(os.path.getsize(os.path.join(media, "e2e", "up.bin")) == len(payload),
              "上传落盘大小一致")
        code, body, _ = http("GET", base + "/api/files/download?share=public&path=e2e/up.bin",
                             token=token, raw=True)
        check(code == 200 and body == payload, "下载内容一致")
        check(http("POST", base + "/api/files/rename?share=public&path=e2e/up.bin",
                   token=token, data={"newName": "moved.bin"})[0] == 200, "重命名")
        check(os.path.exists(os.path.join(media, "e2e", "moved.bin")), "重命名后文件存在")

        # ---- 分块上传（断点续传 / 偏移校验 / 取消）----
        chunk_data = bytes((i * 17) % 251 for i in range(700000))
        code, body, _ = http("POST", base + "/api/files/upload/init?share=public",
                             token=token,
                             data={"path": "e2e/chunk.bin", "size": len(chunk_data),
                                   "chunkSize": 262144})
        check(code == 200, "分块上传初始化")
        up = json.loads(body) if code == 200 else {}
        uid = up.get("uploadId", "")
        cs = int(up.get("chunkSize", 0))
        off = int(up.get("offset", -1))
        check(bool(uid) and cs == 262144 and off == 0,
              "返回 uploadId/chunkSize/offset（%s）" % body)
        if uid:
            code, _, _ = http("PATCH",
                              base + "/api/files/upload/%s?offset=999" % uid,
                              token=token)
            check(code == 409, "分块偏移不匹配 -> 409")
            ok = True
            while off < len(chunk_data):
                piece = chunk_data[off:off + cs]
                code, body, _ = http(
                    "PATCH",
                    base + "/api/files/upload/%s?offset=%d" % (uid, off),
                    data=piece, token=token,
                    headers={"Content-Type": "application/octet-stream"})
                if code != 200:
                    ok = False
                    break
                off = int(json.loads(body).get("offset", -1))
            check(ok and off == len(chunk_data), "分块全部上传")
            code, body, _ = http("POST", base + "/api/files/upload/%s/complete" % uid,
                                 token=token, data={})
            check(code == 201, "分块上传完成（HTTP %s: %s）" % (code, body))
            chunk_path = os.path.join(media, "e2e", "chunk.bin")
            check(os.path.exists(chunk_path)
                  and open(chunk_path, "rb").read() == chunk_data,
                  "分块上传内容一致")
        code, body, _ = http("POST", base + "/api/files/upload/init?share=public",
                             token=token,
                             data={"path": "e2e/cancel.bin", "size": 10})
        uid2 = json.loads(body).get("uploadId", "") if code == 200 else ""
        check(bool(uid2) and http("DELETE", base + "/api/files/upload/" + uid2,
                                  token=token)[0] == 200, "取消分块上传")
        check(not os.path.exists(os.path.join(media, "e2e", "cancel.bin")),
              "取消后未落盘")

        # ---- 历史版本：列表 / 下载 / 恢复 ----
        code, body, _ = http("PUT", base + "/api/files/upload?share=public&path=e2e/chunk.bin",
                             data=b"new-content-after-chunk", token=token,
                             headers={"Content-Type": "application/octet-stream"})
        check(code == 201, "覆盖上传生成版本")
        code, body, _ = http("GET",
                             base + "/api/files/versions?share=public&path=e2e/chunk.bin",
                             token=token)
        check(code == 200, "版本列表可用")
        vers = json.loads(body).get("versions", []) if code == 200 else []
        check(len(vers) >= 1 and vers[0].get("version") == 1
              and vers[0].get("reason") == "overwrite",
              "版本列表含覆盖前版本（%s）" % body)
        code, body, _ = http(
            "GET",
            base + "/api/files/versions/download?share=public&path=e2e/chunk.bin&version=1",
            token=token, raw=True)
        check(code == 200 and body == chunk_data, "下载历史版本内容一致")
        code, body, _ = http("POST",
                             base + "/api/files/versions/restore?share=public&path=e2e/chunk.bin",
                             token=token, data={"version": 1})
        check(code == 200, "恢复历史版本（HTTP %s: %s）" % (code, body))
        check(open(os.path.join(media, "e2e", "chunk.bin"), "rb").read() == chunk_data,
              "恢复后内容为历史版本")
        code, body, _ = http("GET",
                             base + "/api/files/versions?share=public&path=e2e/chunk.bin",
                             token=token)
        vers = json.loads(body).get("versions", []) if code == 200 else []
        check(len(vers) >= 2, "恢复前内容也保留为版本（%d 份）" % len(vers))
        code, _, _ = http(
            "GET",
            base + "/api/files/versions/download?share=public&path=e2e/chunk.bin&version=9999",
            token=token, raw=True)
        check(code == 404, "不存在的版本 -> 404")

        # ---- 文件检索（索引）----
        code, body, _ = http("GET", base + "/api/files/search?q=chunk.bin&share=public",
                             token=token)
        found = json.loads(body) if code == 200 else {}
        check(code == 200 and found.get("total", 0) >= 1
              and any(e.get("path") == "e2e/chunk.bin" for e in found.get("entries", [])),
              "检索到文件（%s）" % body)
        code, body, _ = http("GET", base + "/api/files/search?q=e2e&share=public&type=dir",
                             token=token)
        found = json.loads(body) if code == 200 else {}
        check(code == 200
              and any(e.get("path") == "e2e" and e.get("isDir") for e in found.get("entries", [])),
              "按类型检索到目录")
        code, body, _ = http(
            "GET", base + "/api/files/search?q=chunk.bin&share=public&limit=1", token=token)
        found = json.loads(body) if code == 200 else {}
        check(code == 200 and len(found.get("entries", [])) == 1
              and found.get("total", 0) >= 1, "检索分页 limit 生效")
        check(http("GET", base + "/api/files/search?q=", token=token)[0] == 400,
              "空关键字 -> 400")
        code, body, _ = http("GET", base + "/api/files/search?q=x", token=token)
        check(code == 200 and isinstance(json.loads(body).get("entries"), list),
              "跨根检索可用")

        # ---- 列表排序 / 分页 ----
        code, body, _ = http(
            "GET", base + "/api/files?share=public&path=e2e&sort=size&order=desc&limit=1",
            token=token)
        page = json.loads(body) if code == 200 else {}
        check(code == 200 and page.get("total", 0) >= 2
              and len(page.get("entries", [])) == 1,
              "列表按大小排序并分页（%s）" % body)
        code, body, _ = http(
            "GET", base + "/api/files?share=public&path=e2e&sort=name&order=desc&limit=200",
            token=token)
        names = [e.get("name") for e in json.loads(body).get("entries", [])]
        check(code == 200 and names == sorted(names, reverse=True),
              "列表按名称倒序")
        code, body, _ = http("POST", base + "/api/fs/reindex?share=public", token=token,
                             data={})
        rinfo = json.loads(body) if code == 200 else {}
        check(code == 200 and rinfo.get("ok") is True and rinfo.get("roots", 0) >= 1,
              "管理员重建索引（%s）" % body)
        check(http("POST", base + "/api/fs/reindex?share=public",
                   headers={"Authorization": "Bearer bad"}, data={})[0] == 401,
              "重建索引需要登录")

        # ---- 同步 API（P4.0）----
        code, body, _ = http("POST", base + "/api/sync/v1/devices", token=token,
                             data={"name": "e2e-client", "platform": "linux"})
        check(code == 201, "注册同步设备")
        dinfo = json.loads(body) if code == 201 else {}
        dtoken = dinfo.get("token", "")
        did = dinfo.get("deviceId", 0)
        dheaders = {"Authorization": "Bearer " + dtoken}
        code, body, _ = http("GET", base + "/api/sync/v1/ping", headers=dheaders)
        check(code == 200 and "@private" in json.loads(body).get("roots", []),
              "同步 ping 返回白名单根")
        check(http("GET", base + "/api/sync/v1/ping",
                   headers={"Authorization": "Bearer bad"})[0] == 401,
              "无效设备令牌 -> 401")
        ws = ws_connect(web_port, "/ws/sync?token=" + dtoken)
        check(ws is not None, "同步 WebSocket 连接")
        ready = ws.read_text() if ws else None
        check(bool(ready) and "sync.ready" in ready, "同步 WebSocket 就绪帧")
        code, body, _ = http("POST", base + "/api/sync/v1/folders", headers=dheaders,
                             data={"name": "e2e-sync", "root": "@private",
                                   "path": "sync-e2e", "direction": "two-way"})
        check(code == 201, "创建同步文件夹（%s）" % body)
        finfo = json.loads(body) if code == 201 else {}
        fid = finfo.get("id", 0)
        check(fid > 0, "返回同步文件夹 id")
        code, _, _ = http("PUT",
                          base + "/api/files/upload?share=@private&path=sync-e2e/hello.txt",
                          data=b"sync-payload", token=token,
                          headers={"Content-Type": "application/octet-stream"})
        check(code == 201, "同步目录内写入文件")
        if ws:
            pushed = None
            for _ in range(10):
                frame = ws.read_text()
                if not frame:
                    break
                if "sync.change" in frame and "sync-e2e/hello.txt" in frame:
                    pushed = frame
                    break
            check(bool(pushed), "同步 WebSocket 收到文件变更推送")
            ws.close()
        code, body, _ = http(
            "GET", base + "/api/sync/v1/changes?folder=%d&cursor=0" % fid,
            headers=dheaders)
        cinfo = json.loads(body) if code == 200 else {}
        check(code == 200 and any(c.get("path") == "sync-e2e/hello.txt"
                                  for c in cinfo.get("changes", [])),
              "增量变更能看到文件（%s）" % body)
        code, body, _ = http(
            "GET", base + "/api/sync/v1/manifest?folder=%d&limit=10" % fid,
            headers=dheaders)
        minfo = json.loads(body) if code == 200 else {}
        check(code == 200 and any(e.get("path") == "sync-e2e/hello.txt"
                                  for e in minfo.get("entries", [])),
              "初始清单包含文件")
        code, body, _ = http(
            "GET", base + "/api/sync/v1/download?folder=%d&path=hello.txt" % fid,
            headers=dheaders, raw=True)
        check(code == 200 and body == b"sync-payload", "同步下载内容一致")

        # ---- 设备令牌写入（复用分块上传 + baseVersion 冲突检测）----
        dev_payload = b"device-token-payload"
        code, body, _ = http("POST", base + "/api/files/upload/init?share=@private",
                             headers=dheaders,
                             data={"path": "sync-e2e/dev.txt", "size": len(dev_payload),
                                   "chunkSize": 262144, "baseVersion": 0})
        check(code == 200, "设备令牌初始化上传（%s）" % body)
        uinfo = json.loads(body) if code == 200 else {}
        duid = uinfo.get("uploadId", "")
        code, body, _ = http("PATCH",
                             base + "/api/files/upload/%s?offset=0" % duid,
                             data=dev_payload, headers=dict(dheaders, **{
                                 "Content-Type": "application/octet-stream"}))
        check(code == 200, "设备令牌上传分块")
        code, body, _ = http("POST", base + "/api/files/upload/%s/complete" % duid,
                             headers=dheaders, data={})
        check(code == 201, "设备令牌完成上传（%s）" % body)
        dver = json.loads(body).get("version", 0) if code == 201 else 0
        check(dver == 1, "新文件版本为 1")

        # 再次以 baseVersion=0 上传同路径：应冲突并返回当前版本
        code, body, _ = http("POST", base + "/api/files/upload/init?share=@private",
                             headers=dheaders,
                             data={"path": "sync-e2e/dev.txt",
                                   "size": len(dev_payload), "chunkSize": 262144,
                                   "baseVersion": 0})
        duid = json.loads(body).get("uploadId", "") if code == 200 else ""
        http("PATCH", base + "/api/files/upload/%s?offset=0" % duid, data=dev_payload,
             headers=dict(dheaders, **{"Content-Type": "application/octet-stream"}))
        code, body, _ = http("POST", base + "/api/files/upload/%s/complete" % duid,
                             headers=dheaders, data={})
        cinfo = json.loads(body) if body else {}
        check(code == 409 and cinfo.get("error") == "version conflict"
              and cinfo.get("version") == 1, "baseVersion 不匹配 -> 409（%s）" % body)

        # 带正确 baseVersion 重传：版本 +1
        dev_payload2 = b"device-token-payload-v2"
        code, body, _ = http("POST", base + "/api/files/upload/init?share=@private",
                             headers=dheaders,
                             data={"path": "sync-e2e/dev.txt", "size": len(dev_payload2),
                                   "chunkSize": 262144, "baseVersion": 1})
        duid = json.loads(body).get("uploadId", "") if code == 200 else ""
        http("PATCH", base + "/api/files/upload/%s?offset=0" % duid,
             data=dev_payload2,
             headers=dict(dheaders, **{"Content-Type": "application/octet-stream"}))
        code, body, _ = http("POST", base + "/api/files/upload/%s/complete" % duid,
                             headers=dheaders, data={})
        check(code == 201 and json.loads(body).get("version") == 2,
              "baseVersion 正确 -> 提交成功且版本 +1（%s）" % body)

        # 删除也校验 baseVersion：过期 -> 409，正确 -> 200
        code, body, _ = http(
            "DELETE", base + "/api/files?share=@private&path=sync-e2e/dev.txt&baseVersion=1",
            headers=dheaders)
        check(code == 409, "删除 baseVersion 过期 -> 409（%s）" % body)
        code, body, _ = http(
            "DELETE", base + "/api/files?share=@private&path=sync-e2e/dev.txt&baseVersion=2",
            headers=dheaders)
        check(code == 200, "删除 baseVersion 正确 -> 200")

        # 跨目录移动（设备令牌）：rename → move
        check(http("POST", base + "/api/files/mkdir?share=@private&path=sync-e2e/moved",
                   headers=dheaders, data={})[0] == 201, "设备令牌新建目录")
        code, body, _ = http("POST", base + "/api/files/move?share=@private",
                             headers=dheaders,
                             data={"from": "sync-e2e/hello.txt",
                                   "to": "sync-e2e/moved/hello.txt"})
        check(code == 200, "设备令牌跨目录移动（%s）" % body)
        code, body, _ = http(
            "GET", base + "/api/files?share=@private&path=sync-e2e/moved",
            headers=dheaders)
        listed = json.loads(body).get("entries", []) if code == 200 else []
        check(any(e.get("name") == "hello.txt" for e in listed), "移动后目标位置可见")
        code, body, _ = http(
            "GET", base + "/api/sync/v1/changes?folder=%d&cursor=%d"
            % (fid, cinfo.get("nextCursor", 0)), headers=dheaders)
        moved = json.loads(body).get("changes", []) if code == 200 else []
        check(any(c.get("op") == "rename"
                  and c.get("oldPath") == "sync-e2e/hello.txt"
                  and c.get("path") == "sync-e2e/moved/hello.txt" for c in moved),
              "变更日志记录移动 oldPath")
        code, body, _ = http("GET", base + "/api/sync/v1/folders", headers=dheaders)
        check(code == 200 and len(json.loads(body).get("folders", [])) == 1,
              "同步文件夹列表")
        check(http("DELETE", base + "/api/sync/v1/folders/%d" % fid,
                   headers=dheaders)[0] == 200, "删除同步文件夹")

        # Web 管理页：用户会话也能管理服务端配对
        code, body, _ = http("POST", base + "/api/sync/v1/folders", token=token,
                             data={"name": "web-pair", "root": "@private",
                                   "path": "sync-web", "direction": "down"})
        check(code == 201, "会话令牌创建同步配对（%s）" % body)
        web_fid = json.loads(body).get("id", 0) if code == 201 else 0
        code, body, _ = http("GET", base + "/api/sync/v1/folders", token=token)
        check(code == 200 and any(f.get("id") == web_fid
                                  for f in json.loads(body).get("folders", [])),
              "会话令牌列出同步配对")
        check(http("DELETE", base + "/api/sync/v1/folders/%d" % web_fid,
                   token=token)[0] == 200, "会话令牌移除同步配对")
        code, body, _ = http("GET", base + "/api/sync/v1/devices?all=1", token=token)
        all_devices = json.loads(body) if code == 200 else []
        check(code == 200 and isinstance(all_devices, list)
              and any(d.get("user") == "admin" and d.get("id") == did
                      for d in all_devices), "管理员查看全部设备")

        check(http("DELETE", base + "/api/sync/v1/devices/%d" % did,
                   token=token)[0] == 200, "吊销同步设备")
        check(http("GET", base + "/api/sync/v1/ping", headers=dheaders)[0] == 401,
              "吊销后设备令牌失效")

        # ---- 收藏 / 最近 / 详情 / 活动 / 统计 ----
        code, body, _ = http(
            "GET", base + "/api/files/entry?share=public&path=e2e/chunk.bin",
            token=token)
        einfo = json.loads(body) if code == 200 else {}
        check(code == 200 and einfo.get("path") == "e2e/chunk.bin"
              and einfo.get("versionCount", 0) >= 1 and einfo.get("favorite") is False,
              "条目详情（版本数/收藏状态）")
        check(http("POST", base + "/api/files/favorite?share=public&path=e2e/chunk.bin",
                   token=token, data={"favorite": True})[0] == 200, "收藏文件")
        code, body, _ = http("GET", base + "/api/files/entry?share=public&path=e2e/chunk.bin",
                             token=token)
        check(code == 200 and json.loads(body).get("favorite") is True,
              "详情反映已收藏")
        code, body, _ = http("GET", base + "/api/files/favorites", token=token)
        check(code == 200 and any(e.get("path") == "e2e/chunk.bin"
                                  for e in json.loads(body).get("entries", [])),
              "收藏列表包含文件")
        code, body, _ = http(
            "GET", base + "/api/files/activity?share=public&path=e2e/chunk.bin",
            token=token)
        check(code == 200 and any(c.get("op") == "restore"
                                  for c in json.loads(body).get("changes", [])),
              "活动日志包含恢复记录")
        code, body, _ = http("GET", base + "/api/files/stats?share=public", token=token)
        st = json.loads(body) if code == 200 else {}
        check(code == 200 and st.get("files", 0) >= 1 and st.get("bytes", 0) > 0,
              "索引统计可用")
        check(http("POST", base + "/api/files/favorite?share=public&path=e2e/chunk.bin",
                   token=token, data={"favorite": False})[0] == 200, "取消收藏")
        code, body, _ = http("GET", base + "/api/files/favorites", token=token)
        check(code == 200 and not any(e.get("path") == "e2e/chunk.bin"
                                      for e in json.loads(body).get("entries", [])),
              "取消后不在收藏列表")

        # ---- 回收站 ----
        code, body, _ = http("DELETE", base + "/api/files?share=public&path=e2e", token=token)
        check(code == 200 and json.loads(body).get("result") == "trashed", "删除进回收站")
        entries = json.loads(http("GET", base + "/api/trash?share=public", token=token)[1])["entries"]
        check(len(entries) == 1 and entries[0]["path"] == "e2e", "回收站列出条目")
        code, body, _ = http("GET", base + "/api/trash/all", token=token)
        all_trash = json.loads(body).get("entries", []) if code == 200 else []
        match = [e for e in all_trash if e.get("path") == "e2e"]
        check(code == 200 and match and match[0].get("share") == "public"
              and match[0].get("writable") is True,
              "跨根回收站聚合（%s）" % body)
        code, _, _ = http("POST", base + "/api/trash/restore?share=public", token=token,
                          data={"id": entries[0]["id"]})
        check(code == 200 and os.path.exists(os.path.join(media, "e2e", "moved.bin")),
              "回收站还原")
        check(http("POST", base + "/api/trash/purge?share=public", token=token, data={})[0] == 200,
              "清空回收站")

        # ---- 回收站：伪造批次不得越界还原（路径穿越）----
        fake_batch = os.path.join(media, ".linas-trash", "20990101-000000-1")
        os.makedirs(fake_batch, exist_ok=True)
        with open(os.path.join(fake_batch, "meta"), "w") as f:
            f.write("../../escaped.txt\n")
        with open(os.path.join(fake_batch, "item"), "w") as f:
            f.write("pwn\n")
        escaped_path = os.path.join(work, "escaped.txt")
        code, _, _ = http("POST", base + "/api/trash/restore?share=public", token=token,
                          data={"id": "20990101-000000-1"})
        check(code != 200, "伪造回收站批次还原被拒（HTTP %s）" % code)
        check(not os.path.exists(escaped_path), "越界还原未落地到共享之外")
        code, _, _ = http("POST", base + "/api/trash/restore?share=public", token=token,
                          data={"id": ".."})
        check(code != 200, "非法回收站 id 被拒（HTTP %s）" % code)
        shutil.rmtree(fake_batch, ignore_errors=True)

        # ---- 文件管理器不得写入回收站目录 ----
        code, _, _ = http("PUT", base + "/api/files/upload?share=public&path=.linas-trash/x.txt",
                          data=b"x", token=token,
                          headers={"Content-Type": "application/octet-stream"})
        check(code != 200, "写入回收站目录被拒（HTTP %s）" % code)
        check(not os.path.exists(os.path.join(media, ".linas-trash", "x.txt")),
              "回收站目录内没有落地文件")

        # ---- 转封装（remux，不重新编码）----
        remux_src = os.path.join(media, "remux_src.mp4")
        if os.path.exists(remux_src):
            code, body, _ = http("POST", base + "/api/media/remux", token=token,
                                 data={"path": remux_src})
            check(code == 202, "提交转封装任务")
            out = json.loads(body).get("output", "")
            done = False
            for _ in range(50):
                time.sleep(0.2)
                if out and os.path.exists(out) and os.path.getsize(out) > 0:
                    done = True
                    break
            check(done, "转封装输出已生成")
            check(os.path.basename(out) != os.path.basename(remux_src)
                  and os.path.exists(remux_src), "不覆盖源文件")
            # 等复制任务结束（同一源文件同时只允许一个任务）
            for _ in range(50):
                time.sleep(0.1)
                active = json.loads(
                    http("GET", base + "/api/media/remux", token=token)[1]).get("active", [])
                if remux_src not in active:
                    break

            # ---- 可选压缩：复用在线转码管线（libx264 + AAC → fMP4 文件）----
            code, body, _ = http("POST", base + "/api/media/remux", token=token,
                                 data={"path": remux_src, "compress": True,
                                       "maxHeight": 0, "videoBitrateKbps": 400,
                                       "audioBitrateKbps": 64})
            check(code == 202 and json.loads(body).get("compress") is True,
                  "提交压缩任务")
            comp = json.loads(body).get("output", "")
            comp_done = False
            for _ in range(150):
                time.sleep(0.2)
                if comp and os.path.exists(comp) and os.path.getsize(comp) > 0:
                    active = json.loads(
                        http("GET", base + "/api/media/remux", token=token)[1]).get("active", [])
                    if remux_src not in active:
                        comp_done = True
                        break
            check(comp_done and ".compressed" in os.path.basename(comp),
                  "压缩输出已生成（后台任务完成）")
            head = b""
            try:
                with open(comp, "rb") as fh:
                    head = fh.read(12)
            except OSError:
                pass
            check(len(head) >= 8 and head[4:8] == b"ftyp", "压缩输出是 mp4 容器")
            check(os.path.exists(remux_src), "压缩不覆盖源文件")
            code, _, _ = http("POST", base + "/api/media/remux", token=token,
                              data={"path": remux_src, "compress": True, "maxHeight": 9999})
            check(code == 400, "压缩参数越界被拒")

        # ---- 媒体票据：URL 里只用短时票据，不用长期令牌 ----
        code, body, _ = http("POST", base + "/api/ticket", token=token, data={})
        ticket = json.loads(body).get("ticket", "") if code == 200 else ""
        check(code == 200 and len(ticket) >= 16, "签发媒体票据")
        if ticket:
            thumb = urllib.parse.quote(os.path.join(media, "pic.jpg"))
            check(http("GET", base + "/api/media/file?path=" + thumb + "&ticket="
                       + urllib.parse.quote(ticket), raw=True)[0] == 200,
                  "票据可访问媒体（GET）")
            check(http("GET", base + "/api/media/file?path=" + thumb + "&ticket=deadbeef",
                       raw=True)[0] == 401,
                  "无效票据被拒")
            # 票据不得用于写操作
            check(http("POST", base + "/api/media/favorite?path=" + thumb,
                       data={"favorite": True},
                       headers={"Authorization": "Bearer " + ticket})[0] in (401, 403),
                  "票据不得用于写操作")

        # ---- Prometheus 指标：请求计数 + 耗时直方图 ----
        code, body, _ = http("GET", base + "/metrics", token=token, raw=True)
        metrics = body.decode(errors="replace") if isinstance(body, bytes) else str(body)
        check(code == 200 and "linas_http_requests_total{" in metrics,
              "/metrics 暴露请求计数")
        check("linas_http_request_duration_seconds_bucket{" in metrics
              and "linas_http_request_duration_seconds_count{" in metrics,
              "/metrics 暴露请求耗时直方图")
        check("linas_media_files" in metrics, "/metrics 含媒体条目数")

        # ---- 通知历史 / 指标导出（长期存储）----
        code, body, _ = http("GET", base + "/api/notify/history?limit=10", token=token)
        check(code == 200 and isinstance(json.loads(body), list),
              "通知历史可查（%s）" % code)
        code, body, _ = http("GET", base + "/api/metrics/export?limit=100", token=token,
                             raw=True)
        csv = body.decode(errors="replace") if isinstance(body, bytes) else str(body)
        check(code == 200 and csv.startswith("ts,media_files"),
              "指标样本可导出 CSV（%s）" % code)
        check("linas-metrics.csv" in (http("GET", base + "/api/metrics/export?limit=5",
                                          token=token, raw=True)[2].get(
                                              "Content-Disposition", "") or ""),
              "指标导出带下载文件名")

        # ---- 告警规则可在线配置（写回 [Notify]）----
        code, body, _ = http("GET", base + "/api/settings", token=token)
        settings = json.loads(body) if code == 200 else {}
        notify = (settings.get("notify") or {})
        check(code == 200 and "diskFreePercent" in notify, "设置接口含告警规则")
        orig_pct = notify.get("diskFreePercent", 10)
        code, body, _ = http("POST", base + "/api/settings", token=token,
                             data={"diskFreePercent": 15, "smartWarn": 0, "silenceSec": 120,
                                   "historyRetentionDays": 7})
        applied = json.loads(body).get("applied", []) if code == 200 else []
        check(code == 200 and "notify" in applied, "告警规则可保存并热应用")
        code, body, _ = http("GET", base + "/api/settings", token=token)
        notify2 = (json.loads(body).get("notify") or {})
        check(notify2.get("diskFreePercent") == 15 and notify2.get("smartWarn") is False
              and notify2.get("silenceSec") == 120
              and notify2.get("historyRetentionDays") == 7, "告警规则已写回配置")
        code, _, _ = http("POST", base + "/api/settings", token=token,
                          data={"diskFreePercent": 200})
        check(code == 400, "非法告警阈值被拒绝（%s）" % code)
        # 还原，避免影响后续用例
        http("POST", base + "/api/settings", token=token,
             data={"diskFreePercent": orig_pct, "smartWarn": 1, "silenceSec": 3600,
                   "historyRetentionDays": 30})

        # ---- 健康状态：告警规则可配（阈值来自 [Notify]）----
        code, body, _ = http("GET", base + "/api/health")
        health = json.loads(body) if code == 200 else {}
        check(code == 200 and health.get("status") in ("ok", "degraded"),
              "健康状态可读（%s）" % health.get("status"))
        check(isinstance(health.get("issues"), list), "健康状态含 issues 列表")

        # ---- 安全响应头：HTML/JSON 都带；CSP 不允许内联脚本 ----
        code, _, hdr = http("GET", base + "/")
        hdr_l = {k.lower(): v for k, v in hdr.items()}
        check(code == 200 and hdr_l.get("x-content-type-options") == "nosniff",
              "首页带 X-Content-Type-Options: nosniff")
        check(hdr_l.get("x-frame-options") == "DENY", "首页禁止 iframe 嵌入")
        check(hdr_l.get("referrer-policy") == "no-referrer", "首页不发送 Referer")
        csp = hdr_l.get("content-security-policy", "")
        check("default-src 'self'" in csp and "script-src 'self'" in csp
              and "frame-ancestors 'none'" in csp, "首页 CSP 限制脚本与框架")
        code, _, hdr = http("GET", base + "/api/health")
        check({k.lower(): v for k, v in hdr.items()}.get("x-frame-options") == "DENY",
              "JSON 接口带安全响应头")

        # ---- 数据库诊断/维护（管理员）----
        code, body, _ = http("GET", base + "/api/system/db", token=token)
        db = json.loads(body) if code == 200 else {}
        check(code == 200 and db.get("backend") in ("sqlite", "mysql") and db.get("pageCount", 0) > 0,
              "数据库诊断可读（文件/页统计）")
        code, body, _ = http("POST", base + "/api/system/db/maintain",
                             token=token, data={"action": "check"})
        chk = json.loads(body) if code == 200 else {}
        check(code == 200 and chk.get("quickCheck") == "ok", "数据库 quick_check 通过")
        check(chk.get("missingThumbs", -1) >= 0 and chk.get("thumbsChecked", 0) >= 0,
              "缩略图缺失统计可用")
        code, _, _ = http("POST", base + "/api/system/db/maintain",
                          token=token, data={"action": "optimize"})
        check(code == 200, "数据库 PRAGMA optimize 可用")
        code, _, _ = http("POST", base + "/api/system/db/maintain",
                          token=token, data={"action": "vacuum"})
        check(code == 200, "数据库 VACUUM 可用")
        code, _, _ = http("GET", base + "/api/system/db")
        check(code == 401, "数据库诊断未登录返回 401")

        # ---- 审计：登录失败的用户名原样落库（前端负责转义，接口不得 500）----
        xss_name = "<img src=x onerror=alert(1)>"
        code, _, _ = http("POST", base + "/api/login", {"username": xss_name, "password": "x"})
        check(code == 401, "含 HTML 的用户名登录失败返回 401")
        code, body, _ = http("GET", base + "/api/audit?limit=50", token=token)
        check(code == 200 and xss_name in body, "审计记录保留原始用户名（前端需转义）")

        # ---- 审计统计（图表）：按天分桶 + Top 动作/用户 ----
        code, body, _ = http("GET", base + "/api/audit/stats?days=7", token=token)
        stats = json.loads(body) if code == 200 else {}
        daily = stats.get("daily") or []
        check(code == 200 and stats.get("days") == 7 and len(daily) == 7,
              "审计统计返回 7 天连续分桶")
        check(stats.get("total", 0) > 0 and daily and daily[-1].get("total", 0) > 0,
              "审计统计含今天记录")
        check(any(a.get("name") == "login" for a in stats.get("actions", [])),
              "审计统计含登录动作排行")
        check(any(u.get("count", 0) > 0 for u in stats.get("users", [])),
              "审计统计含用户排行")
        code, body, _ = http("GET", base + "/api/audit/stats?days=0", token=token)
        check(code == 200 and json.loads(body).get("days") == 1,
              "审计统计范围下限截断为 1 天")
        code, _, _ = http("GET", base + "/api/audit/stats")
        check(code == 401, "审计统计未登录返回 401")

        # ---- 重复文件检测 ----
        code, _, _ = http("POST", base + "/api/media/dedup/scan", token=token, data={})
        check(code in (202, 409), "启动重复检测")
        groups = []
        for _ in range(60):
            time.sleep(0.2)
            st = json.loads(http("GET", base + "/api/media/dedup", token=token)[1])
            if not st["running"]:
                groups = st["groups"]
                break
        dup_group = next((g for g in groups
                          if {"dup_a.jpg", "dup_b.jpg"} <= {p.split("/")[-1] for p in g["files"]}),
                         None)
        check(not any({"mid_a.jpg", "mid_b.jpg"} <= {p.split("/")[-1] for p in g["files"]}
                      for g in groups),
              "同尺寸首尾相同但中间不同 → 不判为重复")
        check(dup_group is not None, "重复检测识别同一内容（dup_a/dup_b）")
        if dup_group:
            victim = next(p for p in dup_group["files"] if p.endswith("dup_b.jpg"))
            code, body, _ = http("POST", base + "/api/media/dedup/delete", token=token,
                                 data={"paths": [victim]})
            check(code == 200 and json.loads(body).get("removed") == 1, "删除重复文件")
            check(not os.path.exists(victim), "重复文件已移走")
            check(any(e["path"] == "dup_b.jpg"
                      for e in json.loads(http("GET", base + "/api/trash?share=public",
                                               token=token)[1])["entries"]),
                  "重复文件进入回收站")

        # ---- AI 识别结果：拉清单 → 回写 → 人物/物体相册 ----
        code, body, _ = http("POST", base + "/api/api-tokens", token=token,
                             data={"name": "e2e-ai", "scope": "ai", "expiresSec": 600})
        ai_token = json.loads(body).get("token", "") if code == 201 else ""
        check(bool(ai_token), "创建 ai scope Token")
        if ai_token:
            check(http("GET", base + "/api/users", token=ai_token)[0] == 403,
                  "ai Token 不能访问用户管理（403）")
            code, body, _ = http("GET", base + "/api/ai/media?model=e2e@1.0&limit=100",
                                 token=ai_token)
            ai_items = json.loads(body).get("items", []) if code == 200 else []
            target = next((w for w in ai_items if w["name"] == "exif_gps.jpg"), None)
            check(target is not None, "AI 拉到待分析清单")
            if target:
                result = {
                    "model": "e2e@1.0", "path": target["path"],
                    "size": target["size"], "mtime": target["mtime"], "replace": True,
                    "items": [
                        {"kind": "face", "label": "p_e2e", "score": 0.95,
                         "box": "0.2,0.2,0.2,0.2"},
                        {"kind": "object", "label": "flower", "score": 0.8},
                        {"kind": "scene", "label": "garden", "score": 0.7},
                    ],
                    "people": [{"key": "p_e2e", "name": "测试人物"}],
                }
                code, body, _ = http("POST", base + "/api/ai/results", token=ai_token,
                                     data={"results": [result]})
                payload = json.loads(body)
                check(code == 200 and payload.get("accepted") == 1, "回写 AI 结果")
                bad = dict(result, size=result["size"] + 1)
                code, _, _ = http("POST", base + "/api/ai/results", token=ai_token, data=bad)
                check(code == 400, "版本不一致的结果被拒绝（400）")
                albums = json.loads(http("GET", base + "/api/media/albums?by=person",
                                         token=token)[1])
                check(any(a["label"] == "测试人物" and a["count"] == 1 for a in albums),
                      "人物相册出现（含计数）")
                objects = json.loads(http("GET", base + "/api/media/albums?by=object",
                                          token=token)[1])
                check(any(a["label"] == "flower" for a in objects), "物体相册出现")
                people = json.loads(http("GET", base + "/api/media/people", token=token)[1])
                person = next((p for p in people if p["name"] == "测试人物"), None)
                check(person is not None, "人物列表含该人物")
                if person:
                    person_media = json.loads(http("GET", base + "/api/media?person=%d"
                                                   % person["id"], token=token)[1])
                    check(any(m["name"] == "exif_gps.jpg" for m in person_media),
                          "按人物过滤返回照片")
                    check(any("face:测试人物" in (m.get("ai") or []) for m in person_media),
                          "照片带 face 标签（已用人物名）")

        # ---- 两套存储：网盘（用户选位置）vs 相册（系统按时间归档）----
        files_root = os.path.join(work, "files")
        inbox_dir = os.path.join(work, "inbox")
        code, body, _ = http("GET", base + "/api/files/roots", token=token)
        roots = json.loads(body) if code == 200 else []
        check(bool(roots) and roots[0].get("kind") == "private",
              "根列表首项为「私人空间」")
        code, _, _ = http("POST", base + "/api/files/mkdir?share=&path=nd-e2e", token=token,
                          data={})
        check(code == 201, "网盘新建目录")
        sample = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "fixtures",
                              "exif_gps.jpg")
        photo_bytes = open(sample, "rb").read() if os.path.exists(sample) else b""
        code, _, _ = http("PUT", base + "/api/files/upload?share=&path=nd-e2e/photo.jpg",
                          data=photo_bytes, token=token,
                          headers={"Content-Type": "application/octet-stream"})
        check(code == 201, "网盘上传到用户选择的目录")
        check(os.path.exists(os.path.join(files_root, ".users", "admin", "nd-e2e", "photo.jpg")),
              "网盘落盘位置正确（<网盘根>/.users/<用户名>）")
        scan_names = [m["name"] for m in
                      json.loads(http("GET", base + "/api/media?limit=500", token=token)[1])]
        check("photo.jpg" not in scan_names or not any(
            m["path"].startswith(files_root)
            for m in json.loads(http("GET", base + "/api/media?limit=500", token=token)[1])),
            "网盘里的图片不进入相册")
        code, _, _ = http("PUT", base + "/api/files/upload?share=inbox&path=IMG_E2E.jpg",
                          data=photo_bytes, token=token,
                          headers={"Content-Type": "application/octet-stream"})
        check(code == 201, "上传到相册收件箱")
        archived = None
        for _ in range(50):                    # 归档定时器 5s + 稳定期 3s
            time.sleep(0.4)
            items = json.loads(http("GET", base + "/api/media?limit=500", token=token)[1])
            archived = next((m for m in items if m["name"] == "IMG_E2E.jpg"), None)
            if archived:
                break
        check(archived is not None, "收件箱文件已自动归档并进入相册")
        if archived:
            rel = os.path.relpath(archived["path"], media)
            check(re.match(r"^\d{4}/\d{2}/IMG_E2E\.jpg$", rel) is not None,
                  "归档路径为 <相册>/YYYY/MM（实际 %s）" % rel)
            check(archived.get("taken"), "归档后 EXIF 拍摄时间已解析")
        leftovers = [p for _, _, fs in os.walk(inbox_dir) for p in fs] if os.path.isdir(inbox_dir) else []
        check(not leftovers, "收件箱已清空")
        check(not os.path.exists(os.path.join(files_root, "IMG_E2E.jpg")), "相册内容不在网盘内")

        # ---- 私人空间（按账户隔离）与公共空间并存 ----
        code, body, _ = http("GET", base + "/api/files/roots", token=token)
        roots = json.loads(body) if code == 200 else []
        kinds = [r.get("kind") for r in roots]
        check("private" in kinds and "netdisk" not in kinds,
              "根列表只含「我的网盘」（无公共空间）")
        # 新建用户 dave，写自己的私人空间
        http("POST", base + "/api/users", token=token,
             data={"username": "dave2", "password": "Dave123456", "role": "user"})
        code, body, _ = http("POST", base + "/api/login",
                             {"username": "dave2", "password": "Dave123456"})
        dave = json.loads(body).get("token", "") if code == 200 else ""
        check(bool(dave), "创建并登录普通用户")
        if dave:
            check(http("POST", base + "/api/files/mkdir?share=@private&path=notes",
                       token=dave, data={})[0] == 201, "私人空间可建目录")
            code, _, _ = http("PUT", base + "/api/files/upload?share=@private&path=notes/a.txt",
                              data=b"dave private\n", token=dave,
                              headers={"Content-Type": "application/octet-stream"})
            check(code == 201, "写入自己的私人空间")
            dave_entries = json.loads(http("GET", base + "/api/files?share=@private&path=notes",
                                           token=dave)[1]).get("entries", [])
            check(any(e["name"] == "a.txt" for e in dave_entries), "本人可见自己的私人文件")
            admin_entries = json.loads(http("GET", base + "/api/files?share=@private&path=notes",
                                            token=token)[1]).get("entries", [])
            check(not any(e["name"] == "a.txt" for e in admin_entries),
                  "管理员看不到他人私人空间（目录隔离）")
            check(os.path.exists(os.path.join(work, "files", ".users", "dave2", "notes", "a.txt")),
                  "私人文件落在 <网盘根>/.users/<用户名>/ 下")
            # 公共空间不得直接进入 .users（只经 @private 访问）
            check(http("GET", base + "/api/files?share=@files&path=.users", token=dave)[0] == 403,
                  "公共空间不能浏览 .users")
            public_entries = json.loads(http("GET", base + "/api/files?share=@files",
                                             token=dave)[1]).get("entries", [])
            check(not any(e["name"] == ".users" for e in public_entries),
                  "公共空间列表不显示 .users")
            # 本地文件夹：[Files] libraries 已迁移为只读本地文件夹（kind=mount）；
            # 未授权用户不可见，授权后可浏览；写操作走 /api/mounts 且被拒
            mount_roots = [r for r in roots if r.get("kind") == "mount"]
            check(any(r.get("label") == "external-photos" for r in mount_roots),
                  "旧本地库已迁移为本地文件夹并出现在位置列表")
            if mount_roots:
                lmount = next(r for r in mount_roots if r.get("label") == "external-photos")
                check(http("GET", base + "/api/mounts/list?mount=%d" % lmount["mountId"],
                           token=dave)[0] == 403, "未授权用户不可浏览本地文件夹")
                code, _, _ = http("POST", base + "/api/mounts/acl", token=token,
                                  data={"mount": lmount["mountId"],
                                        "acls": [{"type": "user", "name": "dave2",
                                                  "write": False}]})
                check(code == 200, "管理员为用户授权本地文件夹（只读）")
                code, body, _ = http("GET",
                                     base + "/api/mounts/list?mount=%d" % lmount["mountId"],
                                     token=dave)
                check(code == 200 and any(e["name"] == "external.jpg"
                                          for e in json.loads(body).get("entries", [])),
                      "本地文件夹授权后可浏览")
                code, _, _ = http("POST", base + "/api/mounts/mkdir", token=dave,
                                  data={"mount": lmount["mountId"], "path": "x",
                                        "name": "y"})
                check(code == 403, "只读本地文件夹写操作被拒")
            # 去重会删除磁盘文件：仅管理员可操作
            check(http("POST", base + "/api/media/dedup/scan", token=dave, data={})[0] == 403,
                  "普通用户启动去重扫描 -> 403")
            check(http("POST", base + "/api/media/dedup/delete", token=dave,
                       data={"paths": [os.path.join(media, "pic.jpg")]})[0] == 403,
                  "普通用户删除重复文件 -> 403")
            check(os.path.exists(os.path.join(media, "pic.jpg")), "越权删除未生效")

        # ---- 登录限速不得被伪造的 X-Forwarded-For 绕过 ----
        http("POST", base + "/api/users", token=token,
             data={"username": "ratelimit", "password": "Rate123456", "role": "user"})
        codes = []
        for i in range(6):
            c, _, _ = http("POST", base + "/api/login",
                           {"username": "ratelimit", "password": "wrongpass"},
                           headers={"X-Forwarded-For": "10.0.0.%d" % (i + 1)})
            codes.append(c)
        check(429 in codes, "伪造 X-Forwarded-For 不能绕过登录限速（%s）" % codes)
        check(http("POST", base + "/api/login",
                   {"username": "ratelimit", "password": "Rate123456"})[0] == 429,
              "锁定期内正确口令同样被限速（伪造 XFF 未分裂计数）")
        http("DELETE", base + "/api/users?name=ratelimit", token=token)

        # ---- 自助改密（此前因走 CreateUser 必然失败）----
        http("POST", base + "/api/users", token=token,
             data={"username": "pwuser", "password": "Old1234567", "role": "user"})
        code, body, _ = http("POST", base + "/api/login",
                             {"username": "pwuser", "password": "Old1234567"})
        pw_token = json.loads(body).get("token", "") if code == 200 else ""
        check(bool(pw_token), "普通用户登录")
        if pw_token:
            code, _, _ = http("POST", base + "/api/password", token=pw_token,
                              data={"oldPassword": "Old1234567", "newPassword": "New12345678"})
            check(code == 200, "自助改密成功")
            check(http("POST", base + "/api/login",
                       {"username": "pwuser", "password": "Old1234567"})[0] == 401,
                  "旧口令已失效")
            check(http("POST", base + "/api/login",
                       {"username": "pwuser", "password": "New12345678"})[0] == 200,
                  "新口令可登录")
            # 管理员重置口令
            code, _, _ = http("POST", base + "/api/users/password", token=token,
                              data={"username": "pwuser", "password": "Reset123456"})
            check(code == 200, "管理员重置口令")
            check(http("POST", base + "/api/login",
                       {"username": "pwuser", "password": "Reset123456"})[0] == 200,
                  "重置后的口令可登录")
            # 删用户 → 会话立即失效
            code, body, _ = http("POST", base + "/api/login",
                                 {"username": "pwuser", "password": "Reset123456"})
            dead_token = json.loads(body).get("token", "") if code == 200 else ""
            check(http("DELETE", base + "/api/users?name=pwuser", token=token)[0] == 200,
                  "删除用户")
            if dead_token:
                check(http("GET", base + "/api/profile", token=dead_token)[0] == 401,
                      "删号后会话立即失效")

        # ---- 普通用户不得创建 ai 范围 Token ----
        http("POST", base + "/api/users", token=token,
             data={"username": "plainuser", "password": "Plain123456", "role": "user"})
        code, body, _ = http("POST", base + "/api/login",
                             {"username": "plainuser", "password": "Plain123456"})
        plain_token = json.loads(body).get("token", "") if code == 200 else ""
        if plain_token:
            check(http("POST", base + "/api/api-tokens", token=plain_token,
                       data={"name": "x", "scope": "ai"})[0] == 403,
                  "普通用户创建 ai Token -> 403")
            # 只读 Token 不得上传
            code, body, _ = http("POST", base + "/api/api-tokens", token=plain_token,
                                 data={"name": "ro", "scope": "read"})
            ro_token = json.loads(body).get("token", "") if code == 201 else ""
            if ro_token:
                check(http("PUT", base + "/api/files/upload?share=public&path=ro.txt",
                           data=b"x", token=ro_token,
                           headers={"Content-Type": "application/octet-stream"})[0] == 403,
                      "只读 Token 上传 -> 403")
                check(not os.path.exists(os.path.join(media, "ro.txt")),
                      "只读 Token 未落地文件")

        # ---- 用户级配额：超限的写入被拒 ----
        if dave:
            code, _, _ = http("POST", base + "/api/users/quota", token=token,
                              data={"username": "dave2", "quota": 1024})
            check(code == 200, "设置用户存储配额")
            code, body, _ = http("GET", base + "/api/users/usage?username=dave2",
                                 token=token)
            usage = json.loads(body) if code == 200 else {}
            check(code == 200 and usage.get("quota") == 1024,
                  "查询用户用量（%s）" % usage)
            big = b"x" * 8192
            code, body, _ = http("PUT", base + "/api/files/upload?share=@private&path=big.bin",
                                 data=big, token=dave,
                                 headers={"Content-Type": "application/octet-stream"})
            check(code == 507, "超配额上传被拒（HTTP %s）" % code)
            check(not os.path.exists(os.path.join(work, "files", ".users", "dave2", "big.bin")),
                  "超配额文件未落盘")
            code, _, _ = http("PUT", base + "/api/files/upload?share=@private&path=small.bin",
                              data=b"y" * 100, token=dave,
                              headers={"Content-Type": "application/octet-stream"})
            check(code == 201, "配额内上传成功")
            code, _, _ = http("POST", base + "/api/users/quota", token=token,
                              data={"username": "dave2", "quota": 0})
            check(code == 200, "清除用户配额")
            code, _, _ = http("PUT", base + "/api/files/upload?share=@private&path=big2.bin",
                              data=big, token=dave,
                              headers={"Content-Type": "application/octet-stream"})
            check(code == 201, "清除配额后上传恢复")

        # ---- 外部图库（管理员登记 + 按用户授权）----
        code, body, _ = http("POST", base + "/api/media/libs", token=token,
                             data={"name": "外接图库", "path": external})
        lib_id = json.loads(body).get("id", 0) if code == 201 else 0
        check(code == 201 and lib_id > 0, "登记外部图库")
        http("POST", base + "/api/media/scan", token=token, data={})
        indexed = False
        for _ in range(60):
            time.sleep(0.3)
            items = json.loads(http("GET", base + "/api/media?lib=%d&limit=50" % lib_id,
                                    token=token)[1])
            if isinstance(items, list) and any(m["name"] == "external.jpg" for m in items):
                indexed = True
                break
        check(indexed, "外部图库文件被索引")
        if indexed:
            ext_path = os.path.join(external, "external.jpg")
            # 管理员可见；未被授权的普通用户 403
            check(http("GET", base + "/api/media/file?path=" + urllib.parse.quote(ext_path),
                       token=token, raw=True)[0] == 200, "管理员可读外部图库原图")
            code, _, _ = http("GET", base + "/api/media?lib=%d" % lib_id, token=dave)
            check(code == 403, "未授权用户列该图库 -> 403")
            check(http("GET", base + "/api/media/file?path=" + urllib.parse.quote(ext_path),
                       token=dave, raw=True)[0] == 403, "未授权用户直读原图 -> 403")
            # 授权后可见（新 ACL 端点：用户/组 × 读/写）
            code, _, _ = http("POST", base + "/api/media/libs/%d/acl" % lib_id, token=token,
                              data={"readUsers": ["dave2"], "writeUsers": [],
                                    "readGroups": [], "writeGroups": []})
            check(code == 200, "授权用户访问外部图库")
            code, body, _ = http("GET", base + "/api/media?lib=%d" % lib_id, token=dave)
            check(code == 200 and any(m["name"] == "external.jpg"
                                      for m in json.loads(body)), "授权后可见图库内容")
            check(http("GET", base + "/api/media/file?path=" + urllib.parse.quote(ext_path),
                       token=dave, raw=True)[0] == 200, "授权后可读原图")
            # 自建相册（lib 0）对所有登录用户仍然可见
            code, _, _ = http("GET", base + "/api/media?lib=0", token=dave)
            check(code == 200, "自建相册对所有登录用户可见")
            # 图库路径掉线（未挂载）时，索引条目必须保留（不能当"文件已删除"）
            offline = external + ".offline"
            os.rename(external, offline)
            http("POST", base + "/api/media/scan", token=token, data={})
            time.sleep(2.0)
            code, body, _ = http("GET", base + "/api/media?lib=%d&limit=50" % lib_id, token=token)
            offline_kept = (code == 200
                            and any(m["name"] == "external.jpg" for m in json.loads(body)))
            check(offline_kept, "图库掉线后索引条目保留")
            os.rename(offline, external)

            # 只删索引，不动文件
            code, body, _ = http("DELETE", base + "/api/media/libs?id=%d" % lib_id, token=token)
            check(code == 200 and os.path.exists(ext_path), "删除图库只删索引、保留磁盘文件")
            check(http("GET", base + "/api/media?lib=%d" % lib_id, token=token)[0] == 403,
                  "图库删除后不再可访问")

        # ---- 网盘参与去重（公共空间）+ 回收站保留期 ----
        dup = os.urandom(2048)
        for name in ("pub_dup_a.bin", "pub_dup_b.bin"):
            http("PUT", base + "/api/files/upload?share=&path=" + name, data=dup, token=token,
                 headers={"Content-Type": "application/octet-stream"})
        code, _, _ = http("POST", base + "/api/media/dedup/scan", token=token, data={})
        check(code in (202, 409), "启动去重扫描（含网盘）")
        groups = []
        for _ in range(80):
            time.sleep(0.25)
            st = json.loads(http("GET", base + "/api/media/dedup", token=token)[1])
            if not st.get("running"):
                groups = st.get("groups", [])
                break
        pub_group = next((g for g in groups
                          if {"pub_dup_a.bin", "pub_dup_b.bin"}
                          <= {os.path.basename(p) for p in g["files"]}), None)
        check(pub_group is not None, "网盘（公共空间）的重复文件被检出")
        if pub_group:
            victim = next(p for p in pub_group["files"] if p.endswith("pub_dup_b.bin"))
            code, body, _ = http("POST", base + "/api/media/dedup/delete", token=token,
                                 data={"paths": [victim]})
            check(code == 200 and json.loads(body).get("removed") == 1, "删除网盘重复项")
            check(not os.path.exists(victim), "网盘重复项已移走")
            check(os.path.exists(os.path.join(files_root, ".users", "admin", ".linas-trash")),
                  "网盘删除进入所在根回收站（非硬删除）")

        # 回收站保留期：造一条很旧的条目，prune 后应被清掉
        old_dir = os.path.join(files_root, ".users", "admin", ".linas-trash",
                               "20200101-000000")
        os.makedirs(old_dir, exist_ok=True)
        with open(os.path.join(old_dir, "item"), "w") as fh:
            fh.write("old")
        code, body, _ = http("POST", base + "/api/trash/prune", token=token, data={})
        check(code == 200, "手动触发回收站保留期清理")
        check(not os.path.exists(old_dir), "过期回收站条目已删除")

        # ---- 影视库（扫描 / 剧集 / 海报 / 进度 / 播放 / 字幕）----
        code, body, _ = http("GET", base + "/api/videos/status", token=token)
        status = json.loads(body) if code == 200 else {}
        scanned = False
        for _ in range(60):
            time.sleep(0.3)
            status = json.loads(http("GET", base + "/api/videos/status", token=token)[1])
            if not status.get("scanning") and status.get("episodes", 0) >= 2:
                scanned = True
                break
        check(scanned and status.get("movies", 0) >= 1, "影视库扫描（电影 + 剧集）")

        # ---- 影视/音乐库多路径管理：列出 / 添加 / 恢复 ----
        roots0 = json.loads(http("GET", base + "/api/videos/roots", token=token)[1])
        check(videos in roots0.get("video", []) and audio_dir in roots0.get("audio", []),
              "库路径列出影视与音乐根目录")
        code, body, _ = http("GET", base + "/api/videos/paths?kind=video", token=token)
        video_paths = json.loads(body) if code == 200 else []
        check(any(p.get("path") == videos and p.get("count", 0) >= 1 for p in video_paths),
              "影视按路径分类统计")
        code, body, _ = http("GET", base + "/api/videos/paths?kind=audio", token=token)
        audio_paths = json.loads(body) if code == 200 else []
        check(any(p.get("path") == audio_dir for p in audio_paths),
              "音乐按路径分类统计")
        code, body, _ = http("GET", base + "/api/videos?kind=movie&limit=20&root=" +
                             urllib.parse.quote(videos), token=token)
        check(code == 200 and json.loads(body).get("items"),
              "按路径过滤影视列表")
        extra_video = os.path.join(work, "extra-videos")
        os.makedirs(extra_video, exist_ok=True)
        code, body, _ = http("POST", base + "/api/videos/roots", token=token,
                             data={"video": roots0.get("video", []) + [extra_video],
                                   "audio": roots0.get("audio", [])})
        check(code == 200, "添加影视库路径（HTTP %s）" % code)
        roots1 = json.loads(http("GET", base + "/api/videos/roots", token=token)[1])
        check(extra_video in roots1.get("video", []), "新增影视库路径已生效")
        code, _, _ = http("POST", base + "/api/videos/roots", token=token,
                          data={"video": roots0.get("video", []),
                                "audio": roots0.get("audio", [])})
        check(code == 200, "删除影视库路径（恢复原列表）")
        code, _, _ = http("POST", base + "/api/videos/roots", token=token,
                          data={"video": [os.path.join(work, "not-a-dir")],
                                "audio": roots0.get("audio", [])})
        check(code == 400, "拒绝不存在的库路径")

        items = json.loads(http("GET", base + "/api/videos?kind=movie&limit=20", token=token)[1])
        movie = next((m for m in items.get("items", []) if m["title"] == "Movie"), None)
        check(movie is not None and movie.get("year") == 2019, "电影识别（片名 + 年份）")
        series = json.loads(http("GET", base + "/api/videos/series", token=token)[1])
        show = next((s for s in series if s["name"] == "Show"), None)
        check(show is not None and show.get("episodeCount") == 2, "剧集识别（第N季/第N集）")
        episodes = []
        if show:
            detail = json.loads(http("GET", base + "/api/videos/series/"
                                     + urllib.parse.quote(show["key"]), token=token)[1])
            episodes = detail.get("episodes", [])
            check([e.get("episodeLabel") for e in episodes][:2] == ["S01E01", "S01E02"],
                  "集号归一化为 SxxExx")
            check(detail.get("nextEpisodeId") == episodes[0].get("id"),
                  "剧集详情返回下一集")
        facets = json.loads(http("GET", base + "/api/videos/facets?kind=movie",
                                 token=token)[1])
        check(isinstance(facets.get("genres"), list)
              and 2019 in (facets.get("years") or []),
              "影视筛选分面（类型/年份）")
        if episodes:
            wid = episodes[0]["id"]
            check(http("POST", base + "/api/videos/watchlist", token=token,
                       data={"id": wid, "add": 1})[0] == 200, "加入片单")
            wl = json.loads(http("GET", base + "/api/videos/watchlist",
                                 token=token)[1])
            check(any(x.get("id") == wid for x in wl), "片单列表包含条目")
            check(http("POST", base + "/api/videos/watchlist", token=token,
                       data={"id": wid, "add": 0})[0] == 200, "移出片单")
            if show:
                skey = show["key"]
                check(http("POST", base + "/api/videos/watchlist", token=token,
                           data={"seriesKey": skey, "add": 1})[0] == 200,
                      "加入剧集片单")
                sw = json.loads(http("GET", base + "/api/videos/watchlist?kind=series",
                                     token=token)[1])
                check(any(x.get("key") == skey for x in sw), "剧集片单包含该剧")
                check(http("POST", base + "/api/videos/watchlist", token=token,
                           data={"seriesKey": skey, "add": 0})[0] == 200,
                      "移出剧集片单")

        if episodes:
            first = episodes[0]
            # 字幕：SRT 应被转成 WebVTT
            item_detail = json.loads(http("GET", base + "/api/videos/item?id=%d" % first["id"],
                                          token=token)[1])
            sub = next((s for s in (item_detail.get("subtitles") or [])), None)
            check(sub is not None and sub.get("webPlayable"), "字幕被识别")
            if sub:
                code, body, _ = http("GET", base + sub["url"], token=token)
                check(code == 200 and body.startswith("WEBVTT"), "SRT→WebVTT 转换")
            # 海报（抽帧生成，可能需要几秒）
            poster_ok = False
            for _ in range(40):
                code, body, hdr = http("GET", base + "/api/videos/poster?id=%d" % first["id"],
                                       token=token, raw=True)
                if code == 200 and body[:8] == b"\x89PNG\r\n\x1a\n":
                    poster_ok = True
                    break
                time.sleep(0.3)
            check(poster_ok, "封面自动抽帧生成")
            # 播放 Range
            code, body, hdr = http("GET", base + "/api/videos/stream?id=%d" % first["id"],
                                   token=token, raw=True,
                                   headers={"Range": "bytes=0-1"})
            check(code == 206 and body, "影视播放 Range -> 206")
            # 在线转码（无 ffmpeg/x264 的构建返回 501，跳过）
            code, body, hdr = http("GET", base + "/api/videos/transcode?id=%d"
                                   "&maxHeight=240&vBitrate=400" % first["id"],
                                   token=token, raw=True, timeout=60)
            if code == 501:
                log("跳过在线转码（构建未包含 ffmpeg/x264）")
            else:
                check(code == 200 and hdr.get("Content-Type") == "video/mp4",
                      "在线转码返回 video/mp4")
                check(b"ftyp" in body[:32], "转码输出是 fMP4（ftyp 头）")
                check(len(body) > 5000, "转码输出有实际数据（%d 字节）" % len(body))

        # ---- 在线刮削（本地 mock provider，真实 TMDB 响应格式）----
        if movie is not None and mock is not None:
            code, body, _ = http("POST", base + "/api/videos/scrape", token=token,
                                 data={"missingOnly": False, "limit": 5})
            check(code == 202, "提交刮削任务")
            scraped = None
            for _ in range(80):
                time.sleep(0.3)
                detail = json.loads(http("GET", base + "/api/videos/item?id=%d" % movie["id"],
                                         token=token)[1])
                if detail.get("plot"):
                    scraped = detail
                    break
            if scraped is None:
                st = json.loads(http("GET", base + "/api/videos/scrape/status", token=token)[1])
                log("刮削调试: status=%s mock命中=%s" % (st, mock.hits[:6]))
            check(scraped is not None, "刮削写回简介")
            if scraped:
                check(scraped.get("plot") == "这是 mock 返回的简介",
                      "刮削简介内容正确（%s）" % scraped.get("plot"))
                check("剧情" in (scraped.get("genres") or ""),
                      "刮削题材正确（%s）" % scraped.get("genres"))
                check(abs(float(scraped.get("rating") or 0) - 8.2) < 0.01,
                      "刮削评分正确（%s）" % scraped.get("rating"))
                check(scraped.get("hasPoster"), "刮削海报已下载")
            check(any("api_key=test-key" in h for h in mock.hits),
                  "刮削请求带上了 API Key")
            if proxy is not None:
                check(any(h.startswith("http://127.0.0.1:%d/3/" % mock.port)
                          for h in proxy.hits), "刮削请求经 HTTP 代理（绝对 URI）")
                expected_auth = "Basic " + base64.b64encode(b"user:pass").decode()
                check(any(a == expected_auth for a in proxy.auth),
                      "代理请求带 Basic 认证")

        # ---- 手动匹配：搜索候选 + 应用选中条目 ----
        if movie is not None and mock is not None:
            code, body, _ = http("GET", base + "/api/videos/scrape/search?id=%d&q=Mock"
                                 % movie["id"], token=token)
            cands = json.loads(body) if code == 200 else []
            check(code == 200 and any(c.get("id") == 424242 for c in cands),
                  "手动搜索电影候选")
            code, body, _ = http("POST", base + "/api/videos/scrape/apply", token=token,
                                 data={"id": movie["id"], "tmdbId": 424242})
            check(code == 200 and json.loads(body).get("updated") == 1,
                  "手动应用电影元数据")
            detail = json.loads(http("GET", base + "/api/videos/item?id=%d" % movie["id"],
                                     token=token)[1])
            check(detail.get("title") == "Mock 电影", "手动应用后片名更新")
            check(detail.get("plot") == "这是 mock 返回的简介", "手动应用后简介更新")
        if show is not None and episodes and mock is not None:
            ep_id = episodes[0]["id"]
            code, body, _ = http("GET", base + "/api/videos/scrape/search?id=%d&q=Mock"
                                 % ep_id, token=token)
            cands = json.loads(body) if code == 200 else []
            check(code == 200 and any(c.get("id") == 434343 for c in cands),
                  "剧集手动搜索候选")
            code, body, _ = http("POST", base + "/api/videos/scrape/apply", token=token,
                                 data={"id": ep_id, "tmdbId": 434343})
            check(code == 200 and json.loads(body).get("updated", 0) >= len(episodes),
                  "手动应用剧集元数据（整剧）")
            detail = json.loads(http("GET", base + "/api/videos/series/"
                                     + show["key"], token=token)[1])
            check(detail.get("plot") == "这是 mock 返回的剧集简介", "整剧简介更新")

        # ---- 在线转码（真实 libx264 编码 + fMP4 结构校验）----
        if movie is not None:
            code, tdata, _ = http("GET",
                                   base + "/api/videos/transcode?id=%d&maxHeight=40" % movie["id"],
                                   token=token, raw=True, timeout=120)
            check(code == 200 and len(tdata) > 2000,
                  "转码返回 fMP4 数据（%d 字节）" % len(tdata))
            if code == 200 and len(tdata) > 2000:
                boxes = [t for t, _, _ in mp4_top_boxes(tdata)]
                check("ftyp" in boxes, "fMP4 含 ftyp")
                check("moov" in boxes, "fMP4 含 moov（初始化段）")
                check("moof" in boxes, "fMP4 含 moof（分片）")
                w, h = mp4_track_size(tdata)
                check(w == 150 and h == 40,
                      "转码按 maxHeight 缩放（%dx%d，源 300x80）" % (w, h))


            # 进度 / 继续观看
            http("POST", base + "/api/videos/progress", token=token,
                 data={"id": first["id"], "positionMs": 600000, "durationMs": 6000000})
            cont = json.loads(http("GET", base + "/api/videos/continue", token=token)[1])
            check(any(c["id"] == first["id"] for c in cont), "写入进度后进入「继续观看」")
            http("POST", base + "/api/videos/progress", token=token,
                 data={"id": first["id"], "positionMs": 6000000, "durationMs": 6000000,
                       "watched": True})
            cont = json.loads(http("GET", base + "/api/videos/continue", token=token)[1])
            check(not any(c["id"] == first["id"] for c in cont), "标记看完后移出「继续观看」")
            # 最近播放：看完的也算
            played = json.loads(http("GET", base + "/api/videos/played?limit=20", token=token)[1])
            check(any(p_["id"] == first["id"] for p_ in played), "最近播放包含已看完的条目")
            # 剧集联播：详情里给出下一集
            if len(episodes) > 1:
                detail1 = json.loads(http("GET", base + "/api/videos/item?id=%d"
                                          % episodes[0]["id"], token=token)[1])
                check(detail1.get("nextEpisodeId") == episodes[1]["id"],
                      "详情返回下一集（剧集联播）")
                last = json.loads(http("GET", base + "/api/videos/item?id=%d"
                                       % episodes[-1]["id"], token=token)[1])
                check("nextEpisodeId" not in last, "最后一集没有下一集")

        # ---- 音乐库（Artist/Album/NN - Title，播放与进度复用影视库）----
        code, body, _ = http("GET", base + "/api/videos/status", token=token)
        for _ in range(80):
            time.sleep(0.3)
            status = json.loads(http("GET", base + "/api/videos/status", token=token)[1])
            if not status.get("scanning"):
                break
        # ---- 设置页：端口集中展示（只读校验 + 非法值被拒）----
        settings = json.loads(http("GET", base + "/api/settings", token=token)[1])
        ports = settings.get("ports") or {}
        check(ports.get("webPort") == web_port, "设置返回 Web 服务端口")
        check(all(k in ports for k in ("ftpPort", "smbPort", "rdeskPort",
                                       "rdeskRelayPort", "rdeskApiPort", "btPort",
                                       "dbPort", "smtpPort", "wsdPort", "nbnsPort",
                                       "discoverMetaPort")),
              "设置集中返回共享/远程桌面/其它端口")
        check("discover" in ports, "设置返回局域网发现开关")
        code, _, _ = http("POST", base + "/api/settings", token=token,
                          data={"webPort": 70000})
        check(code == 400, "非法 Web 端口被拒（HTTP %s）" % code)
        # 远程桌面固定再占用 信令-1 / 信令+2 / 中继+2，这些派生端口不能与其它监听重叠
        code, _, _ = http("POST", base + "/api/settings", token=token,
                          data={"rdeskPort": 1})
        check(code == 400, "信令端口过小被拒（派生 NAT 端口非法）")
        code, _, _ = http("POST", base + "/api/settings", token=token,
                          data={"rdeskApiPort": int(ports.get("rdeskPort", 21116)) + 2})
        check(code == 400, "远程桌面端口与派生 WS 端口重叠被拒")
        r = json.loads(http("POST", base + "/api/settings", token=token,
                            data={"discover": 1})[1])
        check(any("share" in a for a in (r.get("applied") or [])),
              "开启局域网发现写入共享配置")

        albums = json.loads(http("GET", base + "/api/videos/albums?by=album", token=token)[1])
        album = next((a for a in albums if a["name"] == "Test Album"), None)
        check(album is not None and album.get("trackCount") == 2,
              "音乐库识别专辑（Artist/Album 目录结构）")
        artists = json.loads(http("GET", base + "/api/videos/albums?by=artist", token=token)[1])
        check(any(a["name"] == "Test Artist" for a in artists), "音乐库识别歌手")
        tracks = json.loads(http("GET", base + "/api/videos?kind=audio&limit=20"
                                 "&album=Test%20Album", token=token)[1]).get("items", [])
        check(len(tracks) == 2, "按专辑列出曲目")
        # 前端用 URLSearchParams 编码，空格会变成 '+'：后端必须按表单编码解码，
        # 否则含空格的专辑/歌手名永远匹配不到（点了分组进去是空的）
        tracks_plus = json.loads(http("GET", base + "/api/videos?kind=audio&limit=20"
                                      "&album=Test+Album", token=token)[1]).get("items", [])
        check(len(tracks_plus) == 2, "查询串 '+' 编码空格时按专辑列出曲目")
        if tracks:
            first_track = tracks[0]
            check(first_track.get("title") == "First Song", "曲目名去掉前导序号")
            check(first_track.get("trackNo") == 1, "曲目号解析")
            code, body, hdr = http("GET", base + "/api/videos/stream?kind=audio&id=%d"
                                   % first_track["id"],
                                   token=token, raw=True, headers={"Range": "bytes=0-3"})
            check(code == 206 and body, "音频播放 Range -> 206")
            http("POST", base + "/api/videos/progress", token=token,
                 data={"id": first_track["id"], "kind": "audio",
                       "positionMs": 8000, "durationMs": 60000})
            cont = json.loads(http("GET", base + "/api/videos/continue?kind=audio",
                                   token=token)[1])
            check(any(c["id"] == first_track["id"] for c in cont), "音乐进度进入继续收听")

        # ---- 备份：源与目标互相包含必须被拒（否则镜像清理会删源）----
        code, _, _ = http("POST", base + "/api/backup/tasks", token=token,
                          data={"name": "e2e_bk_nested", "source": media,
                                "target": os.path.join(media, "sub"), "interval": 0,
                                "enabled": True})
        check(code == 400, "备份目标在源内被拒（HTTP %s）" % code)
        code, _, _ = http("POST", base + "/api/backup/tasks", token=token,
                          data={"name": "e2e_bk_nested2", "source": os.path.join(media, "sub"),
                                "target": media, "interval": 0, "enabled": True})
        check(code == 400, "备份源在目标内被拒（HTTP %s）" % code)

        # ---- 备份：浏览 / 下载 / 恢复 ----
        code, body, _ = http("POST", base + "/api/backup/tasks", token=token,
                             data={"name": "e2e_bk", "source": media,
                                   "target": os.path.join(work, "backup"),
                                   "interval": 0, "verify": True, "enabled": True})
        check(code == 201, "创建备份任务")
        http("POST", base + "/api/backup/run", token=token, data={"name": "e2e_bk"})
        backed_up = False
        for _ in range(60):
            time.sleep(0.2)
            tasks = json.loads(http("GET", base + "/api/backup/tasks", token=token)[1])
            task = next((t for t in tasks if t["name"] == "e2e_bk"), {})
            if task.get("lastRun") and not task.get("running"):
                backed_up = task.get("copied", 0) > 0
                break
        check(backed_up, "备份执行完成（有复制）")
        check(task.get("verified", 0) == task.get("copied", 0) and task.get("verified", 0) > 0,
              "复制时同步算摘要并回读目标校验（verify）")
        # 清单里应记录内容摘要（40 位十六进制），供后续 compareContent/增量校验使用
        index_path = os.path.join(work, "backup", ".linas-backup-index")
        index_text = open(index_path, encoding="utf-8").read() if os.path.exists(index_path) else ""
        check(any(len(f.split("\t")[2]) == 40 for f in index_text.splitlines() if len(f.split("\t")) >= 4),
              "备份清单记录文件摘要")
        block_path = os.path.join(work, "backup", ".linas-backup-blocks")
        block_text = open(block_path, encoding="utf-8").read() if os.path.exists(block_path) else ""
        check(block_text.startswith("#linas-backup-blocks\t1\t") and "docs/readme.txt" in block_text,
              "备份生成块级校验清单")
        code, body, _ = http("GET", base + "/api/backup/browse?task=e2e_bk", token=token)
        entries = json.loads(body).get("entries", [])
        check(code == 200 and any(e["name"] == "docs" for e in entries), "浏览备份根目录")
        check(not any(e["name"].startswith(".linas-backup-") for e in entries),
              "浏览结果不含内部清单")
        code, body, _ = http("GET", base + "/api/backup/download?task=e2e_bk&path=docs/readme.txt",
                             token=token, raw=True)
        check(code == 200 and body == b"hello\n", "从备份下载文件")
        restore_dir = os.path.join(work, "restored")
        code, _, _ = http("POST", base + "/api/backup/restore", token=token,
                          data={"task": "e2e_bk", "paths": [""], "target": restore_dir})
        check(code == 202, "提交恢复任务")
        restored = False
        for _ in range(50):
            time.sleep(0.2)
            if os.path.exists(os.path.join(restore_dir, "docs", "readme.txt")):
                restored = True
                break
        check(restored, "恢复文件已落盘")
        check(os.path.exists(os.path.join(restore_dir, "docs", "readme.txt"))
              and open(os.path.join(restore_dir, "docs", "readme.txt")).read() == "hello\n",
              "恢复内容一致")

        # ---- 完整校验：只读目标，比对清单 SHA-1（不访问源目录）----
        def wait_verify(name, timeout_s=60):
            """等待一次完整校验结束，返回最终状态"""
            deadline = time.time() + timeout_s
            while time.time() < deadline:
                time.sleep(0.2)
                _, body, _ = http("GET", base + "/api/backup/verify?name=" + name, token=token)
                vr = json.loads(body)
                if vr.get("found") and not vr.get("running"):
                    return vr
            return {}

        code, _, _ = http("POST", base + "/api/backup/verify", token=token,
                          data={"name": "e2e_bk"})
        check(code == 202, "启动完整校验")
        vr = wait_verify("e2e_bk")
        check(vr.get("okAll") is True, "完整校验通过（%s）" % vr.get("error", ""))
        check(vr.get("checked", 0) == vr.get("total", 0) and vr.get("ok", 0) > 0,
              "完整校验逐项核对清单")
        check(vr.get("bytes", 0) > 0, "完整校验读取了目标字节")
        check(vr.get("extra", 0) == 0, "干净备份没有清单外文件")
        check(vr.get("badBlocks", 0) == 0 and vr.get("blockChecked", 0) > 0
              and vr.get("blockSize", 0) > 0, "干净备份完成块级校验")

        # 同尺寸改写目标文件 → 位翻转；再放一个清单外文件 → extra（只提示，不算失败）
        readme = os.path.join(work, "backup", "docs", "readme.txt")
        with open(readme, "r+b") as fh:
            fh.seek(0)
            fh.write(b"HELLO\n")
        with open(os.path.join(work, "backup", "stray.txt"), "w") as fh:
            fh.write("stray\n")
        code, _, _ = http("POST", base + "/api/backup/verify", token=token,
                          data={"name": "e2e_bk"})
        check(code == 202, "再次启动完整校验")
        vr = wait_verify("e2e_bk")
        check(vr.get("mismatch", 0) == 1, "完整校验发现位翻转（mismatch=%s）" % vr.get("mismatch"))
        check(vr.get("extra", 0) >= 1, "完整校验报告清单外文件（extra=%s）" % vr.get("extra"))
        check(vr.get("okAll") is False, "摘要不一致时 okAll=false")
        check(any(p.startswith("mismatch\tdocs/readme.txt") for p in vr.get("problems", [])),
              "校验问题列表定位到具体文件")
        check(vr.get("badBlocks", 0) >= 1, "块级校验定位坏块（badBlocks=%s）" % vr.get("badBlocks"))
        check(any(p.startswith("block\tdocs/readme.txt\t0\t") for p in vr.get("problems", [])),
              "坏块问题包含偏移与长度")
        code, body, _ = http("GET", base + "/api/backup/verify/history?task=e2e_bk&limit=5",
                             token=token)
        hist = json.loads(body)
        check(code == 200 and len(hist) >= 2 and any(h.get("okAll") is False for h in hist),
              "完整校验历史入库")
        # 还原目标，避免影响后续用例
        with open(readme, "r+b") as fh:
            fh.seek(0)
            fh.write(b"hello\n")
        os.remove(os.path.join(work, "backup", "stray.txt"))

        # ---- 多目标备份：一个任务写入两个目标（异地容灾）----
        mt1 = os.path.join(work, "mt-a")
        mt2 = os.path.join(work, "mt-b")
        code, _, _ = http("POST", base + "/api/backup/tasks", token=token,
                          data={"name": "e2e_bk_mt", "source": media,
                                "target": mt1 + "," + mt2, "interval": 0,
                                "mirror": True, "enabled": True})
        check(code == 201, "创建多目标备份任务")
        http("POST", base + "/api/backup/run", token=token, data={"name": "e2e_bk_mt"})
        mt_done = False
        for _ in range(60):
            time.sleep(0.2)
            tasks = json.loads(http("GET", base + "/api/backup/tasks", token=token)[1])
            task = next((t for t in tasks if t["name"] == "e2e_bk_mt"), {})
            if task.get("lastRun") and not task.get("running"):
                mt_done = True
                break
        check(mt_done and os.path.exists(os.path.join(mt1, "docs", "readme.txt"))
              and os.path.exists(os.path.join(mt2, "docs", "readme.txt")),
              "多目标任务写入两个目标")
        check(os.path.exists(os.path.join(mt1, ".linas-backup-index"))
              and os.path.exists(os.path.join(mt2, ".linas-backup-index")),
              "每个目标各自维护差异清单")
        # 浏览第二个目标（targetIndex），越界序号拒绝
        code, body, _ = http("GET", base + "/api/backup/browse?task=e2e_bk_mt&targetIndex=1",
                             token=token)
        data = json.loads(body)
        check(code == 200 and data.get("targetIndex") == 1
              and any(e["name"] == "docs" for e in data.get("entries", [])),
              "可浏览第二个目标")
        code, _, _ = http("GET", base + "/api/backup/browse?task=e2e_bk_mt&targetIndex=9",
                          token=token)
        check(code == 404, "浏览越界目标序号返回 404")
        # 从第二个目标恢复
        restore_mt = os.path.join(work, "mt-restored")
        code, _, _ = http("POST", base + "/api/backup/restore", token=token,
                          data={"task": "e2e_bk_mt", "paths": [""],
                                "target": restore_mt, "targetIndex": 1})
        check(code == 202, "从第二个目标提交恢复")
        mt_restored = False
        for _ in range(50):
            time.sleep(0.2)
            if os.path.exists(os.path.join(restore_mt, "docs", "readme.txt")):
                mt_restored = True
                break
        check(mt_restored, "多目标恢复文件已落盘")
        # 镜像清理对每个目标都生效
        for base_dir in (mt1, mt2):
            with open(os.path.join(base_dir, "stale.txt"), "w") as fh:
                fh.write("stale\n")
        http("POST", base + "/api/backup/run", token=token, data={"name": "e2e_bk_mt"})
        mt_cleaned = False
        for _ in range(60):
            time.sleep(0.2)
            if (not os.path.exists(os.path.join(mt1, "stale.txt"))
                    and not os.path.exists(os.path.join(mt2, "stale.txt"))):
                mt_cleaned = True
                break
        check(mt_cleaned, "镜像清理同时作用于两个目标")
        # 多目标完整校验：第二个目标的一处位翻转 → mismatch，问题带目标序号
        with open(os.path.join(mt2, "docs", "readme.txt"), "r+b") as fh:
            fh.seek(0)
            fh.write(b"HELLO\n")
        code, _, _ = http("POST", base + "/api/backup/verify", token=token,
                          data={"name": "e2e_bk_mt"})
        check(code == 202, "启动多目标完整校验")
        vr = wait_verify("e2e_bk_mt")
        check(vr.get("mismatch", 0) == 1 and vr.get("ok", 0) >= 1,
              "多目标校验覆盖两个目标并定位位翻转")
        check(any(p.startswith("mismatch\t[目标 2]") for p in vr.get("problems", [])),
              "校验问题列表标注目标序号")
        check(vr.get("badBlocks", 0) >= 1
              and any(p.startswith("block\t[目标 2]") for p in vr.get("problems", [])),
              "多目标校验定位第二个目标的坏块")

        # ---- 备份：镜像 / 版本化 / 校验和 / 失败重试 ----
        def run_backup(name, timeout_s=40):
            """触发一次备份并等待其结束，返回该任务的状态"""
            http("POST", base + "/api/backup/run", token=token, data={"name": name})
            deadline = time.time() + timeout_s
            while time.time() < deadline:
                time.sleep(0.2)
                tasks = json.loads(http("GET", base + "/api/backup/tasks", token=token)[1])
                task = next((t for t in tasks if t["name"] == name), {})
                if task.get("lastRun") and not task.get("running"):
                    return task
            return {}

        # 镜像模式：源里删掉的文件，目标也要跟着删
        mirror_src = os.path.join(work, "mirror_src")
        os.makedirs(mirror_src, exist_ok=True)
        open(os.path.join(mirror_src, "keep.txt"), "w").write("keep\n")
        open(os.path.join(mirror_src, "gone.txt"), "w").write("gone\n")
        mirror_dst = os.path.join(work, "mirror_dst")
        code, _, _ = http("POST", base + "/api/backup/tasks", token=token,
                          data={"name": "e2e_bk_mirror", "source": mirror_src,
                                "target": mirror_dst, "interval": 0, "mirror": True,
                                "enabled": True})
        check(code == 201, "创建镜像备份任务")
        task = run_backup("e2e_bk_mirror")
        check(os.path.exists(os.path.join(mirror_dst, "gone.txt")), "镜像首次复制成功")
        os.remove(os.path.join(mirror_src, "gone.txt"))
        task = run_backup("e2e_bk_mirror")
        check(task.get("deleted", 0) >= 1, "镜像清理计数（%s）" % task.get("deleted"))
        check(not os.path.exists(os.path.join(mirror_dst, "gone.txt")),
              "镜像删除了源中已不存在的文件")
        check(os.path.exists(os.path.join(mirror_dst, "keep.txt")), "镜像保留仍存在的文件")

        # 版本化快照：keepCount 轮转
        snap_src = os.path.join(work, "snap_src")
        os.makedirs(snap_src, exist_ok=True)
        open(os.path.join(snap_src, "a.txt"), "w").write("v1\n")
        snap_dst = os.path.join(work, "snap_dst")
        code, _, _ = http("POST", base + "/api/backup/tasks", token=token,
                          data={"name": "e2e_bk_snap", "source": snap_src,
                                "target": snap_dst, "interval": 0, "snapshot": True,
                                "keepCount": 2, "enabled": True})
        check(code == 201, "创建版本化备份任务")
        for _ in range(3):
            run_backup("e2e_bk_snap")
        versions = [d for d in os.listdir(snap_dst) if os.path.isdir(os.path.join(snap_dst, d))]
        check(len(versions) == 2, "版本化按 keepCount 轮转（剩 %d 个）" % len(versions))
        code, body, _ = http("GET", base + "/api/backup/browse?task=e2e_bk_snap", token=token)
        check(code == 200 and len(json.loads(body).get("versions", [])) == 2,
              "备份浏览列出 2 个版本")
        # 版本化任务每次都是完整副本，没有差异清单 → 拒绝完整校验
        code, body, _ = http("POST", base + "/api/backup/verify", token=token,
                             data={"name": "e2e_bk_snap"})
        check(code == 400 and "版本化" in json.loads(body).get("error", ""),
              "版本化任务不支持完整校验")

        # SHA-1 校验
        verify_src = os.path.join(work, "verify_src")
        os.makedirs(verify_src, exist_ok=True)
        open(os.path.join(verify_src, "v.txt"), "w").write("verify\n")
        code, _, _ = http("POST", base + "/api/backup/tasks", token=token,
                          data={"name": "e2e_bk_verify", "source": verify_src,
                                "target": os.path.join(work, "verify_dst"), "interval": 0,
                                "verify": True, "enabled": True})
        check(code == 201, "创建带校验的备份任务")
        task = run_backup("e2e_bk_verify")
        check(task.get("verified", 0) >= 1, "备份做了 SHA-1 校验（%s 个）" % task.get("verified"))

        # 失败任务：记录错误原因
        bad_target = os.path.join(work, "not_a_dir")
        open(bad_target, "w").write("x")          # 目标是普通文件 → 无法写入
        code, _, _ = http("POST", base + "/api/backup/tasks", token=token,
                          data={"name": "e2e_bk_fail", "source": verify_src,
                                "target": bad_target, "interval": 0, "enabled": True})
        check(code == 201, "创建注定失败的备份任务")
        task = run_backup("e2e_bk_fail")
        check(bool(task.get("error")), "失败任务记录错误原因（%s）" % task.get("error"))
        hist = json.loads(http("GET", base + "/api/backup/history?task=e2e_bk_fail",
                               token=token)[1])
        check(any(h.get("task") == "e2e_bk_fail" and not h.get("ok") for h in hist),
              "失败写入执行历史")

        # ---- 备份取消：实时进度 + 协作式取消（半成品不落盘）----
        cancel_src = os.path.join(work, "cancel_src")
        os.makedirs(cancel_src, exist_ok=True)
        chunk = b"x" * (256 * 1024)
        for i in range(16):
            with open(os.path.join(cancel_src, "f%02d.bin" % i), "wb") as f:
                f.write(chunk)
        cancel_dst = os.path.join(work, "cancel_dst")
        code, _, _ = http("POST", base + "/api/backup/tasks", token=token,
                          data={"name": "e2e_bk_cancel", "source": cancel_src,
                                "target": cancel_dst, "interval": 0,
                                "maxBytesPerSec": 1024 * 1024, "enabled": True})
        check(code == 201, "创建慢速备份任务")
        code, _, _ = http("POST", base + "/api/backup/run", token=token,
                          data={"name": "e2e_bk_cancel"})
        check(code == 202, "启动慢速备份任务")
        saw_progress = False
        for _ in range(30):
            time.sleep(0.1)
            tasks = json.loads(http("GET", base + "/api/backup/tasks", token=token)[1])
            task = next((t for t in tasks if t["name"] == "e2e_bk_cancel"), {})
            if task.get("running") and task.get("runFiles", 0) >= 2:
                saw_progress = True
                break
        check(saw_progress, "备份运行中返回实时进度")
        code, _, _ = http("POST", base + "/api/backup/cancel", token=token,
                          data={"name": "e2e_bk_cancel"})
        check(code == 202, "请求取消备份任务")
        stopped = False
        for _ in range(50):
            time.sleep(0.1)
            tasks = json.loads(http("GET", base + "/api/backup/tasks", token=token)[1])
            task = next((t for t in tasks if t["name"] == "e2e_bk_cancel"), {})
            if not task.get("running"):
                stopped = True
                break
        check(stopped, "取消后任务停止运行")
        hist = json.loads(http("GET", base + "/api/backup/history?task=e2e_bk_cancel",
                               token=token)[1])
        check(any(not h.get("ok") and "已取消" in (h.get("error") or "") for h in hist),
              "取消写入历史（已取消）")
        leftovers, partial = [], []
        for root, _, files in os.walk(cancel_dst):
            for name in files:
                path = os.path.join(root, name)
                if ".linas-tmp" in name:
                    leftovers.append(path)
                elif name.startswith(".linas-backup-"):
                    continue
                elif os.path.getsize(path) != len(chunk):
                    partial.append(path)
        check(not leftovers, "取消后没有残留临时文件")
        check(not partial, "取消后半成品不落盘")
        index_path = os.path.join(cancel_dst, ".linas-backup-index")
        saved = 0
        if os.path.exists(index_path):
            with open(index_path, encoding="utf-8") as f:
                saved = len([ln for ln in f if "\t" in ln])
        check(saved >= 2, "取消后保留已完成文件的增量清单（%d 条）" % saved)
        code, _, _ = http("POST", base + "/api/backup/cancel", token=token,
                          data={"name": "e2e_bk_cancel"})
        check(code == 409, "未运行的任务取消返回 409")

        # ---- 系统状态导出 / 恢复（数据库 + 配置）----
        sys_dir = os.path.join(work, "sysbackup")
        code, body, _ = http("POST", base + "/api/backup/system/export", token=token,
                             data={"target": sys_dir})
        exported = json.loads(body).get("dir", "") if code == 200 else ""
        check(code == 200 and os.path.isdir(exported), "导出系统状态到目录")
        if exported:
            # 数据库快照：sqlite → linas.db（在线备份 API）；MySQL → linas.sql（mysqldump）
            db_artifacts = [a for a in ("linas.db", "linas.sql")
                            if os.path.exists(os.path.join(exported, a))]
            check(bool(db_artifacts), "导出包含数据库快照")
            check(any(os.path.getsize(os.path.join(exported, a)) > 0
                      for a in db_artifacts), "数据库快照非空")
            check(os.path.exists(os.path.join(exported, "linas.conf")),
                  "导出包含配置文件")
            conf_text = open(os.path.join(exported, "linas.conf"), encoding="utf-8",
                             errors="replace").read()
            check("[Database]" in conf_text, "导出的配置含 [Database] 段")
            check(os.path.exists(os.path.join(exported, "manifest.json")),
                  "导出包含清单")
            # 恢复：写入待恢复标记（下次启动应用）
            code, body, _ = http("POST", base + "/api/backup/system/import", token=token,
                                 data={"dir": exported})
            check(code == 200, "准备恢复系统状态")
            marker = os.path.join(os.path.dirname(conf_path), ".linas-restore-pending")
            check(os.path.exists(marker), "已写入待恢复标记（下次启动生效）")
            if os.path.exists(marker):
                os.remove(marker)             # 清理，避免影响后续运行
            code, _, _ = http("POST", base + "/api/backup/system/import", token=token,
                              data={"dir": os.path.join(work, "not-exist")})
            check(code == 400, "恢复不存在的目录被拒")

        # ---- ZIP 打包下载 ----
        code, body, hdr = http("GET", base + "/api/files/zip?share=public&path=", token=token,
                               raw=True)
        check(code == 200 and hdr.get("Content-Type") == "application/zip", "ZIP 打包下载")
        import io as _io
        import zipfile as _zip
        archive = _zip.ZipFile(_io.BytesIO(body))
        check(archive.testzip() is None, "ZIP 完整性校验")
        check(archive.read("docs/readme.txt") == b"hello\n", "ZIP 内容与原文件一致")
        check(all(".linas-trash" not in n for n in archive.namelist()), "ZIP 不含回收站")

        # ---- 版本化备份轮转（keepCount=2，跑 3 次应只留 2 个版本）----
        snap_target = os.path.join(work, "snapshots")
        code, _, _ = http("POST", base + "/api/backup/tasks", token=token,
                          data={"name": "e2e_snap", "source": media, "target": snap_target,
                                "interval": 0, "snapshot": True, "keepCount": 2,
                                "enabled": True})
        check(code == 201, "创建版本化备份任务")
        for attempt in range(3):
            http("POST", base + "/api/backup/run", token=token, data={"name": "e2e_snap"})
            for _ in range(60):
                time.sleep(0.2)
                task = next((t for t in json.loads(
                    http("GET", base + "/api/backup/tasks", token=token)[1])
                    if t["name"] == "e2e_snap"), {})
                if task.get("lastRun") and not task.get("running"):
                    break
            time.sleep(1.1)                     # 版本目录按秒命名，确保下一次是新的时间戳
        versions = sorted(d for d in os.listdir(snap_target)
                          if os.path.isdir(os.path.join(snap_target, d)))
        check(len(versions) == 2, "轮转后仅保留 keepCount=2 个版本（实际 %d）" % len(versions))
        if versions:
            newest = os.path.join(snap_target, versions[-1])
            check(os.path.isdir(os.path.join(newest, "docs")), "最新版本内容完整")

        # ---- 分享链接 ----
        code, body, _ = http("POST", base + "/api/share-links", token=token,
                             data={"share": "public", "path": "docs/readme.txt"})
        check(code == 201, "创建分享链接")
        url = json.loads(body)["url"]
        code, body, _ = http("GET", base + url)
        check(code == 200 and "readme.txt" in body, "匿名访问分享页")
        code, body, _ = http("GET", base + url + "/download", raw=True)
        check(code == 200 and body == b"hello\n", "匿名下载分享文件")

        # ---- 自助改密 ----
        new_password = "Admin67890"
        check(http("POST", base + "/api/password", token=token,
                   data={"oldPassword": current_password, "newPassword": new_password})[0] == 200,
              "自助改密")
        check(http("POST", base + "/api/login",
                   {"username": "admin", "password": new_password})[0] == 200, "新密码登录")
        current_password = new_password

        # ---- 会话管理 / API Token / 2FA ----
        code, body, _ = http("GET", base + "/api/sessions", token=token)
        sessions = json.loads(body)
        check(code == 200 and any(x["current"] for x in sessions), "会话列表含当前会话")
        check(all(not x["id" ] == "" for x in sessions), "会话 id 为不透明标识")

        code, body, _ = http("POST", base + "/api/api-tokens", token=token,
                             data={"name": "e2e-ro", "scope": "read", "expiresSec": 600})
        check(code == 201, "创建只读 API Token")
        ro_token = json.loads(body).get("token", "")
        check(bool(ro_token), "创建时返回完整令牌")
        code, _, _ = http("GET", base + "/api/media?limit=1", token=ro_token)
        check(code == 200, "只读 Token 允许 GET")
        code, _, _ = http("POST", base + "/api/settings", token=ro_token, data={})
        check(code == 403, "只读 Token 拒绝写操作（403）")
        listed = json.loads(http("GET", base + "/api/api-tokens", token=token)[1])
        check(all("token" not in item for item in listed), "列表不返回完整令牌")
        tid = next(x["id"] for x in listed if x["name"] == "e2e-ro")
        http("DELETE", base + "/api/api-tokens?id=%d" % tid, token=token)
        check(http("GET", base + "/api/media", token=ro_token)[0] == 401,
              "撤销后 Token 立即失效")

        st = json.loads(http("POST", base + "/api/2fa/status", token=token, data={})[1])
        if not st.get("enabled"):
            setup = json.loads(http("POST", base + "/api/2fa/setup", token=token, data={})[1])
            secret = setup["secret"]
            check(bool(secret) and setup["otpauth"].startswith("otpauth://totp/"),
                  "2FA 生成密钥与 otpauth 链接")
            import base64 as b64
            import hmac as hm
            import hashlib as hl
            import struct as stt

            def totp(sec):
                key = b64.b32decode(sec + "=" * ((8 - len(sec) % 8) % 8))
                msg = stt.pack(">Q", int(time.time()) // 30)
                mac = hm.new(key, msg, hl.sha1).digest()
                off = mac[-1] & 0x0F
                return "%06d" % ((stt.unpack(">I", mac[off:off + 4])[0] & 0x7FFFFFFF) % 1000000)

            code, body, _ = http("POST", base + "/api/2fa/enable", token=token,
                                 data={"code": totp(secret)})
            check(code == 200, "用 TOTP 启用 2FA")
            recovery = json.loads(body).get("recoveryCodes", [])
            check(len(recovery) == 8, "生成 8 个恢复码")

            code, body, _ = http("POST", base + "/api/login",
                                 {"username": "admin", "password": current_password})
            payload = json.loads(body)
            check(code == 200 and payload.get("need2fa") and payload.get("challenge"),
                  "2FA 登录第一步返回 challenge")
            challenge = payload.get("challenge", "")
            code, _, _ = http("POST", base + "/api/login/2fa",
                              {"challenge": challenge, "code": "000000"})
            check(code == 401, "错误验证码被拒")
            # 连续错误达到上限后挑战作废（6 位码不可爆破）——用另一个 challenge
            code, body, _ = http("POST", base + "/api/login",
                                 {"username": "admin", "password": current_password})
            brute_challenge = json.loads(body).get("challenge", "")
            for _ in range(6):
                http("POST", base + "/api/login/2fa",
                     {"challenge": brute_challenge, "code": "000001"})
            check(http("POST", base + "/api/login/2fa",
                       {"challenge": brute_challenge, "code": totp(secret)})[0] != 200,
                  "2FA 错误次数超限后挑战作废")
            code, body, _ = http("POST", base + "/api/login/2fa",
                                 {"challenge": challenge, "code": totp(secret)})
            check(code == 200 and json.loads(body).get("token"), "正确验证码登录成功")
            check(http("POST", base + "/api/login/2fa",
                       {"challenge": challenge, "code": totp(secret)})[0] == 401,
                  "challenge 不可复用")

            # 恢复码一次性
            ch2 = json.loads(http("POST", base + "/api/login",
                                  {"username": "admin", "password": current_password})[1])["challenge"]
            check(http("POST", base + "/api/login/2fa",
                       {"challenge": ch2, "code": recovery[0]})[0] == 200, "恢复码可登录")
            ch3 = json.loads(http("POST", base + "/api/login",
                                  {"username": "admin", "password": current_password})[1])["challenge"]
            check(http("POST", base + "/api/login/2fa",
                       {"challenge": ch3, "code": recovery[0]})[0] == 401,
                  "恢复码只能用一次")

            # 关闭 2FA（需口令 + 当前验证码）
            new_token = json.loads(http("POST", base + "/api/login/2fa",
                                        {"challenge": ch3, "code": recovery[1]})[1]).get("token", "")
            code, _, _ = http("POST", base + "/api/2fa/disable", token=new_token,
                              data={"password": current_password, "code": totp(secret)})
            check(code == 200, "关闭 2FA")
            token = json.loads(http("POST", base + "/api/login",
                                    {"username": "admin", "password": current_password})[1])["token"]

        # ---- FTP（可选）----
        if not args.skip_ftp:
            try:
                ftp = ftplib.FTP()
                ftp.connect("127.0.0.1", ftp_port, timeout=10)
                ftp.login("admin", current_password)
                check(True, "FTP 登录（新口令）")
                # STOR 临时文件 + 原子替换：覆盖不产生半成品，也不残留 .linas-part-*
                first = b"ftp-atomic-v1"
                ftp.storbinary("STOR ftppub/ftp_atomic.txt", io.BytesIO(first))
                with open(os.path.join(media, "ftp_atomic.txt"), "rb") as fh:
                    check(fh.read() == first, "FTP 上传落盘")
                second = b"ftp-atomic-v2-longer"
                ftp.storbinary("STOR ftppub/ftp_atomic.txt", io.BytesIO(second))
                with open(os.path.join(media, "ftp_atomic.txt"), "rb") as fh:
                    check(fh.read() == second, "FTP 覆盖写入完整")
                leftovers = [n for n in os.listdir(media)
                             if n.startswith(".linas-part-ftp-")]
                check(not leftovers, "FTP 上传无临时文件残留")

                # 暂存前缀：列表不可见，读/写/删除都拒绝（本地预置探针）
                part_probe = os.path.join(media, ".linas-part-ftp-hidden")
                with open(part_probe, "w", encoding="utf-8") as fh:
                    fh.write("ftp-part-probe\n")
                check(all(".linas-part-ftp-hidden" not in n
                          for n in ftp.nlst("ftppub")),
                      "FTP 列表不暴露 .linas-part-* 暂存文件")
                part_read = False
                try:
                    buf = io.BytesIO()
                    ftp.retrbinary("RETR ftppub/.linas-part-ftp-hidden", buf.write)
                    part_read = True
                except ftplib.error_perm:
                    pass
                check(not part_read, "FTP 不能读取 .linas-part-* 暂存文件")
                part_write = False
                try:
                    ftp.storbinary("STOR ftppub/.linas-part-ftp-hidden",
                                   io.BytesIO(b"evil"))
                    part_write = True
                except ftplib.error_perm:
                    pass
                with open(part_probe, encoding="utf-8") as fh:
                    check(not part_write and fh.read() == "ftp-part-probe\n",
                          "FTP 不能覆盖 .linas-part-* 暂存文件")
                part_delete = False
                try:
                    ftp.delete("ftppub/.linas-part-ftp-hidden")
                    part_delete = True
                except ftplib.error_perm:
                    pass
                check(not part_delete and os.path.exists(part_probe),
                      "FTP 不能删除 .linas-part-* 暂存文件")
                os.unlink(part_probe)

                # REST 断点续传：下载/上传从偏移处继续，失败不破坏原文件
                resume_path = os.path.join(media, "ftp_resume.txt")
                resume_data = b"0123456789abcdef"
                with open(resume_path, "wb") as fh:
                    fh.write(resume_data)
                buf = io.BytesIO()
                ftp.retrbinary("RETR ftppub/ftp_resume.txt", buf.write, rest=10)
                check(buf.getvalue() == resume_data[10:],
                      "FTP REST 断点下载从偏移处开始")
                ftp.storbinary("STOR ftppub/ftp_resume.txt",
                               io.BytesIO(resume_data[10:]), rest=10)
                with open(resume_path, "rb") as fh:
                    check(fh.read() == resume_data, "FTP REST 断点上传保留前缀")
                before = open(resume_path, "rb").read()
                bad_offset = False
                try:
                    ftp.storbinary("STOR ftppub/ftp_resume.txt",
                                   io.BytesIO(b"x"), rest=len(resume_data) + 10)
                except ftplib.error_perm:
                    bad_offset = True
                with open(resume_path, "rb") as fh:
                    check(bad_offset and fh.read() == before,
                          "FTP REST 偏移超界被拒且不破坏原文件")
                check(not any(n.startswith(".linas-part-ftp-")
                              for n in os.listdir(media)),
                      "FTP REST 失败无临时文件残留")
                os.unlink(resume_path)

                ftp.delete("ftppub/ftp_atomic.txt")
                open(os.path.join(media, "ftp_del.txt"), "w").write("x")
                ftp.delete("ftppub/ftp_del.txt")
                check(not os.path.exists(os.path.join(media, "ftp_del.txt")),
                      "FTP 删除进回收站")
                check(ftp.size("restricted/secret.txt") == len("restricted\n"),
                      "FTP 可访问仅 FTP 的共享")
                relogin = json.loads(http("POST", base + "/api/login",
                                          {"username": "admin",
                                           "password": current_password})[1])["token"]
                entries = json.loads(http("GET", base + "/api/trash?share=public",
                                          token=relogin)[1])["entries"]
                check(any(e["path"] == "ftp_del.txt" for e in entries), "FTP 删除出现在回收站")
                check(all(".linas-trash" not in n for n in ftp.nlst("ftppub")),
                      "FTP 列表不暴露回收站")
                trash_cwd = False
                try:
                    ftp.cwd("ftppub/.linas-trash")
                    trash_cwd = True
                except ftplib.error_perm:
                    pass
                check(not trash_cwd, "FTP 不能进入回收站")

                # 共享内软链不得把 FTP 读写带出共享（与 WebDAV 同一套边界规则）
                outside = os.path.join(work, "outside_ftp.txt")
                with open(outside, "w", encoding="utf-8") as fh:
                    fh.write("ftp-outside\n")
                link = os.path.join(media, "ftp_escape_link")
                os.symlink(outside, link)
                leaked = False
                try:
                    buf = io.BytesIO()
                    ftp.retrbinary("RETR ftppub/ftp_escape_link", buf.write)
                    leaked = b"ftp-outside" in buf.getvalue()
                except ftplib.error_perm:
                    pass
                check(not leaked, "FTP 不跟随越界软链读取")
                check(all("ftp_escape_link" not in n for n in ftp.nlst("ftppub")),
                      "FTP 列表不暴露越界软链")
                wrote = False
                try:
                    ftp.storbinary("STOR ftppub/ftp_escape_link", io.BytesIO(b"pwned"))
                    wrote = True
                except ftplib.error_perm:
                    pass
                with open(outside, encoding="utf-8") as fh:
                    check(not wrote and fh.read() == "ftp-outside\n",
                          "FTP 不能经越界软链写入")
                dlink = os.path.join(media, "ftp_escape_dir")
                os.symlink(external, dlink)
                cwd_ok = False
                try:
                    ftp.cwd("ftppub/ftp_escape_dir")
                    cwd_ok = True
                except ftplib.error_perm:
                    pass
                check(not cwd_ok, "FTP 不能进入越界软链目录")
                os.unlink(link)
                os.unlink(dlink)

                ftp.quit()
            except Exception as exc:                      # noqa: BLE001
                check(False, "FTP 用例异常: %s" % exc)

        # ---- WebDAV（Basic 认证 + PROPFIND/PUT/GET/MKCOL/DELETE/Range）----
        if not args.skip_ftp:
            dav = base + "/dav"

            def dav_http(method, path, body=None, auth=True, headers=None):
                h = dict(headers or {})
                if auth and "Authorization" not in h:
                    cred = base64.b64encode(
                        ("admin:" + current_password).encode()).decode()
                    h["Authorization"] = "Basic " + cred
                req = urllib.request.Request(dav + path, data=body, headers=h, method=method)
                try:
                    with urllib.request.urlopen(req, timeout=30) as resp:
                        return resp.status, resp.read(), dict(resp.headers)
                except urllib.error.HTTPError as exc:
                    return exc.code, exc.read(), dict(exc.headers)

            # ---- 用户私有相册：按上传者隔离 ----
            def dav_http_as(user, password, method, path, body=None, headers=None):
                h = dict(headers or {})
                if "Authorization" not in h:
                    cred = base64.b64encode(("%s:%s" % (user, password)).encode()).decode()
                    h["Authorization"] = "Basic " + cred
                req = urllib.request.Request(dav + path, data=body, headers=h, method=method)
                try:
                    with urllib.request.urlopen(req, timeout=30) as resp:
                        return resp.status, resp.read(), dict(resp.headers)
                except urllib.error.HTTPError as exc:
                    return exc.code, exc.read(), dict(exc.headers)

            http("POST", base + "/api/users", token=token,
                 data={"username": "erin", "password": "Erin123456", "role": "user"})
            code, body, _ = http("POST", base + "/api/login",
                                 {"username": "erin", "password": "Erin123456"})
            erin = json.loads(body).get("token", "") if code == 200 else ""
            check(bool(erin), "第二个普通用户登录")
            code, _, _ = dav_http_as("dave2", "Dave123456", "PUT", "/inbox/IMG_DAVE.jpg",
                                     photo_bytes)
            check(code in (200, 201, 204), "普通用户 WebDAV 上传到收件箱")
            dave_lib = None
            dave_item = None
            for _ in range(80):
                time.sleep(0.4)
                if not dave:
                    break
                libs = json.loads(http("GET", base + "/api/media/libs", token=dave)[1])
                personal = [l for l in libs if l.get("kind") == "personal"]
                if not personal:
                    continue
                dave_lib = personal[0]
                items = json.loads(http("GET", base + "/api/media?lib=%d&limit=50"
                                        % dave_lib["id"], token=dave)[1])
                dave_item = next((m for m in items if m["name"] == "IMG_DAVE.jpg"), None)
                if dave_item:
                    break
            check(dave_lib is not None, "普通用户获得自己的私有相册")
            check(dave_item is not None, "上传的照片进入本人私有相册")
            if dave_item:
                user_root = os.path.join(media, ".users")
                rel = os.path.relpath(dave_item["path"], os.path.join(user_root, "dave2"))
                check(re.match(r"^\d{4}/\d{2}/IMG_DAVE\.jpg$", rel) is not None,
                      "私有相册路径为 <相册根>/.users/<用户名>/YYYY/MM（实际 %s）" % rel)
            if erin and dave_lib is not None:
                code, _, _ = http("GET", base + "/api/media?lib=%d" % dave_lib["id"], token=erin)
                check(code == 403, "他人私有相册不可访问（403）")
                erin_items = json.loads(http("GET", base + "/api/media?limit=200", token=erin)[1])
                check(not any(m["name"] == "IMG_DAVE.jpg" for m in erin_items),
                      "他人看不到我的照片")
                dave_items = json.loads(http("GET", base + "/api/media?limit=200", token=dave)[1])
                check(any(m["name"] == "IMG_DAVE.jpg" for m in dave_items),
                      "本人能看到自己的照片")

            code, body, _ = dav_http("PROPFIND", "/public/", b"",
                                     headers={"Depth": "1"})
            check(code == 207 and b"docs" in body, "WebDAV PROPFIND 207 且列出子项")
            check(dav_http("PROPFIND", "/public/", b"", auth=False)[0] == 401,
                  "WebDAV 无凭据 -> 401")
            bad = base64.b64encode(("admin:wrong").encode()).decode()
            code, _, _ = dav_http("PROPFIND", "/public/", b"",
                                  headers={"Depth": "0", "Authorization": "Basic " + bad})
            check(code == 401, "WebDAV 错误口令 -> 401")

            payload = b"webdav-body-" + b"y" * 1024
            code, _, _ = dav_http("PUT", "/public/dav/put.txt", payload)
            check(code in (200, 201, 204), "WebDAV PUT 上传")
            check(os.path.exists(os.path.join(media, "dav", "put.txt")),
                  "WebDAV 上传落盘")
            code, body, _ = dav_http("GET", "/public/dav/put.txt")
            check(code == 200 and body == payload, "WebDAV GET 内容一致")
            code, body, hdr = dav_http("GET", "/public/dav/put.txt",
                                       headers={"Range": "bytes=0-6"})
            check(code == 206 and body == payload[:7], "WebDAV Range -> 206")
            check(dav_http("MKCOL", "/public/dav/subdir", b"")[0] in (200, 201),
                  "WebDAV MKCOL 建目录")
            check(os.path.isdir(os.path.join(media, "dav", "subdir")), "MKCOL 落盘")
            check(dav_http("DELETE", "/public/dav/put.txt")[0] in (200, 204),
                  "WebDAV DELETE")
            check(not os.path.exists(os.path.join(media, "dav", "put.txt")),
                  "WebDAV 删除生效")
            trash_entries = json.loads(http("GET", base + "/api/trash?share=public",
                                            token=token)[1])["entries"]
            check(any("put.txt" in e["path"] for e in trash_entries),
                  "WebDAV 删除进回收站")
            code, body, _ = dav_http("PROPFIND", "/public/", b"", headers={"Depth": "1"})
            check(code == 207 and b".linas-trash" not in body,
                  "WebDAV 不列出回收站目录")
            check(dav_http("PROPFIND", "/public/.linas-trash/", b"",
                           headers={"Depth": "1"})[0] == 404,
                  "WebDAV 不能浏览回收站")
            check(dav_http("GET", "/public/../../etc/passwd")[0] in (400, 403, 404),
                  "WebDAV 越界路径被拒")

            # 暂存前缀：列表不可见，读/写/删除都拒绝（本地预置探针）
            part_probe = os.path.join(media, ".linas-part-dav-hidden")
            with open(part_probe, "w", encoding="utf-8") as fh:
                fh.write("dav-part-probe\n")
            code, body, _ = dav_http("PROPFIND", "/public/", b"",
                                     headers={"Depth": "1"})
            check(code == 207 and b".linas-part-dav-hidden" not in body,
                  "WebDAV 不列出 .linas-part-* 暂存文件")
            check(dav_http("PROPFIND", "/public/.linas-part-dav-hidden", b"",
                           headers={"Depth": "0"})[0] == 404,
                  "WebDAV 不能 STAT .linas-part-* 暂存文件")
            check(dav_http("GET", "/public/.linas-part-dav-hidden")[0] == 404,
                  "WebDAV 不能读取 .linas-part-* 暂存文件")
            code, _, _ = dav_http("PUT", "/public/.linas-part-dav-hidden", b"evil")
            check(code in (403, 404), "WebDAV 不能覆盖 .linas-part-* 暂存文件")
            with open(part_probe, encoding="utf-8") as fh:
                check(fh.read() == "dav-part-probe\n",
                      "WebDAV 暂存文件内容未被覆盖")
            code, _, _ = dav_http("DELETE", "/public/.linas-part-dav-hidden")
            check(code in (403, 404) and os.path.exists(part_probe),
                  "WebDAV 不能删除 .linas-part-* 暂存文件")
            os.unlink(part_probe)

            # L3 服务白名单：restricted 只开 FTP，WebDAV 即使知道路径也必须拒绝
            code, _, _ = dav_http("PROPFIND", "/restricted/", b"",
                                  headers={"Depth": "1"})
            check(code == 404, "WebDAV 不暴露未开放共享（PROPFIND %d）" % code)
            code, body, _ = dav_http("GET", "/restricted/secret.txt")
            check(code == 404 and b"restricted" not in body,
                  "WebDAV 读不到未开放共享的文件")
            code, _, _ = dav_http("PUT", "/restricted/hack.txt", b"x")
            check(code >= 400, "WebDAV 不能写入未开放共享（%d）" % code)
            check(not os.path.exists(os.path.join(restricted, "hack.txt")),
                  "未开放共享未被写入")
            check(dav_http("MKCOL", "/restricted/newdir", b"")[0] in (403, 404, 409),
                  "WebDAV 不能在建未开放共享下建目录")
            check(not os.path.isdir(os.path.join(restricted, "newdir")),
                  "未开放共享未创建目录")
            code, body, _ = dav_http("PROPFIND", "/", b"", headers={"Depth": "1"})
            check(code == 207 and b"restricted" not in body,
                  "WebDAV 根列表不含未开放共享")

            # ---- WebDAV COPY / MOVE：替换语义、原子性与越界软链 ----
            src_payload = b"copy-payload"
            dav_big = bytes((i * 97) % 251 for i in range(6 * 1024 * 1024 + 11))
            check(dav_http("PUT", "/public/dav/big.bin", dav_big)[0] in (200, 201, 204),
                  "WebDAV 流式上传 6MB")
            check(dav_http("GET", "/public/dav/big.bin")[1] == dav_big,
                  "WebDAV 流式上传回读一致")

            check(dav_http("PUT", "/public/dav/copy_src.txt", src_payload)[0] in (200, 201, 204),
                  "COPY 准备源文件")
            code, _, _ = dav_http("COPY", "/public/dav/copy_src.txt",
                                  headers={"Destination": dav + "/public/dav/copy_dst.txt"})
            check(code == 201, "WebDAV COPY 文件 -> 201")
            check(dav_http("GET", "/public/dav/copy_dst.txt")[1] == src_payload,
                  "COPY 文件内容一致")
            check(dav_http("GET", "/public/dav/copy_src.txt")[0] == 200, "COPY 保留源文件")

            check(dav_http("MKCOL", "/public/dav/copy_dir", b"")[0] == 201,
                  "COPY 准备目录")
            dav_http("PUT", "/public/dav/copy_dir/a.txt", b"a")
            dav_http("PUT", "/public/dav/copy_dir/sub/b.txt", b"b")
            code, _, _ = dav_http("COPY", "/public/dav/copy_dir",
                                  headers={"Destination": dav + "/public/dav/copy_dir2"})
            check(code == 201, "WebDAV COPY 目录 -> 201")
            check(dav_http("GET", "/public/dav/copy_dir2/sub/b.txt")[1] == b"b",
                  "COPY 目录递归内容一致")
            code, _, _ = dav_http("COPY", "/public/dav/copy_dir",
                                  headers={"Destination": dav + "/public/dav/copy_dir2",
                                           "Overwrite": "F"})
            check(code == 412, "COPY Overwrite:F 且目标存在 -> 412")
            dav_http("PUT", "/public/dav/copy_dir2/extra.txt", b"extra")
            code, _, _ = dav_http("COPY", "/public/dav/copy_dir",
                                  headers={"Destination": dav + "/public/dav/copy_dir2",
                                           "Overwrite": "T"})
            check(code == 204, "COPY Overwrite:T -> 204")
            check(dav_http("GET", "/public/dav/copy_dir2/extra.txt")[0] == 404,
                  "COPY 覆盖为替换而非合并（旧目标多余文件被清除）")
            check(dav_http("GET", "/public/dav/copy_dir2/a.txt")[0] == 200,
                  "COPY 覆盖后新内容可用")

            code, _, _ = dav_http("MOVE", "/public/dav/copy_dst.txt",
                                  headers={"Destination": dav + "/public/dav/copy_moved.txt"})
            check(code == 201, "WebDAV MOVE 文件 -> 201")
            check(dav_http("GET", "/public/dav/copy_dst.txt")[0] == 404, "MOVE 后源不存在")
            check(dav_http("GET", "/public/dav/copy_moved.txt")[1] == src_payload,
                  "MOVE 后目标内容一致")

            dav_http("PUT", "/public/dav/move_old.txt", b"old")
            code, _, _ = dav_http("MOVE", "/public/dav/copy_moved.txt",
                                  headers={"Destination": dav + "/public/dav/move_old.txt",
                                           "Overwrite": "T"})
            check(code == 204, "MOVE Overwrite:T -> 204")
            check(dav_http("GET", "/public/dav/move_old.txt")[1] == src_payload,
                  "MOVE 覆盖后内容为新文件")

            code, _, _ = dav_http("COPY", "/public/dav/copy_src.txt",
                                  headers={"Destination": dav + "/public/dav/no_parent/x.txt"})
            check(code == 409, "COPY 目标父目录不存在 -> 409")

            # 本地创建越界软链（模拟经 SFTP 等渠道留下的链接）
            outside = os.path.join(work, "outside_secret.txt")
            with open(outside, "w", encoding="utf-8") as fh:
                fh.write("outside-secret\n")
            link = os.path.join(media, "dav", "escape_link")
            try:
                os.symlink(outside, link)
                linked = True
            except OSError:
                linked = False
            if linked:
                code, body, _ = dav_http("GET", "/public/dav/escape_link")
                check(code == 404 and b"outside-secret" not in body,
                      "WebDAV 不跟随越界符号链接")
                code, body, _ = dav_http("PROPFIND", "/public/dav/", b"",
                                         headers={"Depth": "1"})
                check(code == 207 and b"escape_link" not in body,
                      "WebDAV 列表不暴露越界符号链接")
                code, _, _ = dav_http("PUT", "/public/dav/escape_link", b"pwned")
                check(code >= 400, "WebDAV 不能经越界软链写入（%d）" % code)
                with open(outside, encoding="utf-8") as fh:
                    check(fh.read() == "outside-secret\n", "共享外文件未被改写")
                code, _, _ = dav_http("COPY", "/public/dav/escape_link",
                                      headers={"Destination": dav + "/public/dav/escape_copy.txt"})
                check(code == 409, "COPY 拒绝复制越界软链")
                check(dav_http("GET", "/public/dav/escape_copy.txt")[0] == 404,
                      "越界软链没有被复制进共享")
                os.unlink(link)
            else:
                check(True, "无法创建软链（跳过）")

        # ---- 手机自动上传路径：Token 认证 + 自动建目录 + 上传即索引 + 幂等 ----
        if not args.skip_ftp:
            code, body, _ = http("POST", base + "/api/api-tokens", token=token,
                                 data={"name": "e2e-phone", "scope": "full",
                                       "expiresSec": 3600})
            phone_token = json.loads(body).get("token", "") if code == 201 else ""
            check(bool(phone_token), "创建手机上传用 full Token")
            sample = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..",
                                  "fixtures", "exif_gps.jpg")
            payload = open(sample, "rb").read() if os.path.exists(sample) else b""
            nested = "phone/2026/10/IMG_9001.jpg"
            cred = base64.b64encode(("admin:" + phone_token).encode()).decode()
            code, _, _ = dav_http("PUT", "/public/" + nested, payload,
                                  auth=False, headers={"Authorization": "Basic " + cred})
            check(code == 201, "WebDAV 用 Token 上传并自动创建多级目录")
            check(os.path.exists(os.path.join(media, nested)), "上传落盘到按日期目录")
            indexed = None
            for _ in range(100):                      # 队列 2s 轮询；不依赖 scanInterval（留足慢机余量）
                time.sleep(0.3)
                items = json.loads(http("GET", base + "/api/media?limit=200", token=token)[1])
                indexed = next((m for m in items
                                if os.path.basename(m["path"]) == "IMG_9001.jpg"), None)
                if indexed:
                    break
            if indexed is None:
                try:
                    qpath = os.path.join(work, "media-queue.txt")
                    qtext = open(qpath, encoding="utf-8", errors="replace").read()
                except Exception as exc:              # noqa: BLE001
                    qtext = "读取队列失败: %s" % exc
                try:
                    import sqlite3 as _sqlite3
                    _con = _sqlite3.connect(os.path.join(data_dir, "linas.db"))
                    rows = [r[0] for r in _con.execute(
                        "SELECT path FROM media ORDER BY path").fetchall()]
                    _con.close()
                except Exception as exc:              # noqa: BLE001
                    rows = ["查询数据库失败: %s" % exc]
                rel_logs = []
                try:
                    lf = json.loads(http("GET", base + "/api/logs?lines=1",
                                         token=token)[1]).get("file", "")
                    if lf and os.path.exists(lf):
                        text = open(lf, encoding="utf-8", errors="replace").read()
                        keys = ("IMG_9001", "上传队列", "上传索引", "扫描器忙",
                                "媒体库索引完成", "相册归档", "媒体目录扫描完成")
                        rel_logs = [ln for ln in text.splitlines()
                                    if any(k in ln for k in keys)][-15:]
                except Exception as exc:              # noqa: BLE001
                    rel_logs = ["读取日志失败: %s" % exc]
                diag = "队列=%r 媒体库=%r 日志=%r" % (qtext[-400:], rows, rel_logs)
                log("诊断：%s" % diag)
                check(False, "上传后秒级进入媒体库（队列索引）[%s]" % diag)
            else:
                check(True, "上传后秒级进入媒体库（队列索引）")
            if indexed:
                check(indexed.get("taken"), "上传照片的 EXIF 已解析")
            code, _, _ = dav_http("PUT", "/public/" + nested, payload, auth=False,
                                  headers={"Authorization": "Basic " + cred})
            check(code == 204, "重复上传同内容返回 204（幂等）")
            items = json.loads(http("GET", base + "/api/media?limit=500", token=token)[1])
            same = [m for m in items if os.path.basename(m["path"]) == "IMG_9001.jpg"]
            check(len(same) == 1, "重复上传不产生副本（实际 %d）" % len(same))
            leftovers = [f for _, _, fs in os.walk(media) for f in fs if ".linas-part" in f]
            check(not leftovers, "没有残留的半成品临时文件")

        # ---- SFTP（paramiko；未安装则跳过）----
        if not args.skip_ftp:
            try:
                import paramiko
            except ImportError:
                paramiko = None
            if paramiko is None:
                log("跳过 SFTP（缺少 paramiko）")
            else:
                try:
                    transport = paramiko.Transport(("127.0.0.1", sftp_port))
                    transport.connect(username="admin", password=current_password)
                    sftp = paramiko.SFTPClient.from_transport(transport)
                    check(True, "SFTP 登录（新口令）")
                    # SFTP 根是各共享的公共父目录，共享以自身目录名挂载（如 /media）
                    roots = sftp.listdir("/")
                    check(any("media" in n for n in roots), "SFTP 根列出共享挂载点")
                    mount = next(n for n in roots if "media" in n)
                    mount_names = sftp.listdir("/" + mount)
                    check("docs" in mount_names, "SFTP 列出共享内容")
                    check(".linas-trash" not in mount_names, "SFTP 列表不暴露回收站")
                    part = os.path.join(media, ".linas-part-sftp-hidden")
                    with open(part, "wb") as fh:
                        fh.write(b"sftp-part-secret")
                    mount_names = sftp.listdir("/" + mount)
                    check(".linas-part-sftp-hidden" not in mount_names,
                          "SFTP 列表不暴露临时文件")
                    trash_read = False
                    try:
                        sftp.listdir("/%s/.linas-trash" % mount)
                        trash_read = True
                    except Exception:
                        pass
                    check(not trash_read, "SFTP 不能进入回收站")
                    part_read = False
                    try:
                        with sftp.open("/%s/.linas-part-sftp-hidden" % mount, "rb") as fh:
                            part_read = bool(fh.read(64))
                    except Exception:
                        pass
                    check(not part_read, "SFTP 不能读取临时文件")
                    os.unlink(part)
                    data = b"sftp-payload-" + b"z" * 512
                    remote = "/%s/sftp_put.txt" % mount
                    with sftp.open(remote, "wb") as fh:
                        fh.write(data)
                    check(os.path.exists(os.path.join(media, "sftp_put.txt")),
                          "SFTP 上传落盘")
                    with sftp.open(remote, "rb") as fh:
                        check(fh.read() == data, "SFTP 下载内容一致")
                    sftp.remove(remote)
                    check(not os.path.exists(os.path.join(media, "sftp_put.txt")),
                          "SFTP 删除生效")
                    # 符号链接不得指向共享之外（否则可经其它协议读根外文件）
                    esc = "/%s/escape_link" % mount
                    try:
                        sftp.symlink("/etc/passwd", esc)
                        link_made = True
                    except Exception:
                        link_made = False
                    if link_made:
                        leaked = False
                        try:
                            with sftp.open(esc, "rb") as fh:
                                leaked = b"root:" in fh.read(4096)
                        except Exception:
                            leaked = False
                        check(not leaked, "SFTP 软链不得读到共享外文件")
                        try:
                            sftp.remove(esc)
                        except Exception:
                            pass
                    else:
                        check(True, "SFTP 拒绝越界软链")
                    # 已存在的越界软链（模拟经本地/其它渠道留下）：读/写/列目录都必须拒绝
                    sftp_link = os.path.join(media, "sftp_escape_link")
                    sftp_dir_link = os.path.join(media, "sftp_escape_dir")
                    try:
                        os.symlink(outside, sftp_link)
                        os.symlink(external, sftp_dir_link)
                    except OSError:
                        pass
                    else:
                        leaked = False
                        try:
                            with sftp.open("/%s/sftp_escape_link" % mount, "rb") as fh:
                                leaked = b"outside-secret" in fh.read(4096)
                        except Exception:
                            leaked = False
                        check(not leaked, "SFTP 不跟随已存在的越界软链读取")
                        wrote = False
                        try:
                            with sftp.open("/%s/sftp_escape_link" % mount, "wb") as fh:
                                fh.write(b"pwned")
                            wrote = True
                        except Exception:
                            wrote = False
                        with open(outside, encoding="utf-8") as fh:
                            check(not wrote and fh.read() == "outside-secret\n",
                                  "SFTP 不能经已存在的越界软链写入")
                        listed = False
                        try:
                            sftp.listdir("/%s/sftp_escape_dir" % mount)
                            listed = True
                        except Exception:
                            listed = False
                        check(not listed, "SFTP 不能进入已存在的越界软链目录")
                        os.unlink(sftp_link)
                        os.unlink(sftp_dir_link)
                    sftp.close()
                    transport.close()
                except Exception as exc:                 # noqa: BLE001
                    check(False, "SFTP 用例异常: %s" % exc)

        # ---- SMB（impacket；未安装则跳过）----
        try:
            from impacket.smbconnection import SMBConnection
        except ImportError:
            SMBConnection = None
        if SMBConnection is None:
            log("跳过 SMB（缺少 impacket）")
        else:
            conn = None
            try:
                conn = SMBConnection("127.0.0.1", "127.0.0.1",
                                     sess_port=smb_port, timeout=10)
                conn.login("admin", current_password)
                check(True, "SMB 登录")

                # 回收站：列表不可见、不可读写（本地预置探针文件）
                trash_dir = os.path.join(media, ".linas-trash")
                os.makedirs(trash_dir, exist_ok=True)
                probe = os.path.join(trash_dir, "smb_probe.txt")
                with open(probe, "w", encoding="utf-8") as fh:
                    fh.write("smb-trash-probe\n")
                names = [e.get_longname() for e in conn.listPath("smbpub", "*")]
                check(".linas-trash" not in names, "SMB 列表不暴露回收站")
                trash_read = False
                try:
                    buf = io.BytesIO()
                    conn.getFile("smbpub", ".linas-trash/smb_probe.txt", buf.write)
                    trash_read = True
                except Exception:
                    pass
                check(not trash_read, "SMB 不能读取回收站")
                trash_write = False
                try:
                    conn.putFile("smbpub", ".linas-trash/smb_evil.txt",
                                 io.BytesIO(b"evil").read)
                    trash_write = True
                except Exception:
                    pass
                check(not trash_write
                      and not os.path.exists(os.path.join(trash_dir, "smb_evil.txt")),
                      "SMB 不能写入回收站")
                os.unlink(probe)

                # 暂存前缀：列表不可见，读/写/删除/改名都拒绝（本地预置探针）
                part_probe = os.path.join(media, ".linas-part-smb-hidden")
                with open(part_probe, "w", encoding="utf-8") as fh:
                    fh.write("smb-part-probe\n")
                names = [e.get_longname() for e in conn.listPath("smbpub", "*")]
                check(".linas-part-smb-hidden" not in names,
                      "SMB 列表不暴露 .linas-part-* 暂存文件")
                part_read = False
                try:
                    buf = io.BytesIO()
                    conn.getFile("smbpub", ".linas-part-smb-hidden", buf.write)
                    part_read = True
                except Exception:
                    pass
                check(not part_read, "SMB 不能读取 .linas-part-* 暂存文件")
                part_write = False
                try:
                    conn.putFile("smbpub", ".linas-part-smb-hidden",
                                 io.BytesIO(b"evil").read)
                    part_write = True
                except Exception:
                    pass
                with open(part_probe, encoding="utf-8") as fh:
                    check(not part_write and fh.read() == "smb-part-probe\n",
                          "SMB 不能覆盖 .linas-part-* 暂存文件")
                part_delete = False
                try:
                    conn.deleteFile("smbpub", ".linas-part-smb-hidden")
                    part_delete = True
                except Exception:
                    pass
                check(not part_delete and os.path.exists(part_probe),
                      "SMB 不能删除 .linas-part-* 暂存文件")
                conn.putFile("smbpub", "smb_part_rename_src.txt",
                             io.BytesIO(b"rename").read)
                part_rename = False
                try:
                    conn.rename("smbpub", "smb_part_rename_src.txt",
                                ".linas-part-renamed")
                    part_rename = True
                except Exception:
                    pass
                check(not part_rename
                      and os.path.exists(os.path.join(media, "smb_part_rename_src.txt")),
                      "SMB 不能改名为 .linas-part-*")
                conn.deleteFile("smbpub", "smb_part_rename_src.txt")
                os.unlink(part_probe)

                # 正常上传 / 下载 / 删除（删除进回收站）
                conn.putFile("smbpub", "smb_ok.txt", io.BytesIO(b"smb-ok").read)
                check(os.path.exists(os.path.join(media, "smb_ok.txt")), "SMB 上传落盘")
                buf = io.BytesIO()
                conn.getFile("smbpub", "smb_ok.txt", buf.write)
                check(buf.getvalue() == b"smb-ok", "SMB 下载内容一致")
                conn.deleteFile("smbpub", "smb_ok.txt")
                check(not os.path.exists(os.path.join(media, "smb_ok.txt")),
                      "SMB 删除进回收站")

                # 本地预置越界软链：列表不显示，读/写/进目录都拒绝
                outside_smb = os.path.join(work, "outside_smb.txt")
                with open(outside_smb, "w", encoding="utf-8") as fh:
                    fh.write("smb-outside\n")
                link = os.path.join(media, "smb_escape_link")
                dlink = os.path.join(media, "smb_escape_dir")
                os.symlink(outside_smb, link)
                os.symlink(external, dlink)
                names = [e.get_longname() for e in conn.listPath("smbpub", "*")]
                check("smb_escape_link" not in names and "smb_escape_dir" not in names,
                      "SMB 列表不暴露越界软链")
                leaked = False
                try:
                    buf = io.BytesIO()
                    conn.getFile("smbpub", "smb_escape_link", buf.write)
                    leaked = b"smb-outside" in buf.getvalue()
                except Exception:
                    pass
                check(not leaked, "SMB 不跟随越界软链读取")
                wrote = False
                try:
                    conn.putFile("smbpub", "smb_escape_link",
                                 io.BytesIO(b"pwned").read)
                    wrote = True
                except Exception:
                    pass
                with open(outside_smb, encoding="utf-8") as fh:
                    check(not wrote and fh.read() == "smb-outside\n",
                          "SMB 不能经越界软链写入")
                dir_ok = False
                try:
                    conn.listPath("smbpub", "smb_escape_dir/*")
                    dir_ok = True
                except Exception:
                    pass
                check(not dir_ok, "SMB 不能进入越界软链目录")
                os.unlink(link)
                os.unlink(dlink)
                os.unlink(outside_smb)
            except Exception as exc:                     # noqa: BLE001
                check(False, "SMB 用例异常: %s" % exc)
            finally:
                try:
                    if conn is not None:
                        conn.logoff()
                except Exception:
                    pass

        # ---- 存储挂载（OpenList 式：本地 + WebDAV；FTP 可选）----
        mount_ids = []

        def create_mount(name, mount_path, driver, cfg, readonly=1):
            code, _, _ = http("POST", base + "/api/mounts", token=token,
                              data={"name": name, "mountPath": mount_path,
                                    "driver": driver, "config": json.dumps(cfg),
                                    "readOnly": readonly, "enabled": 1})
            mounts_now = json.loads(http("GET", base + "/api/mounts", token=token)[1])
            found = next((m for m in mounts_now if m["mountPath"] == mount_path), None)
            if found:
                mount_ids.append(found["id"])
            return code == 201, found

        ok_local, local_mount = create_mount("本地测试", "/localtest", "local",
                                             {"root": mount_dir}, readonly=0)
        check(ok_local and local_mount is not None, "新增本地挂载")
        if local_mount:
            mid = local_mount["id"]
            code, body, _ = http("GET", base + "/api/mounts/list?mount=%d&path=/" % mid,
                                 token=token)
            names = [e["name"] for e in json.loads(body).get("entries", [])]
            check(code == 200 and "hello.txt" in names, "浏览本地挂载")
            check(http("GET", base + "/api/mounts/download?mount=%d&path=/hello.txt" % mid,
                       token=token, raw=True)[1] == b"mount-hello\n", "下载本地挂载文件")
            code, _, _ = http("PUT", base + "/api/mounts/upload?mount=%d&path=up.txt" % mid,
                              data=b"up", token=token,
                              headers={"Content-Type": "application/octet-stream"})
            check(code == 201 and os.path.exists(os.path.join(mount_dir, "up.txt")),
                  "上传到本地挂载")
            big_stream = bytes((i * 131) % 251 for i in range(6 * 1024 * 1024 + 7))
            check(http("PUT", base + "/api/mounts/upload?mount=%d&path=/big.bin" % mid,
                       data=big_stream, token=token,
                       headers={"Content-Type": "application/octet-stream"})[0] == 201,
                  "本地流式上传 6MB（临时文件直拷）")
            check(http("GET", base + "/api/mounts/download?mount=%d&path=/big.bin" % mid,
                       token=token, raw=True)[1] == big_stream,
                  "本地流式上传回读一致")
            check(http("POST", base + "/api/mounts/mkdir", token=token,
                       data={"mount": mid, "path": "/newdir"})[0] == 201,
                  "本地挂载建目录")
            check(http("POST", base + "/api/mounts/rename", token=token,
                       data={"mount": mid, "path": "/up.txt", "newName": "renamed.txt"})[0] == 200,
                  "本地挂载重命名")
            check(http("POST", base + "/api/mounts/copy", token=token,
                       data={"mount": mid, "from": "/renamed.txt", "to": "/copy.txt"})[0] == 201,
                  "本地挂载复制")
            check(http("POST", base + "/api/mounts/delete", token=token,
                       data={"mount": mid, "path": "/copy.txt"})[0] == 200,
                  "本地挂载删除")
            # 大文件复制走临时文件 + WriteFile（内存不随文件大小增长）
            check(http("POST", base + "/api/mounts/copy", token=token,
                       data={"mount": mid, "from": "/big.bin",
                             "to": "/big_copy.bin"})[0] == 201,
                  "本地挂载复制 6MB")
            check(http("GET", base + "/api/mounts/download?mount=%d&path=/big_copy.bin"
                       % mid, token=token, raw=True)[1] == big_stream,
                  "本地挂载复制 6MB 内容一致")
            # 目录复制/移动（含子目录）
            check(http("POST", base + "/api/mounts/mkdir", token=token,
                       data={"mount": mid, "path": "/newdir/sub"})[0] == 201,
                  "目录复制准备子目录")
            check(http("PUT", base + "/api/mounts/upload?mount=%d&path=/newdir/a.txt" % mid,
                       data=b"dir-a", token=token,
                       headers={"Content-Type": "application/octet-stream"})[0] == 201,
                  "目录复制准备文件 a")
            check(http("PUT", base + "/api/mounts/upload?mount=%d&path=/newdir/sub/b.txt"
                       % mid, data=b"dir-b", token=token,
                       headers={"Content-Type": "application/octet-stream"})[0] == 201,
                  "目录复制准备文件 b")
            check(http("POST", base + "/api/mounts/copy", token=token,
                       data={"mount": mid, "from": "/newdir",
                             "to": "/newdir_copy"})[0] == 201,
                  "目录复制")
            check(http("GET", base + "/api/mounts/download?mount=%d&path=/newdir_copy/a.txt"
                       % mid, token=token, raw=True)[1] == b"dir-a",
                  "目录复制文件 a 内容一致")
            check(http("GET", base + "/api/mounts/download?mount=%d&path=/newdir_copy/sub/b.txt"
                       % mid, token=token, raw=True)[1] == b"dir-b",
                  "目录复制子目录文件 b 内容一致")
            check(http("POST", base + "/api/mounts/copy", token=token,
                       data={"mount": mid, "from": "/newdir",
                             "to": "/newdir/inside"})[0] == 400,
                  "禁止复制到自身子目录")
            check(http("POST", base + "/api/mounts/copy", token=token,
                       data={"mount": mid, "from": "/newdir_copy",
                             "to": "/newdir_moved", "move": 1})[0] == 201,
                  "目录移动")
            check(http("GET", base + "/api/mounts/list?mount=%d&path=/" % mid,
                       token=token)[1].find("newdir_copy") == -1,
                  "目录移动后源已删除")
            check(http("GET", base + "/api/mounts/list?mount=%d&path=/../" % mid,
                       token=token)[0] in (400, 404), "挂载路径越界被拒")

        # 跨挂载复制/移动（本地 → 第二本地挂载）
        mount_dir2 = os.path.join(work, "mountlocal2")
        os.makedirs(mount_dir2, exist_ok=True)
        ok_m2, m2 = create_mount("本地测试2", "/localtest2", "local",
                                 {"root": mount_dir2}, readonly=0)
        check(ok_m2 and m2 is not None, "新增第二个本地挂载")
        if local_mount and m2:
            check(http("POST", base + "/api/mounts/copy", token=token,
                       data={"fromMount": local_mount["id"], "from": "/hello.txt",
                             "toMount": m2["id"], "to": "/copied.txt"})[0] == 201,
                  "跨挂载复制")
            check(os.path.exists(os.path.join(mount_dir2, "copied.txt")),
                  "跨挂载复制落盘")
            check(http("POST", base + "/api/mounts/copy", token=token,
                       data={"fromMount": local_mount["id"], "from": "/renamed.txt",
                             "toMount": m2["id"], "to": "/moved.txt", "move": 1})[0] == 201,
                  "跨挂载移动")
            check(os.path.exists(os.path.join(mount_dir2, "moved.txt"))
                  and not os.path.exists(os.path.join(mount_dir, "renamed.txt")),
                  "跨挂载移动删除源")

        # 挂载分享链接（免登录下载）
        if local_mount:
            code, body, _ = http("POST", base + "/api/mounts/links", token=token,
                                 data={"mount": local_mount["id"], "path": "/hello.txt",
                                       "password": "pw", "expireSec": 3600,
                                       "maxDownloads": 2})
            link = json.loads(body) if code == 200 else {}
            check(code == 200 and link.get("url", "").startswith("/s/m/"),
                  "创建挂载分享链接")
            if link:
                url = base + link["url"]
                check(http("GET", url + "?password=bad")[0] == 403,
                      "分享链接密码错误被拒")
                check(http("GET", url + "?password=pw", raw=True)[1]
                      == b"mount-hello\n", "分享链接免登录下载")
                check(http("GET", url + "?password=pw")[0] == 200,
                      "分享链接第二次下载")
                check(http("GET", url + "?password=pw")[0] == 403,
                      "分享链接超过次数被拒")
                code, body, _ = http("GET", base + "/api/mounts/links", token=token)
                tokens = [x["token"] for x in json.loads(body)]
                check(code == 200 and link["token"] in tokens, "分享链接列表")
                check(http("DELETE", base + "/api/mounts/links?token=" + link["token"],
                           token=token)[0] == 200, "删除分享链接")
                check(http("GET", url + "?password=pw")[0] == 403,
                      "删除后链接失效")

        # 离线下载任务（HTTP → 本地挂载）
        if local_mount:
            file_srv = MockFileServer().start()
            try:
                code, body, _ = http("POST", base + "/api/mounts/tasks", token=token,
                                     data={"url": file_srv.base + "/file.bin",
                                           "mount": local_mount["id"],
                                           "path": "/offline.bin"})
                check(code == 201, "创建离线下载任务")
                task = None
                for _ in range(30):
                    time.sleep(0.5)
                    tasks = json.loads(http("GET", base + "/api/mounts/tasks",
                                            token=token)[1])
                    task = next((t for t in tasks
                                 if t["path"].endswith("/offline.bin")), None)
                    if task and task["status"] in ("done", "failed"):
                        break
                check(task is not None and task["status"] == "done",
                      "离线下载任务完成（%s）" % (task["status"] if task else "none"))
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/offline.bin"
                           % local_mount["id"], token=token, raw=True)[1]
                      == b"offline-data-12345", "离线下载文件内容正确")
                if task:
                    check(http("DELETE", base + "/api/mounts/tasks?id=%d"
                               % task["id"], token=token)[0] == 200,
                          "删除离线任务")

                # 6MB 流式离线下载（响应体不整包驻留内存）
                code, _, _ = http("POST", base + "/api/mounts/tasks", token=token,
                                  data={"url": file_srv.base + "/big.bin",
                                        "mount": local_mount["id"],
                                        "path": "/offline_big.bin"})
                check(code == 201, "创建大文件离线下载任务")
                big_task = None
                for _ in range(60):
                    time.sleep(0.5)
                    tasks = json.loads(http("GET", base + "/api/mounts/tasks",
                                            token=token)[1])
                    big_task = next((t for t in tasks
                                     if t["path"].endswith("/offline_big.bin")), None)
                    if big_task and big_task["status"] in ("done", "failed"):
                        break
                check(big_task is not None and big_task["status"] == "done",
                      "大文件离线下载完成（%s）"
                      % (big_task["status"] if big_task else "none"))
                check(big_task is not None
                      and big_task["downloaded"] == len(file_srv.big)
                      and big_task["total"] == len(file_srv.big),
                      "离线下载进度记录完整（%s/%s）"
                      % (big_task["downloaded"] if big_task else "none",
                         big_task["total"] if big_task else "none"))
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/offline_big.bin"
                           % local_mount["id"], token=token, raw=True)[1] == file_srv.big,
                      "大文件离线下载内容正确")
                if big_task:
                    check(http("DELETE", base + "/api/mounts/tasks?id=%d"
                               % big_task["id"], token=token)[0] == 200,
                          "删除大文件离线任务")
            finally:
                file_srv.stop()

        # 通用下载导入：扫描云端目录中的种子并原地续传
        def bencode(v):
            if isinstance(v, int):
                return b"i%de" % v
            if isinstance(v, str):
                v = v.encode("utf-8")
            if isinstance(v, bytes):
                return b"%d:%s" % (len(v), v)
            if isinstance(v, dict):
                out = b"d"
                for k in sorted(v):
                    out += bencode(k) + bencode(v[k])
                return out + b"e"
            if isinstance(v, list):
                return b"l" + b"".join(bencode(x) for x in v) + b"e"
            raise TypeError(type(v))

        import_dir = os.path.join(work, "import_dir")
        os.makedirs(import_dir, exist_ok=True)
        import_data = b"\0" * 1024
        with open(os.path.join(import_dir, "sample.bin"), "wb") as fh:
            fh.write(import_data)
        import_torrent = bencode({
            "announce": "http://127.0.0.1:1/announce",
            "info": {"name": "sample.bin", "length": len(import_data),
                     "piece length": 16384,
                     "pieces": hashlib.sha1(import_data).digest()},
        })
        with open(os.path.join(import_dir, "sample.torrent"), "wb") as fh:
            fh.write(import_torrent)
        code, body, _ = http("GET", base + "/api/downloads/import/apps", token=token)
        apps = json.loads(body).get("apps", []) if code == 200 else []
        check(code == 200 and any(a.get("id") == "qbittorrent" for a in apps),
              "下载导入探测常用应用（%d 个）" % len(apps))
        code, body, _ = http("POST", base + "/api/downloads/import/scan", token=token,
                             data={"dir": import_dir})
        scan = json.loads(body) if code == 200 else {}
        items = scan.get("items", [])
        sample = next((it for it in items if it.get("name") == "sample.bin"), None)
        check(code == 200 and sample is not None and sample.get("hasResume") is False,
              "通用导入扫描目录内 .torrent（%d 项）" % len(items))
        code, _, _ = http("POST", base + "/api/downloads/import", token=token,
                          data={"dir": import_dir})
        check(code == 400, "无备份种子且未指定种子/磁力时拒绝（%d）" % code)
        code, body, _ = http("POST", base + "/api/downloads/import", token=token,
                             data={"dir": import_dir,
                                   "hashes": [sample["hash"]] if sample else []})
        results = json.loads(body).get("results", []) if code == 200 else []
        check(code == 200 and results and results[0].get("ok") is True,
              "通用导入所选种子并原地续传（%s）"
              % (results[0].get("error") if results else code))
        if results and results[0].get("ok"):
            tid = results[0].get("id")
            check(http("DELETE", base + "/api/downloads/%d" % tid, token=token)[0] == 200,
                  "清理导入下载任务")
            check(os.path.exists(os.path.join(import_dir, "sample.bin")),
                  "导入任务不移动原目录数据")
        # 目录无备份种子时：用云端种子（base64）原地导入
        empty_dir = os.path.join(work, "import_empty")
        os.makedirs(empty_dir, exist_ok=True)
        code, body, _ = http("POST", base + "/api/downloads/import", token=token,
                             data={"dir": empty_dir,
                                   "torrent": base64.b64encode(import_torrent).decode()})
        results2 = json.loads(body).get("results", []) if code == 200 else []
        check(code == 200 and results2 and results2[0].get("ok") is True,
              "无备份种子时使用云端种子导入（%s）"
              % (results2[0].get("error") if results2 else code))
        if results2 and results2[0].get("ok"):
            http("DELETE", base + "/api/downloads/%d" % results2[0].get("id"), token=token)

        # BT 直下选项：继续下载已有部分文件 / 创建同名文件夹
        def wait_dl_done(tid, limit=120):
            last = None
            for _ in range(limit):
                time.sleep(0.25)
                code, body, _ = http("GET", base + "/api/downloads/%d" % tid, token=token)
                if code != 200:
                    return code, {}
                last = json.loads(body)
                t = last.get("task") if isinstance(last, dict) and "task" in last else last
                if t and t.get("status") in ("done", "failed"):
                    return code, t
            return 0, last or {}

        single_rel = "bt_direct_single"
        single_dir = os.path.join(work, "files", ".users", "admin", single_rel)
        os.makedirs(single_dir, exist_ok=True)
        with open(os.path.join(single_dir, "sample.bin"), "wb") as fh:
            fh.write(import_data)
        code, body, _ = http("POST", base + "/api/downloads", token=token,
                             data={"kind": "bt",
                                   "torrent": base64.b64encode(import_torrent).decode(),
                                   "dest": {"root": "@private", "path": single_rel},
                                   "direct": True, "createFolder": False, "resume": True})
        t_id = json.loads(body).get("id") if code == 201 else None
        check(code == 201 and t_id, "创建 BT 直下任务（续传已有文件）")
        if t_id:
            _, task = wait_dl_done(t_id)
            check(task.get("status") == "done",
                  "BT 直下校验已有文件并续传完成（%s）" % task.get("status"))
            check(os.path.exists(os.path.join(single_dir, "sample.bin")),
                  "BT 直下不移动原目录文件")
            http("DELETE", base + "/api/downloads/%d" % t_id, token=token)

        multi_data = b"abc" + b"defg"
        multi_torrent = bencode({
            "announce": "http://127.0.0.1:1/announce",
            "info": {"name": "BTDemo", "piece length": 16384,
                     "pieces": hashlib.sha1(multi_data).digest(),
                     "files": [{"length": 3, "path": ["a.bin"]},
                               {"length": 4, "path": ["sub", "b.bin"]}]},
        })
        folder_rel = "bt_direct_folder"
        folder_base = os.path.join(work, "files", ".users", "admin", folder_rel)
        os.makedirs(os.path.join(folder_base, "BTDemo", "sub"), exist_ok=True)
        with open(os.path.join(folder_base, "BTDemo", "a.bin"), "wb") as fh:
            fh.write(b"abc")
        with open(os.path.join(folder_base, "BTDemo", "sub", "b.bin"), "wb") as fh:
            fh.write(b"defg")
        code, body, _ = http("POST", base + "/api/downloads", token=token,
                             data={"kind": "bt",
                                   "torrent": base64.b64encode(multi_torrent).decode(),
                                   "dest": {"root": "@private", "path": folder_rel},
                                   "direct": True, "createFolder": True, "resume": True})
        t2_id = json.loads(body).get("id") if code == 201 else None
        check(code == 201 and t2_id, "创建 BT 直下任务（创建文件夹）")
        if t2_id:
            _, task2 = wait_dl_done(t2_id)
            check(task2.get("status") == "done",
                  "BT 直下按同名文件夹校验续传完成（%s）" % task2.get("status"))
            check(os.path.exists(os.path.join(folder_base, "BTDemo", "a.bin")) and
                  os.path.exists(os.path.join(folder_base, "BTDemo", "sub", "b.bin")),
                  "BT 直下多文件落在同名子文件夹")
            http("DELETE", base + "/api/downloads/%d" % t2_id, token=token)

        flat_rel = "bt_direct_flat"
        flat_base = os.path.join(work, "files", ".users", "admin", flat_rel)
        os.makedirs(os.path.join(flat_base, "sub"), exist_ok=True)
        with open(os.path.join(flat_base, "a.bin"), "wb") as fh:
            fh.write(b"abc")
        with open(os.path.join(flat_base, "sub", "b.bin"), "wb") as fh:
            fh.write(b"defg")
        code, body, _ = http("POST", base + "/api/downloads", token=token,
                             data={"kind": "bt",
                                   "torrent": base64.b64encode(multi_torrent).decode(),
                                   "dest": {"root": "@private", "path": flat_rel},
                                   "direct": True, "createFolder": False, "resume": True})
        t3_id = json.loads(body).get("id") if code == 201 else None
        check(code == 201 and t3_id, "创建 BT 直下任务（不创建文件夹）")
        if t3_id:
            _, task3 = wait_dl_done(t3_id)
            check(task3.get("status") == "done",
                  "BT 直下不建文件夹校验续传完成（%s）" % task3.get("status"))
            check(os.path.exists(os.path.join(flat_base, "a.bin")) and
                  os.path.exists(os.path.join(flat_base, "sub", "b.bin")) and
                  not os.path.exists(os.path.join(flat_base, "BTDemo")),
                  "BT 直下不建文件夹时多文件直接平铺")
            http("DELETE", base + "/api/downloads/%d" % t3_id, token=token)
        # 取消“继续下载”：已有完整文件也视为从 0 开始，不应直接完成
        reset_rel = "bt_direct_reset"
        reset_base = os.path.join(work, "files", ".users", "admin", reset_rel)
        os.makedirs(reset_base, exist_ok=True)
        with open(os.path.join(reset_base, "sample.bin"), "wb") as fh:
            fh.write(import_data)
        code, body, _ = http("POST", base + "/api/downloads", token=token,
                             data={"kind": "bt",
                                   "torrent": base64.b64encode(import_torrent).decode(),
                                   "dest": {"root": "@private", "path": reset_rel},
                                   "direct": True, "createFolder": False, "resume": False})
        t4_id = json.loads(body).get("id") if code == 201 else None
        check(code == 201 and t4_id, "创建 BT 直下任务（不继续下载）")
        if t4_id:
            time.sleep(1.5)
            code, body, _ = http("GET", base + "/api/downloads/%d" % t4_id, token=token)
            st4 = json.loads(body).get("status") if code == 200 else None
            check(st4 != "done", "取消继续下载时不复用已有文件（状态 %s）" % st4)
            http("DELETE", base + "/api/downloads/%d" % t4_id, token=token)

        # 在线预览（inline）与目录分享
        if local_mount:
            lmid = local_mount["id"]
            code, _, hdrs = http(
                "GET", base + "/api/mounts/download?mount=%d&path=/hello.txt&inline=1"
                % lmid, token=token, raw=True)
            check(code == 200 and
                  hdrs.get("Content-Disposition", "").startswith("inline"),
                  "inline 预览使用 inline 处置（%s / %s）"
                  % (code, hdrs.get("Content-Disposition")))
            check(code == 200 and hdrs.get("Content-Type", "").startswith("text/plain"),
                  "inline 预览返回正确 MIME（%s）" % hdrs.get("Content-Type"))
            code, _, hdrs = http(
                "GET", base + "/api/mounts/download?mount=%d&path=/hello.txt" % lmid,
                token=token, raw=True)
            check(code == 200 and
                  hdrs.get("Content-Disposition", "").startswith("attachment"),
                  "普通下载仍使用 attachment")

            code, body, _ = http("POST", base + "/api/mounts/links", token=token,
                                 data={"mount": lmid, "path": "/newdir",
                                       "password": "", "expireSec": 3600,
                                       "maxDownloads": 0})
            dlink = json.loads(body) if code == 200 else {}
            dtok = dlink.get("token", "")
            check(code == 200 and dtok, "创建目录分享链接（%s）" % code)
            if dtok:
                code, body, _ = http("GET", base + "/s/m/" + dtok)
                check(code == 200 and "a.txt" in body and "sub" in body,
                      "目录分享列表页")
                child = urllib.parse.quote("/newdir/a.txt")
                code, body, _ = http("GET", base + "/s/m/" + dtok + "?path=" + child)
                check(code == 200 and body == "dir-a", "目录分享下载子文件")
                outside = urllib.parse.quote("/big.bin")
                check(http("GET", base + "/s/m/" + dtok + "?path=" + outside)[0] == 403,
                      "目录分享拒绝越界路径")
                links = json.loads(http("GET", base + "/api/mounts/links",
                                        token=token)[1])
                dl = next((l for l in links if l["token"] == dtok), None)
                check(dl is not None and dl["downloads"] == 1,
                      "目录浏览不计下载次数、文件下载计 1 次（%s）"
                      % (dl["downloads"] if dl else None))
                check(http("DELETE", base + "/api/mounts/links?token=" + dtok,
                           token=token)[0] == 200, "删除目录分享链接")

            code, body, _ = http("POST", base + "/api/mounts/links", token=token,
                                 data={"mount": lmid, "path": "/newdir",
                                       "password": "pw", "expireSec": 3600,
                                       "maxDownloads": 0})
            ptok = (json.loads(body) if code == 200 else {}).get("token", "")
            check(code == 200 and ptok, "创建带密码目录分享")
            if ptok:
                check(http("GET", base + "/s/m/" + ptok)[0] == 403,
                      "目录分享密码校验")
                check(http("GET", base + "/s/m/" + ptok + "?password=pw")[0] == 200,
                      "目录分享密码正确可访问")
                http("DELETE", base + "/api/mounts/links?token=" + ptok, token=token)

            # 目录打包下载（流式 ZIP）
            code, body, hdrs = http(
                "GET", base + "/api/mounts/zip?mount=%d&path=/newdir" % lmid,
                token=token, raw=True)
            check(code == 200 and body[:2] == b"PK" and
                  "zip" in hdrs.get("Content-Type", ""), "目录打包下载")
            if code == 200 and body[:2] == b"PK":
                import zipfile
                try:
                    zf = zipfile.ZipFile(io.BytesIO(body))
                    names = zf.namelist()
                    check("a.txt" in names and "sub/b.txt" in names,
                          "打包内容完整（%s）" % names)
                    check(zf.read("sub/b.txt") == b"dir-b", "打包文件内容一致")
                except Exception as exc:                 # noqa: BLE001
                    check(False, "打包文件可解析：%s" % exc)

            # 挂载 ACL：无配置默认可见；配置后按用户/写权限收敛
            http("POST", base + "/api/users", token=token,
                 data={"username": "mnt_a", "password": "Mnt123456", "role": "user"})
            http("POST", base + "/api/users", token=token,
                 data={"username": "mnt_b", "password": "Mnt123456", "role": "user"})
            code, body, _ = http("POST", base + "/api/login",
                                 {"username": "mnt_a", "password": "Mnt123456"})
            mta = json.loads(body).get("token", "") if code == 200 else ""
            code, body, _ = http("POST", base + "/api/login",
                                 {"username": "mnt_b", "password": "Mnt123456"})
            mtb = json.loads(body).get("token", "") if code == 200 else ""
            check(bool(mta) and bool(mtb), "创建挂载 ACL 测试用户")
            if mta and mtb:
                vis = json.loads(http("GET", base + "/api/mounts", token=mta)[1])
                check(not any(m["id"] == lmid for m in vis), "无 ACL 时本地文件夹仅管理员可见")
                check(http("POST", base + "/api/mounts/acl", token=token,
                           data={"mount": lmid,
                                 "acls": [{"type": "user", "name": "mnt_a",
                                           "write": False}]})[0] == 200,
                      "保存挂载 ACL（只读）")
                vis_a = json.loads(http("GET", base + "/api/mounts", token=mta)[1])
                vis_b = json.loads(http("GET", base + "/api/mounts", token=mtb)[1])
                check(any(m["id"] == lmid for m in vis_a), "被授权用户仍可见挂载")
                check(not any(m["id"] == lmid for m in vis_b), "未授权用户不可见挂载")
                check(http("GET", base + "/api/mounts/list?mount=%d&path=/" % lmid,
                           token=mta)[0] == 200, "被授权用户可浏览")
                check(http("POST", base + "/api/mounts/mkdir", token=mta,
                           data={"mount": lmid, "path": "/acl_no"})[0] == 403,
                      "只读授权不可建目录")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/hello.txt"
                           % lmid, token=mta, raw=True)[0] == 200,
                      "被授权用户可下载")
                check(http("POST", base + "/api/mounts/acl", token=token,
                           data={"mount": lmid,
                                 "acls": [{"type": "user", "name": "mnt_a",
                                           "write": True}]})[0] == 200,
                      "保存挂载 ACL（读写）")
                check(http("POST", base + "/api/mounts/mkdir", token=mta,
                           data={"mount": lmid, "path": "/acl_yes"})[0] == 201,
                      "读写授权可建目录")
                check(http("POST", base + "/api/mounts/acl", token=token,
                           data={"mount": lmid, "acls": []})[0] == 200,
                      "清空挂载 ACL")
                vis_b2 = json.loads(http("GET", base + "/api/mounts", token=mtb)[1])
                check(not any(m["id"] == lmid for m in vis_b2), "清空 ACL 后本地文件夹恢复仅管理员可见")
            http("DELETE", base + "/api/users?name=mnt_a", token=token)
            http("DELETE", base + "/api/users?name=mnt_b", token=token)

        mount_dir3 = os.path.join(work, "mountlocal3")
        os.makedirs(mount_dir3, exist_ok=True)
        ok_ro, ro_mount = create_mount("只读", "/readonly", "local",
                                       {"root": mount_dir3}, readonly=1)
        check(ok_ro and ro_mount is not None, "新增只读挂载")
        if ro_mount:
            check(http("PUT", base + "/api/mounts/upload?mount=%d&path=no.txt"
                       % ro_mount["id"], data=b"x", token=token,
                       headers={"Content-Type": "application/octet-stream"})[0] == 403,
                  "只读挂载拒绝上传")
            check(http("POST", base + "/api/mounts/mkdir", token=token,
                       data={"mount": ro_mount["id"], "path": "/no"})[0] == 403,
                  "只读挂载拒绝建目录")

        ok_dav, dav_mount = create_mount(
            "WebDAV", "/davm", "webdav",
            {"url": base + "/dav/public", "username": "admin",
             "password": current_password}, readonly=1)
        check(ok_dav and dav_mount is not None, "新增 WebDAV 挂载")
        if dav_mount:
            did = dav_mount["id"]
            code, body, _ = http("GET", base + "/api/mounts/list?mount=%d&path=/" % did,
                                 token=token)
            lm_names = [e["name"] for e in json.loads(body).get("entries", [])]
            check(code == 200 and any(n.endswith(".jpg") for n in lm_names),
                  "浏览 WebDAV 挂载（实际 %s）" % (lm_names[:3],))
            code, body, _ = http("GET", base + "/api/mounts/download?mount=%d&path=/docs/readme.txt"
                                 % did, token=token, raw=True)
            check(code == 200 and body == b"hello\n", "从 WebDAV 挂载下载")

        # WebDAV 挂载（读写）：验证驱动 WriteFile 分块 PUT
        ok_davw, davw_mount = create_mount(
            "WebDAV 读写", "/davmw", "webdav",
            {"url": base + "/dav/public", "username": "admin",
             "password": current_password}, readonly=0)
        check(ok_davw and davw_mount is not None, "新增读写 WebDAV 挂载")
        if davw_mount:
            dwid = davw_mount["id"]
            dav_big = bytes((i * 89) % 251 for i in range(6 * 1024 * 1024 + 13))
            check(http("PUT", base + "/api/mounts/upload?mount=%d&path=/dav_big.bin"
                       % dwid, data=dav_big, token=token,
                       headers={"Content-Type": "application/octet-stream"})[0] == 201,
                  "WebDAV 挂载流式上传 6MB")
            check(http("GET", base + "/api/mounts/download?mount=%d&path=/dav_big.bin"
                       % dwid, token=token, raw=True)[1] == dav_big,
                  "WebDAV 挂载流式上传回读一致")

        if not args.skip_ftp:
            ok_ftp, ftp_mount = create_mount(
                "FTP", "/ftpm", "ftp",
                {"host": "127.0.0.1", "port": ftp_port, "username": "admin",
                 "password": current_password, "root": "/ftppub"}, readonly=1)
            check(ok_ftp and ftp_mount is not None, "新增 FTP 挂载")
            if ftp_mount:
                fid = ftp_mount["id"]
                code, body, _ = http("GET", base + "/api/mounts/list?mount=%d&path=/" % fid,
                                     token=token)
                fm_names = [e["name"] for e in json.loads(body).get("entries", [])]
                check(code == 200 and "pic.jpg" in fm_names,
                      "浏览 FTP 挂载（实际 %s）" % (fm_names[:3],))
                code, body, _ = http("GET",
                                     base + "/api/mounts/download?mount=%d&path=/docs/readme.txt"
                                     % fid, token=token, raw=True)
                check(code == 200 and body == b"hello\n", "从 FTP 挂载下载")

        if not args.skip_ftp:
            ok_ftpw, ftpw_mount = create_mount(
                "FTP 读写", "/ftpmw", "ftp",
                {"host": "127.0.0.1", "port": ftp_port, "username": "admin",
                 "password": current_password, "root": "/ftppub"}, readonly=0)
            check(ok_ftpw and ftpw_mount is not None, "新增读写 FTP 挂载")
            if ftpw_mount:
                fwid = ftpw_mount["id"]
                code, _, _ = http("PUT", base + "/api/mounts/upload?mount=%d&path=/ftp_up.txt"
                                  % fwid, data=b"ftp-upload", token=token,
                                  headers={"Content-Type": "application/octet-stream"})
                check(code == 201, "上传到 FTP 挂载")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/ftp_up.txt"
                           % fwid, token=token, raw=True)[1] == b"ftp-upload",
                      "FTP 上传后可下载")
                ftp_big = bytes((i * 83) % 251 for i in range(6 * 1024 * 1024 + 31))
                check(http("PUT", base + "/api/mounts/upload?mount=%d&path=/ftp_big.bin"
                           % fwid, data=ftp_big, token=token,
                           headers={"Content-Type": "application/octet-stream"})[0] == 201,
                      "FTP 流式上传 6MB（分块 STOR）")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/ftp_big.bin"
                           % fwid, token=token, raw=True)[1] == ftp_big,
                      "FTP 流式上传回读一致")
                check(http("POST", base + "/api/mounts/copy", token=token,
                           data={"mount": fwid, "from": "/ftp_big.bin",
                                 "to": "/ftp_copy.bin"})[0] == 201,
                      "FTP 挂载复制 6MB（流式下载到临时文件）")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/ftp_copy.bin"
                           % fwid, token=token, raw=True)[1] == ftp_big,
                      "FTP 挂载复制内容一致")

        # 阿里云盘驱动（OpenAPI 模拟，验证云盘集成主链路）
        aliyun_mock = MockAliyunDrive().start()
        try:
            ok_ali, ali_mount = create_mount(
                "阿里云盘", "/ali", "aliyun",
                {"refreshToken": "mock-refresh", "clientId": "cid",
                 "clientSecret": "csecret", "apiBase": aliyun_mock.base},
                readonly=0)
            check(ok_ali and ali_mount is not None, "新增阿里云盘挂载")
            if ali_mount:
                aid = ali_mount["id"]
                code, body, _ = http("GET", base + "/api/mounts/list?mount=%d&path=/" % aid,
                                     token=token)
                names = [e["name"] for e in json.loads(body).get("entries", [])]
                check(code == 200 and "docs" in names and "pic.jpg" in names,
                      "浏览阿里云盘根目录（%s）" % (names[:4],))
                code, body, _ = http("GET", base + "/api/mounts/list?mount=%d&path=/docs" % aid,
                                     token=token)
                names = [e["name"] for e in json.loads(body).get("entries", [])]
                check(code == 200 and "readme.txt" in names, "浏览阿里云盘子目录")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/docs/readme.txt"
                           % aid, token=token, raw=True)[1] == b"hello\n",
                      "下载阿里云盘文件")
                code, _, _ = http("PUT", base + "/api/mounts/upload?mount=%d&path=/up.txt"
                                  % aid, data=b"ali-upload", token=token,
                                  headers={"Content-Type": "application/octet-stream"})
                check(code == 201, "上传到阿里云盘")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/up.txt"
                           % aid, token=token, raw=True)[1] == b"ali-upload",
                      "阿里云盘上传后可下载")
                ali_big = bytes((i * 43) % 251 for i in range(6 * 1024 * 1024 + 9))
                check(http("PUT", base + "/api/mounts/upload?mount=%d&path=/ali_big.bin"
                           % aid, data=ali_big, token=token,
                           headers={"Content-Type": "application/octet-stream"})[0] == 201,
                      "阿里云盘流式上传 6MB（4MB 分片）")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/ali_big.bin"
                           % aid, token=token, raw=True)[1] == ali_big,
                      "阿里云盘流式上传回读一致")
                check(http("POST", base + "/api/mounts/mkdir", token=token,
                           data={"mount": aid, "path": "/newdir"})[0] == 201,
                      "阿里云盘建目录")
                check(http("POST", base + "/api/mounts/rename", token=token,
                           data={"mount": aid, "path": "/up.txt",
                                 "newName": "renamed.txt"})[0] == 200,
                      "阿里云盘重命名")
                check(http("POST", base + "/api/mounts/delete", token=token,
                           data={"mount": aid, "path": "/renamed.txt"})[0] == 200,
                      "阿里云盘删除")
        finally:
            aliyun_mock.stop()

        # OneDrive 驱动（Graph 模拟）
        onedrive_mock = MockOneDrive().start()
        try:
            ok_od, od_mount = create_mount(
                "OneDrive", "/od", "onedrive",
                {"refreshToken": "mock-od-refresh", "clientId": "cid",
                 "clientSecret": "csecret",
                 "apiBase": onedrive_mock.base + "/v1.0",
                 "oauthBase": onedrive_mock.base + "/oauth"}, readonly=0)
            check(ok_od and od_mount is not None, "新增 OneDrive 挂载")
            if od_mount:
                oid = od_mount["id"]
                code, body, _ = http("GET", base + "/api/mounts/list?mount=%d&path=/" % oid,
                                     token=token)
                names = [e["name"] for e in json.loads(body).get("entries", [])]
                check(code == 200 and "docs" in names and "pic.jpg" in names,
                      "浏览 OneDrive 根目录（%s）" % (names[:4],))
                code, body, _ = http("GET", base + "/api/mounts/list?mount=%d&path=/docs"
                                     % oid, token=token)
                names = [e["name"] for e in json.loads(body).get("entries", [])]
                check(code == 200 and "readme.txt" in names, "浏览 OneDrive 子目录")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/docs/readme.txt"
                           % oid, token=token, raw=True)[1] == b"hello\n",
                      "下载 OneDrive 文件")
                code, _, _ = http("PUT", base + "/api/mounts/upload?mount=%d&path=/up.txt"
                                  % oid, data=b"od-upload", token=token,
                                  headers={"Content-Type": "application/octet-stream"})
                check(code == 201, "上传到 OneDrive")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/up.txt"
                           % oid, token=token, raw=True)[1] == b"od-upload",
                      "OneDrive 上传后可下载")
                od_big = bytes((i * 47) % 251 for i in range(6 * 1024 * 1024 + 11))
                check(http("PUT", base + "/api/mounts/upload?mount=%d&path=/od_big.bin"
                           % oid, data=od_big, token=token,
                           headers={"Content-Type": "application/octet-stream"})[0] == 201,
                      "OneDrive 流式上传 6MB（上传会话分片）")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/od_big.bin"
                           % oid, token=token, raw=True)[1] == od_big,
                      "OneDrive 流式上传回读一致")
                check(http("POST", base + "/api/mounts/mkdir", token=token,
                           data={"mount": oid, "path": "/newdir"})[0] == 201,
                      "OneDrive 建目录")
                check(http("POST", base + "/api/mounts/rename", token=token,
                           data={"mount": oid, "path": "/up.txt",
                                 "newName": "renamed.txt"})[0] == 200,
                      "OneDrive 重命名")
                check(http("POST", base + "/api/mounts/delete", token=token,
                           data={"mount": oid, "path": "/renamed.txt"})[0] == 200,
                      "OneDrive 删除")
        finally:
            onedrive_mock.stop()

        # Google Drive 驱动（Drive v3 模拟）
        google_mock = MockGoogleDrive().start()
        try:
            ok_gd, gd_mount = create_mount(
                "GoogleDrive", "/gd", "google",
                {"refreshToken": "mock-g-refresh", "clientId": "cid",
                 "clientSecret": "csecret",
                 "apiBase": google_mock.base + "/drive/v3",
                 "uploadBase": google_mock.base + "/upload/drive/v3",
                 "oauthBase": google_mock.base + "/oauth/token"}, readonly=0)
            check(ok_gd and gd_mount is not None, "新增 Google Drive 挂载")
            if gd_mount:
                gid = gd_mount["id"]
                code, body, _ = http("GET", base + "/api/mounts/list?mount=%d&path=/" % gid,
                                     token=token)
                names = [e["name"] for e in json.loads(body).get("entries", [])]
                check(code == 200 and "docs" in names and "pic.jpg" in names,
                      "浏览 Google Drive 根目录（%s）" % (names[:4],))
                code, body, _ = http("GET", base + "/api/mounts/list?mount=%d&path=/docs"
                                     % gid, token=token)
                names = [e["name"] for e in json.loads(body).get("entries", [])]
                check(code == 200 and "readme.txt" in names, "浏览 Google Drive 子目录")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/docs/readme.txt"
                           % gid, token=token, raw=True)[1] == b"hello\n",
                      "下载 Google Drive 文件")
                code, _, _ = http("PUT", base + "/api/mounts/upload?mount=%d&path=/up.txt"
                                  % gid, data=b"gd-upload", token=token,
                                  headers={"Content-Type": "application/octet-stream"})
                check(code == 201, "上传到 Google Drive")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/up.txt"
                           % gid, token=token, raw=True)[1] == b"gd-upload",
                      "Google Drive 上传后可下载")
                gd_big = bytes((i * 59) % 251 for i in range(6 * 1024 * 1024 + 17))
                check(http("PUT", base + "/api/mounts/upload?mount=%d&path=/gd_big.bin"
                           % gid, data=gd_big, token=token,
                           headers={"Content-Type": "application/octet-stream"})[0] == 201,
                      "Google Drive 流式上传 6MB（可续传分片）")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/gd_big.bin"
                           % gid, token=token, raw=True)[1] == gd_big,
                      "Google Drive 流式上传回读一致")
                check(http("POST", base + "/api/mounts/mkdir", token=token,
                           data={"mount": gid, "path": "/newdir"})[0] == 201,
                      "Google Drive 建目录")
                check(http("POST", base + "/api/mounts/rename", token=token,
                           data={"mount": gid, "path": "/up.txt",
                                 "newName": "renamed.txt"})[0] == 200,
                      "Google Drive 重命名")
                check(http("POST", base + "/api/mounts/delete", token=token,
                           data={"mount": gid, "path": "/renamed.txt"})[0] == 200,
                      "Google Drive 删除")
        finally:
            google_mock.stop()

        # 百度网盘驱动（xpan 模拟）
        baidu_mock = MockBaiduPan().start()
        try:
            ok_bd, bd_mount = create_mount(
                "百度网盘", "/bd", "baidu",
                {"refreshToken": "mock-bd-refresh", "clientId": "cid",
                 "clientSecret": "csecret",
                 "apiBase": baidu_mock.base,
                 "uploadBase": baidu_mock.base,
                 "oauthBase": baidu_mock.base + "/oauth/2.0/token"}, readonly=0)
            check(ok_bd and bd_mount is not None, "新增百度网盘挂载")
            if bd_mount:
                bid = bd_mount["id"]
                code, body, _ = http("GET", base + "/api/mounts/list?mount=%d&path=/" % bid,
                                     token=token)
                names = [e["name"] for e in json.loads(body).get("entries", [])]
                check(code == 200 and "docs" in names and "pic.jpg" in names,
                      "浏览百度网盘根目录（%s）" % (names[:4],))
                code, body, _ = http("GET", base + "/api/mounts/list?mount=%d&path=/docs"
                                     % bid, token=token)
                names = [e["name"] for e in json.loads(body).get("entries", [])]
                check(code == 200 and "readme.txt" in names, "浏览百度网盘子目录")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/docs/readme.txt"
                           % bid, token=token, raw=True)[1] == b"hello\n",
                      "下载百度网盘文件")
                code, _, _ = http("PUT", base + "/api/mounts/upload?mount=%d&path=/up.txt"
                                  % bid, data=b"bd-upload", token=token,
                                  headers={"Content-Type": "application/octet-stream"})
                check(code == 201, "上传到百度网盘")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/up.txt"
                           % bid, token=token, raw=True)[1] == b"bd-upload",
                      "百度网盘上传后可下载")
                bd_big = bytes((i * 67) % 251 for i in range(6 * 1024 * 1024 + 19))
                check(http("PUT", base + "/api/mounts/upload?mount=%d&path=/bd_big.bin"
                           % bid, data=bd_big, token=token,
                           headers={"Content-Type": "application/octet-stream"})[0] == 201,
                      "百度网盘流式上传 6MB（流式 MD5 + superfile2 分片）")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/bd_big.bin"
                           % bid, token=token, raw=True)[1] == bd_big,
                      "百度网盘流式上传回读一致")
                check(http("POST", base + "/api/mounts/mkdir", token=token,
                           data={"mount": bid, "path": "/newdir"})[0] == 201,
                      "百度网盘建目录")
                check(http("POST", base + "/api/mounts/rename", token=token,
                           data={"mount": bid, "path": "/up.txt",
                                 "newName": "renamed.txt"})[0] == 200,
                      "百度网盘重命名")
                check(http("POST", base + "/api/mounts/delete", token=token,
                           data={"mount": bid, "path": "/renamed.txt"})[0] == 200,
                      "百度网盘删除")
        finally:
            baidu_mock.stop()

        # 123pan 驱动（web API 模拟；上传暂不支持）
        pan123_mock = Mock123Pan().start()
        try:
            ok_pan, pan_mount = create_mount(
                "123pan", "/pan123", "123pan",
                {"username": "user", "password": "pass",
                 "apiBase": pan123_mock.base + "/b/api",
                 "loginBase": pan123_mock.base + "/api"}, readonly=0)
            check(ok_pan and pan_mount is not None, "新增 123pan 挂载")
            if pan_mount:
                pid = pan_mount["id"]
                code, body, _ = http("GET", base + "/api/mounts/list?mount=%d&path=/" % pid,
                                     token=token)
                names = [e["name"] for e in json.loads(body).get("entries", [])]
                check(code == 200 and "docs" in names and "pic.jpg" in names,
                      "浏览 123pan 根目录（%s）" % (names[:4],))
                code, body, _ = http("GET", base + "/api/mounts/list?mount=%d&path=/docs"
                                     % pid, token=token)
                names = [e["name"] for e in json.loads(body).get("entries", [])]
                check(code == 200 and "readme.txt" in names, "浏览 123pan 子目录")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/docs/readme.txt"
                           % pid, token=token, raw=True)[1] == b"hello\n",
                      "下载 123pan 文件")
                up_body = b"hello 123pan upload"
                check(http("PUT", base + "/api/mounts/upload?mount=%d&path=/up.txt"
                           % pid, data=up_body, token=token,
                           headers={"Content-Type": "application/octet-stream"})[0]
                      == 201, "123pan 上传成功（upload_request + S3 PUT）")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/up.txt"
                           % pid, token=token, raw=True)[1] == up_body,
                      "123pan 上传内容回读一致")
                pan_big = bytes((i * 61) % 251 for i in range(6 * 1024 * 1024 + 5))
                check(http("PUT", base + "/api/mounts/upload?mount=%d&path=/pan_big.bin"
                           % pid, data=pan_big, token=token,
                           headers={"Content-Type": "application/octet-stream"})[0] == 201,
                      "123pan 流式上传 6MB（upload_request + S3 分段 PUT）")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/pan_big.bin"
                           % pid, token=token, raw=True)[1] == pan_big,
                      "123pan 流式上传回读一致")
                check(http("POST", base + "/api/mounts/mkdir", token=token,
                           data={"mount": pid, "path": "/newdir"})[0] == 201,
                      "123pan 建目录")
                check(http("POST", base + "/api/mounts/rename", token=token,
                           data={"mount": pid, "path": "/pic.jpg",
                                 "newName": "pic2.jpg"})[0] == 200,
                      "123pan 重命名")
                check(http("POST", base + "/api/mounts/delete", token=token,
                           data={"mount": pid, "path": "/pic2.jpg"})[0] == 200,
                      "123pan 删除")
        finally:
            pan123_mock.stop()

        # 夸克网盘驱动（Cookie 认证；上传暂不支持）
        quark_mock = MockQuark().start()
        try:
            ok_quark, quark_mount = create_mount(
                "夸克", "/quark", "quark",
                {"refreshToken": "mock-refresh", "appId": "mock-app",
                 "signKey": "mock-sign",
                 "apiBase": quark_mock.base + "/1/clouddrive"}, readonly=0)
            check(ok_quark and quark_mount is not None, "新增夸克网盘挂载")
            if quark_mount:
                qid = quark_mount["id"]
                code, body, _ = http("GET", base + "/api/mounts/list?mount=%d&path=/"
                                     % qid, token=token)
                names = [e["name"] for e in json.loads(body).get("entries", [])]
                check(code == 200 and "docs" in names and "pic.jpg" in names,
                      "浏览夸克网盘根目录（%s）" % (names[:4],))
                code, body, _ = http("GET", base + "/api/mounts/list?mount=%d&path=/docs"
                                     % qid, token=token)
                names = [e["name"] for e in json.loads(body).get("entries", [])]
                check(code == 200 and "readme.txt" in names, "浏览夸克网盘子目录")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/docs/readme.txt"
                           % qid, token=token, raw=True)[1] == b"hello\n",
                      "下载夸克网盘文件")
                check(http("POST", base + "/api/mounts/mkdir", token=token,
                           data={"mount": qid, "path": "/newdir"})[0] == 201,
                      "夸克网盘建目录")
                check(http("POST", base + "/api/mounts/rename", token=token,
                           data={"mount": qid, "path": "/pic.jpg",
                                 "newName": "pic2.jpg"})[0] == 200,
                      "夸克网盘重命名")
                check(http("POST", base + "/api/mounts/delete", token=token,
                           data={"mount": qid, "path": "/pic2.jpg"})[0] == 200,
                      "夸克网盘删除")
        finally:
            quark_mock.stop()

        # 115 开放平台驱动（Bearer token；上传走 OSS STS）
        pan115_mock = Mock115().start()
        try:
            ok_115, m115 = create_mount(
                "115", "/pan115", "115",
                {"accessToken": "mock-token", "refreshToken": "mock-refresh",
                 "apiBase": pan115_mock.base,
                 "passportBase": pan115_mock.base}, readonly=0)
            check(ok_115 and m115 is not None, "新增 115 网盘挂载")
            if m115:
                uid = m115["id"]
                code, body, _ = http("GET", base + "/api/mounts/list?mount=%d&path=/"
                                     % uid, token=token)
                names = [e["name"] for e in json.loads(body).get("entries", [])]
                check(code == 200 and "docs" in names and "pic.jpg" in names,
                      "浏览 115 根目录（%s）" % (names[:4],))
                code, body, _ = http("GET", base + "/api/mounts/list?mount=%d&path=/docs"
                                     % uid, token=token)
                names = [e["name"] for e in json.loads(body).get("entries", [])]
                check(code == 200 and "readme.txt" in names, "浏览 115 子目录")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/docs/readme.txt"
                           % uid, token=token, raw=True)[1] == b"hello\n",
                      "下载 115 文件")
                up_body = b"hello 115 upload"
                check(http("PUT", base + "/api/mounts/upload?mount=%d&path=/up.txt"
                           % uid, data=up_body, token=token,
                           headers={"Content-Type": "application/octet-stream"})[0]
                      == 201, "115 上传成功（init + OSS PutObject）")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/up.txt"
                           % uid, token=token, raw=True)[1] == up_body,
                      "115 上传内容回读一致")
                p115_big = bytes((i * 71) % 251 for i in range(6 * 1024 * 1024 + 3))
                check(http("PUT", base + "/api/mounts/upload?mount=%d&path=/p115_big.bin"
                           % uid, data=p115_big, token=token,
                           headers={"Content-Type": "application/octet-stream"})[0] == 201,
                      "115 流式上传 6MB（流式 SHA1 + OSS PutObject）")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/p115_big.bin"
                           % uid, token=token, raw=True)[1] == p115_big,
                      "115 流式上传回读一致")
                check(http("PUT", base + "/api/mounts/upload?mount=%d&path=/again.txt"
                           % uid, data=up_body, token=token,
                           headers={"Content-Type": "application/octet-stream"})[0]
                      == 201, "115 秒传（status=2）")
                check(http("POST", base + "/api/mounts/mkdir", token=token,
                           data={"mount": uid, "path": "/newdir"})[0] == 201,
                      "115 建目录")
                check(http("POST", base + "/api/mounts/rename", token=token,
                           data={"mount": uid, "path": "/pic.jpg",
                                 "newName": "pic2.jpg"})[0] == 200,
                      "115 重命名")
                check(http("POST", base + "/api/mounts/delete", token=token,
                           data={"mount": uid, "path": "/pic2.jpg"})[0] == 200,
                      "115 删除")
        finally:
            pan115_mock.stop()

        # SFTP 挂载（对本项目自带的 SFTP 服务端做真实联调）
        ok_sf, sf_mount = create_mount(
            "SFTP", "/sftpm", "sftp",
            {"host": "127.0.0.1", "port": sftp_port, "username": "admin",
             "password": current_password, "root": "/media"}, readonly=0)
        check(ok_sf and sf_mount is not None, "新增 SFTP 挂载")
        if sf_mount:
            sid = sf_mount["id"]
            code, body, _ = http("GET", base + "/api/mounts/list?mount=%d&path=/" % sid,
                                 token=token)
            names = [e["name"] for e in json.loads(body).get("entries", [])]
            check(code == 200 and "docs" in names and "pic.jpg" in names,
                  "浏览 SFTP 挂载（%s）" % (names[:4],))
            check(http("GET", base + "/api/mounts/download?mount=%d&path=/docs/readme.txt"
                       % sid, token=token, raw=True)[1] == b"hello\n",
                  "从 SFTP 挂载下载")
            code, _, _ = http("PUT", base + "/api/mounts/upload?mount=%d&path=/sftp_up.txt"
                              % sid, data=b"sftp-upload", token=token,
                              headers={"Content-Type": "application/octet-stream"})
            check(code == 201, "上传到 SFTP 挂载")
            check(http("GET", base + "/api/mounts/download?mount=%d&path=/sftp_up.txt"
                       % sid, token=token, raw=True)[1] == b"sftp-upload",
                  "SFTP 上传后可下载")
            sftp_big = bytes((i * 73) % 251 for i in range(6 * 1024 * 1024 + 23))
            check(http("PUT", base + "/api/mounts/upload?mount=%d&path=/sftp_big.bin"
                       % sid, data=sftp_big, token=token,
                       headers={"Content-Type": "application/octet-stream"})[0] == 201,
                  "SFTP 流式上传 6MB（临时文件直传）")
            check(http("GET", base + "/api/mounts/download?mount=%d&path=/sftp_big.bin"
                       % sid, token=token, raw=True)[1] == sftp_big,
                  "SFTP 流式上传回读一致")
            check(http("POST", base + "/api/mounts/copy", token=token,
                       data={"mount": sid, "from": "/sftp_big.bin",
                             "to": "/sftp_copy.bin"})[0] == 201,
                  "SFTP 挂载复制 6MB")
            check(http("GET", base + "/api/mounts/download?mount=%d&path=/sftp_copy.bin"
                       % sid, token=token, raw=True)[1] == sftp_big,
                  "SFTP 挂载复制内容一致")
            check(http("POST", base + "/api/mounts/mkdir", token=token,
                       data={"mount": sid, "path": "/sftpdir"})[0] == 201,
                  "SFTP 建目录")
            check(http("POST", base + "/api/mounts/rename", token=token,
                       data={"mount": sid, "path": "/sftp_up.txt",
                             "newName": "sftp_renamed.txt"})[0] == 200,
                  "SFTP 重命名")
            check(http("POST", base + "/api/mounts/delete", token=token,
                       data={"mount": sid, "path": "/sftp_renamed.txt"})[0] == 200,
                  "SFTP 删除")

        # SMB 挂载（对本项目自带的 SMB 服务端做真实联调）
        ok_smb, smb_mount = create_mount(
            "SMB", "/smbm", "smb",
            {"host": "127.0.0.1", "port": smb_port, "share": "smbpub",
             "username": "admin", "password": current_password}, readonly=0)
        check(ok_smb and smb_mount is not None, "新增 SMB 挂载")
        if smb_mount:
            sid = smb_mount["id"]
            code, body, _ = http("GET", base + "/api/mounts/list?mount=%d&path=/" % sid,
                                 token=token)
            names = [e["name"] for e in json.loads(body).get("entries", [])]
            check(code == 200 and "docs" in names and "pic.jpg" in names,
                  "浏览 SMB 挂载（%s）" % (names[:4],))
            check(http("GET", base + "/api/mounts/download?mount=%d&path=/docs/readme.txt"
                       % sid, token=token, raw=True)[1] == b"hello\n",
                  "从 SMB 挂载下载")
            code, _, _ = http("PUT", base + "/api/mounts/upload?mount=%d&path=/smb_up.txt"
                              % sid, data=b"smb-upload", token=token,
                              headers={"Content-Type": "application/octet-stream"})
            check(code == 201, "上传到 SMB 挂载")
            check(http("GET", base + "/api/mounts/download?mount=%d&path=/smb_up.txt"
                       % sid, token=token, raw=True)[1] == b"smb-upload",
                  "SMB 上传后可下载")
            smb_big = bytes((i * 79) % 251 for i in range(6 * 1024 * 1024 + 29))
            check(http("PUT", base + "/api/mounts/upload?mount=%d&path=/smb_big.bin"
                       % sid, data=smb_big, token=token,
                       headers={"Content-Type": "application/octet-stream"})[0] == 201,
                  "SMB 流式上传 6MB（文件 source 回调）")
            check(http("GET", base + "/api/mounts/download?mount=%d&path=/smb_big.bin"
                       % sid, token=token, raw=True)[1] == smb_big,
                  "SMB 流式上传回读一致")
            check(http("POST", base + "/api/mounts/copy", token=token,
                       data={"mount": sid, "from": "/smb_big.bin",
                             "to": "/smb_copy.bin"})[0] == 201,
                  "SMB 挂载复制 6MB")
            check(http("GET", base + "/api/mounts/download?mount=%d&path=/smb_copy.bin"
                       % sid, token=token, raw=True)[1] == smb_big,
                  "SMB 挂载复制内容一致")
            check(http("POST", base + "/api/mounts/mkdir", token=token,
                       data={"mount": sid, "path": "/smbdir"})[0] == 201,
                  "SMB 建目录")
            check(http("POST", base + "/api/mounts/rename", token=token,
                       data={"mount": sid, "path": "/smb_up.txt",
                             "newName": "smb_renamed.txt"})[0] == 200,
                  "SMB 重命名")
            check(http("POST", base + "/api/mounts/delete", token=token,
                       data={"mount": sid, "path": "/smb_renamed.txt"})[0] == 200,
                  "SMB 删除")

        # S3 对象存储驱动（MockS3）
        s3_mock = MockS3().start()
        try:
            ok_s3, s3_mount = create_mount(
                "S3", "/s3", "s3",
                {"endpoint": s3_mock.base, "region": "us-east-1",
                 "bucket": "test", "accessKey": "ak", "secretKey": "sk",
                 "pathStyle": True}, readonly=0)
            check(ok_s3 and s3_mount is not None, "新增 S3 挂载")
            if s3_mount:
                sid = s3_mount["id"]
                code, body, _ = http("GET", base + "/api/mounts/list?mount=%d&path=/" % sid,
                                     token=token)
                names = [e["name"] for e in json.loads(body).get("entries", [])]
                check(code == 200 and "docs" in names and "pic.jpg" in names,
                      "浏览 S3 根目录（%s）" % (names[:4],))
                code, body, _ = http("GET", base + "/api/mounts/list?mount=%d&path=/docs"
                                     % sid, token=token)
                names = [e["name"] for e in json.loads(body).get("entries", [])]
                check(code == 200 and "readme.txt" in names, "浏览 S3 子目录")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/docs/readme.txt"
                           % sid, token=token, raw=True)[1] == b"hello\n",
                      "下载 S3 文件")
                code, _, _ = http("PUT", base + "/api/mounts/upload?mount=%d&path=/up.txt"
                                  % sid, data=b"s3-upload", token=token,
                                  headers={"Content-Type": "application/octet-stream"})
                check(code == 201, "上传到 S3")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/up.txt"
                           % sid, token=token, raw=True)[1] == b"s3-upload",
                      "S3 上传后可下载")
                s3_big = bytes((i * 53) % 251 for i in range(6 * 1024 * 1024 + 7))
                check(http("PUT", base + "/api/mounts/upload?mount=%d&path=/s3_big.bin"
                           % sid, data=s3_big, token=token,
                           headers={"Content-Type": "application/octet-stream"})[0] == 201,
                      "S3 流式上传 6MB（分段 PUT + SigV4）")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/s3_big.bin"
                           % sid, token=token, raw=True)[1] == s3_big,
                      "S3 流式上传回读一致")
                check(http("POST", base + "/api/mounts/copy", token=token,
                           data={"mount": sid, "from": "/s3_big.bin",
                                 "to": "/s3_copy.bin"})[0] == 201,
                      "S3 挂载复制 6MB（分块读 + 流式写）")
                check(http("GET", base + "/api/mounts/download?mount=%d&path=/s3_copy.bin"
                           % sid, token=token, raw=True)[1] == s3_big,
                      "S3 挂载复制内容一致")
                check(http("POST", base + "/api/mounts/mkdir", token=token,
                           data={"mount": sid, "path": "/newdir"})[0] == 201,
                      "S3 建目录")
                check(http("POST", base + "/api/mounts/rename", token=token,
                           data={"mount": sid, "path": "/up.txt",
                                 "newName": "renamed.txt"})[0] == 200,
                      "S3 重命名")
                check(http("POST", base + "/api/mounts/delete", token=token,
                           data={"mount": sid, "path": "/renamed.txt"})[0] == 200,
                      "S3 删除")
        finally:
            s3_mock.stop()

        # 清理挂载（external-photos 是本用例登记的本地文件夹，单独保留断言）
        for mid in mount_ids:
            http("DELETE", base + "/api/mounts?id=%d" % mid, token=token)
        left = [m for m in json.loads(http("GET", base + "/api/mounts", token=token)[1])
                if m.get("name") != "external-photos"]
        check(len(left) == 0, "挂载已全部清理")

        # ---- HTTPS（管理面 TLS + 纯 HTTP 跳转端口）----
        if shutil.which("openssl"):
            # 端口去重：free_port 关闭后端口可能被重复分配
            used_ports = {web_port, ftp_port, sftp_port, smb_port}

            def alloc_port():
                while True:
                    p = free_port()
                    if p not in used_ports:
                        used_ports.add(p)
                        return p

            tls_port = alloc_port()
            redirect_port = alloc_port()
            cert_dir = os.path.join(work, "tls")
            os.makedirs(cert_dir, exist_ok=True)
            crt = os.path.join(cert_dir, "linas.crt")
            key = os.path.join(cert_dir, "linas.key")
            gen = subprocess.run(
                ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes",
                 "-keyout", key, "-out", crt, "-days", "2", "-subj", "/CN=127.0.0.1",
                 "-addext", "subjectAltName=IP:127.0.0.1"],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            if gen.returncode == 0:
                tls_conf = patch_web_listen(conf, tls_port)
                # 第二个实例：rdesk 端口不能与主实例冲突（模块初始化失败会退出进程）
                tls_conf = patch_section_setting(tls_conf, "RDesk", "port",
                                                 str(alloc_port()))
                tls_conf = patch_section_setting(tls_conf, "RDesk", "relayPort",
                                                 str(alloc_port()))
                tls_conf = patch_section_setting(
                    tls_conf, "Database", "file",
                    os.path.join(work, "data", "linas-tls.db"))
                tls_conf = patch_web_setting(tls_conf, "tls", "true")
                tls_conf = patch_web_setting(tls_conf, "tlsCert", crt)
                tls_conf = patch_web_setting(tls_conf, "tlsKey", key)
                tls_conf = patch_web_setting(tls_conf, "tlsRedirectPort", str(redirect_port))
                tls_conf_path = os.path.join(work, "linas-tls.conf")
                open(tls_conf_path, "w", encoding="utf-8").write(tls_conf)
                tls_log = open(os.path.join(work, "web-tls.log"), "w")
                tls_proc = subprocess.Popen(
                    [args.web, "--config", tls_conf_path, "--log-config",
                     os.path.join(os.path.abspath(args.conf).rsplit("/", 1)[0],
                                  "uvlogplus.properties")],
                    stdout=tls_log, stderr=subprocess.STDOUT, env=env)
                try:
                    up = wait_port(tls_port)
                    check(up, "linas-web HTTPS 监听 %d" % tls_port)
                    if up:
                        import ssl as ssl_mod
                        ctx = ssl_mod._create_unverified_context()
                        try:
                            with urllib.request.urlopen(
                                    "https://127.0.0.1:%d/api/health" % tls_port,
                                    timeout=20, context=ctx) as resp:
                                body = resp.read()
                                check(resp.status == 200 and b"status" in body,
                                      "HTTPS 请求可用（自签证书，校验关闭仅用于测试）")
                        except Exception as exc:              # noqa: BLE001
                            check(False, "HTTPS 请求异常: %s" % exc)
                        # 纯 HTTP 端口应 301 跳到 HTTPS（不跟随重定向：跳过去是自签证书）
                        class _NoRedirect(urllib.request.HTTPRedirectHandler):
                            def redirect_request(self, req, fp, code, msg, headers, newurl):
                                return None

                        opener = urllib.request.build_opener(_NoRedirect)
                        try:
                            with opener.open("http://127.0.0.1:%d/api/health" % redirect_port,
                                             timeout=20) as resp:
                                check(resp.status in (301, 302),
                                      "HTTP 跳转端口返回重定向（%s）" % resp.status)
                        except urllib.error.HTTPError as exc:
                            loc = exc.headers.get("Location", "")
                            check(exc.code == 301 and loc.startswith("https://"),
                                  "HTTP 跳转端口 301 → HTTPS（Location=%s）" % loc)
                        except Exception as exc:              # noqa: BLE001
                            check(False, "跳转端口异常: %s" % exc)
                finally:
                    tls_proc.terminate()
                    try:
                        tls_proc.wait(timeout=10)
                    except Exception:
                        tls_proc.kill()
                    tls_log.close()
            else:
                check(True, "跳过 HTTPS 用例（openssl 生成证书失败）")
        else:
            check(True, "跳过 HTTPS 用例（缺少 openssl）")

        # ---- 未授权 ----
        check(http("GET", base + "/api/files?share=public&path=")[0] == 401, "无凭据访问 -> 401")
        check(http("GET", base + "/api/media/file?path=/etc/passwd", token=token)[0] == 403,
              "媒体越权路径 -> 403")

        # ---- 共享控制套接字：单协议服务按各自套接字接收通知 ----
        for service in ("ftp", "sftp", "smb"):
            check(os.path.exists(f"{conf_path}.share-{service}.sock"),
                  f"{service} 控制套接字已创建")
        check(not os.path.exists(conf_path + ".restart"),
              "不再使用 .restart 标记文件")
        code, body, _ = http("POST", base + "/api/settings/restart", token=token,
                             data={"target": "share"})
        restarted = json.loads(body)
        check(code == 200 and restarted.get("ok") is True,
              "共享设置重启请求已接受（HTTP %s）" % code)
        for name, port in (("FTP", ftp_port), ("SFTP", sftp_port), ("SMB", smb_port)):
            check(wait_port(port), f"重启后 {name} 仍在监听")

        return 0 if not FAILED else 1
    finally:
        if proxy is not None:
            proxy.stop()
        if mock is not None:
            mock.stop()
        for p in procs:

            try:
                p.terminate()
                p.wait(timeout=10)
            except Exception:                             # noqa: BLE001
                try:
                    p.kill()
                except Exception:                         # noqa: BLE001
                    pass
        web_log.close()
        ftp_log.close()
        sftp_log.close()
        smb_log.close()
        if FAILED:
            for log_name in ("ftp.log", "sftp.log", "smb.log"):
                log_path = os.path.join(work, log_name)
                if os.path.exists(log_path):
                    print("\n---- " + log_name + " (tail) ----")
                    print(open(log_path, encoding="utf-8",
                               errors="replace").read()[-3000:])
            print("---- web.log (tail) ----")
            print(open(os.path.join(work, "web.log"), encoding="utf-8",
                       errors="replace").read()[-3000:])
        if args.keep_logs or FAILED:
            print("临时目录: " + work)
        else:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())

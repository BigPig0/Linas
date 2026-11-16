#!/usr/bin/env python3
"""通知通道端到端测试：Webhook（HTTP POST）+ SMTP（最小客户端）。

流程：
  1. 在本进程内起「假 Webhook」与「假 SMTP」两个服务端；
  2. 用临时配置启动 linas-web（两个通道都指向本地假服务端）；
  3. 创建一个必然失败的备份任务并执行 → 触发「备份失败」通知；
  4. 断言 Webhook 收到 JSON、SMTP 收到邮件（Subject/正文），并检查健康降级通知。

用法（ctest 自动调用）：
  python3 tests/e2e/notify.py --web build/Linas/bin/linas-web --conf conf/linas.conf
"""
import argparse
import http.server
import json
import os
import re
import shutil
import socket
import socketserver
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request


def patch_web_listen(conf, port):
    """把 [Web] 的 host/port 改为测试用回环地址，不依赖模板里的当前端口。"""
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

def free_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def patch_section_setting(conf, section, key, value):
    """替换指定 section 的某个键；不存在则插到段首（按行首匹配段头）。"""
    match = re.search(r"(?m)^\s*\[" + re.escape(section) + r"\]\s*$", conf)
    if match is None:
        return conf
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


def wait_port(port, timeout=20):
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=1):
                return True
        except OSError:
            time.sleep(0.2)
    return False


class Webhook(http.server.BaseHTTPRequestHandler):
    received = []

    def do_POST(self):                                   # noqa: N802
        length = int(self.headers.get("Content-Length", "0"))
        body = self.rfile.read(length)
        try:
            Webhook.received.append(json.loads(body))
        except Exception:                                # noqa: BLE001
            Webhook.received.append({"raw": body.decode(errors="replace")})
        self.send_response(204)
        self.end_headers()

    def log_message(self, *args):                        # noqa: D401
        pass


class SmtpHandler(socketserver.StreamRequestHandler):
    mails = []

    def handle(self):
        def reply(text):
            self.wfile.write((text + "\r\n").encode())

        reply("220 fake-smtp ready")
        in_data = False
        body = []
        while True:
            line = self.rfile.readline()
            if not line:
                break
            text = line.decode(errors="replace").rstrip("\r\n")
            if in_data:
                if text == ".":
                    in_data = False
                    SmtpHandler.mails.append("\n".join(body))
                    body = []
                    reply("250 queued")
                else:
                    body.append(text)
                continue
            cmd = text.upper()
            if cmd.startswith("EHLO"):
                reply("250-fake")
                reply("250 AUTH LOGIN PLAIN")
            elif cmd.startswith("AUTH LOGIN"):
                reply("334 VXNlcm5hbWU6")
            elif cmd.startswith("AUTH"):
                reply("235 ok")
            elif cmd.startswith("MAIL FROM"):
                reply("250 ok")
            elif cmd.startswith("RCPT TO"):
                reply("250 ok")
            elif cmd.startswith("DATA"):
                in_data = True
                reply("354 end with .")
            elif cmd.startswith("QUIT"):
                reply("221 bye")
                break
            else:
                reply("250 ok")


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
            payload = resp.read()
            return resp.status, payload.decode(errors="replace")
    except urllib.error.HTTPError as exc:
        return exc.code, exc.read().decode(errors="replace")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--web", required=True)
    ap.add_argument("--conf", required=True, help="conf/linas.conf 模板")
    ap.add_argument("--www", default="", help="静态前端目录（可选）")
    args = ap.parse_args()

    failures = []

    def check(cond, what):
        print(("  [ok]   " if cond else "  [FAIL] ") + what, flush=True)
        if not cond:
            failures.append(what)

    hook_port = free_port()
    smtp_port = free_port()
    web_port = free_port()

    hook = http.server.HTTPServer(("127.0.0.1", hook_port), Webhook)
    threading.Thread(target=hook.serve_forever, daemon=True).start()
    smtp = socketserver.ThreadingTCPServer(("127.0.0.1", smtp_port), SmtpHandler)
    smtp.daemon_threads = True
    threading.Thread(target=smtp.serve_forever, daemon=True).start()
    check(wait_port(hook_port) and wait_port(smtp_port), "假 Webhook / 假 SMTP 已监听")

    work = tempfile.mkdtemp(prefix="linas_notify_")
    conf_path = os.path.join(work, "linas.conf")
    conf = open(args.conf, encoding="utf-8").read()
    replacements = [
        ("file=./data/linas.db", "backend=sqlite\nfile=%s/linas.db" % work),
        ("scanDir=./media", "scanDir=%s/media" % work),
        ("thumbDir=./data/thumbs", "thumbDir=%s/thumbs" % work),
        ("ftpPort=2121", "ftpPort=0"), ("webdavPort=8081", "webdavPort=0"),
        ("sftpPort=2022", "sftpPort=0"), ("smbPort=1445", "smbPort=0"),
        ("webhook=", "webhook=http://127.0.0.1:%d/hook" % hook_port),
        ("smtpHost=", "smtpHost=127.0.0.1"),
        ("smtpPort=0", "smtpPort=%d" % smtp_port),
        ("mailFrom=", "mailFrom=nas@linas.local"),
        ("mailTo=", "mailTo=admin@linas.local"),
        ("adminPassword=", "adminPassword=Notify12345"),
        ("metricSampleInterval=300", "metricSampleInterval=2"),
    ]
    for old, new in replacements:
        conf = conf.replace(old, new)
    conf = patch_web_listen(conf, web_port)
    # rdesk 端口固定，与本机已运行的服务冲突时模块初始化会直接退出；
    # 测试统一改用临时端口。
    conf = patch_section_setting(conf, "RDesk", "port", str(free_port()))
    conf = patch_section_setting(conf, "RDesk", "relayPort", str(free_port()))
    conf = patch_section_setting(conf, "RDesk", "apiPort", "0")

    if args.www:
        conf = conf.replace("staticDir=./www", "staticDir=" + os.path.abspath(args.www))
    os.makedirs(os.path.join(work, "media"), exist_ok=True)
    open(conf_path, "w", encoding="utf-8").write(conf)

    log = open(os.path.join(work, "web.log"), "w")
    proc = subprocess.Popen(
        [args.web, "--config", conf_path, "--log-config",
         os.path.join(os.path.abspath(args.conf).rsplit("/", 1)[0], "uvlogplus.properties")],
        stdout=log, stderr=subprocess.STDOUT)
    base = "http://127.0.0.1:%d" % web_port
    try:
        check(wait_port(web_port), "linas-web 已监听")
        time.sleep(0.5)
        _, body = api_http("POST", base + "/api/login",
                       {"username": "admin", "password": "Notify12345"})
        token = json.loads(body)["token"]

        code, _ = api_http("POST", base + "/api/backup/tasks", token=token,
                       data={"name": "notify_fail", "source": os.path.join(work, "missing"),
                             "target": os.path.join(work, "bk"), "interval": 0,
                             "retryCount": 0, "enabled": True})
        check(code == 201, "创建失败任务")
        api_http("POST", base + "/api/backup/run", token=token, data={"name": "notify_fail"})

        deadline = time.time() + 20
        while time.time() < deadline:
            if any(m.get("title") == "备份失败: notify_fail" for m in Webhook.received) \
               and any("备份失败: notify_fail" in m for m in SmtpHandler.mails):
                break
            time.sleep(0.3)

        check(any(m.get("title") == "备份失败: notify_fail" for m in Webhook.received),
              "Webhook 收到备份失败通知")
        hook_msg = next((m for m in Webhook.received
                         if m.get("title") == "备份失败: notify_fail"), {})
        check(hook_msg.get("level") == "error" and "源目录" in hook_msg.get("body", ""),
              "Webhook JSON 含 level/body")
        check(any("备份失败: notify_fail" in m for m in SmtpHandler.mails),
              "SMTP 收到备份失败邮件")
        mail = next((m for m in SmtpHandler.mails if "备份失败: notify_fail" in m), "")
        check("Subject: 备份失败: notify_fail" in mail and "To: admin@linas.local" in mail,
              "邮件头（Subject/To）正确")

        # 健康降级边沿（失败任务已使 health=degraded，采样周期 2s）
        deadline = time.time() + 15
        while time.time() < deadline:
            if any(m.get("title") == "存储/备份状态降级" for m in Webhook.received):
                break
            time.sleep(0.3)
        check(any(m.get("title") == "存储/备份状态降级" for m in Webhook.received),
              "Webhook 收到健康降级通知")
        return 0 if not failures else 1
    finally:
        try:
            proc.terminate()
            proc.wait(timeout=10)
        except Exception:                                # noqa: BLE001
            proc.kill()
        log.close()
        hook.shutdown()
        smtp.shutdown()
        if failures:
            print("\n---- web.log (tail) ----")
            print(open(os.path.join(work, "web.log"), encoding="utf-8",
                       errors="replace").read()[-2500:])
            print("临时目录: " + work)
        else:
            shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())

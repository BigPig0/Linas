#!/usr/bin/env python3
"""CSP / 安全响应头静态检查。

管理页在 CSP `script-src 'self'` 下运行：不允许内联 <script> / 内联事件处理器；
首屏主题引导必须是外部脚本。所有原始 WriteHead 的头必须显式追加 SecurityHeaders()。
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
WEB = ROOT / "src" / "webapi"
FAIL = []


def fail(msg):
    FAIL.append(msg)


html = (ROOT / "www" / "index.html").read_text(encoding="utf-8")
for m in re.finditer(r"<script\b([^>]*)>", html, re.I):
    if "src=" not in m.group(1).lower():
        fail("index.html 存在内联 <script>，会被 script-src 'self' 拦截")
if 'src="/theme-init.js"' not in html:
    fail("index.html 未引用 /theme-init.js")
theme = ROOT / "www" / "theme-init.js"
if not theme.exists():
    fail("缺少 www/theme-init.js")
else:
    text = theme.read_text(encoding="utf-8")
    for token in ("linas_theme", "prefers-color-scheme"):
        if token not in text:
            fail("theme-init.js 缺少 " + token)

for f in (ROOT / "www" / "index.html", ROOT / "www" / "app.js"):
    text = f.read_text(encoding="utf-8")
    for m in re.finditer(r"\son[a-z]+\s*=\s*[\"']", text, re.I):
        fail("%s 存在内联事件处理器 %r" % (f.name, m.group(0)))

util = (WEB / "api_server_util.h").read_text(encoding="utf-8")
for token in ("Content-Security-Policy", "script-src 'self'", "frame-ancestors 'none'",
              "X-Frame-Options", "Referrer-Policy", "SetSecurityHeaders"):
    if token not in util:
        fail("api_server_util.h 缺少 " + token)

server = (WEB / "api_server.cpp").read_text(encoding="utf-8")
if not re.search(r"SetSecurityHeaders\(response\b", server):
    fail("api_server.cpp 未在请求入口调用 SetSecurityHeaders")

# 每个原始 WriteHead 附近都必须出现 SecurityHeaders()（头在调用前拼接或参数内追加）
for f in [WEB / "api_server_util.h"] + sorted(WEB.glob("*.cpp")):
    text = f.read_text(encoding="utf-8")
    for m in re.finditer(r"WriteHead\(", text):
        # +700/-600：多行参数缩进较深时（视频字幕分支）300 字符窗口会截断
        window = text[max(0, m.start() - 700):m.start() + 600]
        if "SecurityHeaders" not in window:
            fail("%s 的 WriteHead 未追加 SecurityHeaders" % f.name)

if FAIL:
    for msg in FAIL:
        print("FAIL: " + msg)
    sys.exit(1)
print("CSP / 安全响应头检查通过")

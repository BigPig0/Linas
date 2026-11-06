#!/usr/bin/env python3
"""下载 RustDesk 官方 Web 客户端引擎到本地（不依赖官方页面地址）。

只取 canvas Web 客户端需要的 js/dist/index.js + vendor.js、libs 和我们的
legacy.html/control-legacy.js；不取 Flutter 的 main.dart.js/CanvasKit/资源。
输出目录：$HOME/install/share/linas/rdesk-web
"""
import json, os, shutil, sys, urllib.request
from pathlib import Path

BASE = 'https://rustdesk.com/web/'
UA = 'Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 Chrome/120 Safari/537.36'
HERE = Path(__file__).resolve().parent
DEST = Path(sys.argv[1] if len(sys.argv) > 1 else
            os.path.expanduser('~/install/share/linas/rdesk-web'))

def fetch(rel):
    req = urllib.request.Request(BASE + rel.lstrip('/'), headers={'User-Agent': UA})
    with urllib.request.urlopen(req, timeout=60) as r:
        return r.read()

def save(rel, data):
    p = DEST / rel.lstrip('/')
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_bytes(data)

FILES = [
    'js/dist/index.js?v=8cf86a5e',
    'js/dist/vendor.js?v=97fc7629',
    'libs/stream/ponyfill.min.js?v=6b59433b',
    'libs/stream/StreamSaver.min.js?v=2d2e87e9',
    'libs/stream/mitm.html?v=b077b300',
    'libs/firebase-app.js?v=78279d7f',
    'libs/firebase-analytics.js?v=d311c148',
    'favicon.svg',
    'manifest.json',
    'version.json',
]

ok = fail = 0
for rel in FILES:
    try:
        save(rel.split('?')[0], fetch(rel))
        ok += 1
    except Exception as e:
        fail += 1
        print(f'fail {rel}: {e}', file=sys.stderr)

# 我们的页面/引导脚本
for name in ('legacy.html', 'control-legacy.js'):
    shutil.copy2(HERE / name, DEST / name)

print(f'web client: {ok} files ok, {fail} failed, dest={DEST}')

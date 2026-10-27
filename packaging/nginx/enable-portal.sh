#!/usr/bin/env bash
# 安装 nginx 静态服务主页，并把原来的 /（127.0.0.1:9090）迁到 /mihomo/。
# 用法：sudo packaging/nginx/enable-portal.sh
set -euo pipefail

[ "$(id -u)" -eq 0 ] || { echo "请用 sudo 运行：sudo $0" >&2; exit 1; }

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
HTML=/var/www/html/index.html
PORTAL=/etc/nginx/snippets/linas-portal.conf
SERVICES=/etc/nginx/snippets/linas-default-services.conf
STAMP="$(date +%Y%m%d-%H%M%S)"
backups=()

# 先确保 /linas 代理已安装（重复执行安全）
"$ROOT/packaging/nginx/enable-linas.sh"

install -m 0644 "$ROOT/packaging/nginx/portal.conf" "$PORTAL"
install -m 0644 "$ROOT/packaging/nginx/default-services.conf" "$SERVICES"

if [ -f "$HTML" ]; then
    cp -a "$HTML" "$HTML.bak.portal.$STAMP"
fi
install -m 0644 "$ROOT/packaging/nginx/index.html" "$HTML"

python3 - "$ROOT" "$STAMP" <<'PY'
import re
import sys
from pathlib import Path

root = Path(sys.argv[1])
stamp = sys.argv[2]
backups = []

def backup(path):
    p = Path(path)
    dst = p.with_name(p.name + ".bak.portal." + stamp)
    if p.exists():
        dst.write_bytes(p.read_bytes())
    backups.append((p, dst))

def add_include(path, snippet):
    p = Path(path)
    text = p.read_text(encoding="utf-8")
    marker = "include " + snippet + ";"
    if marker in text:
        return
    server = text.find("server {")
    if server < 0:
        raise SystemExit("找不到 server 块: " + path)
    pos = server + len("server {")
    text = text[:pos] + "\n    " + marker + text[pos:]
    p.write_text(text, encoding="utf-8")

myconfig = Path("/etc/nginx/sites-available/myconfig")
default = Path("/etc/nginx/sites-available/default")
for p in (myconfig, default):
    backup(p)

# 8000 端口：静态主页 + /mihomo/，替换原来的 location / -> 9090
text = myconfig.read_text(encoding="utf-8")
static = """        location / {
                try_files $uri $uri/ =404;
        }
"""
pattern = re.compile(r"(?ms)^[ \t]*location / \{.*?^[ \t]*\}[ \t]*\n")
text, count = pattern.subn(static, text, count=1)
if count != 1:
    raise SystemExit("无法定位 myconfig 的 location / 块")
# /nextcloud/ 恢复为 Docker Nextcloud 代理（容器映射 8081）
legacy = re.compile(r"(?ms)^[ \t]*location \^~ /nextcloud/ \{.*?^[ \t]*\}[ \t]*\n")
legacy_block = ("        location ^~ /nextcloud/ {\n"
                "                proxy_set_header Host $http_host;\n"
                "                proxy_set_header X-Real-IP $remote_addr;\n"
                "                proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;\n"
                "                proxy_set_header X-Forwarded-Proto $scheme;\n"
                "                proxy_http_version 1.1;\n"
                "                client_max_body_size 0;\n"
                "                proxy_request_buffering off;\n"
                "                proxy_read_timeout 3600s;\n"
                "                proxy_send_timeout 3600s;\n"
                "                proxy_pass http://127.0.0.1:8081/;\n"
                "        }\n")
text, legacy_count = legacy.subn(legacy_block, text, count=1)
if legacy_count == 1:
    print("/nextcloud/ 已恢复为 Docker Nextcloud 代理")
else:
    print("未找到旧 /nextcloud/ 块，跳过")
myconfig.write_text(text, encoding="utf-8")
add_include(str(myconfig), "/etc/nginx/snippets/linas-portal.conf")

# 80 端口：补上原 myconfig 的其它服务路径，以及同一主页
add_include(str(default), "/etc/nginx/snippets/linas-portal.conf")
add_include(str(default), "/etc/nginx/snippets/linas-default-services.conf")

Path("/tmp/linas-portal-backups.txt").write_text(
    "\n".join("%s\t%s" % (p, b) for p, b in backups), encoding="utf-8")
print("portal config updated")
PY

if ! nginx -t; then
    echo "nginx 配置检查失败，正在恢复原配置" >&2
    while IFS=$'\t' read -r file backup; do
        [ -n "$file" ] && cp -a "$backup" "$file"
    done < /tmp/linas-portal-backups.txt
    [ -f "$HTML.bak.portal.$STAMP" ] && cp -a "$HTML.bak.portal.$STAMP" "$HTML"
    nginx -t || true
    exit 1
fi
rm -f /tmp/linas-portal-backups.txt

systemctl reload nginx
echo "完成：http://<主机>/  （8000 端口同样使用该主页）"
echo "Mihomo 已迁移到：/mihomo/ ，控制台：/mihomo/ui/"

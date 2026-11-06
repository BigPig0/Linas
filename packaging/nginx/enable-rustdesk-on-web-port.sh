#!/usr/bin/env bash
# 路由器只有一个 Web 端口时：把 RustDesk WSS/API 挂到现有 nginx 的 8001 Web 端口。
#
# 用法（先确认 /etc/nginx/sites-available/myconfig 是现有 Web 端口对应站点）：
#   sudo /home/wll/code/Linas/packaging/nginx/enable-rustdesk-on-web-port.sh
#
# 效果：
#   * myconfig 的 8001 从 HTTP 改为 HTTPS（自签证书 /etc/nginx/ssl/rustdesk/）
#   * 引入 /api/ -> 21114、/ws/id -> 21118、/ws/relay -> 21119
#   * 外部端口不变；网页客户端 ID 服务器填 wss://域名:<现有外部 Web 端口>
#   * 管理页也变成 https://域名:<现有外部 Web 端口>/（首次需接受自签证书）
set -euo pipefail

CONF="/etc/nginx/sites-available/myconfig"
SNIPPET="/etc/nginx/snippets/rustdesk-wss-locations.conf"
HERE="$(cd "$(dirname "$0")" && pwd)"
CERT="/etc/nginx/ssl/rustdesk/rustdesk.crt"
KEY="/etc/nginx/ssl/rustdesk/rustdesk.key"

if [[ $EUID -ne 0 ]]; then
    echo "请用 sudo 运行：sudo $0" >&2
    exit 1
fi
if [[ ! -f "$CONF" ]]; then
    echo "找不到 $CONF" >&2
    exit 1
fi
if [[ ! -f "$CERT" || ! -f "$KEY" ]]; then
    echo "找不到证书 $CERT / $KEY" >&2
    exit 1
fi

install -m 0644 "$HERE/rustdesk-wss-locations.conf" "$SNIPPET"
BAK="$CONF.bak.rustdesk.$(date +%Y%m%d-%H%M%S)"
cp -a "$CONF" "$BAK"
echo "已备份: $BAK"

python3 - "$CONF" "$CERT" "$KEY" <<'PY'
import re
import sys

conf, cert, key = sys.argv[1:4]
lines = open(conf, encoding="utf-8").read().splitlines()
out = []
server_name_found = False
include_found = any("rustdesk-wss-locations.conf" in l for l in lines)
cert_found = any("ssl_certificate" in l and "rustdesk" in l for l in lines)
tls_listen_found = False

for line in lines:
    s = line.strip()
    if re.match(r"^listen\s+8001\s+default_server\s*;", s):
        out.append("    listen 8001 ssl default_server;")
        tls_listen_found = True
        continue
    if re.match(r"^listen\s+\[::\]:8001\s+default_server\s*;", s):
        out.append("    listen [::]:8001 ssl default_server;")
        tls_listen_found = True
        if not cert_found:
            out.append(f"    ssl_certificate     {cert};")
            out.append(f"    ssl_certificate_key {key};")
            out.append("    ssl_protocols TLSv1.2 TLSv1.3;")
            cert_found = True
        continue
    out.append(line)
    if re.match(r"^server_name\s+31486rn260\.qicp\.vip\s*;", s):
        server_name_found = True
        if not include_found:
            out.append("    include /etc/nginx/snippets/rustdesk-wss-locations.conf;")
            include_found = True

if not tls_listen_found:
    sys.exit("未找到 'listen 8001 default_server;'，请手动确认现有 Web 端口/站点。")
if not server_name_found:
    sys.exit("未找到 'server_name 31486rn260.qicp.vip;'，请手动确认站点。")

open(conf, "w", encoding="utf-8").write("\n".join(out) + "\n")
PY

echo "--- 修改后的 listen/证书/include ---"
grep -nE 'listen|ssl_certificate|rustdesk-wss-locations' "$CONF" || true

if ! nginx -t; then
    echo "nginx -t 失败，恢复备份 $BAK" >&2
    cp -a "$BAK" "$CONF"
    exit 1
fi
systemctl reload nginx
echo
echo "完成。现在访问：https://31486rn260.qicp.vip:<现有外部Web端口>/"
echo "网页客户端 ID 服务器：wss://31486rn260.qicp.vip:<现有外部Web端口>"
echo "首次浏览器需接受自签证书（证书 SAN 为 31486rn260.qicp.vip）。"

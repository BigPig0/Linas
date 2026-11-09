#!/usr/bin/env bash
# 安装/更新 Web 客户端静态页到 Linas www，并给 8443 server 增加 /rdesk-web/ 反代。
# 用法：
#   python3 Linas/packaging/rdesk-web/mirror.py
#   sudo Linas/packaging/rdesk-web/install.sh
set -euo pipefail
if [[ $EUID -ne 0 ]]; then
    echo "请用 sudo 运行：sudo $0" >&2
    exit 1
fi
SRC="${1:-/opt/linas/install/share/linas/rdesk-web}"
DST="/opt/linas/src/Linas/www/rdesk-web"
CONF="/etc/nginx/sites-available/rustdesk-wss.conf"
HERE="$(cd "$(dirname "$0")" && pwd)"

if [[ ! -f "$SRC/index.html" || ! -f "$SRC/js/dist/index.js" ]]; then
    echo "缺少 $SRC/index.html 或 js/dist/index.js，请先运行 mirror.py" >&2
    exit 1
fi

rm -rf "$DST"
mkdir -p "$DST"
# 拷贝镜像内容；排除 legacy（镜像下载的 Canvas 客户端页，已不再使用）与 firebase 根副本
find "$SRC" -type f \
    ! -name 'legacy.html' ! -name 'control-legacy.js' \
    ! -name 'firebase-app.js' ! -name 'firebase-analytics.js' -print0 |
    tar --null -T - -cf - | tar -C "$DST" -xf -
# control-flutter.js 是版本管理的引导脚本；安装时覆盖官方/镜像里的 control.js。
cp -a "$HERE/control-flutter.js" "$DST/control.js"
# 官方 Web 客户端每次更新后重新打补丁（幂等）；补丁脚本同时重建 .gz。
python3 "$HERE/patch-web.py" "$DST"
chown -R wll:wll "$DST" 2>/dev/null || true

if [[ -f "$CONF" ]] && ! grep -q 'location \^~ /rdesk-web/' "$CONF"; then
    cp -a "$CONF" "$CONF.bak.rdesk-web.$(date +%Y%m%d-%H%M%S)"
    python3 - "$CONF" <<'PY'
import sys
p=sys.argv[1]
s=open(p,encoding='utf-8').read()
loc='''    location ^~ /rdesk-web/ {
        proxy_pass http://127.0.0.1:8090/rdesk-web/;
        proxy_http_version 1.1;
        proxy_set_header Host $host;
        proxy_set_header X-Real-IP $remote_addr;
        proxy_set_header X-Forwarded-For $proxy_add_x_forwarded_for;
        proxy_set_header X-Forwarded-Proto $scheme;
        proxy_read_timeout 120s;
    }

'''
if 'location ^~ /rdesk-web/' not in s:
    # insert before the final fallback location / in the 8443 server
    idx=s.find('\n    # 兜底：wss://域名:8443/')
    if idx >= 0:
        s=s[:idx]+'\n'+loc+s[idx:]
    else:
        idx=s.find('\n    location / {')
        if idx >= 0:
            s=s[:idx]+'\n'+loc+s[idx:]
        else:
            s=s.rstrip()+'\n\n'+loc+'\n'
    open(p,'w',encoding='utf-8').write(s)
PY
fi

nginx -t
systemctl reload nginx
echo "已安装：$DST"
echo "网页控制入口：https://<域名>:<现有Web端口>/rdesk-web/index.html?id=<设备ID>"

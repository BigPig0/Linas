#!/usr/bin/env bash
# 把 Linas 的 /linas 反向代理接入本机 nginx。
# 用法：sudo packaging/nginx/enable-linas.sh
set -euo pipefail

[ "$(id -u)" -eq 0 ] || { echo "请用 sudo 运行：sudo $0" >&2; exit 1; }

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
SNIPPET=/etc/nginx/snippets/linas.conf
install -m 0644 "$ROOT/packaging/nginx/linas.conf" "$SNIPPET"

backups=()
# 默认处理 default（80）与本机 myconfig（8000）；可用 LINAS_NGINX_SITES 覆盖
SITES="${LINAS_NGINX_SITES:-default myconfig}"
for site in $SITES; do
    f="/etc/nginx/sites-available/$site"
    [ -f "$f" ] || continue
    if grep -q 'snippets/linas.conf' "$f"; then
        echo "已包含：$f"
        continue
    fi
    backup="$f.bak.linas.$(date +%Y%m%d-%H%M%S)"
    cp -a "$f" "$backup"
    backups+=("$f:$backup")
    awk '
        { print }
        !done && /^[[:space:]]*server[[:space:]]*\{/ {
            print "    include /etc/nginx/snippets/linas.conf;"
            done = 1
        }
    ' "$f" > "$f.linas.new"
    cat "$f.linas.new" > "$f"
    rm -f "$f.linas.new"
    echo "已接入：$f"
done

if ! nginx -t; then
    echo "nginx 配置检查失败，正在恢复原配置" >&2
    for pair in "${backups[@]}"; do
        cp -a "${pair#*:}" "${pair%%:*}"
    done
    nginx -t || true
    exit 1
fi

systemctl reload nginx
echo "完成：http://<主机>/linas/ （8000 端口同样生效）"

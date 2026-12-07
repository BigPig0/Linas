#!/usr/bin/env bash
# 用 Let's Encrypt 给 nginx 反代入口配置受信任证书（Linas 管理面 HTTPS）。
#
# 架构：浏览器 --TLS(nginx 8443, LE 证书)--> nginx --明文 HTTP--> linas-web 8090
#       （反代内部不重新加密，与现有 linas-https.conf / snippets/linas.conf 一致）
#
# 前提：
#   1) 域名的公网 DNS 指向本机出口（如花生壳 DDNS nas.example.com）；
#   2) 路由器把**外部 80 端口**转发到本机 80（Let's Encrypt HTTP-01 验证必需，
#      与外部业务端口 27080 无关，可同时并存）；
#   3) nginx 已启用 linas-https.conf（8443 站点），80 端口站点 root=/var/www/html。
#
# 用法（需 root）：
#   sudo bash scripts/letsencrypt-setup.sh [域名] [webroot]
# 例：
#   sudo bash scripts/letsencrypt-setup.sh nas.example.com /var/www/html
#
# 脚本完成的事：
#   1. certbot certonly --webroot 签发证书（失败则原样退出，不改 nginx）
#   2. 把 nginx 站点里的 ssl_certificate(→fullchain.pem)/ssl_certificate_key(→privkey.pem)
#      换成 LE 路径（幂等；nginx -t 失败会自动回滚）
#   3. 安装续期 deploy 钩子（自动 reload nginx；Ubuntu 的 certbot.timer 每天两次
#      自动检查续期，到期前 30 天内自动续）
set -eu

DOMAIN="${1:-nas.example.com}"
WEBROOT="${2:-/var/www/html}"
SITE="${3:-/etc/nginx/sites-available/linas-https.conf}"
LIVE_DIR="/etc/letsencrypt/live/$DOMAIN"

if [ "$(id -u)" != "0" ]; then
    echo "请用 sudo 运行（需要写 /etc/letsencrypt 与 /etc/nginx）" >&2
    exit 1
fi
if [ ! -f "$SITE" ]; then
    echo "nginx 站点不存在：$SITE" >&2
    exit 1
fi

echo "== 1/3 certbot 签发证书（webroot: $WEBROOT, 域名: $DOMAIN）=="
certbot certonly --webroot -w "$WEBROOT" -d "$DOMAIN" \
    --non-interactive --agree-tos --keep-until-expiring --expand

if [ ! -f "$LIVE_DIR/fullchain.pem" ]; then
    echo "签发失败：未找到 $LIVE_DIR/fullchain.pem" >&2
    echo "常见原因：外部 80 端口没有转发到本机 80（HTTP-01 验证连不进来）。" >&2
    echo "  → 在路由器把外部 80 转发到 192.168.x.x:80 后重试；" >&2
    echo "  → 或运营商封了 80：只能改用有 API 的自有域名做 DNS 验证。" >&2
    exit 1
fi
openssl x509 -in "$LIVE_DIR/fullchain.pem" -noout -subject -enddate

echo "== 2/3 替换 nginx 证书路径 =="
if grep -q "$LIVE_DIR" "$SITE"; then
    echo "已指向 LE 证书，跳过"
else
    cp "$SITE" "$SITE.bak.$(date +%Y%m%d-%H%M%S)"
    # ssl_certificate\s 不会误匹配 ssl_certificate_key（后者是 _ 连接）
    sed -i \
        -e "s#^\(\s*ssl_certificate\s\+\).\+;\$#\1$LIVE_DIR/fullchain.pem;#" \
        -e "s#^\(\s*ssl_certificate_key\s\+\).\+;\$#\1$LIVE_DIR/privkey.pem;#" \
        "$SITE"
    if ! nginx -t; then
        echo "nginx -t 失败，回滚"
        LATEST_BAK=$(ls -t "$SITE".bak.* | head -1)
        cp "$LATEST_BAK" "$SITE"
        nginx -t
        exit 1
    fi
fi

echo "== 3/3 reload nginx + 续期钩子 =="
systemctl reload nginx

HOOK=/etc/letsencrypt/renewal-hooks/deploy/linas-nginx-reload.sh
mkdir -p "$(dirname "$HOOK")"
cat > "$HOOK" <<EOF
#!/usr/bin/env bash
# 证书续期后自动重载 nginx（certbot 续期成功时自动调用）
systemctl reload nginx
EOF
chmod 755 "$HOOK"

echo
echo "完成。入口不变：https://$DOMAIN:27080/linas/（外网）"
echo "  或 https://<局域网IP>:8443/linas/（内网直连 8443，证书同样受信任）"
echo "续期：certbot.timer 每天自动检查；到期前 30 天自动续并 reload nginx。"
echo "检查定时器：systemctl list-timers | grep certbot"
echo "注意：若浏览器仍显示旧证书，强制刷新（Ctrl+Shift+R）或重开页面。"

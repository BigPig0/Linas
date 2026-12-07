#!/usr/bin/env bash
# 生成自签名证书（Linas 管理面 HTTPS 用）
#
# 用法：
#   bash scripts/gen-cert.sh [输出目录] [CN] [天数] [额外 SAN...]
# 例：
#   bash scripts/gen-cert.sh ./conf nas.local 3650
#   bash scripts/gen-cert.sh ./conf nas.local 3650 DNS:nas.example.com IP:10.0.0.5
#
# SAN 默认包含：CN、localhost、127.0.0.1，以及**本机主机名与全部本机 IP**
# （浏览器按「访问时用的地址」匹配 SAN；缺了会报「名称不匹配/不安全」，
#  例如从其它电脑用 https://192.168.x.x 访问时 SAN 里必须有这个 IP）。
#
# 自签证书默认不被任何电脑信任——要让所有电脑都显示「安全」：
#   1) 把生成的 linas.crt 导入每台客户端的「受信任的根证书颁发机构」；或
#   2) 用公网域名 + Let's Encrypt 等受信任 CA 的正式证书替换 linas.crt/linas.key。
# 生成后把 conf/linas.conf 的 [Web] 段改为：
#   tls=true
#   tlsCert=./conf/linas.crt
#   tlsKey=./conf/linas.key
# 并重启 linas-web（管理面「系统 → 重启 Web 监听」或重启进程）。
set -eu

OUT_DIR="${1:-./conf}"
CN="${2:-linas.local}"
DAYS="${3:-3650}"
EXTRA_SAN=("${@:4}")

if ! command -v openssl >/dev/null 2>&1; then
    echo "缺少 openssl，无法生成证书" >&2
    exit 1
fi

mkdir -p "$OUT_DIR"
CRT="$OUT_DIR/linas.crt"
KEY="$OUT_DIR/linas.key"

# 收集本机地址：主机名（DNS 名）+ 全部 IP（含 IPv4/IPv6，不含回环）
HOST_NAME=$(hostname 2>/dev/null || true)
HOST_IPS=()
if command -v hostname >/dev/null 2>&1; then
    while read -r tok; do
        [ -n "$tok" ] || continue
        HOST_IPS+=("$tok")
    done < <(hostname -I 2>/dev/null | tr ' ' '\n' | grep -v '^$' | grep -v '^127\.' || true)
fi

SAN="DNS:${CN},DNS:localhost,IP:127.0.0.1"
if [ -n "$HOST_NAME" ]; then
    SAN="${SAN},DNS:${HOST_NAME}"
fi
for ip in "${HOST_IPS[@]}"; do
    SAN="${SAN},IP:${ip}"
done
for s in "${EXTRA_SAN[@]}"; do
    SAN="${SAN},${s}"
done

# 自签证书 + SAN（浏览器按 SAN 匹配，CN 仅旧客户端使用）
openssl req -x509 -newkey rsa:2048 -nodes \
    -keyout "$KEY" -out "$CRT" -days "$DAYS" \
    -subj "/CN=$CN" \
    -addext "subjectAltName=$SAN" 2>/dev/null

chmod 600 "$KEY"
echo "已生成："
echo "  证书 $CRT"
echo "  私钥 $KEY（权限 600）"
echo "  CN=$CN，有效期 ${DAYS} 天"
echo "  SAN=$SAN"
echo
echo "在 conf/linas.conf 的 [Web] 段加入："
echo "  tls=true"
echo "  tlsCert=$CRT"
echo "  tlsKey=$KEY"
echo "  tlsRedirectPort=8080     # 可选：纯 HTTP 端口，301 跳到 HTTPS"
echo
echo "提示：自签证书不被客户端默认信任，从其它电脑访问会显示「不安全」。"
echo "  消除方法：把 $CRT 导入客户端「受信任的根证书颁发机构」，"
echo "  或改用受信任 CA 签发的正式证书（如 Let's Encrypt）。"

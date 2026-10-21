#!/usr/bin/env bash
# 生成自签名证书（Linas 管理面 HTTPS 用）
#
# 用法：
#   bash scripts/gen-cert.sh [输出目录] [CN] [天数]
# 例：
#   bash scripts/gen-cert.sh ./conf nas.local 3650
#
# 生成后把 conf/linas.conf 的 [Web] 段改为：
#   tls=true
#   tlsCert=./conf/linas.crt
#   tlsKey=./conf/linas.key
# 并重启 linas-web（管理面「系统 → 重启 Web 监听」或重启进程）。
set -eu

OUT_DIR="${1:-./conf}"
CN="${2:-linas.local}"
DAYS="${3:-3650}"

if ! command -v openssl >/dev/null 2>&1; then
    echo "缺少 openssl，无法生成证书" >&2
    exit 1
fi

mkdir -p "$OUT_DIR"
CRT="$OUT_DIR/linas.crt"
KEY="$OUT_DIR/linas.key"

# 自签证书 + SAN（IP 与 DNS 都带上，否则浏览器会报「名称不匹配」）
openssl req -x509 -newkey rsa:2048 -nodes \
    -keyout "$KEY" -out "$CRT" -days "$DAYS" \
    -subj "/CN=$CN" \
    -addext "subjectAltName=DNS:$CN,DNS:localhost,IP:127.0.0.1" 2>/dev/null

chmod 600 "$KEY"
echo "已生成："
echo "  证书 $CRT"
echo "  私钥 $KEY（权限 600）"
echo "  CN=$CN，有效期 ${DAYS} 天"
echo
echo "在 conf/linas.conf 的 [Web] 段加入："
echo "  tls=true"
echo "  tlsCert=$CRT"
echo "  tlsKey=$KEY"
echo "  tlsRedirectPort=8080     # 可选：纯 HTTP 端口，301 跳到 HTTPS"

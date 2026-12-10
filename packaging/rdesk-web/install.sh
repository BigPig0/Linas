#!/usr/bin/env bash
# 安装/更新 Web 客户端静态页到 Linas www（不涉及任何反向代理配置）。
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


echo "已安装：$DST"
echo "网页控制入口：https://<域名>:<现有Web端口>/rdesk-web/index.html?id=<设备ID>"

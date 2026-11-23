#!/usr/bin/env bash
# Linas 发行包构建：把 cmake 安装前缀打包成可直接部署的 tarball。
#
# 产物（默认 dist/）：
#   linas-<版本>-<日期>-x86_64.tar.xz
#     ├── README            # 三步快速开始
#     ├── VERSION
#     ├── SHA256SUMS
#     ├── install.sh        # 部署脚本（不覆盖已有 conf）
#     └── prefix/           # 标准前缀布局：bin/ etc/linas/ share/linas/www
#                           #                 share/doc/Linas/ share/linas/systemd/
#
# 用法：
#   bash scripts/package.sh                # 构建 bin/ 后打包
#   bash scripts/package.sh --skip-build   # 复用已构建的 bin/
#   VERSION=0.2.0 bash scripts/package.sh  # 覆盖版本号
#
# 说明：打包只依赖已构建的 build 目录 + 仓库内的 conf/www/doc/systemd，
#       不做额外安装；产物可用 `tar -xJf ... && sudo ./install.sh --prefix /opt/linas` 部署。
set -u -o pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
INSTALL="${INSTALL_PREFIX:-$HOME/install}"
BUILD_ROOT="${BUILD_ROOT:-$ROOT/../build}"
BUILD="$BUILD_ROOT/Linas"
OUT_DIR="${OUT_DIR:-$ROOT/dist}"
VERSION="${VERSION:-$(sed -n 's/.*return "\([0-9][^"]*\)".*/\1/p' "$ROOT/src/core/log.cpp" | head -1)}"
[ -n "$VERSION" ] || VERSION="0.0.0"
ARCH="$(uname -m)"
DATE="$(date +%Y%m%d)"
SKIP_BUILD=0

for arg in "$@"; do
    case "$arg" in
        --skip-build) SKIP_BUILD=1 ;;
        -h|--help) sed -n '2,20p' "$0"; exit 0 ;;
        *) echo "未知参数: $arg" >&2; exit 2 ;;
    esac
done

step() { printf '\n\033[1m== %s ==\033[0m\n' "$*"; }

if [ "$SKIP_BUILD" = "0" ]; then
    step "构建（Release，-j1）"
    cmake -S "$ROOT" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release \
          -DCMAKE_INSTALL_PREFIX="$INSTALL" -DLINAS_BUILD_TESTS=ON \
          -DLINAS_COVERAGE=OFF > /tmp/linas_pkg_configure.log 2>&1 \
        || { echo "配置失败"; tail -20 /tmp/linas_pkg_configure.log; exit 1; }
    cmake --build "$BUILD" -j1 > /tmp/linas_pkg_build.log 2>&1 \
        || { echo "构建失败"; grep -a "error:" /tmp/linas_pkg_build.log | head -10; exit 1; }
    echo "  完成"
fi

step "生成安装前缀（cmake --install）"
STAGE="$(mktemp -d /tmp/linas_stage_XXXXXX)"
trap 'rm -rf "$STAGE"' EXIT
cmake --install "$BUILD" --prefix "$STAGE" > /tmp/linas_pkg_install.log 2>&1 \
    || { echo "安装失败"; tail -20 /tmp/linas_pkg_install.log; exit 1; }
for f in bin/linas-web bin/linas-share bin/linas-smb bin/linas-privd; do
    [ -x "$STAGE/$f" ] || { echo "缺少可执行文件: $f"; exit 1; }
done
echo "  bin: $(ls "$STAGE/bin" | tr '\n' ' ')"

# 生成器自检：确认二进制可运行（避免把错误架构/缺库的产物发出去）
if "$STAGE/bin/linas-web" --help > /dev/null 2>&1 || [ $? -eq 0 ] || [ $? -eq 2 ]; then
    echo "  linas-web 可执行 ✓"
else
    echo "  警告: linas-web --help 返回异常（继续，但请确认目标机器架构/依赖）" >&2
fi

step "组装发行目录"
NAME="linas-${VERSION}-${DATE}-${ARCH}"
PKG="$STAGE/../${NAME}"
rm -rf "$PKG"
mkdir -p "$PKG"
cp -a "$STAGE" "$PKG/prefix"
cp "$ROOT/packaging/install.sh" "$PKG/install.sh"
chmod +x "$PKG/install.sh"
printf '%s\n' "$VERSION" > "$PKG/VERSION"

cat > "$PKG/README" <<EOF
Linas NAS ${VERSION}（${ARCH}，${DATE}）

快速开始（Linux，需 root 才能装 systemd 单元与创建运行用户）：
  1) tar -xJf ${NAME}.tar.xz && cd ${NAME}
  2) sudo ./install.sh --prefix /opt/linas --with-systemd
     （或用户目录：./install.sh --prefix ~/linas --no-user）
  3) sudo systemctl enable --now linas-privd linas-smb linas-web linas-share（若用了 --with-systemd）
     否则手工启动：
       /opt/linas/bin/linas-web   --config /opt/linas/conf/linas.conf --log-config /opt/linas/conf/uvlogplus.properties
       /opt/linas/bin/linas-share --config /opt/linas/conf/linas.conf --log-config /opt/linas/conf/uvlogplus.properties
       sudo /opt/linas/bin/linas-smb --config /opt/linas/conf/linas.conf --log-config /opt/linas/conf/uvlogplus.properties
       sudo /opt/linas/bin/linas-privd --socket /run/linas/priv.sock --socket-group linas --allow-uid <服务账号 uid>
  4) 浏览器打开 http://<主机>:8080/ —— 首次访问会引导设置管理员口令
     （conf 中 adminPassword 留空即启用引导；填了则直接创建该账号）

目录：prefix/bin 可执行程序；prefix/etc/linas 配置；prefix/share/linas/www 前端；
      prefix/share/doc/Linas 文档；prefix/share/linas/systemd 单元模板。
安装脚本把上述布局展开为：bin/ conf/ www/ doc/ data/ log/（与 systemd 的
WorkingDirectory 一致），**不会覆盖已存在的 conf 文件**。

依赖：libuv、mbedtls、zlib 等由构建机静态链接进二进制；运行机只需 glibc。
详见 doc/install.md。
EOF

step "计算校验和并打包"
( cd "$PKG" && find . -type f ! -name SHA256SUMS -print0 | sort -z | xargs -0 sha256sum > SHA256SUMS )
mkdir -p "$OUT_DIR"
TARBALL="$OUT_DIR/${NAME}.tar.xz"
tar -C "$(dirname "$PKG")" -cJf "$TARBALL" "$NAME"
rm -rf "$PKG"

printf '\n\033[32m发行包: %s（%s）\033[0m\n' "$TARBALL" "$(du -h "$TARBALL" | cut -f1)"
echo "内容："
tar -tJf "$TARBALL" | head -12
echo "  ...（共 $(tar -tJf "$TARBALL" | wc -l) 项）"

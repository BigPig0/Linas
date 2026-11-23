#!/usr/bin/env bash
# Linas 安装脚本：把已构建的前缀内容部署到目标目录，并创建运行用户/目录。
#
# 用法（在构建目录执行过 cmake --install 之后）：
#   sudo packaging/install.sh --prefix /opt/linas
#   sudo packaging/install.sh --prefix /opt/linas --with-systemd
#   packaging/install.sh --prefix ~/linas --no-user         # 用户目录安装（无需 root）
#
# 行为：
#   * 复制 bin/ 与 www/、doc/；
#   * conf/ 只在**目标不存在**时复制（避免覆盖已有配置）；
#   * 创建 data/ 与 log/ 目录并赋权；
#   * --with-systemd 时安装 unit 并提示 daemon-reload（需 root）。
set -u -o pipefail

PREFIX_DEFAULT="${PREFIX:-/opt/linas}"
PREFIX=""
WITH_SYSTEMD=0
CREATE_USER=1
SRC=""

usage() {
    sed -n '2,16p' "$0"
    exit "${1:-0}"
}

while [ $# -gt 0 ]; do
    case "$1" in
        --prefix) PREFIX="$2"; shift 2 ;;
        --src) SRC="$2"; shift 2 ;;
        --with-systemd) WITH_SYSTEMD=1; shift ;;
        --no-user) CREATE_USER=0; shift ;;
        -h|--help) usage 0 ;;
        *) echo "未知参数: $1" >&2; usage 1 ;;
    esac
done

[ -n "$PREFIX" ] || PREFIX="$PREFIX_DEFAULT"
# 脚本所在目录：发行包里是解压根目录（与 prefix/ 同级），源码树里是 packaging/
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
if [ -z "$SRC" ]; then
    if [ -d "$SCRIPT_DIR/prefix" ]; then
        SRC="$SCRIPT_DIR/prefix"          # 发行包
    elif [ -d "$SCRIPT_DIR/stage" ]; then
        SRC="$SCRIPT_DIR/stage"           # 源码树 packaging/stage
    else
        SRC="$SCRIPT_DIR/../packaging/stage"
    fi
fi

if [ ! -d "$SRC" ]; then
    cat >&2 <<EOF
找不到安装内容: $SRC

请先生成安装内容（二选一）：
  1) 发行包：把本脚本与 prefix/ 放在同一目录（解压 tarball 即如此）
  2) 源码树：cmake --install <build-dir> --prefix "$SRC"，或用 --src 指定
EOF
    exit 1
fi

echo "== 安装到 $PREFIX（来源 $SRC）=="

# 标准前缀布局：bin/  etc/linas/  share/linas/www/  share/doc/Linas/  share/linas/systemd/
# 部署后统一为：bin/ conf/ www/ doc/ data/ log/（与 systemd unit 的 WorkingDirectory 一致）
copy_dir() {   # $1=源目录 $2=目标目录
    [ -d "$1" ] || return 0
    mkdir -p "$2"
    cp -a "$1/." "$2/"
    echo "  安装 $2/"
}

mkdir -p "$PREFIX"
copy_dir "$SRC/bin" "$PREFIX/bin"
copy_dir "$SRC/share/linas/www" "$PREFIX/www"
copy_dir "$SRC/share/doc/Linas" "$PREFIX/doc"

# 配置不覆盖：只复制目标缺失的文件
if [ -d "$SRC/etc/linas" ]; then
    mkdir -p "$PREFIX/conf"
    for f in "$SRC/etc/linas"/*; do
        [ -e "$f" ] || continue
        base="$(basename "$f")"
        if [ -e "$PREFIX/conf/$base" ]; then
            echo "  保留已有配置: $PREFIX/conf/$base"
        else
            cp -a "$f" "$PREFIX/conf/"
            echo "  安装配置: $PREFIX/conf/$base"
        fi
    done
fi

mkdir -p "$PREFIX/data" "$PREFIX/log" "$PREFIX/conf/authorized_keys.d"

if [ "$CREATE_USER" = "1" ] && [ "$(id -u)" = "0" ]; then
    if ! id linas >/dev/null 2>&1; then
        useradd --system --home-dir "$PREFIX" --shell /usr/sbin/nologin linas
        echo "  已创建系统用户 linas"
    fi
    chown -R linas:linas "$PREFIX/data" "$PREFIX/log"
elif [ "$(id -u)" != "0" ]; then
    echo "  （非 root：跳过创建用户；请确保当前用户对 $PREFIX/{data,log} 可写）"
fi

if [ "$WITH_SYSTEMD" = "1" ]; then
    if [ "$(id -u)" != "0" ]; then
        echo "  --with-systemd 需要 root" >&2
        exit 1
    fi
    UNIT_DIR=/etc/systemd/system
    for unit in linas-web.service linas-share.service linas-smb.service linas-privd.service; do
        src_unit="$SRC/share/linas/systemd/$unit"
        [ -f "$src_unit" ] || src_unit="$SCRIPT_DIR/systemd/$unit"
        [ -f "$src_unit" ] || src_unit="$ROOT/packaging/systemd/$unit"
        sed "s#/opt/linas#$PREFIX#g" "$src_unit" > "$UNIT_DIR/$unit"
        # 特权助手只接受服务账号：把模板里的占位 uid 换成 linas 用户真实 uid
        if [ "$unit" = "linas-privd.service" ]; then
            LINAS_UID="$(id -u linas 2>/dev/null || echo 1000)"
            LINAS_GROUP="$(id -gn linas 2>/dev/null || echo linas)"
            sed -i "s#--allow-uid 1000#--allow-uid $LINAS_UID#" "$UNIT_DIR/$unit"
            sed -i "s#--socket-group linas#--socket-group $LINAS_GROUP#" "$UNIT_DIR/$unit"
        fi
        echo "  安装 unit: $UNIT_DIR/$unit"
    done
    systemctl daemon-reload
    echo "  已 daemon-reload；启动：systemctl enable --now linas-privd linas-smb linas-web linas-share"
fi

echo
echo "完成。启动："
echo "  $PREFIX/bin/linas-web   --config $PREFIX/conf/linas.conf --log-config $PREFIX/conf/uvlogplus.properties"
echo "  $PREFIX/bin/linas-share --config $PREFIX/conf/linas.conf --log-config $PREFIX/conf/uvlogplus.properties"
echo "  $PREFIX/bin/linas-smb  --config $PREFIX/conf/linas.conf --log-config $PREFIX/conf/uvlogplus.properties   # 需 root（445）"
echo "  $PREFIX/bin/linas-privd --socket /run/linas/priv.sock --socket-group linas --allow-uid $(id -u linas 2>/dev/null || echo 1000)   # 需 root"
echo "首次启动若 conf 中 adminPassword 为空，浏览器打开 http://<host>:8080/ 会引导设置管理员口令。"
echo "SFTP 主机密钥（conf/ssh_host_rsa_key）在首次启动时自动生成（需要 ssh-keygen）。"

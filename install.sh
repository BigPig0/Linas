#!/usr/bin/env bash
# ============================================================================
# Linas 一键部署脚本
#
# 从 GitHub Releases 下载最新发行包（x86_64），交互式询问配置后完成部署：
#   * 安装目录（默认 /opt/linas）
#   * 数据存放路径（数据库/网盘/相册/缩略图/离线下载等，默认 <安装目录>/data）
#   * Web 管理端口（默认 8080）
#   * 管理员账号与口令（口令留空 = 首次访问网页时引导设置，推荐）
#   * 是否安装 systemd 服务（root 下默认是）
#
# 用法：
#   sudo bash install.sh                       # 全交互
#   sudo bash install.sh --yes                 # 全部用默认值（口令走首次引导）
#   sudo bash install.sh --prefix /srv/linas --port 80 --data-dir /mnt/disk1/linas
#
# 常用参数：
#   --prefix <目录>       安装目录
#   --data-dir <目录>     数据存放路径
#   --port <端口>         Web 管理端口
#   --admin-user <名字>   管理员用户名
#   --admin-password <口令> 管理员口令（留空 = 首次访问引导设置）
#   --systemd / --no-systemd  是否安装 systemd 服务
#   --release <tag>       指定版本（默认最新 Release）
#   --source <auto|gitee|github>
#                         发行包来源（默认 auto：先试 Gitee，失败自动回退 GitHub；
#                         两者文件名完全一致）
#   --repo <owner/name>   指定仓库（默认 BigPig0/Linas，Gitee 与 GitHub 同名同产物）
#   --yes                 非交互：未指定的配置全部用默认值
# ============================================================================
set -u -o pipefail

REPO="${LINAS_REPO:-BigPig0/Linas}"
SOURCE="${LINAS_SOURCE:-auto}"
RELEASE_TAG=""
ASSUME_YES=0
WANT_SYSTEMD=""
PREFIX=""
DATA_DIR=""
WEB_PORT=""
ADMIN_USER=""
ADMIN_PASSWORD=""

err() { printf '\033[31m错误: %s\033[0m\n' "$*" >&2; }
info() { printf '  %s\n' "$*"; }
step() { printf '\n\033[1m== %s ==\033[0m\n' "$*"; }

usage() { sed -n '2,28p' "$0"; exit "${1:-0}"; }

while [ $# -gt 0 ]; do
    case "$1" in
        --repo) REPO="$2"; shift 2 ;;
        --source) SOURCE="$2"; shift 2 ;;
        --release) RELEASE_TAG="$2"; shift 2 ;;
        --prefix) PREFIX="$2"; shift 2 ;;
        --data-dir) DATA_DIR="$2"; shift 2 ;;
        --port) WEB_PORT="$2"; shift 2 ;;
        --admin-user) ADMIN_USER="$2"; shift 2 ;;
        --admin-password) ADMIN_PASSWORD="$2"; shift 2 ;;
        --systemd) WANT_SYSTEMD=1; shift ;;
        --no-systemd) WANT_SYSTEMD=0; shift ;;
        --yes|-y) ASSUME_YES=1; shift ;;
        -h|--help) usage 0 ;;
        *) err "未知参数: $1"; usage 1 ;;
    esac
done

# ---- 基础环境检查 ----
command -v curl >/dev/null 2>&1 || { err "缺少 curl"; exit 1; }
command -v tar  >/dev/null 2>&1 || { err "缺少 tar"; exit 1; }
command -v xz   >/dev/null 2>&1 || { err "缺少 xz（xz-utils）"; exit 1; }
command -v sha256sum >/dev/null 2>&1 || { err "缺少 sha256sum"; exit 1; }

ARCH="$(uname -m)"
if [ "$ARCH" != "x86_64" ]; then
    err "当前发行包仅支持 x86_64（检测到 $ARCH）。如需其它架构请联系维护者。"
    exit 1
fi

# ---- 交互辅助：非 TTY 或 --yes 时直接用默认值 ----
ask() {            # ask <提示> <默认值> → REPLY
    local prompt="$1" default="$2"
    if [ "$ASSUME_YES" = "1" ] || [ ! -t 0 ]; then
        REPLY="$default"
        return 0
    fi
    read -r -p "$prompt [$default]: " REPLY
    [ -n "$REPLY" ] || REPLY="$default"
}

ask_secret() {     # ask_secret <提示> → REPLY（不回显）
    if [ "$ASSUME_YES" = "1" ] || [ ! -t 0 ]; then
        REPLY=""
        return 0
    fi
    read -r -s -p "$1（直接回车 = 首次访问网页时引导设置）: " REPLY
    echo
}

# ---- INI 键设置（awk 行级替换，值可含任意字符，不覆盖注释行）----
set_key() {        # set_key <文件> <section> <key> <value>
    local file="$1" sec="$2" key="$3" val="$4"
    if awk -v sec="[$sec]" -v key="$key" -v val="$val" '
        /^[ \t]*\[/ { line=$0; gsub(/^[ \t]+/, "", line); gsub(/[ \t]+$/, "", line); insec = (line == sec) }
        insec && !done && $0 ~ "^[ \t]*" key "=" { printf "%s=%s\n", key, val; done = 1; next }
        { print }
        END { exit (done ? 0 : 1) }
    ' "$file" > "$file.tmp"; then
        mv "$file.tmp" "$file"
    else
        rm -f "$file.tmp"
        return 1
    fi
}

# ============================================================================
step "1/4 获取最新发行包信息"
# ============================================================================
case "$SOURCE" in
    auto)   SOURCES="gitee github" ;;
    gitee)  SOURCES="gitee" ;;
    github) SOURCES="github" ;;
    *) err "--source 必须是 auto / gitee / github"; exit 1 ;;
esac
info "仓库: $REPO（来源: $SOURCE）"

# Gitee（api v5）与 GitHub（api.github.com）的 Release JSON 均含
# assets[].browser_download_url，且两边产物同名——解析逻辑共用。
API_JSON=""
USED_SRC=""
for src in $SOURCES; do
    case "$src" in
        gitee)  API_BASE="https://gitee.com/api/v5/repos/$REPO" ;;
        github) API_BASE="https://api.github.com/repos/$REPO" ;;
    esac
    if [ -n "$RELEASE_TAG" ]; then
        API_URL="$API_BASE/releases/tags/$RELEASE_TAG"
    else
        API_URL="$API_BASE/releases/latest"
    fi
    info "尝试 $src: $API_URL"
    if JSON="$(curl -fsSL --connect-timeout 15 --retry 2 "$API_URL" 2>/dev/null)" \
       && printf '%s' "$JSON" | grep -q 'browser_download_url'; then
        API_JSON="$JSON"
        USED_SRC="$src"
        break
    fi
    info "$src 不可用（无网络/无 Release），尝试下一个来源"
done
[ -n "$API_JSON" ] || { err "无法获取 Release 信息（来源: $SOURCES）。检查网络，或手动下载后离线安装"; exit 1; }
info "发行包来源: $USED_SRC"

JSON="$API_JSON"
TARBALL_URL="$(printf '%s' "$JSON" \
    | grep -o '"browser_download_url": *"[^"]*-x86_64\.tar\.xz"' \
    | head -1 | sed 's/.*"\(https[^"]*\)"/\1/')"
SHA_URL="$(printf '%s' "$JSON" \
    | grep -o '"browser_download_url": *"[^"]*-x86_64\.tar\.xz\.sha256"' \
    | head -1 | sed 's/.*"\(https[^"]*\)"/\1/')"
[ -n "$TARBALL_URL" ] || { err "Release 中未找到 x86_64 发行包"; exit 1; }
TARBALL_NAME="${TARBALL_URL##*/}"
info "发行包: $TARBALL_NAME"

# ============================================================================
step "2/4 询问部署配置"
# ============================================================================
ask "安装目录" "/opt/linas"; PREFIX="$REPLY"
ask "数据存放路径（数据库/网盘/相册/缩略图/离线下载）" "$PREFIX/data"; DATA_DIR="$REPLY"
ask "Web 管理端口" "8080"; WEB_PORT="$REPLY"
ask "管理员用户名" "admin"; ADMIN_USER="${REPLY:-admin}"
ask_secret "管理员口令"; [ -n "$REPLY" ] && ADMIN_PASSWORD="$REPLY"

if [ -z "$WANT_SYSTEMD" ]; then
    if [ "$(id -u)" = "0" ]; then
        ask "安装 systemd 服务（开机自启）" "yes"; [ "$REPLY" = "yes" ] && WANT_SYSTEMD=1 || WANT_SYSTEMD=0
    else
        WANT_SYSTEMD=0
        info "非 root：跳过 systemd，稍后手动启动"
    fi
fi
if [ "$WANT_SYSTEMD" = "1" ] && [ "$(id -u)" != "0" ]; then
    err "--systemd 需要 root（sudo）"; exit 1
fi

case "$DATA_DIR" in
    /*) ;; *) err "数据路径必须是绝对路径: $DATA_DIR"; exit 1 ;;
esac
[ "$WEB_PORT" =~ ^[0-9]+$ ] || { err "端口必须是数字: $WEB_PORT"; exit 1; }

IS_ROOT=0
[ "$(id -u)" = "0" ] && IS_ROOT=1

info "安装目录: $PREFIX"
info "数据目录: $DATA_DIR"
info "Web 端口: $WEB_PORT"
info "管理员:   $ADMIN_USER（口令 $([ -n "$ADMIN_PASSWORD" ] && echo '已设置' || echo '待首次访问引导设置')）"
info "systemd:  $([ "$WANT_SYSTEMD" = "1" ] && echo '是' || echo '否')"

# ============================================================================
step "3/4 下载并校验发行包"
# ============================================================================
WORKDIR="$(mktemp -d /tmp/linas-install.XXXXXX)"
trap 'rm -rf -- "$WORKDIR"' EXIT
info "下载 $TARBALL_URL"
curl -fL --connect-timeout 30 --retry 3 -o "$WORKDIR/$TARBALL_NAME" "$TARBALL_URL" \
    || { err "下载失败"; exit 1; }
if [ -n "$SHA_URL" ]; then
    curl -fL --connect-timeout 30 --retry 3 -o "$WORKDIR/$TARBALL_NAME.sha256" "$SHA_URL" \
        && (cd "$WORKDIR" && sha256sum -c "$TARBALL_NAME.sha256") \
        || { err "SHA256 校验失败（文件损坏或被篡改）"; exit 1; }
    info "SHA256 校验通过"
else
    info "（Release 未提供 .sha256，跳过校验）"
fi
tar -xJf "$WORKDIR/$TARBALL_NAME" -C "$WORKDIR"
PKGDIR="$(find "$WORKDIR" -maxdepth 1 -type d -name 'linas-*' | head -1)"
[ -n "$PKGDIR" ] || { err "解压后未找到发行目录"; exit 1; }

# ============================================================================
step "4/4 安装与配置"
# ============================================================================
INNER_ARGS=(--prefix "$PREFIX")
if [ "$WANT_SYSTEMD" = "1" ]; then
    INNER_ARGS+=(--with-systemd)
elif [ "$IS_ROOT" = "0" ]; then
    INNER_ARGS+=(--no-user)
fi
bash "$PKGDIR/install.sh" "${INNER_ARGS[@]}" || { err "安装失败"; exit 1; }

CONF="$PREFIX/conf/linas.conf"
[ -f "$CONF" ] || { err "未找到配置文件 $CONF"; exit 1; }

# Web 端口与管理员
set_key "$CONF" "Web"  "port" "$WEB_PORT"          || info "提示: [Web] port 未写入（配置模板缺失该键）"
set_key "$CONF" "Auth" "adminUser" "$ADMIN_USER"   || info "提示: [Auth] adminUser 未写入"
if [ -n "$ADMIN_PASSWORD" ]; then
    set_key "$CONF" "Auth" "adminPassword" "$ADMIN_PASSWORD"
    chmod 600 "$CONF" 2>/dev/null || true
fi

# 数据路径：统一指到 DATA_DIR（数据库/网盘/相册/收件箱/缩略图/离线下载/存储池/公共共享）
DATA_KEYS="Database.file=$DATA_DIR/linas.db
Files.root=$DATA_DIR/files
Media.scanDir=$DATA_DIR/photos
Media.inboxDir=$DATA_DIR/inbox
Media.thumbDir=$DATA_DIR/thumbs
Media.uploadQueue=$DATA_DIR/media-queue.txt
Video.posterDir=$DATA_DIR/posters
Download.dataDir=$DATA_DIR/downloads
Storage.defaultPool=$DATA_DIR/pool
Share.public.path=$DATA_DIR/share/public"
printf '%s\n' "$DATA_KEYS" | while IFS= read -r kv; do
    sec_full="${kv%%=*}"      # 如 Share.public.path
    rest="${kv#*=}"           # 等号后的值
    sec="${sec_full%.*}"      # 按最后一个点拆分：Share.public（section 可含点）
    key="${sec_full##*.}"     # path
    val="$rest"
    set_key "$CONF" "$sec" "$key" "$val" || info "提示: [$sec] $key 未写入"
done

# 数据目录就位并赋权
mkdir -p "$DATA_DIR/files" "$DATA_DIR/photos" "$DATA_DIR/inbox" \
         "$DATA_DIR/share/public" "$DATA_DIR/downloads" \
         "$DATA_DIR/posters" "$DATA_DIR/thumbs" "$DATA_DIR/pool"
if [ "$IS_ROOT" = "1" ] && id linas >/dev/null 2>&1; then
    chown -R linas:linas "$DATA_DIR"
    info "数据目录已赋权给运行用户 linas"
fi

# systemd：启动（或重载新配置）
if [ "$WANT_SYSTEMD" = "1" ]; then
    systemctl daemon-reload 2>/dev/null || true
    systemctl enable linas-privd linas-web linas-share >/dev/null 2>&1 || true
    systemctl restart linas-privd linas-web linas-share 2>/dev/null \
        || systemctl start linas-privd linas-web linas-share 2>/dev/null \
        || info "服务启动失败，请检查：journalctl -u linas-web -e"
    info "服务已启动：systemctl status linas-web"
fi

# ============================================================================
printf '\n\033[32m安装完成。\033[0m\n'
echo "访问:     http://$(hostname -f 2>/dev/null || echo '<本机IP>'):$WEB_PORT/"
echo "管理入口: 用户 $ADMIN_USER$([ -z "$ADMIN_PASSWORD" ] && echo '，首次访问引导设置口令')"
if [ "$WANT_SYSTEMD" != "1" ]; then
    echo
    echo "手动启动（systemd 未安装）："
    echo "  cd $PREFIX"
    echo "  ./bin/linas-web   --config conf/linas.conf --log-config conf/uvlogplus.properties"
    echo "  ./bin/linas-share --config conf/linas.conf --log-config conf/uvlogplus.properties"
    echo "  sudo ./bin/linas-privd --socket /run/linas/priv.sock --socket-group linas --allow-uid \$(id -u linas)   # 需 root"
fi
echo
echo "数据目录: $DATA_DIR（配置文件 $CONF，可随时修改后重启服务生效）"

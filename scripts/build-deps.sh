#!/usr/bin/env bash
# ============================================================================
# build-deps.sh —— 从零构建 Linas 的全部第三方依赖到统一安装前缀
#
# 产物：$INSTALL_PREFIX 下的静态库与头文件（全部静态，最终二进制只依赖 glibc）。
#       Linas 构建时用同一前缀：cmake -DCMAKE_INSTALL_PREFIX=$INSTALL_PREFIX
#
# 用法：
#   bash scripts/build-deps.sh
#   INSTALL_PREFIX=/opt/linas-deps BUILD_ROOT=/tmp/deps bash scripts/build-deps.sh
#
# 环境变量：
#   INSTALL_PREFIX  依赖安装前缀（默认 $HOME/install）
#   BUILD_ROOT      中间构建目录（默认 $HOME/linas-deps-build）
#   JOBS            并行度（默认 1；此前并行构建在 mbedtls/ffmpeg 上出过问题）
#
# 内容与顺序：
#   1) 自研基础库源码（gitee.com/ztwlla，浅克隆 + 限流重试）：
#      thirdparty util utilc crypto uvlogplus uvnetplus ludb
#   2) thirdparty 内的直编库：zlib cjson hiredis rabbitmq-c pugixml sqlite3 lua+luapp
#   3) 上游库：openssl libuv mbedtls mariadb osip sodium nanopb x264 ffmpeg libtorrent
#   4) 自研库：util → utilc → crypto → uvlogplus → uvnetplus → ludb
#   5) 清理前缀内动态库 + 产物校验清单
#
# 幂等：每个组件先检查前缀内产物，已存在则跳过（配合 CI 缓存使用）。
# ============================================================================
set -u -o pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
INSTALL="${INSTALL_PREFIX:-$HOME/install}"
BUILD_ROOT="${BUILD_ROOT:-$HOME/linas-deps-build}"
REPOS="$BUILD_ROOT/repos"
TARBALLS="$BUILD_ROOT/tarballs"
SRCS="$BUILD_ROOT/src"
LOGS="$BUILD_ROOT/log"
JOBS="${JOBS:-1}"
T0=$(date +%s)

mkdir -p "$INSTALL" "$REPOS" "$TARBALLS" "$SRCS" "$LOGS"

# 统一编译参数（个别库会在此基础上追加）
FLAGS="-O2 -fPIC -DNDEBUG -DHAVE_UNISTD_H -D_LARGEFILE64_SOURCE=1"
export CFLAGS="$FLAGS"
export CXXFLAGS="$FLAGS"
export CC="${CC:-gcc}"
export CXX="${CXX:-g++}"

step() { printf '\n\033[1m== %s ==\033[0m\n' "$*"; }
log()  { printf '  %s\n' "$*"; }
die()  { echo "错误: $*" >&2; exit 1; }

# nasm 缺失时关闭 x86 汇编优化（CI 上装了 nasm，不受影响）
if command -v nasm >/dev/null 2>&1; then
    HAVE_NASM=1
else
    HAVE_NASM=0
    log "未检测到 nasm：x264/ffmpeg 将禁用 x86 汇编（仅影响速度，不影响功能）"
fi

# ---- 工具自检 ----
for t in gcc g++ cmake make ar git curl tar; do
    command -v "$t" >/dev/null 2>&1 || die "缺少工具: $t"
done

# nasm：加速 x264/ffmpeg 的 x86 汇编；缺失只影响速度，不致命（有 apt 就顺手装）
if ! command -v nasm >/dev/null 2>&1 && command -v apt-get >/dev/null 2>&1; then
    apt-get update -qq >/dev/null 2>&1 || true
    apt-get install -y -qq --no-install-recommends nasm >/dev/null 2>&1 || true
fi
command -v nasm >/dev/null 2>&1 || log "未检测到 nasm：x264/ffmpeg 将禁用 x86 汇编（仅影响速度，不影响功能）"

# mbedtls 4.x 构建期代码生成需要 jsonschema/jinja2。
# 补齐顺序：apt（云端 runner 可用且走内网源）→ pip（国内镜像）→ pip（默认源）
if ! python3 -c "import jsonschema, jinja2" >/dev/null 2>&1; then
    log "python3 缺少 jsonschema/jinja2（mbedtls 需要），尝试补齐"
    if command -v apt-get >/dev/null 2>&1; then
        apt-get update -qq >/dev/null 2>&1 || true
        apt-get install -y -qq --no-install-recommends \
            python3-jsonschema python3-jinja2 >/dev/null 2>&1 \
            || log "apt 安装 python 模块失败，转 pip"
    fi
    if ! python3 -c "import jsonschema, jinja2" >/dev/null 2>&1; then
        for mirror in https://pypi.tuna.tsinghua.edu.cn/simple \
                      https://mirrors.aliyun.com/pypi/simple/ \
                      ""; do
            [ -n "$mirror" ] && mirror_arg="-i $mirror" || mirror_arg=""
            python3 -m pip install --quiet $mirror_arg jsonschema jinja2 2>/dev/null && break
            python3 -m pip install --quiet --break-system-packages \
                $mirror_arg jsonschema jinja2 2>/dev/null && break
        done
    fi
    python3 -c "import jsonschema, jinja2" >/dev/null 2>&1 \
        || die "python3 缺少 jsonschema/jinja2（apt 与 pip 均失败）"
fi

# libtorrent 需要 Boost 开发头文件（CI 由工作流 apt 安装；本机缺失时自动补齐）
if ! echo '#include <boost/version.hpp>' | g++ -E -x c++ - >/dev/null 2>&1; then
    if command -v apt-get >/dev/null 2>&1; then
        log "安装 Boost 开发包（libtorrent 需要）"
        apt-get update -qq >/dev/null 2>&1
        apt-get install -y -qq --no-install-recommends \
            libboost-dev libboost-system-dev libboost-chrono-dev \
            libboost-random-dev libboost-date-time-dev >/dev/null 2>&1 \
            || log "警告: apt 安装 Boost 失败，libtorrent 构建将失败"
    fi
fi

# 自研 util 库需要 libuuid（uuid-dev 提供 uuid/uuid.h 与静态库）
if [ ! -e /usr/include/uuid/uuid.h ] && command -v apt-get >/dev/null 2>&1; then
    log "安装 uuid-dev（util 库需要 libuuid）"
    apt-get update -qq >/dev/null 2>&1
    apt-get install -y -qq --no-install-recommends uuid-dev >/dev/null 2>&1 \
        || log "警告: apt 安装 uuid-dev 失败，util 构建将失败"
fi

# ---- 通用辅助 ----
need_build() {   # need_build <prefix 内产物相对路径>；存在则跳过（返回 1）
    if [ -e "$INSTALL/$1" ]; then
        log "已存在 $1，跳过"
        return 1
    fi
    return 0
}

# github 直连在国内网络/云端 runner 常超时中断；gh-proxy 反代实测可用（200）
# GitHub Actions 默认直连优先、镜像兜底；Gitee Go / 国内环境自动改为镜像优先。
# 显式控制：GH_MIRROR_FIRST=1 镜像优先，GH_MIRROR_FIRST=0 直连优先。
if [ -z "${GH_MIRROR_FIRST:-}" ]; then
    if [ -n "${GITEE_BRANCH:-}${GITEE_PIPELINE_NAME:-}${GITEE_PIPELINE_ID:-}${GITEE_BUILD_NUMBER:-}${GITEE_COMMIT:-}${GITEE_REPO_OWNER:-}${GITEE_REPO_NAME:-}" ]; then
        GH_MIRROR_FIRST=1
    else
        GH_MIRROR_FIRST=0
    fi
fi
if [ "$GH_MIRROR_FIRST" = "1" ]; then
    log "检测到 Gitee/国内环境或已指定 GH_MIRROR_FIRST=1：GitHub 资源优先走镜像"
fi

GH_MIRRORS=("https://gh-proxy.com/")

mirror_urls() {  # mirror_urls <url> → 输出 GitHub URL 的候选链（镜像优先或直连优先）
    local url="$1" m
    case "$url" in
        https://github.com/*)
            local p="${url#https://github.com/}"
            if [ "$GH_MIRROR_FIRST" = "1" ]; then
                for m in "${GH_MIRRORS[@]}"; do
                    printf '%s\n' "${m}https://github.com/$p"
                done
                printf '%s\n' "$url"
            else
                printf '%s\n' "$url"
                for m in "${GH_MIRRORS[@]}"; do
                    printf '%s\n' "${m}https://github.com/$p"
                done
            fi
            ;;
        *)
            printf '%s\n' "$url"
            ;;
    esac
}

clone_repo() {   # clone_repo <git clone 参数...>；单次尝试限时 5 分钟，避免卡死
    if command -v timeout >/dev/null 2>&1; then
        timeout 300 git clone "$@"
    else
        git clone "$@"
    fi
}

gclone() {       # gclone <url> <dir> [额外 git 参数]
    local url="$1" dir="$2"; shift 2
    if [ -d "$dir/.git" ]; then
        log "复用已有克隆 $(basename "$dir")"
        return 0
    fi
    local u n
    for u in $(mirror_urls "$url"); do
        log "克隆 $(basename "$dir") ← $u"
        for n in 1 2 3; do
            if clone_repo --depth 1 --quiet "$@" "$u" "$dir" 2>/dev/null; then
                return 0
            fi
            rm -rf -- "$dir"
            [ "$n" = "3" ] && break
            log "克隆失败（$u），15s 后重试 #$n"
            sleep 15
        done
        log "换镜像重试: $u"
    done
    die "克隆失败: $url"
}

fetch() {        # fetch <url> <保存文件名>
    local url="$1" out="$TARBALLS/$2" u
    if [ -s "$out" ]; then
        log "复用已下载 $2"
        return 0
    fi
    for u in $(mirror_urls "$url"); do
        log "下载 $2 ← $u"
        # --http1.1：github 的 h2 长下载易被中途 CANCEL（runner 实测）；
        # -C - 断点续传配合 --retry 应对慢网
        if curl -fL --http1.1 --retry 3 --retry-delay 3 -C - \
                --connect-timeout 30 --speed-limit 1024 --speed-time 60 \
                -o "$out.tmp" "$u" 2>/dev/null \
                && [ -s "$out.tmp" ]; then
            mv "$out.tmp" "$out"
            return 0
        fi
        rm -f "$out.tmp"
    done
    die "下载失败: $url"
}

unpack() {       # unpack <tar 包文件名> <解压根目录名>
    local pkg="$TARBALLS/$1" dir="$SRCS/$2"
    test -n "$dir" && test "$dir" != "/" || die "unpack: 非法目录 $dir"
    rm -rf -- "$dir"
    mkdir -p "$dir"
    tar -xf "$pkg" -C "$dir" --strip-components=1
}

cmake_dep() {    # cmake_dep <源目录> <名字> [cmake -D 参数...]
    local src="$1" name="$2"; shift 2
    local bdir="$BUILD_ROOT/build/$name"
    test -n "$bdir" && test "$bdir" != "/" || die "非法构建目录"
    rm -rf -- "$bdir"
    cmake -S "$src" -B "$bdir" -DCMAKE_BUILD_TYPE=Release \
          -DCMAKE_INSTALL_PREFIX="$INSTALL" "$@" \
          > "$LOGS/$name-configure.log" 2>&1 \
        || { tail -20 "$LOGS/$name-configure.log"; die "cmake 配置失败: $name"; }
    cmake --build "$bdir" -j "$JOBS" > "$LOGS/$name-build.log" 2>&1 \
        || { grep -aE "error|错误" "$LOGS/$name-build.log" | head -15; die "构建失败: $name"; }
    cmake --install "$bdir" > "$LOGS/$name-install.log" 2>&1 \
        || { tail -20 "$LOGS/$name-install.log"; die "安装失败: $name"; }
}

auto_dep() {     # auto_dep <源目录> <名字> [configure 参数...]  （autotools）
    local src="$1" name="$2"; shift 2
    local bdir="$BUILD_ROOT/build/$name"
    test -n "$bdir" && test "$bdir" != "/" || die "非法构建目录"
    rm -rf -- "$bdir"
    mkdir -p "$bdir"
    ( cd "$bdir" && "$src/configure" --prefix="$INSTALL" --disable-shared --enable-static "$@" \
          > "$LOGS/$name-configure.log" 2>&1 ) \
        || { tail -20 "$LOGS/$name-configure.log"; die "configure 失败: $name"; }
    make -C "$bdir" -j "$JOBS" > "$LOGS/$name-build.log" 2>&1 \
        || { grep -aE "error|错误" "$LOGS/$name-build.log" | head -15; die "构建失败: $name"; }
    make -C "$bdir" install > "$LOGS/$name-install.log" 2>&1 \
        || { tail -20 "$LOGS/$name-install.log"; die "安装失败: $name"; }
}

# ============================================================================
step "1/6 拉取自研依赖源码（gitee）"
# ============================================================================
cd "$REPOS"
for r in thirdparty util utilc crypto uvlogplus uvnetplus ludb; do
    gclone "https://gitee.com/ztwlla/$r.git" "$REPOS/$r"
done

TP="$REPOS/thirdparty"
UTIL_REPOS="$REPOS"

# ============================================================================
step "2/6 thirdparty 直编库（静态）"
# ============================================================================

# ---- zlib → libz.a ----
if need_build lib/libz.a; then
    log "构建 zlib"
    ZSRC="$TP/zlib"
    ( cd "$ZSRC" || exit 1
      for f in adler32 compress crc32 deflate gzclose gzlib gzread gzwrite \
               infback inffast inflate inftrees trees uncompr zutil; do
          gcc $CFLAGS -c "$f.c" -o "/tmp/linas_z_$f.o" || exit 1
      done
      ar rcs libz.a /tmp/linas_z_*.o ) || die "zlib 构建失败"
    mkdir -p "$INSTALL/lib" "$INSTALL/include"
    cp "$ZSRC/libz.a" "$INSTALL/lib/"
    cp "$ZSRC/zlib.h" "$ZSRC/zconf.h" "$INSTALL/include/"
    log "zlib 完成"
fi

# ---- cjson → libcjson.a ----
if need_build lib/libcjson.a; then
    log "构建 cjson"
    CSRC="$TP/cjson"
    ( cd "$CSRC" || exit 1
      gcc $CFLAGS -c cJSON.c cJSON_Utils.c || exit 1
      ar rcs libcjson.a cJSON.o cJSON_Utils.o ) || die "cjson 构建失败"
    cp "$CSRC/libcjson.a" "$INSTALL/lib/"
    mkdir -p "$INSTALL/include/cjson"
    cp "$CSRC/cJSON.h" "$CSRC/cJSON_Utils.h" "$INSTALL/include/cjson/"
    log "cjson 完成"
fi

# ---- hiredis → libhiredis.a（不带 SSL）----
if need_build lib/libhiredis.a; then
    log "构建 hiredis"
    HSRC="$TP/hiredis"
    ( cd "$HSRC" || exit 1
      gcc $CFLAGS -std=gnu99 -c alloc.c async.c dict.c hiredis.c net.c read.c sds.c sockcompat.c || exit 1
      ar rcs libhiredis.a alloc.o async.o dict.o hiredis.o net.o read.o sds.o sockcompat.o ) \
        || die "hiredis 构建失败"
    cp "$HSRC/libhiredis.a" "$INSTALL/lib/"
    mkdir -p "$INSTALL/include/hiredis"
    for h in hiredis.h async.h alloc.h read.h sds.h dict.h net.h sockcompat.h fmacros.h sdsalloc.h; do
        cp "$HSRC/$h" "$INSTALL/include/hiredis/" || exit 1
    done
    log "hiredis 完成"
fi

# ---- rabbitmq-c → librabbitmq.a（不带 SSL）----
if need_build lib/librabbitmq.a; then
    log "构建 rabbitmq-c"
    RSRC="$TP/librabbitmq"
    ( cd "$RSRC" || exit 1
      gcc $CFLAGS -DAMQP_STATIC -DAMQP_BUILD -DHAVE_SELECT '-DAMQ_PLATFORM="Linux"' \
          -I. -I./unix \
          -c amqp_api.c amqp_connection.c amqp_consumer.c amqp_framing.c \
             amqp_hostcheck.c amqp_mem.c amqp_socket.c amqp_table.c \
             amqp_tcp_socket.c amqp_time.c amqp_url.c || exit 1
      ar rcs librabbitmq.a amqp_api.o amqp_connection.o amqp_consumer.o amqp_framing.o \
             amqp_hostcheck.o amqp_mem.o amqp_socket.o amqp_table.o \
             amqp_tcp_socket.o amqp_time.o amqp_url.o ) || die "rabbitmq-c 构建失败"
    cp "$RSRC/librabbitmq.a" "$INSTALL/lib/"
    cp "$RSRC/amqp.h" "$RSRC/amqp_framing.h" "$INSTALL/include/"
    mkdir -p "$INSTALL/include/rabbitmq-c"
    cp "$RSRC/amqp.h"        "$INSTALL/include/rabbitmq-c/amqp.h"
    cp "$RSRC/amqp_framing.h" "$INSTALL/include/rabbitmq-c/framing.h"
    log "rabbitmq-c 完成"
fi

# ---- pugixml → libpugixml.a ----
if need_build lib/libpugixml.a; then
    log "构建 pugixml"
    PSRC="$TP/pugixml"
    ( cd "$PSRC" || exit 1
      g++ $CXXFLAGS -c pugixml.cpp || exit 1
      ar rcs libpugixml.a pugixml.o ) || die "pugixml 构建失败"
    cp "$PSRC/libpugixml.a" "$INSTALL/lib/"
    cp "$PSRC/pugixml.hpp" "$PSRC/pugiconfig.hpp" "$INSTALL/include/"
    log "pugixml 完成"
fi

# ---- sqlite3 → libsqlite3.a ----
if need_build lib/libsqlite3.a; then
    log "构建 sqlite3"
    SSRC="$TP/sqlite3"
    ( cd "$SSRC" || exit 1
      gcc $CFLAGS -DSQLITE_ENABLE_FTS5 -DSQLITE_ENABLE_RTREE -c sqlite3.c || exit 1
      ar rcs libsqlite3.a sqlite3.o ) || die "sqlite3 构建失败"
    cp "$SSRC/libsqlite3.a" "$INSTALL/lib/"
    cp "$SSRC/sqlite3.h" "$SSRC/sqlite3ext.h" "$INSTALL/include/"
    log "sqlite3 完成"
fi

# ---- lua + luapp → liblua.a ----
LSRC="$TP/lua/lua"
if need_build lib/liblua.a; then
    log "构建 lua + luapp"
    ( cd "$LSRC" || exit 1
      rm -f ./*.o liblua.a
      local_srcs=$(ls ./*.c | grep -vE '/(lua|luac|onelua)\.c$' || true)
      [ -n "$local_srcs" ] || { echo "lua: 未找到源文件"; exit 1; }
      gcc $CFLAGS -std=gnu99 -DLUA_USE_LINUX -c $local_srcs || exit 1
      ar rcs liblua.a ./*.o ) || die "lua 构建失败"
    cp "$LSRC/liblua.a" "$INSTALL/lib/"
fi
# 头文件无论如何都刷新：lib 命中跳过时，旧前缀可能残留旧布局/旧内容
# （实测：老前缀的 include/luapp/luapp/ 双层嵌套导致产物校验失败）
rm -rf -- "$INSTALL/include/lua" "$INSTALL/include/luapp"
mkdir -p "$INSTALL/include/lua"
cp "$LSRC"/*.h "$LSRC"/*.hpp "$INSTALL/include/lua/"
cp "$TP/lua/luapp.hpp" "$INSTALL/include/lua/luapp.hpp"
# luapp 是多层头文件树（含 stl/ 等子目录，Standard.hpp 引用 luapp/stl/*.hpp），
# 必须整树复制，不能只拷顶层 *.hpp
cp -a "$TP/lua/luapp" "$INSTALL/include/luapp"
log "lua + luapp 完成"

# ============================================================================
step "3/6 上游第三方库（openssl/libuv/mbedtls/mariadb/osip/sodium/nanopb/x264/ffmpeg/libtorrent）"
# ============================================================================

# ---- OpenSSL 3.5.2（静态，供 libtorrent 链接；避免引入系统动态依赖）----
if need_build lib/libssl.a; then
    log "构建 openssl 3.5.2"
    fetch "https://github.com/openssl/openssl/archive/refs/tags/openssl-3.5.2.tar.gz" "openssl-3.5.2.tar.gz"
    unpack "openssl-3.5.2.tar.gz" "openssl"
    ODIR="$SRCS/openssl"
    ( cd "$ODIR" || exit 1
      ./Configure --prefix="$INSTALL" --openssldir="$INSTALL/ssl" \
          --libdir=lib no-shared no-docs \
          > "$LOGS/openssl-configure.log" 2>&1 ) \
        || { tail -20 "$LOGS/openssl-configure.log"; die "openssl Configure 失败"; }
    make -C "$ODIR" -j "$JOBS" > "$LOGS/openssl-build.log" 2>&1 \
        || { tail -20 "$LOGS/openssl-build.log"; die "openssl 构建失败"; }
    make -C "$ODIR" install_sw > "$LOGS/openssl-install.log" 2>&1 \
        || { tail -20 "$LOGS/openssl-install.log"; die "openssl 安装失败"; }
    # 兼容 lib64 布局（旧缓存/默认 Configure 会把静态库放进 lib64），统一归位到 lib/
    if [ -d "$INSTALL/lib64" ]; then
        for f in "$INSTALL"/lib64/*.a; do
            [ -e "$f" ] || continue
            cp -f "$f" "$INSTALL/lib/"
        done
    fi
    log "openssl 完成"
fi

# ---- libuv 1.53.0 ----
if need_build lib/libuv.a; then
    log "构建 libuv 1.53.0"
    fetch "https://github.com/libuv/libuv/archive/refs/tags/v1.53.0.tar.gz" "libuv-1.53.0.tar.gz"
    unpack "libuv-1.53.0.tar.gz" "libuv"
    cmake_dep "$SRCS/libuv" "libuv" -DBUILD_SHARED_LIBS=OFF
    # 静态目标产物名是 libuv_a.a，统一改名
    if [ -f "$INSTALL/lib/libuv_a.a" ]; then
        mv -f "$INSTALL/lib/libuv_a.a" "$INSTALL/lib/libuv.a"
    fi
    log "libuv 完成"
fi

# ---- mbedtls 4.3.0（uvnetplus TLS 后端；构建需 python3 + jsonschema/jinja2）----
if need_build lib/libmbedtls.a; then
    log "构建 mbedtls 4.3.0"
    gclone "https://github.com/Mbed-TLS/mbedtls.git" "$SRCS/mbedtls" --branch v4.3.0
    # 子模块在 .gitmodules 里写死 github.com；仓库级 url.insteadOf 不会被
    # `git submodule update` 应用，必须用 GIT_CONFIG_GLOBAL 让子进程继承重写。
    if [ "$GH_MIRROR_FIRST" = "1" ]; then
        mirror_cfg="$BUILD_ROOT/github-mirror.gitconfig"
        : > "$mirror_cfg"
        for m in "${GH_MIRRORS[@]}"; do
            printf '[url "%shttps://github.com/"]\n\tinsteadOf = https://github.com/\n' \
                "$m" >> "$mirror_cfg"
        done
        GIT_CONFIG_GLOBAL="$mirror_cfg" \
            git -C "$SRCS/mbedtls" submodule update --init --recursive --depth 1 \
            || die "mbedtls 子模块拉取失败"
    else
        git -C "$SRCS/mbedtls" submodule update --init --recursive --depth 1 \
            || die "mbedtls 子模块拉取失败"
    fi
    for m in mbedtls psa everest p256m; do
        rm -rf -- "$INSTALL/include/$m"
    done
    cmake_dep "$SRCS/mbedtls" "mbedtls" \
        -DUSE_STATIC_MBEDTLS_LIBRARY=ON -DUSE_SHARED_MBEDTLS_LIBRARY=OFF \
        -DENABLE_PROGRAMS=OFF -DENABLE_TESTING=OFF
    [ -f "$INSTALL/lib/libmbedcrypto.a" ] || die "mbedtls 安装后缺少 libmbedcrypto.a"
    log "mbedtls 完成"
fi

# ---- MariaDB Connector/C 3.3.8（ludb mysql 后端）----
if need_build lib/libmariadb.a; then
    log "构建 mariadb-connector-c 3.3.8"
    fetch "https://github.com/mariadb-corporation/mariadb-connector-c/archive/refs/tags/v3.3.8.tar.gz" "mariadb-3.3.8.tar.gz"
    unpack "mariadb-3.3.8.tar.gz" "mariadb"
    cmake_dep "$SRCS/mariadb" "mariadb" -DWITH_SSL=OFF -DWITH_ZLIB=OFF
    # 静态库落在 lib/mariadb/libmariadbclient.a，复制到 lib/ 两种名字（Linas 两种查找名都支持）
    MCLI=""
    for c in "$INSTALL/lib/mariadb/libmariadbclient.a" "$INSTALL/lib/libmariadbclient.a"; do
        [ -f "$c" ] && { MCLI="$c"; break; }
    done
    [ -n "$MCLI" ] || die "mariadb 安装后未找到 libmariadbclient.a"
    cp -f "$MCLI" "$INSTALL/lib/libmariadbclient.a"
    cp -f "$MCLI" "$INSTALL/lib/libmariadb.a"
    log "mariadb 完成"
fi

# ---- libosip2 5.3.1（SIP）----
if need_build lib/libosip2.a; then
    log "构建 osip 5.3.1"
    fetch "https://ftp.gnu.org/gnu/osip/libosip2-5.3.1.tar.gz" "libosip2-5.3.1.tar.gz"
    unpack "libosip2-5.3.1.tar.gz" "osip"
    auto_dep "$SRCS/osip" "osip"
    log "osip 完成"
fi

# ---- libsodium 1.0.20（RustDesk secure_tcp）----
if need_build lib/libsodium.a; then
    log "构建 libsodium 1.0.20"
    fetch "https://download.libsodium.org/libsodium/releases/libsodium-1.0.20.tar.gz" "libsodium-1.0.20.tar.gz"
    unpack "libsodium-1.0.20.tar.gz" "sodium"
    auto_dep "$SRCS/sodium" "sodium"
    log "libsodium 完成"
fi

# ---- nanopb 0.4.9.3（rdesk 协议；安装到 include/nanopb）----
if need_build lib/libprotobuf-nanopb.a; then
    log "构建 nanopb 0.4.9.3"
    fetch "https://github.com/nanopb/nanopb/archive/refs/tags/0.4.9.3.tar.gz" "nanopb-0.4.9.3.tar.gz"
    unpack "nanopb-0.4.9.3.tar.gz" "nanopb"
    cmake_dep "$SRCS/nanopb" "nanopb" \
        -DBUILD_STATIC_LIBS=ON -DBUILD_SHARED_LIBS=OFF -Dnanopb_BUILD_GENERATOR=OFF
    # Linas 期望 pb.h 位于 include/nanopb/
    if [ -f "$INSTALL/include/pb.h" ] && [ ! -f "$INSTALL/include/nanopb/pb.h" ]; then
        mkdir -p "$INSTALL/include/nanopb"
        mv "$INSTALL/include"/pb*.h "$INSTALL/include/nanopb/"
    fi
    log "nanopb 完成"
fi

# ---- x264（stable 分支；ffmpeg H.264 编码）----
if need_build lib/libx264.a; then
    log "构建 x264（stable）"
    gclone "https://code.videolan.org/videolan/x264.git" "$SRCS/x264" --branch stable
    XCFG=(--prefix="$INSTALL" --enable-static --disable-shared --disable-cli
          --extra-cflags="-O2 -fPIC")
    [ "$HAVE_NASM" = "1" ] || XCFG+=(--disable-asm)
    ( cd "$SRCS/x264" || exit 1
      ./configure "${XCFG[@]}" > "$LOGS/x264-configure.log" 2>&1 ) \
        || { tail -20 "$LOGS/x264-configure.log"; die "x264 configure 失败"; }
    make -C "$SRCS/x264" -j "$JOBS" > "$LOGS/x264-build.log" 2>&1 \
        || { tail -20 "$LOGS/x264-build.log"; die "x264 构建失败"; }
    make -C "$SRCS/x264" install > "$LOGS/x264-install.log" 2>&1 \
        || { tail -20 "$LOGS/x264-install.log"; die "x264 安装失败"; }
    log "x264 完成"
fi

# ---- ffmpeg 7.1.1（媒体缩略图/在线转码）----
if need_build lib/libavformat.a; then
    log "构建 ffmpeg 7.1.1"
    fetch "https://github.com/FFmpeg/FFmpeg/archive/refs/tags/n7.1.1.tar.gz" "ffmpeg-n7.1.1.tar.gz"
    unpack "ffmpeg-n7.1.1.tar.gz" "ffmpeg"
    FCFG=(--prefix="$INSTALL" --enable-static --disable-shared --disable-programs --disable-doc
          --disable-autodetect --enable-gpl --enable-libx264 --enable-zlib
          --extra-cflags="-I$INSTALL/include -O2"
          --extra-ldflags="-L$INSTALL/lib" --pkg-config-flags=--static)
    [ "$HAVE_NASM" = "1" ] || FCFG+=(--disable-x86asm)
    ( cd "$SRCS/ffmpeg" || exit 1
      export PKG_CONFIG_PATH="$INSTALL/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
      ./configure "${FCFG[@]}" > "$LOGS/ffmpeg-configure.log" 2>&1 ) \
        || { tail -30 "$LOGS/ffmpeg-configure.log"; die "ffmpeg configure 失败"; }
    make -C "$SRCS/ffmpeg" -j "$JOBS" > "$LOGS/ffmpeg-build.log" 2>&1 \
        || { tail -30 "$LOGS/ffmpeg-build.log"; die "ffmpeg 构建失败"; }
    make -C "$SRCS/ffmpeg" install > "$LOGS/ffmpeg-install.log" 2>&1 \
        || { tail -20 "$LOGS/ffmpeg-install.log"; die "ffmpeg 安装失败"; }
    log "ffmpeg 完成"
fi

# ---- libtorrent-rasterbar 2.0.10（BT 离线下载；静态链接前缀内 OpenSSL）----
# 注：必须以 BOOST_ASIO_HEADER_ONLY 编译——boost::asio 少量错误类别符号
#     （ssl_category 等）默认编进 libboost_asio 编译库，静态分发不带它；
#     加宏后全部内联，最终链接不再引用任何 boost 编译库。
#     以 .linas-torrent-flags 戳记录编译宏，宏变更时强制重建（缓存续跑兼容）。
TORRENT_STAMP="$INSTALL/.linas-torrent-flags"
if [ -f "$INSTALL/lib/libtorrent-rasterbar.a" ] && grep -qs "BOOST_ASIO_HEADER_ONLY" "$TORRENT_STAMP"; then
    log "已存在 lib/libtorrent-rasterbar.a（含 BOOST_ASIO_HEADER_ONLY），跳过"
else
    log "构建 libtorrent-rasterbar 2.0.10"
    fetch "https://github.com/arvidn/libtorrent/releases/download/v2.0.10/libtorrent-rasterbar-2.0.10.tar.gz" "libtorrent-rasterbar-2.0.10.tar.gz"
    unpack "libtorrent-rasterbar-2.0.10.tar.gz" "libtorrent"
    cmake_dep "$SRCS/libtorrent" "libtorrent" \
        -DBUILD_SHARED_LIBS=OFF -Ddeprecated-functions=OFF \
        -DCMAKE_CXX_FLAGS="$CXXFLAGS -DBOOST_ASIO_HEADER_ONLY" \
        -DOPENSSL_ROOT_DIR="$INSTALL" -DOPENSSL_USE_STATIC_LIBS=ON \
        -Dbuild_tests=OFF -Dbuild_examples=OFF -Dbuild_tools=OFF -Dpython-bindings=OFF
    echo "BOOST_ASIO_HEADER_ONLY" > "$TORRENT_STAMP"
    log "libtorrent 完成"
fi

# ============================================================================
step "4/6 自研基础库（util → utilc → crypto → uvlogplus → uvnetplus → ludb）"
# ============================================================================

if need_build lib/libutil.a; then
    log "构建 util"
    cmake_dep "$UTIL_REPOS/util" "util"
    log "util 完成"
fi

if need_build lib/libutilc.a; then
    log "构建 utilc"
    cmake_dep "$UTIL_REPOS/utilc" "utilc"
    log "utilc 完成"
fi

if need_build lib/libminicrypto.a; then
    log "构建 crypto（产物 libminicrypto.a）"
    cmake_dep "$UTIL_REPOS/crypto" "crypto"
    log "crypto 完成"
fi

if need_build lib/libuvlogplus.a; then
    log "构建 uvlogplus"
    cmake_dep "$UTIL_REPOS/uvlogplus" "uvlogplus"
    log "uvlogplus 完成"
fi

if need_build lib/libuvnetplus.a; then
    log "构建 uvnetplus（TLS_BACKEND=mbedtls，redis/amqp/sip 开启）"
    # 补丁 1：find_path/find_library 只在安装前缀内查找，
    #         否则系统 nettle 的 sha1.h/md4.h 会污染自研 crypto 头。
    if ! grep -q "NO_DEFAULT_PATH" "$UTIL_REPOS/uvnetplus/CMakeLists.txt"; then
        python3 - "$UTIL_REPOS/uvnetplus/CMakeLists.txt" <<'PYEOF'
import re, sys
p = sys.argv[1]
s = open(p, encoding="utf-8").read()
s = re.sub(
    r'(find_(?:path|library)\([^)]*PATHS \$\{CMAKE_INSTALL_PREFIX\}[^)]*)\)',
    r'\1 NO_DEFAULT_PATH)',
    s)
open(p, "w", encoding="utf-8").write(s)
print("已为 uvnetplus 的 find_* 追加 NO_DEFAULT_PATH")
PYEOF
    fi
    # 补丁 2：smb_server.cpp 用了只有 Windows 侧 win_posix.h 才定义的 helper，
    #         Linux 构建按 stat 字段内联展开（master 遗留缺陷）。
    SMB="$UTIL_REPOS/uvnetplus/smb/smb_server.cpp"
    sed -i 's/uv_stat_blocks(st)/(static_cast<uint64_t>((st).st_size + 511) \/ 512)/g' "$SMB"
    sed -i 's/uv_stat_mtime_ns(st)/(static_cast<uint64_t>((st).st_mtime) * 1000000000ull)/g' "$SMB"
    cmake_dep "$UTIL_REPOS/uvnetplus" "uvnetplus" \
        -DUSE_TLS=ON -DTLS_BACKEND=mbedtls \
        -DUSE_REDIS=ON -DUSE_AMQP=ON -DUSE_SIP=ON \
        -DZLIB_ROOT="$INSTALL"
    log "uvnetplus 完成"
fi

if need_build lib/libludb.a; then
    log "构建 ludb（sqlite + mysql 后端）"
    cmake_dep "$UTIL_REPOS/ludb" "ludb" -DDB_SQLITE=ON -DDB_MYSQL=ON
    log "ludb 完成"
fi

# ============================================================================
step "5/6 清理动态库（全部静态链接）"
# ============================================================================
# 注意：不加 -type f——mariadb 等留下的悬空 .so 符号链接也要清掉
FOUND_SO=$(find "$INSTALL" \( -name "*.so" -o -name "*.so.*" \) 2>/dev/null)
if [ -n "$FOUND_SO" ]; then
    echo "$FOUND_SO" | head -5
    log "共 $(echo "$FOUND_SO" | wc -l) 个动态库文件，移除"
    find "$INSTALL" \( -name "*.so" -o -name "*.so.*" \) -exec rm -f {} +
fi

# ============================================================================
step "6/6 产物校验"
# ============================================================================
MISSING=0
CHECKED=0
check() {
    CHECKED=$((CHECKED + 1))
    if [ ! -e "$INSTALL/$1" ]; then
        echo "  缺少: $1"
        MISSING=$((MISSING + 1))
    fi
}

for f in lib/libz.a lib/libcjson.a lib/libhiredis.a lib/librabbitmq.a \
         lib/libpugixml.a lib/libsqlite3.a lib/liblua.a \
         lib/libssl.a lib/libcrypto.a \
         lib/libuv.a lib/libmbedtls.a lib/libmbedx509.a lib/libmbedcrypto.a \
         lib/libmariadb.a lib/libmariadbclient.a \
         lib/libosip2.a lib/libosipparser2.a lib/libsodium.a \
         lib/libprotobuf-nanopb.a lib/libx264.a \
         lib/libavformat.a lib/libavcodec.a lib/libavutil.a \
         lib/libswscale.a lib/libswresample.a \
         lib/libtorrent-rasterbar.a \
         lib/libutil.a lib/libutilc.a lib/libminicrypto.a \
         lib/libuvlogplus.a lib/libuvnetplus.a \
         lib/libludb.a lib/libludb_sqlite.a lib/libludb_mysql.a ; do
    check "$f"
done

for h in uv.h uvlogplus/uvlogplus.h uvnetplus/uvnetplus.h util/util.h \
         utilc/utilc.h crypto/sha1.h ludb/ludb.h cjson/cJSON.h \
         sqlite3.h pugixml.hpp zlib.h mbedtls/ssl.h sodium.h \
         hiredis/hiredis.h amqp.h rabbitmq-c/amqp.h rabbitmq-c/framing.h \
         osip2/osip.h osipparser2/osip_parser.h \
         lua/lua.h lua/luapp.hpp luapp/Function.hpp \
         nanopb/pb.h mariadb/mysql.h \
         openssl/ssl.h libtorrent/session.hpp \
         libavformat/avformat.h libavcodec/avcodec.h libavutil/avutil.h \
         libswscale/swscale.h libswresample/swresample.h x264.h ; do
    check "include/$h"
done

if [ "$MISSING" -ne 0 ]; then
    die "校验失败：$MISSING 项缺失"
fi

ELAPSED=$(( $(date +%s) - T0 ))
printf '\n\033[32m依赖构建完成：%d 项校验全部通过，耗时 %d 分 %d 秒\033[0m\n' \
    "$CHECKED" $((ELAPSED / 60)) $((ELAPSED % 60))
printf '前缀: %s\n' "$INSTALL"

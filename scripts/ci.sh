#!/usr/bin/env bash
# Linas CI：依赖检查 → 构建（单线程）→ uvnetplus 测试 → Linas 单测/端到端 → 汇总
#
# 用法：
#   bash scripts/ci.sh                 # 全量
#   SKIP_E2E=1 bash scripts/ci.sh      # 跳过端到端（快速回归）
#   SKIP_UVNETPLUS=1 bash scripts/ci.sh
#
# 说明：构建一律单线程（项目规则要求不使用 -j / 最多 -j1）。
set -u -o pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
INSTALL="${INSTALL_PREFIX:-$HOME/install}"
BUILD_ROOT="${BUILD_ROOT:-$ROOT/../build}"
JOBS="${JOBS:-$(nproc 2>/dev/null || echo 1)}"
FAIL=0

step() { printf '\n\033[1m== %s ==\033[0m\n' "$*"; }
ok()   { printf '  \033[32m[ok]\033[0m %s\n' "$*"; }
bad()  {
    printf '  \033[31m[FAIL]\033[0m %s\n' "$*"
    FAIL=1
    if [ "${GITHUB_ACTIONS:-}" = "true" ]; then
        printf '::error::%s\n' "$*"
    fi
}

annotate_errors() {
    if [ "${GITHUB_ACTIONS:-}" = "true" ]; then
        sed 's/^/::error::/'
    else
        cat
    fi
}

# 打印日志中的失败行；GitHub Actions 下同时发为注解，便于通过 API 读取
show_failures() {
    local lines
    lines="$(grep -a '\[FAIL\]' "$1" | head -"${2:-20}" || true)"
    if [ -z "$lines" ]; then
        # 测试进程可能崩溃/异常退出（无 [FAIL] 行）：给出日志末尾上下文
        lines="$(tail -30 "$1" || true)"
    fi
    if [ -n "$lines" ]; then
        printf '%s\n' "$lines"
        if [ "${GITHUB_ACTIONS:-}" = "true" ]; then
            printf '%s\n' "$lines" | sed 's/^/::error::/'
        fi
    fi
}

step "环境检查"
for tool in cmake g++; do
    if command -v "$tool" >/dev/null 2>&1; then ok "$tool: $(command -v "$tool")"; else bad "缺少 $tool"; fi
done
[ -d "$INSTALL/include" ] && ok "依赖前缀 $INSTALL" || bad "依赖前缀不存在: $INSTALL（先构建 util/uvnetplus/ludb 等）"
[ "$FAIL" = 0 ] || { echo; echo "环境不满足，终止"; exit 1; }

step "构建 Linas（-j$JOBS）"
cmake -S "$ROOT" -B "$BUILD_ROOT/Linas" \
      -DCMAKE_INSTALL_PREFIX="$INSTALL" -DCMAKE_BUILD_TYPE=Release \
      -DLINAS_BUILD_TESTS=ON -DLINAS_COVERAGE=OFF > /tmp/linas_ci_configure.log 2>&1 \
    && cmake --build "$BUILD_ROOT/Linas" -j "$JOBS" > /tmp/linas_ci_build.log 2>&1 \
    && ok "构建完成" \
    || { bad "构建失败（日志 /tmp/linas_ci_build.log）"; tail -30 /tmp/linas_ci_build.log | annotate_errors; exit 1; }

if [ "${SKIP_UVNETPLUS:-0}" != "1" ] && [ -x "$BUILD_ROOT/uvnetplus/test_runner" ]; then
    step "uvnetplus 全量测试"
    if ( cd "$BUILD_ROOT/uvnetplus" && ./test_runner > /tmp/uvnetplus_tests.log 2>&1 ); then
        ok "$(grep -a 'Results:' /tmp/uvnetplus_tests.log | tail -1 | sed 's/.*Results: //')"
    else
        bad "uvnetplus 测试失败（日志 /tmp/uvnetplus_tests.log）"
        show_failures /tmp/uvnetplus_tests.log 10
    fi
fi

step "接口文档覆盖检查"
if python3 "$ROOT/scripts/check_api_docs.py" > /tmp/linas_apidoc.log 2>&1; then
    ok "$(tail -1 /tmp/linas_apidoc.log)"
else
    bad "doc/api.md 缺少路由（见 /tmp/linas_apidoc.log）"
    tail -12 /tmp/linas_apidoc.log
fi

step "前端一致性检查（DOM id / API 路径）"
if python3 "$ROOT/scripts/check_frontend.py" > /tmp/linas_frontend.log 2>&1; then
    ok "$(tail -1 /tmp/linas_frontend.log)"
else
    bad "前端与后端/HTML 不一致（见 /tmp/linas_frontend.log）"
    cat /tmp/linas_frontend.log
fi

step "CSP / 安全响应头检查"
if python3 "$ROOT/scripts/check_csp.py" > /tmp/linas_csp.log 2>&1; then
    ok "$(tail -1 /tmp/linas_csp.log)"
else
    bad "CSP/安全头不一致（见 /tmp/linas_csp.log）"
    cat /tmp/linas_csp.log
fi

step "前端冒烟（各页面渲染）"
if command -v node >/dev/null 2>&1; then
    if node "$ROOT/scripts/frontend_smoke.js" "$ROOT/www/app.js" > /tmp/linas_frontend_smoke.log 2>&1; then
        ok "$(tail -1 /tmp/linas_frontend_smoke.log)"
    else
        bad "前端冒烟失败（见 /tmp/linas_frontend_smoke.log）"
        show_failures /tmp/linas_frontend_smoke.log 10
    fi
else
    bad "缺少 node（前端冒烟无法运行）"
fi

step "前端交互测试（登录 / 滚动 / 查询参数）"
if command -v node >/dev/null 2>&1; then
    if node "$ROOT/scripts/frontend_interact.js" "$ROOT/www/app.js" > /tmp/linas_frontend_interact.log 2>&1; then
        ok "$(tail -1 /tmp/linas_frontend_interact.log)"
    else
        bad "前端交互测试失败（见 /tmp/linas_frontend_interact.log）"
        show_failures /tmp/linas_frontend_interact.log 10
    fi
else
    bad "缺少 node（前端交互测试无法运行）"
fi

step "Linas 单元测试"
if "$BUILD_ROOT/Linas/bin/linas_test_runner" > /tmp/linas_unit.log 2>&1; then
    ok "$(grep -a 'Results:' /tmp/linas_unit.log | tail -1 | sed 's/.*Results: //')"
else
    bad "单元测试失败"
    show_failures /tmp/linas_unit.log 20
fi

if [ "${SKIP_E2E:-0}" != "1" ]; then
    step "Linas 端到端冒烟"
    for share_bin in linas-ftp linas-sftp linas-smb; do
        if [ ! -x "$BUILD_ROOT/Linas/bin/$share_bin" ]; then
            bad "端到端冒烟缺少可执行文件：$BUILD_ROOT/Linas/bin/$share_bin"
        fi
    done
    if python3 "$ROOT/tests/e2e/smoke.py" \
            --web "$BUILD_ROOT/Linas/bin/linas-web" \
            --ftp "$BUILD_ROOT/Linas/bin/linas-ftp" \
            --sftp "$BUILD_ROOT/Linas/bin/linas-sftp" \
            --smb "$BUILD_ROOT/Linas/bin/linas-smb" \
            --conf "$ROOT/conf/linas.conf" --www "$ROOT/www" > /tmp/linas_e2e.log 2>&1; then
        ok "$(grep -c '\[ok\]' /tmp/linas_e2e.log) 项检查通过"
    else
        bad "端到端冒烟失败（日志 /tmp/linas_e2e.log）"
        show_failures /tmp/linas_e2e.log 20
    fi
fi

if [ "${SKIP_E2E:-0}" != "1" ]; then
    step "通知通道（Webhook / SMTP）"
    if [ ! -x "$BUILD_ROOT/Linas/bin/linas-web" ]; then
        bad "通知测试缺少可执行文件（$BUILD_ROOT/Linas/bin/linas-web）"
    fi
    if python3 "$ROOT/tests/e2e/notify.py" \
            --web "$BUILD_ROOT/Linas/bin/linas-web" \
            --conf "$ROOT/conf/linas.conf" --www "$ROOT/www" > /tmp/linas_notify.log 2>&1; then
        ok "$(grep -c '\[ok\]' /tmp/linas_notify.log) 项检查通过"
    else
        bad "通知测试失败（日志 /tmp/linas_notify.log）"
        show_failures /tmp/linas_notify.log 10
    fi
fi

step "汇总"
if [ "$FAIL" = 0 ]; then
    printf '  \033[32m全部通过\033[0m\n'
    exit 0
fi
printf '  \033[31m存在失败项\033[0m\n'
exit 1

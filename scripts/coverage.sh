#!/usr/bin/env bash
# Linas 覆盖率统计（gcov，零外部依赖）：
#   1) 以 -DLINAS_COVERAGE=ON 重新配置并单线程构建；
#   2) 跑单元测试 + 端到端冒烟（两个独立进程都会写 .gcda）；
#   3) 用 gcov --json-format 汇总每个源文件的行覆盖率，按覆盖率升序打印（最差在前）；
#   4) --html 时额外生成 build/Linas/coverage/report.html（自包含，无需 lcov/genhtml）。
#
# 用法：
#   bash scripts/coverage.sh                 # 构建 + 测试 + 文本报告（默认执行门槛检查）
#   bash scripts/coverage.sh --html          # 同时输出 HTML
#   bash scripts/coverage.sh --no-test       # 只重新统计（复用已有 .gcda）
#   bash scripts/coverage.sh --no-gate       # 只报告，不执行门槛检查
#   MIN_TOTAL=55 MIN_FILE=20 bash scripts/coverage.sh   # 自定义门槛（默认 55% / 20%）
#   SKIP_E2E=1 bash scripts/coverage.sh      # 只跑单测（更快）
#
# 门槛：合计行覆盖率 < MIN_TOTAL 或任一文件 < MIN_FILE 时以非 0 退出（硬门禁）。
# 注意：覆盖率构建是 Debug + -O0，**不要**用它做性能/安装产物。
set -u -o pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
INSTALL="${INSTALL_PREFIX:-$HOME/install}"
BUILD_ROOT="${BUILD_ROOT:-$ROOT/../build}"
BUILD="$BUILD_ROOT/Linas"
HTML=0
DO_TEST=1
NO_GATE=0

for arg in "$@"; do
    case "$arg" in
        --html) HTML=1 ;;
        --no-test) DO_TEST=0 ;;
        --no-gate) NO_GATE=1 ;;
        -h|--help) sed -n '2,16p' "$0"; exit 0 ;;
        *) echo "未知参数: $arg" >&2; exit 2 ;;
    esac
done

if [ "$NO_GATE" = "1" ]; then
    export NO_GATE=1
fi

step() { printf '\n\033[1m== %s ==\033[0m\n' "$*"; }

step "配置（Debug + --coverage）"
cmake -S "$ROOT" -B "$BUILD" \
      -DCMAKE_INSTALL_PREFIX="$INSTALL" \
      -DCMAKE_BUILD_TYPE=Debug \
      -DLINAS_COVERAGE=ON \
      -DLINAS_BUILD_TESTS=ON > /tmp/linas_cov_configure.log 2>&1 \
    || { echo "配置失败（/tmp/linas_cov_configure.log）"; tail -20 /tmp/linas_cov_configure.log; exit 1; }

step "构建（-j1）"
cmake --build "$BUILD" -j1 > /tmp/linas_cov_build.log 2>&1 \
    || { echo "构建失败（/tmp/linas_cov_build.log）"; grep -a "error:" /tmp/linas_cov_build.log | head -10; exit 1; }
echo "  完成"

if [ "$DO_TEST" = "1" ]; then
    step "清空旧计数并重跑测试"
    find "$BUILD" -name '*.gcda' -delete 2>/dev/null
    "$BUILD/bin/linas_test_runner" > /tmp/linas_cov_unit.log 2>&1
    grep -a "Results:" /tmp/linas_cov_unit.log | tail -1 || true
    if [ "${SKIP_E2E:-0}" != "1" ] && [ -x "$BUILD/bin/linas-web" ]; then
        python3 "$ROOT/tests/e2e/smoke.py" \
                --web "$BUILD/bin/linas-web" --ftp "$BUILD/bin/linas-ftp" --sftp "$BUILD/bin/linas-sftp" --smb "$BUILD/bin/linas-smb" \
                --conf "$ROOT/conf/linas.conf" --www "$ROOT/www" > /tmp/linas_cov_e2e.log 2>&1
        echo "  e2e: $(grep -c '\[ok\]' /tmp/linas_cov_e2e.log) 项通过"
        python3 "$ROOT/tests/e2e/notify.py" \
                --web "$BUILD/bin/linas-web" --conf "$ROOT/conf/linas.conf" \
                --www "$ROOT/www" > /tmp/linas_cov_notify.log 2>&1
        echo "  notify: $(grep -c '\[ok\]' /tmp/linas_cov_notify.log) 项通过"
    fi
fi

step "汇总（gcov）"
# gcov 必须与编译器版本一致（否则报 "version 'B52*', prefer 'B15*'" 并拒绝读取）
CXX_MAJOR="$("${CXX:-g++}" -dumpversion 2>/dev/null | cut -d. -f1)"
GCOV="gcov"
if command -v "gcov-$CXX_MAJOR" >/dev/null 2>&1; then
    GCOV="gcov-$CXX_MAJOR"
fi
echo "  编译器 g++ $CXX_MAJOR / gcov: $(command -v "$GCOV")"

WORK="$(mktemp -d /tmp/linas_gcov_XXXXXX)"
trap 'rm -rf "$WORK"' EXIT

# 收集所有 .gcno（每个编译单元一个），交给 gcov 生成 json
find "$BUILD" -name '*.gcno' -print0 | while IFS= read -r -d '' gcno; do
    ( cd "$WORK" && "$GCOV" --json-format "$gcno" > /dev/null 2>&1 || true )
done

python3 - "$WORK" "$ROOT" "$BUILD" "$HTML" <<'PY'
import glob
import gzip
import html
import json
import os
import sys
from collections import defaultdict

work, root, build, want_html = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4] == "1"

# gcov --json-format 在 cwd 生成 *.gcov.json.gz
per_file = defaultdict(lambda: [0, 0])          # src -> [covered, total]
for path in glob.glob(os.path.join(work, "*.gcov.json.gz")):
    try:
        with gzip.open(path, "rt", encoding="utf-8", errors="replace") as fh:
            data = json.load(fh)
    except Exception:
        continue
    for entry in data.get("files", []):
        name = entry.get("file", "")
        if "/src/" not in name and not name.startswith(root):
            continue
        if "/tests/" in name or "/third_party/" in name:
            continue
        if not name.endswith(".cpp"):
            continue                      # 只统计实现文件（头文件会被多个 TU 重复计数）
        lines = entry.get("lines", [])
        # 只统计可执行行（count 为 null 的是非代码行）
        executable = [ln for ln in lines if ln.get("count") is not None]
        if not executable:
            continue
        covered = sum(1 for ln in executable if ln["count"] > 0)
        rel = name.split("/src/", 1)[1] if "/src/" in name else os.path.relpath(name, root)
        per_file[rel][0] += covered
        per_file[rel][1] += len(executable)

if not per_file:
    print("  未收集到覆盖率数据（检查是否用 -DLINAS_COVERAGE=ON 构建并实际运行过）")
    sys.exit(1)

rows = sorted(((c / t * 100.0 if t else 0.0, c, t, f) for f, (c, t) in per_file.items()))
total_c = sum(c for _, c, _, _ in rows)
total_t = sum(t for _, _, t, _ in rows)
total_pct = total_c / total_t * 100.0 if total_t else 0.0

print("  %-46s %6s  %s" % ("文件", "行覆盖", "覆盖/可执行"))
print("  " + "-" * 72)
for pct, c, t, name in rows:
    flag = "  " if pct >= 60 else ("! " if pct >= 30 else "!!")
    print("  %s%-44s %5.1f%%  %d/%d" % (flag, name[:44], pct, c, t))
print("  " + "-" * 72)
print("  合计: %d/%d = %.1f%%（%d 个文件）" % (total_c, total_t, total_pct, len(rows)))

# 简单分档统计，便于设定门槛
buckets = [(90, "≥90%"), (60, "60–89%"), (30, "30–59%"), (0, "<30%")]
counts = {label: 0 for _, label in buckets}
for pct, _, _, _ in rows:
    for threshold, label in buckets:
        if pct >= threshold:
            counts[label] += 1
            break
print("  分布: " + "，".join("%s %d 个" % (label, counts[label]) for _, label in buckets))

# ---- 门槛（硬门禁）：合计与最差文件 ----
if os.environ.get("NO_GATE", "0") != "1":
    min_total = float(os.environ.get("MIN_TOTAL", "55") or 0)
    min_file = float(os.environ.get("MIN_FILE", "20") or 0)
    worst_pct, _, _, worst_name = rows[0]
    failures = []
    if total_pct < min_total:
        failures.append("合计 %.1f%% < 门槛 %.1f%%" % (total_pct, min_total))
    if min_file > 0 and worst_pct < min_file:
        failures.append("最低文件 %s %.1f%% < 门槛 %.1f%%"
                        % (worst_name, worst_pct, min_file))
    if failures:
        print("  \033[31m覆盖率门槛未通过：%s\033[0m" % "；".join(failures))
        sys.exit(1)
    print("  \033[32m覆盖率门槛通过\033[0m（合计 ≥ %.1f%%，单文件 ≥ %.1f%%）"
          % (min_total, min_file))
else:
    print("  覆盖率门槛已跳过（--no-gate）")

if want_html:
    out_dir = os.path.join(build, "coverage")
    os.makedirs(out_dir, exist_ok=True)
    out = os.path.join(out_dir, "report.html")
    with open(out, "w", encoding="utf-8") as fh:
        fh.write("<!doctype html><meta charset='utf-8'><title>Linas coverage</title>\n")
        fh.write("<style>body{font:13px/1.5 system-ui,sans-serif;margin:24px}"
                 "td{padding:2px 10px;border-bottom:1px solid #eee}"
                 ".lo{color:#b91c1c}.mid{color:#b45309}.hi{color:#15803d}</style>\n")
        fh.write("<h1>Linas 行覆盖率</h1><p>合计 %d/%d = <b>%.1f%%</b></p>\n"
                 % (total_c, total_t, total_pct))
        fh.write("<table><tr><th>文件</th><th>行覆盖</th><th>覆盖/可执行</th></tr>\n")
        for pct, c, t, name in rows:
            cls = "hi" if pct >= 60 else ("mid" if pct >= 30 else "lo")
            fh.write("<tr><td>%s</td><td class='%s'>%.1f%%</td><td>%d/%d</td></tr>\n"
                     % (html.escape(name), cls, pct, c, t))
        fh.write("</table>\n")
    print("  HTML: " + out)
PY

#!/usr/bin/env python3
"""前端一致性检查（无需浏览器/jsdom）。

检查两件事：
  1) DOM id：`www/app.js` 里通过 $('x') / getElementById('x') / querySelector('#x') 引用的 id，
     必须能在 `www/index.html` 的 id="x" 或 app.js 动态创建的 id="x" 中找到；
  2) API 路径：`api('/api/...')` 里出现的路径（含 `/s/<token>`），必须存在于后端路由
     （从 src/webapi/api_server.cpp 提取，规则与 doc/api.md 的校验脚本一致）。

用途：`python3 scripts/check_frontend.py`，已接入 scripts/ci.sh。
退出码：0 = 通过；1 = 有悬空引用。
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
APP = ROOT / "www" / "app.js"
HTML = ROOT / "www" / "index.html"
# webapi 已按域拆成多个编译单元 → 扫描全部源文件
SERVERS = sorted((ROOT / "src" / "webapi").glob("api_server*.cpp"))

# 允许的例外：运行时由第三方/浏览器提供，或本来就是可选节点
IGNORED_IDS = set()


def collect_ids(text: str):
    ids = set(re.findall(r"""id=["']([A-Za-z0-9_-]+)["']""", text))
    # 动态创建：dlg.id = 'secDialog' / el.setAttribute('id','x')
    ids |= set(re.findall(r"""\.id\s*=\s*['"]([A-Za-z0-9_-]+)['"]""", text))
    # 对象字面量：input('x', { id: 'quarkRefreshToken' })
    ids |= set(re.findall(r"""\bid\s*:\s*['"]([A-Za-z0-9_-]+)['"]""", text))
    # 模板辅助：ghost('mountMkdir', ...) 生成 id="${id}"
    ids |= set(re.findall(r"""ghost\(\s*['"]([A-Za-z0-9_-]+)['"]""", text))
    return ids


def referenced_ids(js: str):
    quote = "['\"]"          # 单引号或双引号
    refs = set(re.findall(r"\$\(" + quote + r"([A-Za-z0-9_-]+)" + quote + r"\)", js))
    refs |= set(re.findall(r"getElementById\(" + quote + r"([A-Za-z0-9_-]+)" + quote + r"\)", js))
    # 只收完整选择器（'#id'）；'#port_' + key 这类前缀拼接不是 id 引用
    refs |= set(re.findall(r"querySelector(?:All)?\(\s*" + quote + r"#([A-Za-z0-9_-]+)" + quote + r"\s*\)", js))
    return refs


def server_routes(text: str):
    exact = set(re.findall(r'path == "(/api/[A-Za-z0-9_/-]+)"', text))
    prefix = set(re.findall(r'path\.rfind\("(/api/[A-Za-z0-9_/-]+)", 0\)', text))
    return exact | prefix


def frontend_paths(js: str):
    """api('/api/...') 与 api(`/api/...`) 中的字面量路径（截到 ? 或 ${）。"""
    raw = re.findall(r"""api\(\s*['"`](/api/[^'"`]*)['"`]""", js)
    paths = set()
    for item in raw:
        cut = len(item)
        for sep in ("?", "${"):
            pos = item.find(sep)
            if pos != -1:
                cut = min(cut, pos)
        paths.add(item[:cut])
    # 分享页链接（/s/<token>）
    if "/s/" in js:
        paths.add("/s/")
    return paths


def main() -> int:
    for path in (APP, HTML):
        if not path.exists():
            print("缺少文件: %s" % path, file=sys.stderr)
            return 1
    if not SERVERS:
        print("缺少 webapi 源文件", file=sys.stderr)
        return 1

    js = APP.read_text(encoding="utf-8")
    html = HTML.read_text(encoding="utf-8")
    server = "\n".join(p.read_text(encoding="utf-8") for p in SERVERS)

    defined = collect_ids(html) | collect_ids(js)
    used = referenced_ids(js) - IGNORED_IDS
    dangling = sorted(used - defined)

    routes = server_routes(server)
    paths = frontend_paths(js)
    # 前缀路由（如 /api/storage/）允许前端用其子路径
    def known(path: str) -> bool:
        if path in routes:
            return True
        if path.startswith("/s/"):
            return True
        return any(path == r.rstrip("/") or path.startswith(r if r.endswith("/") else r + "/")
                   for r in routes)

    unknown = sorted(p for p in paths if not known(p))

    print("DOM id：引用 %d 个，定义 %d 个（HTML %d / 动态 %d）"
          % (len(used), len(defined), len(collect_ids(html)), len(collect_ids(js))))
    print("API 路径：前端 %d 个，后端路由 %d 个" % (len(paths), len(routes)))

    ok = True
    if dangling:
        ok = False
        print("\n悬空 DOM id（前端引用但未定义）:", file=sys.stderr)
        for name in dangling:
            print("  #" + name, file=sys.stderr)
    if unknown:
        ok = False
        print("\n未匹配到后端路由的前端路径:", file=sys.stderr)
        for name in unknown:
            print("  " + name, file=sys.stderr)

    if ok:
        print("一致 ✓")
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())

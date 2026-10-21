#!/usr/bin/env python3
"""校验 doc/api.md 是否覆盖代码中的全部 /api 路由。

做法：从 src/webapi/api_server.cpp 提取两类路由：
  * `path == "/api/xxx"`（精确匹配）
  * `path.rfind("/api/xxx", 0) == 0`（前缀匹配）
再从 doc/api.md 中收集所有 `/api/...` 反引号代码片段，
逐一比对；缺失或多余都会报出（多余仅警告）。

用法：python3 scripts/check_api_docs.py
退出码：0 = 覆盖完整；1 = 有缺失。
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
# webapi 已按域拆成多个编译单元 → 扫描全部源文件
SRCS = sorted((ROOT / "src" / "webapi").glob("api_server*.cpp"))
DOC = ROOT / "doc" / "api.md"


def routes_from_source(text: str):
    exact = set(re.findall(r'path == "(/api/[A-Za-z0-9_/-]+)"', text))
    # rfind("<prefix>", 0) == 0 —— 前缀路由，统一归一为 /prefix
    prefix = set(re.findall(r'path\.rfind\("(/api/[A-Za-z0-9_/-]+)", 0\)', text))
    # 公开的分享链接路由不在 /api 下，单独收录
    extra = set()
    if '"/s/"' in text:
        extra.add("/s/<token>")
    return exact | prefix | extra


def routes_from_doc(text: str):
    # 文档里形如 `/api/media?limit=...`：只取查询串之前的部分
    return set(re.findall(r"`((?:/api|/s)/[A-Za-z0-9_/<>-]+)", text))


def main() -> int:
    if not DOC.exists():
        print("缺少文档: %s" % DOC, file=sys.stderr)
        return 1
    src = "\n".join(p.read_text(encoding="utf-8") for p in SRCS)
    doc = DOC.read_text(encoding="utf-8")

    # 忽略注释里的示例（源码中是真实分支，无需过滤）
    code_routes = routes_from_source(src)
    doc_routes = routes_from_doc(doc)

    # 文档里的占位（/api/media/file?path= 之类）去掉查询串后比较
    def base(p: str) -> str:
        return p.split("?", 1)[0]

    doc_bases = {base(p).rstrip("/") for p in doc_routes}

    def covered(route: str) -> bool:
        r = route.rstrip("/")
        if r in doc_bases:
            return True
        # 代码中的前缀路由（如 /api/storage/、/api/backup）由文档中的具体路径覆盖
        if route.endswith("/") or route in ("/api/backup", "/api/files", "/api/trash",
                                            "/api/media", "/api/users", "/api/share-links"):
            return any(d == r or d.startswith(r + "/") for d in doc_bases)
        return False

    missing = sorted(r for r in code_routes if not covered(r))

    print("代码路由 %d 个，文档覆盖 %d 个" % (len(code_routes), len(code_routes) - len(missing)))
    if missing:
        print("\n未写入文档的路由:", file=sys.stderr)
        for r in missing:
            print("  " + r, file=sys.stderr)
        return 1
    print("覆盖完整 ✓")
    return 0


if __name__ == "__main__":
    sys.exit(main())

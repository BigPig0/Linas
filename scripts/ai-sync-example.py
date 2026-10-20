#!/usr/bin/env python3
"""Linas AI 同步参考客户端（最小可运行示例 / e2e 用）。

做的事：
  1. GET  /api/ai/media       拉取待分析清单（分页，keyset=after）
  2. GET  fileUrl/thumbUrl    取图（可选，默认只取前 N 张做示例）
  3. 造一个确定性的「假识别结果」（不依赖任何模型）
  4. POST /api/ai/results     回写（批量）
  5. GET  /api/ai/stats       打印统计

用法：
  python3 scripts/ai-sync-example.py --base http://127.0.0.1:8080 --token <AI_TOKEN>
  python3 scripts/ai-sync-example.py --base … --token … --dry-run --limit 10
  python3 scripts/ai-sync-example.py --base … --token … --only-fetch   # 只看清单/取图

只有标准库依赖。
"""
import argparse
import hashlib
import json
import sys
import urllib.error
import urllib.parse
import urllib.request

SCENES = ["beach", "indoor", "mountain", "city", "forest", "night"]
OBJECTS = ["person", "cat", "dog", "car", "food", "plant"]


def http(method, url, data=None, token=None, timeout=60, raw=False):
    headers = {}
    if data is not None:
        headers["Content-Type"] = "application/json"
    if token:
        headers["Authorization"] = "Bearer " + token
    body = json.dumps(data).encode() if data is not None else None
    req = urllib.request.Request(url, data=body, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            payload = resp.read()
            if raw:
                return resp.status, payload
            text = payload.decode(errors="replace")
            return resp.status, (json.loads(text) if text.strip().startswith(("{", "[")) else text)
    except urllib.error.HTTPError as exc:
        payload = exc.read()
        try:
            return exc.code, json.loads(payload)
        except Exception:                                # noqa: BLE001
            return exc.code, payload[:200]


def fake_result(item, model):
    """按路径摘要生成确定性的假标注：2~4 个物体 + 1 个场景 + 0~2 张脸。"""
    digest = hashlib.sha1(item["path"].encode()).digest()
    objects = [OBJECTS[digest[0] % len(OBJECTS)]]
    if digest[1] % 3 == 0:
        objects.append(OBJECTS[digest[2] % len(OBJECTS)])
    items = [{"kind": "object", "label": obj,
              "score": round(0.6 + (digest[3] % 40) / 100.0, 3)} for obj in dict.fromkeys(objects)]
    items.append({"kind": "scene", "label": SCENES[digest[4] % len(SCENES)],
                  "score": round(0.5 + (digest[5] % 45) / 100.0, 3)})
    # 人物：用 digest 生成 0~2 个稳定的人物键（便于相册聚合）
    people = []
    faces = digest[6] % 3
    for i in range(faces):
        key = "p_%02x%02x" % (digest[7 + i], digest[9 + i])
        box = "%.2f,%.2f,%.2f,%.2f" % (
            0.05 + (digest[11 + i] % 60) / 100.0,
            0.10 + (digest[12 + i] % 40) / 100.0,
            0.10 + (digest[13 + i] % 20) / 100.0,
            0.10 + (digest[14 + i] % 20) / 100.0)
        items.append({"kind": "face", "label": key, "score": 0.8, "box": box})
        people.append({"key": key})
    return {"model": model, "path": item["path"], "size": item["size"],
            "mtime": item["mtime"], "replace": True, "items": items, "people": people}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--base", required=True, help="http://host:port")
    ap.add_argument("--token", required=True, help="scope=ai 的 API Token")
    ap.add_argument("--model", default="example@1.0", help="模型标识 name@version")
    ap.add_argument("--limit", type=int, default=100, help="每页数量（≤500）")
    ap.add_argument("--max-pages", type=int, default=1000)
    ap.add_argument("--dry-run", action="store_true", help="只打印清单，不回写")
    ap.add_argument("--only-fetch", action="store_true", help="只拉清单并取一张图验证可达")
    ap.add_argument("--batch", type=int, default=100, help="每次回写的条数")
    args = ap.parse_args()

    base = args.base.rstrip("/")
    code, models = http("GET", base + "/api/ai/models", token=args.token)
    if code != 200:
        print("无法读取模型列表（HTTP %s）：%s" % (code, models), file=sys.stderr)
        return 1
    print("已注册模型：", [m["name"] + "@" + m["version"] for m in models] or "（无）")

    after = ""
    pages = 0
    total_seen = 0
    total_sent = 0
    total_accepted = 0
    while pages < args.max_pages:
        query = {"model": args.model, "limit": args.limit}
        if after:
            query["after"] = after
        code, body = http("GET", base + "/api/ai/media?" + urllib.parse.urlencode(query),
                          token=args.token)
        if code != 200:
            print("拉清单失败（HTTP %s）：%s" % (code, body), file=sys.stderr)
            return 1
        items = body.get("items", [])
        if not items:
            break
        pages += 1
        total_seen += len(items)
        print("第 %d 页：%d 条（待分析总数 %s）" % (pages, len(items), body.get("total")))

        if args.dry_run or args.only_fetch:
            for item in items[:3]:
                print("  -", item["path"], item["size"], "字节")
            if args.only_fetch and items:
                target = items[0]
                code, payload = http("GET", base + target["fileUrl"], token=args.token, raw=True)
                print("  取图验证：HTTP %s，%d 字节" % (code, len(payload)))
                code, payload = http("GET", base + target["thumbUrl"], token=args.token, raw=True)
                print("  取缩略图：HTTP %s，%d 字节" % (code, len(payload)))
        else:
            batch = [fake_result(item, args.model) for item in items]
            for start in range(0, len(batch), args.batch):
                chunk = batch[start:start + args.batch]
                code, resp = http("POST", base + "/api/ai/results",
                                  {"results": chunk}, token=args.token)
                if code not in (200, 400):
                    print("回写失败（HTTP %s）：%s" % (code, resp), file=sys.stderr)
                    return 1
                total_sent += len(chunk)
                total_accepted += int(resp.get("accepted", 0))
                for result in resp.get("results", []):
                    if not result.get("ok"):
                        print("  跳过：%s（%s）" % (result.get("path"), result.get("error")))

        after = items[-1]["path"]
        if len(items) < args.limit:
            break

    print("清单 %d 条；回写 %d 条（接受 %d）" % (total_seen, total_sent, total_accepted))
    code, stats = http("GET", base + "/api/ai/stats", token=args.token)
    print("统计：", json.dumps(stats, ensure_ascii=False) if code == 200 else stats)
    code, albums = http("GET", base + "/api/media/albums?by=person", token=args.token)
    if code == 200:
        print("人物相册：", [(a["label"], a["count"]) for a in albums[:10]])
    code, albums = http("GET", base + "/api/media/albums?by=object", token=args.token)
    if code == 200:
        print("物体相册：", [(a["label"], a["count"]) for a in albums[:10]])
    return 0


if __name__ == "__main__":
    sys.exit(main())

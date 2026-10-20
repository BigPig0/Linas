# AI 识别结果接口（供外部 AI 服务回写）

Linas 本身**不做机器视觉**。相册里的「人物 / 物体 / 场景」来自外部 AI 程序：
它在任意机器上运行（本机或另一台服务器），通过下面的 HTTP 接口**拉取待分析清单**、
**取图**、**回写结果**。Linas 负责存储、去重、过期判定与展示。

> 设计原则：Linas 不主动调度 AI（不需要出站网络）；AI 侧自己决定何时跑、跑多少、用什么模型。

## 0. 鉴权

用**专用 token**（最小权限），不要用管理员口令：

```bash
TOKEN=$(curl -s -X POST https://nas/api/api-tokens \
  -H "Authorization: Bearer $ADMIN_TOKEN" -H 'Content-Type: application/json' \
  -d '{"name":"ai-worker","scope":"ai","expiresSec":0}' | jq -r .token)
```

`scope=ai` 的权限边界：

| 允许 | 拒绝 |
|---|---|
| `GET /api/media*`（列表/缩略图/原图，含 Range） | 任何写操作（`/api/settings`、`/api/files`…） |
| `GET/POST/DELETE /api/ai/*` | `/api/users`、`/api/trash`、`/api/storage/*`、`/api/backup/*` |

请求头：`Authorization: Bearer <token>`。

## 1. 注册模型（可选，推荐）

```
POST /api/ai/models
{"name":"faces","version":"1.0","kind":"face","provider":"insightface"}
```
`kind`：`face` / `object` / `scene` / `text` / `nsfw` / `clip`（自定义字符串也可用）。
注册后 `GET /api/ai/models` 可查。模型名在结果里用 **`name@version`** 形式（如 `faces@1.0`），
同一文件可并存多个模型的结果。

## 2. 拉取待分析清单

```
GET /api/ai/media?model=faces@1.0&limit=100&after=<上一页最后一条的 path>&since=<mtime 下界>
```

```json
{
  "total": 1284,
  "model": "faces@1.0",
  "items": [
    {
      "path": "/srv/media/2026/10/IMG_0001.jpg",
      "name": "IMG_0001.jpg",
      "format": "jpg",
      "kind": 1,                       // 1=图片 2=视频 3=音频
      "size": 3481923,
      "mtime": 1792459800,
      "taken": 1792458000,
      "analyzed": false,
      "thumb": "…/thumbs/xx.jpg",
      "fileUrl": "/api/media/file?path=%2Fsrv%2Fmedia%2F…",
      "thumbUrl": "/api/media/thumb?path=…"
    }
  ]
}
```

要点：

- 传 `model` 时，**已经用当前文件版本分析过**的会被跳过（`src_size/src_mtime` 与文件一致）；
  文件被替换（size 或 mtime 变化）会自动重新出现 → 天然支持增量重算。
- 分页用 `after`（按 `path` 升序的 keyset），比 `offset` 稳定；`since` 可只取新文件。
- 取图：`fileUrl`（原图，支持 `Range`）与 `thumbUrl`（缩略图）。**人脸/物体识别建议用原图**，
  预览/向量化可用缩略图。

## 3. 回写结果（幂等）

```
POST /api/ai/results
```

单条：

```json
{
  "model": "faces@1.0",
  "path": "/srv/media/2026/10/IMG_0001.jpg",
  "size": 3481923,
  "mtime": 1792459800,
  "replace": true,
  "items": [
    {"kind":"face","label":"p_7f3a","score":0.982,"box":"0.31,0.22,0.12,0.16"},
    {"kind":"face","label":"p_91bc","score":0.915,"box":"0.55,0.28,0.10,0.13"},
    {"kind":"object","label":"cat","score":0.88},
    {"kind":"scene","label":"beach","score":0.77,"extra":"outdoor"}
  ],
  "people": [
    {"key":"p_7f3a","name":"张三"},
    {"key":"p_91bc"}
  ]
}
```

批量（推荐，一次 ≤ 500 条）：

```json
{"results": [ {…单条结构…}, {…} ]}
```

字段语义：

| 字段 | 说明 |
|---|---|
| `model` | `name@version`，必填 |
| `path` / `size` / `mtime` | **必须与拉清单时一致**；不一致返回 400 并在 `currentSize/currentMtime` 给新值（避免旧结果挂到新文件上） |
| `replace` | 默认 `true`：先删该文件该模型的旧结果（重算语义）；`false` 为累加 |
| `items[].kind` | `face`（label = 人物键）/ `object` / `scene` / `text` / 其它 |
| `items[].label` | 物体名、场景名、文本、人物键（≤128 字符） |
| `items[].score` | 0..1 置信度（可空） |
| `items[].box` | 归一化 `x,y,w,h`（0..1）；整图标注留空。**同文件同人物的多张脸靠 box 区分** |
| `items[].extra` | 自由字符串（≤512） |
| `people[]` | 人物键 → 显示名。**名字只在首次写入**；用户后续改名不会被覆盖 |

响应：

```json
{"ok": true, "accepted": 1, "rejected": 0,
 "results": [{"path":"…","model":"faces@1.0","ok":true,"items":4,"people":2}]}
```

幂等性：同样的 `(path, model, kind, label, box)` 重复提交只会更新，不会产生重复行。

## 4. 清理与统计

```
DELETE /api/ai/results?path=<urlencoded>&model=faces@1.0   # 清空某文件某模型（重算前）
DELETE /api/ai/results?path=<urlencoded>                   # 清空某文件全部模型
GET    /api/ai/stats
```

```json
{"media": 1284,
 "models": [{"model":"faces@1.0","analyzed":1200,"stale":84}]}
```
`stale` = 结果对应的文件版本已过期的媒体数（会被重新列入待分析清单）。

## 5. 相册与展示（读侧）

```
GET /api/media/albums?by=person      # 人物相册（按人脸聚类）
GET /api/media/albums?by=object      # 物体相册
GET /api/media/albums?by=scene       # 场景相册
GET /api/media/people                # 人物列表（id/key/name/cover/coverThumb/count）
GET /api/media?person=<id>           # 某人物所有照片
GET /api/media?ai=object:cat         # 按标注过滤（省略 label 即该类型全部）
POST /api/media/people/<id>          # {"name":"张三"} 改名
POST /api/media/people/<id>          # {"mergeInto":<另一 id>} 合并（人工纠正聚类）
```

媒体列表每条会带 `ai` 数组，例如 `["face:张三","object:cat","scene:beach"]`（face 已命名时显示名字）。

## 6. 参考客户端

`scripts/ai-sync-example.py` 是最小可运行示例（拉清单 → 造标注 → 回写 → 打印统计），
也用于 e2e 验证整条链路：

```bash
python3 scripts/ai-sync-example.py --base http://nas:8080 --token <AI_TOKEN> \
        --model example@1.0 --limit 50
# 只看清单不回写：
python3 scripts/ai-sync-example.py --base … --token … --dry-run
```

## 7. 约定与限制

- **不做**：Linas 不调度 AI、不存模型权重、不做推理；不提供向量检索（`extra` 可存向量 id，自行关联）。
- 缩略图可能不足人脸识别精度，建议 AI 侧用 `fileUrl` 取原图（支持 `Range` 分段读取）。
- 一个人物键（`label`）跨文件复用 → 同一人物的照片会自动聚合到同一相册。
- 若 AI 侧重置聚类（键变化），先 `DELETE /api/ai/results?path=…&model=…` 再回写即可；
  旧人物可用 `people` 合并接口人工归并。

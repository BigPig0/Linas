# Linas 同步服务端对齐 Syncthing — 差距分析与实施计划

> 版本：1.2 ｜ 日期：2026-12-18 ｜ 状态：**S1–S5 全部完成**；P2 决策已定（见 §8）
> 前置：服务端 P4.0/P4.1 已实现（`cloud_drive_design.md` §9.6）；本文记录"对齐 Syncthing"各阶段落地情况。
> 参考源码：`thirdparty/syncthing`（v2.2.0 浅克隆，最新发布版；本机安装版仅为参考实例，不要求版本一致）。
> 约定：同步目标以 `@private` 为主（`share:` 共享位置不是同步的典型场景，保持现状不扩展）。

---

## 1. 拓扑差异与总原则

Syncthing 是 P2P（BEP over TLS，设备互信、版本向量多点收敛）；Linas 是 **hub 拓扑**（客户端 ↔ NAS，HTTPS/WS，中心权威版本号）。
**对齐的目标不是实现 BEP 协议互通，而是功能概念与行为对齐**：块级增量、忽略规则语义、文件夹管理、状态/事件、冲突与修改者语义。

保留 Linas 现有中心化设计（单一 `version` 计数 + `baseVersion` 乐观锁），理由：
hub 是唯一权威，单计数器即无歧义；Syncthing 需要版本向量是因为多点无权威。
对齐策略：**用 `modifiedBy`（设备名）补齐信息量，不引入版本向量**（见 §3 P2 项）。

---

## 2. 现状（服务端已有）

| 能力 | 位置 | 说明 |
|---|---|---|
| 设备令牌 | `src/sync/sync_service.cpp` `CreateDevice/VerifyDeviceToken` | 随机 64 hex，仅存 SHA-256，可吊销 |
| 文件夹配对 | `sync_folders` + `CreateFolder` | 白名单根 + relPath + direction(two-way/up/down) + ignore_json + 每用户上限 |
| 增量 | `GET /changes`，游标 `(device_id,folder_id)` 持久化 | 基于 `fs_changes.seq`，含改名 oldPath，过期→`reset` |
| 初始清单 | `GET /manifest` | `fs_entries` 按 rel_path 分页，含整文件 SHA-256 |
| 写入 | 复用 `/api/files/*`（init/chunk/complete、delete、rename/move） | baseVersion 409 冲突检测 |
| 下载 | `GET /download` | Range + 历史版本 |
| WS 推送 | `/ws/sync`，`sync.ready` + `sync.change` | 单一事件类型 |
| 限速 | `[Sync] downloadLimit/uploadLimit` | 全局 |
| 版本/回收站 | `CFileService` 版本快照、fs_trash | 服务端 |

已知遗留（设计文档承认的）：只读设备（`sync_folder_users.can_write`）未在写路径强制；direction=down 的客户端上传未被服务端拦截。

---

## 3. Syncthing 参考要点与概念映射

关键源码位置（`thirdparty/syncthing/`）：

| Syncthing 概念 | 源码 | Linas 现状 | 差距定级 |
|---|---|---|---|
| FileInfo：`Version(Vector)`、`Sequence`、`Blocks[]`、`ModifiedBy`、`RawBlockSize` | `lib/protocol/bep_fileinfo.go`、`lib/protocol/vector.go` | 单一 version + seq；无块信息、无 modifiedBy | **P0：块信息**（§S3）；P1：modifiedBy（§S4） |
| 块尺寸：128 KiB–16 MiB 2 的幂，`DesiredPerFileBlocks=2000`（每文件 ≤2000 块），新旧相差 ≤2× 时保留旧档 | `lib/protocol/protocol.go:49-55`、`lib/scanner/walk.go:437-449` | 无块概念 | P0（§S3） |
| 逐块 SHA-256 + WeakHash（滚动哈希找重块） | `lib/scanner/blocks.go` | 仅整文件哈希 | P0：块哈希；P2：weak hash |
| Request 按块拉取（folder,name,offset,size,hash 校验） | `lib/protocol/bep_request_response.go` | Range 下载（整文件语义） | P0（§S3，见下文方案） |
| 临时文件 `.syncthing.<名>.tmp`、`.syncthing.*.tmp` 默认忽略 | `lib/fs/tempname.go` | `.linas-uploads`/`.linas-tmp` 暂存（内部目录已拒绝同步） | 无差距（语义等价），忽略默认项补齐（§S2） |
| 冲突命名 `.sync-conflict-YYYYMMDD-HHMMSS-<ShortID>`，MaxConflicts=10 | `lib/model/folder_sendrecv.go:2213` | `原名 (冲突 <设备名> <时间>).ext` | 无差距（信息量等价，命名保留现风格） |
| 文件夹类型 send-receive/send-only/receive-only；`IgnoreDelete`；`paused`；rescan | `lib/config/folderconfiguration.go:55,69` | direction 映射已有；无 pause/rescan/ignoreDelete | **P0：写方向强制**；P1：pause/rescan/ignoreDelete（§S1） |
| `.stignore` 语法：glob、`!` 反选、`(?d)` 可删标记、`include`、`//` 注释、caseSensitive 选项 | `lib/ignore/ignore.go` | ignore_json 仅存储不过滤，匹配语义未定义 | **P0：忽略规则**（§S2） |
| 文件夹共享给多设备/多用户 | folder.devices[] | `sync_folder_users` 表已建但无 API | P1（§S1） |
| REST：`/rest/db/status`、`completion`、`/rest/events`（StateChanged/ItemFinished/…） | `cmd/`、`lib/model/` | `/status` 极简；WS 仅 `sync.change` | P1（§S5） |
| 版本向量冲突收敛 | `lib/protocol/vector.go` | baseVersion 乐观锁 + 冲突副本 | 不做（hub 有权威，§1） |
| 设备证书 PKI / 发现 / 中继 / NAT / 加密文件夹 | `lib/connections`、`lib/relay` | HTTPS + 设备 token | 不做（明确超范围） |
| symlink / 权限 / 属主同步（SyncOwnership 等） | `lib/fs/`、folder config | fs 层不支持 | P2（v2 决定） |

---

## 4. 差距清单（按优先级）

**P0 — 不做则同步功能在真实数据上不可用/不可信：**

1. **块级增量传输**：现状是"整文件 + 分块续传"。改一个 10 GB 文件末尾 4 KB 要重传 10 GB（Syncthing 只传 1 块）。这是 Syncthing 的核心价值，也是 `cloud_drive_design.md` 原本推到 P5 的项——本次提前。
2. **忽略规则语义**：现在 ignore 列表只是存档，服务端既不校验语法也不过滤 changes/manifest；客户端各自解释会导致两台机器状态分叉。
3. **写方向/只读强制**（P4.1 遗留）：down 文件夹与只读设备当前仍可写入。

**P1 — 对齐管理体验：**

4. 文件夹 pause/resume、rescan（触发对账）、`PATCH /folders/{id}`（改 ignore/direction）。
5. 文件夹共享给其他用户（`sync_folder_users` API 化）。
6. `modifiedBy`（哪个设备改的）贯穿 changes/manifest/版本历史。
7. 状态与事件对齐：per-folder 全局统计（files/bytes）、WS 事件细分（folder state / item start-finished / error）。

**P2 — 记录，暂不做：**

8. 版本向量（见 §1 理由）。
9. WeakHash、symlink/权限/属主同步、staggered 版本策略、选择性同步子路径。

**明确不做：** BEP 线协议、设备证书互信、发现/中继/NAT、加密文件夹、P2P 直连。

---

## 5. 实施计划

### S1 文件夹模型补齐（已完成 ✅ 2026-12-18）

落地：paused/ignore_delete 字段（schema v2）、`PATCH /folders/{id}`、
`POST /folders/{id}/rescan`、设备令牌写方向强制（down/只读配对 403）。
**范围修订**：同步固定为同一用户 `@private` 网盘内目录（撤掉了原计划的跨用户配对共享
与 `share:` 根支持，`[Sync] roots` 配置移除，ping 固定返回 `@private`）。

| 项 | 内容 |
|---|---|
| schema | `sync_folders` 增加 `paused INTEGER DEFAULT 0`、`ignore_delete INTEGER DEFAULT 0`（`CSchema::Migrate` 新 step，向后兼容） |
| API | `PATCH /api/sync/v1/folders/{id}`（paused/direction/ignore）；`POST /api/sync/v1/folders/{id}/rescan` → 对该配对 relPath 调 `CFileService::IndexTree`（幂等：未变条目不产生日志） |
| 方向强制 | 写路径（upload complete/delete/rename/move，设备令牌进入 `api_server_files.cpp` 处）加前缀校验：命中 `direction=down` 或 `can_write=0` 的配对 → 403。一个文件可能命中多个配对，取最宽松判定 |
| 文件夹共享 | `POST/DELETE /folders/{id}/users`（owner 限定）写 `sync_folder_users`；`ListFolders` 改为 `owner=我 OR 已共享给我`（共享文件夹只读跟随 can_write） |
| ping | capabilities 追加 `pause,rescan,folder-users`（旧客户端忽略未知能力，兼容） |
| 测试 | `test_sync.cpp` 新增：PATCH/pause 后 changes 不再推送、down 配对写 403、rescan 幂等、共享可见性与写限 |

### S2 忽略规则对齐 .stignore（已完成 ✅ 2026-12-18）

落地：`src/sync/sync_ignore.{h,cpp}`（glob→正则匹配器，`!`/`(?d)`/`(?i)`/`//`/`*`/`**`/`?`/`[...]`，
无斜杠模式全层级匹配 + 祖先目录命中传播到子树，内置 `~$*`/`.DS_Store`/`Thumbs.db`）；
`Changes`/`Manifest` 服务层过滤（分批取数保证游标/分页正确推进）；
`PATCH /folders/{id}` 的 ignore 接受 `.stignore` 文本或旧 JSON 数组（列格式兼容读取）；
`POST /folders/{id}/validate-ignore` 逐行校验。测试：`Sync_Ignore_Matcher`、`Sync_Ignore_Filtering`。

| 项 | 内容 |
|---|---|
| 新文件 | `src/sync/sync_ignore.{h,cpp}`：Syncthing 兼容匹配器。语法：`*`/`**`/`?`/`[a-z]`、`!` 反选（后匹配优先）、`(?d)` 标记（透传给客户端决定删除权）、`//`/`#` 注释、可选 `caseSensitive`（默认不敏感，对齐 Syncthing Windows 语义） |
| 数据 | `sync_folders.ignore_json` 迁移为 `.stignore` 文本（同列存储文本；读侧兼容旧 JSON 数组），新字段 `ignore_text` 语义 |
| 应用点 | ① `Manifest`/`Changes` 结果在服务层过滤（glob 难以下推 SQL；分页改为内部循环取满 limit）；② rescan/IndexTree 不把匹配项写进 `fs_changes`（配对视角） |
| 默认项 | 服务端始终过滤：`.linas-*` 内部目录（已有）、`~$*`、`.DS_Store`、`Thumbs.db`、`*.tmp` 暂存名 |
| API | `POST /folders/{id}/validate-ignore`（返回每行解析结果，供 UI） |
| 测试 | 新增 `test_sync_ignore.cpp`：语法解析（含 `(?d)`、`!`、`**`）、manifest/changes 过滤、分页不漏项、旧 JSON 兼容 |

> 实施修订（2026-12-18，模块未正式使用、无需旧版兼容）：`ignore_json` 列**写入时统一归一化为
> `.stignore` 文本**（CreateFolder/PATCH 把 JSON 数组请求转换后落库），读取端只按文本解析；
> 变更通过 `POST /folders/{id}`（PATCH）与 `POST /folders/{id}/validate-ignore` 提供。

### S3 块级索引与增量传输（已完成 ✅ 2026-12-18）

落地：
- `src/fs/fs_blocks.{h,cpp}`：块尺寸阶梯（128 KiB–16 MiB 2 的幂、每文件 ≤2000 块、新旧差 ≤2× 沿用旧档）、
  流式逐块+整文件双哈希（`ComputeBlocks`）、增量组装（`AssembleDelta`：basis 命中拷贝 + 上传流补缺，逐块与整文件哈希校验）。
- schema v4：`fs_block_meta(entry_id, block_size, content_hash)` + `fs_blocks(entry_id, idx, off, size, hash)`。
- 写路径统一挂接：`IndexCommitted` 后自动算块（改名/移动凭 content_hash 复用不重算；存量文件由 `/blocks` 端点懒回填）。
- `manifest` 条目带 `blockSize`；新端点 `GET /api/sync/v1/blocks?folder=&path=`（当前版本块清单，懒回填）。
- 增量上传（复用 `/api/files/upload` 会话）：
  `init` 请求可带 `blockSize`+`blocks[{idx,hash}]`（须严格递增、覆盖全文件、尺寸为 2 的幂，否则降级整文件）；
  响应 `needed:[{idx,offset,size}]`（basis 未命中的块）+ `targetSize`；basis 版本不匹配直接 409（fail fast）。
  `complete` 时服务端组装：校验逐块哈希与整文件哈希，失败返回 409（客户端应取消会话改整传）；
  data 流长度 = 缺失块总长（session.size），目标大小在 `tsize`。
- capabilities 追加 `delta,blocks`；旧客户端不传 blocks 完全不受影响。
- 测试：`Sync_Blocks_And_Delta`（阶梯/哈希/组装/篡改失败/basis 变化失败）、`Sync_Blocks_Index_Backfill`（写路径建索引/manifest 带 blockSize/改名复用）。

| 项 | 内容 |
|---|---|
| 块尺寸规则 | 对齐 Syncthing：128 KiB → 16 MiB 2 的幂，选最小使每文件 ≤ 2000 块；旧块相差 ≤2× 时沿用旧档（源码 `lib/protocol/bep_fileinfo.go:328`、`lib/scanner/walk.go:437`） |
| schema | `fs_entries` 加 `block_size INTEGER DEFAULT 0`；新表 `fs_blocks(entry_id BIGINT, idx INTEGER, off BIGINT, size INTEGER, hash CHAR(64), PRIMARY KEY(entry_id, idx))`（实施时改用 `fs_block_meta` 元表存 block_size，fs_entries 不加列） |
| 计算 | `CFileService` 写入落位（WriteFile/complete/restore）时流式计算逐块哈希（现已有整文件 SHA-256 的流式读取，扩展为分块双哈希：整文件 + 逐块）；`IndexTree`/对账时对 block_size=0 的存量文件**懒回填**（每次调用限预算，避免一次性扫全库） |
| 索引接口 | `manifest` 条目增加 `blockSize`（廉价，恒带）；块列表走新端点 `GET /api/sync/v1/blocks?folder=&path=&version=`（避免 manifest 膨胀；Syncthing 是索引内联块，hub 走 HTTP 按需取更合适） |
| 增量上传 | `POST /upload/begin` 扩展：请求可带 `blocks:[{idx,hash}]`（客户端对目标文件逐块哈希）与 `baseVersion`（服务器现存文件作为 basis）。响应 `needed:[{idx,offset,size}]`。客户端只传缺失块（现有 PATCH 分块会话复用）；`complete` 时服务端组装：暂存文件 ← basis 现存内容按块拷贝 + 新块写入，校验整文件 hash → fsync → rename（沿用现有原子落位）。basis 变化导致整文件 hash 不符 → 会话失败，客户端退回整文件上传 |
| 下载 | 现有 Range 已够按块拉取；`/blocks` 返回的 hash 供客户端校验（对齐 Request 消息的 hash 校验语义） |
| capabilities | 追加 `delta`；旧客户端不传 blocks → 走原整文件路径，零破坏 |
| 测试 | 单测：块尺寸阶梯、needed 计算、basis 组装 hash 校验；e2e：大文件改 1 块只传该块、basis 并发变更回退整传、续传 + delta 混合 |
| 明确不做 | weak hash（P2）、跨文件去重（dedup，P2） |

### S4 modifiedBy 与冲突语义（已完成 ✅ 2026-12-18）

落地：
- `fs_changes.device_id` 列启用（本就存在）：`CFileService::SetActorProvider` 注入
  "当前请求写入方"（webapi 从设备令牌解析出设备名；扫描/对账无 actor），`RecordChange` 自动带上。
- `fs_entries` 加 `modified_by`（schema v5）：`IndexCommitted` 有 actor 时记录，扫描保留原值。
- `User` 增加 `device` 字段（AuthorizeUserOrDevice / SyncDeviceAuth 填充）。
- changes/manifest 返回 `by`（JSON 仅非空时输出）。
- 测试 `Sync_ModifiedBy`：注入固定 actor 验证 entries/changes/manifest 全链路 + 扫描不覆盖。

| 项 | 内容 |
|---|---|
| schema | `fs_changes` 加 `actor VARCHAR(128) DEFAULT ''`；`fs_entries` 加 `modified_by VARCHAR(128) DEFAULT ''` |
| 填充 | 写路径把令牌身份（设备名 / `web` / `webdav`）作为 actor 写入（`source` 列已有，补"具体设备"粒度） |
| 接口 | changes/manifest/版本历史返回 `by`；冲突副本命名仍用设备名（客户端侧已有） |
| 测试 | 设备 A、B 先后写同一文件，changes 的 by 正确 |

### S5 状态与事件（已完成 ✅ 2026-12-18）

落地：
- `CSyncService::FolderStats`：per-pairing 全局规模（fs_entries 前缀内文件数/字节）
  + 未拉取变更数（与 Changes 同口径：前缀 + old_rel_path + seq > 已存游标）。
- `GET /status` 每配对返回 `globalFiles/globalBytes/pendingChanges/paused/state`
  （state = `paused` | `idle`；hub 无"同步中"状态，同步进度在客户端）。
- WS：`fs.change` 事件载荷已含 `seq/path/op/version/hash/source/deviceId`（S4 起 deviceId
  为实际设备名）——即 Syncthing `ItemFinished` 等价信息，随既有 `sync.change` 推送；
  休眠（paused）配对不单独过滤推送，但 `Changes` 返回空，客户端行为等效。
- `sync.error`：hub 无错误源（错误都发生在客户端/网络层），不做。
- 测试 `Sync_Folder_Stats`：初始统计、拉取后归零、前缀外不计、配对删除后失败。

| 项 | 内容 |
|---|---|
| `/status` | 每配对增加：`globalFiles/globalBytes`（fs_entries 前缀统计）、`pendingChanges`（seq > cursor 的条数）、`state`（idle/error，error 带 lastError） |
| WS | 保留 `sync.change`；新增 `sync.folder.state`（配对有变更→idle）、`sync.item`（ItemFinished 对齐：path/op/by/version）、`sync.error`；paused 配对不推送 |
| 测试 | status 统计正确性、事件序列（对齐 Syncthing StateChanged/ItemFinished 语义） |

### 阶段顺序与依赖

```
S1（模型补齐）→ S2（忽略规则）→ S3（块级增量，最大件）→ S4 → S5
```

S3 依赖 S2（忽略过滤先稳定，避免块索引为被忽略文件白算）；S4/S5 独立，可并行插队。
每阶段完成即提交推送（Linas 硬性约定 4）。合计约 **16–22 人日**。

---

## 6. 兼容性

- 协议只做**加法**：新字段/新端点/新 capabilities；`/api/sync/v1` 前缀不变，旧客户端（含已实现的 Web 同步页）不受影响。
- schema 全部走 `CSchema::Migrate` 增量 step；`fs_blocks` 懒回填，不强求一次性重建索引。
- 客户端规格（`sync_client_design.md`）在 S3 落地后需同步更新 §4 接口契约（blocks/delta 部分）。

## 7. 风险

| 风险 | 对策 |
|---|---|
| S3 basis 组装期间现存文件被改 | 组装前对 basis 打版本快照引用（或校验 mtime+version），不符即失败回退整传；整文件 hash 终校验兜底 |
| `fs_blocks` 表体积（1 GB ≈ 1000 行/文件） | 仅文件级存（目录不存）；懒回填限预算；可按配对清理已删 entry 的块行 |
| 忽略过滤影响分页正确性 | 服务层内部循环取满 limit；单测覆盖 |
| 写路径方向校验的遗漏（绕过 /api/files 的写入口，如 WebDAV） | 校验放在设备令牌进入文件 API 的统一入口处；WebDAV/会话路径不受影响（本来就走用户 ACL） |

---

## 8. P2 决策记录与后续任务（2026-12-18 评审定案）

### 8.1 已定决策

| 项 | 决策 | 说明 |
|---|---|---|
| WeakHash / 内容定义分块 | **做，随客户端实现** | 服务端协议已天然支持（`AssembleDelta` 按 `(hash,size)` 匹配 basis、不关心目标块偏移）。只需客户端把"固定偏移分块"换成"滚动哈希对齐 basis 内容的分块"，插入/删除类修改即可只传差量。**客户端实现时必须预留该接口** |
| delta 上传 e2e | **做，随客户端实现** | 客户端本身即最真实的 e2e（init→PATCH→complete→双端收敛）；届时补 Python e2e：大文件改 1 块只传该块、basis 并发变更回退整传 |
| 跨文件去重 | **不做** | 由 Linas 独立的"重复文件扫描"功能承担，同步层不引入块级引用计数 |
| 版本向量 | **不做（终版）** | hub 是唯一写入仲裁点：离线双改在推送瞬间被 `baseVersion` 409 捕获并生成冲突副本，无需事后收敛。即便未来做 BT 直连**传输**，写路径仍经 hub，VV 依旧多余 |
| 固定同步文件夹 | **已实现** | 网盘下固定 `Sync` 目录（`[Sync] root` 可配，默认 `Sync`）；配对只能建在其内（`Sync` 或 `Sync/<子目录>`）；`POST /folders` 幂等引导该目录；`GET /ping` 返回 `syncRoot`。文件页/同步页的专门 UI 待设计 |
| 版本历史 by | **已实现** | 版本快照 `createdBy` 记实际写入方（设备名；系统/对账记 `system`）；`/api/files/versions` 已返回该字段 |
| fs_blocks 清理 + 日志保留 | **已实现** | `CFileService::Maintain(cutoff)`：清理过期 `fs_changes`（保留期与 `[Sync] changeRetentionDays` 对齐）+ 失效块索引行；同步模块每日调度（首次延迟 5 分钟） |

### 8.2 设备间直连 P2P —— BT 传输可行性分析（结论：受限版可行，列为 P2）

**能复用什么**：`libtorrent` 已是依赖（离线下载在用），自带 DHT/tracker/PEX（NAT 穿透）、
piece 哈希完整性、多点并发。把它当"传输加速器"是成熟路径。

**推荐的受限形态（hub 权威不变）**：
- 索引/清单/游标/冲突检测**全部仍走 hub HTTPS**（现状不变）；
- 仅"大数据搬运"用 BT 私有种子：初始拉取大文件夹时，hub 把快照发布为**私有 torrent**
  （hub 常驻做种 + 充当 tracker，同账号设备互为 peer）；piece 完整性由 BT 保证，
  落地后逐文件校验 manifest 哈希；小变更照旧走 HTTPS；
- 写路径不经 BT → 冲突模型、配额、审计、`baseVersion` 语义全部保持。

**为什么不建议做完整 P2P 同步（写路径直连）**：
1. 冲突仲裁移到端侧 → 需要 VV/合并逻辑，推翻 hub 权威模型（§8.1 第 4 条）；
2. 数据不经服务端 → 配额、审计、回收站、版本快照全部失效或要双写；
3. 设备在线率不稳定（笔记本/手机），写路径直连的可靠性反而低于 hub。

**做受限版的成本清单**：私有种子鉴权（token 化 infohash、防外泄）、libtorrent 嵌入
linas-web 的端口/线程/限速管理、做种生命周期（空间回收、过期下架）、客户端防火墙/权限、
传输层抽象（HTTPS / BT 可切换）。**预估 5–8 人日，放客户端阶段之后做**。

### 8.3 移交客户端阶段的事项清单

1. WeakHash/内容定义分块（§8.1，服务端零改动，客户端哈希策略可扩展）；
2. delta e2e（§8.1，客户端落地时补）；
3. 配对路径固定为 `syncRoot` 下（`ping.syncRoot` 已下发）；
4. Windows 大小写冲突处理、maxConflicts 冲突副本上限（客户端生成副本时执行）；
5. 冲突副本命名沿用 `原名 (冲突 <设备名> <时间>).ext`，设备名取登录设备。

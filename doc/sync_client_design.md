# Linas 同步客户端设计（P4.2）

> 版本：1.0 ｜ 日期：2026-11-14 ｜ 状态：服务端 P4.0/P4.1 已实现；客户端待实现
> 关联文档：`cloud_drive_design.md` §9（同步协议/服务端表）、`linas_client_plan.md` §9（UI 入口与约束）
> 适用范围：Linux 与 Windows 桌面客户端；NAS 为同步 hub（不做 P2P / 中继）

本文档是**客户端的实现规格**，服务端接口以本文为准（均已在 `linas-web` 落地并有 e2e 覆盖）。
客户端代码位于 `client/`（xamlui 应用壳 + `linas-client-core`），只新增模块与页面，不改应用壳架构。

---

## 1. 范围与约束

| 项 | 约定 |
|---|---|
| 平台 | Linux（inotify）、Windows 10/11（ReadDirectoryChangesW） |
| 同步拓扑 | 客户端 ↔ NAS，双向/仅上传/仅下载；v1 不做多点直连 |
| 同步范围 | 服务端白名单根（`[Sync] roots`，默认仅 `@private`），按文件夹配对（可指定子目录） |
| 冲突 | 永不静默覆盖；保留两者，命名 `原名 (冲突 <设备名> <yyyy-MM-dd HH-mm-ss>).扩展名` |
| 选择性同步 | v1 不支持子路径排除（整文件夹同步），`.linasignore` 只做忽略 |
| 版本 | 上传/删除/恢复均产生服务端版本；客户端不本地保存历史 |
| 传输 | HTTPS + 分块上传（支持断点续传）、Range 下载 |
| 权限 | 设备令牌只能访问文件/回收站/同步接口；用户会话用于注册与管理设备 |

---

## 2. 客户端结构（新增部分）

```
client/
  core/
    include/rdcore/          （沿用）
    src/
    sync/                    新增：平台无关同步引擎（linas-client-core）
      sync_engine.{h,cpp}    调度器：扫描/队列/冲突/重试
      sync_state.{h,cpp}     本地状态库（SQLite via ludb）
      sync_scanner.{h,cpp}   目录扫描 + 哈希（SHA-256）
      sync_watcher_linux.cpp inotify
      sync_watcher_win.cpp   ReadDirectoryChangesW
      sync_api.{h,cpp}       /api/sync/v1 + /api/files/*（设备令牌）
  modules/
    sync/                    UI 模块（侧边导航「同步」）
      sync_page.{h,cpp}
      pairing_wizard.{h,cpp}
      conflict_list.{h,cpp}
  app/                       （沿用应用壳，仅注册新模块与页面）
```

依赖：`uvnetplus`（HTTPS/Range/分块）、`crypto`（SHA-256）、`ludb`（`state.db`）、`uvlogplus`、`util`。
构建：out-of-source `build/client`，不加 `-j`，依赖从 `$HOME/install` 查找。

---

## 3. 认证与设备

### 3.1 首次登录 / 注册设备

1. 用户用账号密码登录：`POST /api/login` → `token`（会话，24h）。
2. 注册设备：`POST /api/sync/v1/devices`（Bearer 会话令牌）

```json
{"name": "DESKTOP-01", "platform": "windows"}
```

响应（**明文 token 只返回这次**）：

```json
{"ok": true, "deviceId": 3, "token": "64 hex chars", "user": "alice",
 "name": "DESKTOP-01", "platform": "windows"}
```

3. 设备名用于冲突副本命名；用户可在设置中改（重新注册或后续 P4.3 支持改名）。
4. token 存储：Windows DPAPI / Linux（libsecret 或 0600 文件），绝不写日志。
5. 设备被吊销时所有同步接口返回 401 → 客户端暂停同步并提示重新登录/注册。

### 3.2 请求头

```
Authorization: Bearer <device-token>
```

设备令牌可用于：`/api/sync/v1/*`、`/api/files/*`（含上传/删除/改名/移动/回收站）。
不可用于 `/api/users`、`/api/system` 等管理接口。

---

## 4. 服务端接口契约

> 全部路径前缀 `/api/sync/v1`，除非另注。`folder` 为服务端返回的配对 id。
> 时间字段为 Unix 秒；`hash` 为整文件 SHA-256（小写 hex，可为空串）。

### 4.1 `GET /ping`

```json
{"server":"linas","user":"alice","time":1794650000,
 "roots":["@private"],"chunkSize":8388608,"maxFoldersPerUser":20,
 "capabilities":["changes","manifest","download","versions","ws-change"]}
```

`capabilities` 用于客户端灰度：已含 `changes/manifest/download/versions/ws-change`；
写入通过文件 API（见 §4.5）。新增能力只追加字段，客户端缺失时降级。

### 4.2 文件夹配对

- `GET /folders` → `{folders:[{id,name,root,path,direction,ignore,cursor}]}`
- `POST /folders`

```json
{"name":"工作文档","root":"@private","path":"work","direction":"two-way",
 "ignore":[".git","node_modules","*.tmp"]}
```

响应 `201 {id,name,root,path,direction,cursor:0}`。
`direction`：`two-way` / `up`（仅上传）/ `down`（仅下载）。
错误：根不在白名单（400）、重复配对（400）、超上限（400）、无权限（400）。

- `DELETE /folders/{id}` → `{ok:true}`（只删配对，不删任何文件）

### 4.2b WebSocket 推送（`/ws/sync`）

```
GET /ws/sync?token=<device-token>        （或 Authorization: Bearer）
```

- 升级成功后服务端立即下发 `{"topic":"sync.ready","data":{"deviceId":N}}`；
- 之后每次文件变更推送：

```json
{"topic":"sync.change","data":{"seq":1024,"root":"@private","owner":"alice",
  "path":"work/a.txt","oldPath":"","op":"update","version":7,"size":1234,
  "hash":"…","source":"api","deviceId":"","ts":1790000000}}
```

- `root=@private` 只推给该用户；`@public`/`share:*` 推给所有同步连接（客户端按已配对文件夹过滤）；
- 推送仅是“有新变更”的提示：客户端仍应以 `changes` 游标为准（去重/断线补拉），
  不能把 WS 当作可靠传输；未连接或断线时按 10–30s 轮询；
- 帧为文本帧；`sync.ready` 之前不要发送业务消息（服务端当前忽略客户端消息）。

### 4.3 增量 `GET /changes?folder=&cursor=&limit=`

- `cursor`：上次返回的 `nextCursor`；传 0 时服务端使用该设备已保存的游标。
- 返回：

```json
{"changes":[
   {"seq":1024,"op":"update","path":"work/a.txt","oldPath":"","version":7,
    "size":1234,"mtime":1790000000,"hash":"…","source":"web","isDir":false}
 ],
 "nextCursor":1024,"hasMore":false,"reset":false}
```

- `op`：`create/update/rename/move/restore/trash/purge/delete`（以服务端日志为准）。
- 服务端按文件夹 `root + path` 前缀过滤，并且 `oldPath` 命中前缀的改名也会返回（不会漏掉“移出”）。
- `reset=true`：游标早于日志保留期（`[Sync] changeRetentionDays`，默认 30 天）。
  客户端收到后停止应用增量，改走 §4.4 全量清单对比，然后把游标推进到 `nextCursor`。
- `hasMore=true` 时立即继续拉取，直到 false。

### 4.4 清单 `GET /manifest?folder=&after=&limit=`

按 `rel_path` 升序分页（`after` 为上一页 `nextAfter`，空 = 第一页）：

```json
{"entries":[{"path":"work/a.txt","version":7,"size":1234,
             "mtime":1790000000,"hash":"…","isDir":false}],
 "nextAfter":"work/a.txt","hasMore":true}
```

用途：首次同步与 `reset` 后的全量对比。`hash` 可能为空（懒计算），客户端需对空 hash
的文件按需下载/校验，不能仅凭空 hash 判定相同。

### 4.5 写入（复用文件 API，设备令牌可用）

| 操作 | 请求 | 说明 |
|---|---|---|
| 上传/覆盖 | `POST /api/files/upload/init?share=<root>&path=<rel>` | JSON: `{size,chunkSize,hash,baseVersion}`；`path` 为**根内路径**（folder.path + 相对路径） |
| | `PATCH /api/files/upload/{id}?offset=N` | 二进制；`offset` 必须等于返回的偏移；成功回 `{offset,size}` |
| | `POST /api/files/upload/{id}/complete` | 校验长度/hash → `baseVersion` 冲突检测 → 落位；成功 `201 {size,hash,version}` |
| | `DELETE /api/files/upload/{id}` | 取消并清理会话 |
| 删除 | `DELETE /api/files?share=&path=&baseVersion=` | 冲突 409；成功 `{result:"trashed"}` |
| 改名（同目录） | `POST /api/files/rename?share=&path=&baseVersion=` | JSON `{newName}` |
| 移动（跨目录） | `POST /api/files/move?share=&path=&baseVersion=` | JSON `{from,to}`（都在根内，目标父目录需已存在） |
| 下载 | `GET /api/sync/v1/download?folder=&path=&version=` | 支持 `Range`；`path` 为文件夹内相对路径 |
| 版本下载 | 同上加 `version=N` | 文件名带 `(vN)` |

**`baseVersion` 语义**：

- 新建：`0`（目标已存在 → 409，客户端生成冲突副本后改为新路径上传）。
- 覆盖：客户端上次同步/拉取到的 `version`（服务端与本地记录不一致 → 409）。
- 409 响应体带当前状态：`{error:"version conflict",version,size,mtime,hash,isDir}`。

`chunkSize` 由服务端在 init 响应里钳制（256KB–64MB，默认 8MB），客户端必须使用返回值，
不要自行假设。上传会话 24h 过期；过期/不存在返回 404/410，需重新 init。

### 4.6 状态 `GET /status`

设备信息、文件夹列表与游标、`chunkSize`、限速（字节/秒）。客户端用于设置页展示。

### 4.7 设备管理（用户会话）

- `GET /api/sync/v1/devices`：设备列表（createdAt/lastSeen/revoked）。
- `DELETE /api/sync/v1/devices/{id}`：吊销。客户端应提供“退出登录并吊销本设备”选项。

---

## 5. 本地状态库（`state.db`）

SQLite（`ludb`），与 `sync_engine` 同线程或单写线程访问。

```sql
sync_folders(
  id INTEGER PRIMARY KEY, server_folder_id INTEGER UNIQUE,
  root TEXT, server_path TEXT, local_path TEXT,
  direction TEXT, cursor INTEGER DEFAULT 0, paused INTEGER DEFAULT 0,
  last_sync_at INTEGER DEFAULT 0, last_error TEXT DEFAULT '');

local_entries(
  folder_id INTEGER NOT NULL, rel_path TEXT NOT NULL,
  size INTEGER, mtime INTEGER, hash TEXT, version INTEGER,
  etag TEXT, state TEXT,            -- clean/localDirty/remoteDirty/conflict/deleted
  is_dir INTEGER DEFAULT 0,
  PRIMARY KEY(folder_id, rel_path));

pending_ops(
  id INTEGER PRIMARY KEY, folder_id INTEGER, op TEXT,      -- upload/delete/move/mkdir
  path TEXT, new_path TEXT, base_version INTEGER,
  upload_id TEXT, offset INTEGER, size INTEGER, hash TEXT,
  attempts INTEGER DEFAULT 0, next_try_at INTEGER DEFAULT 0, error TEXT DEFAULT '');

sync_conflicts(
  id INTEGER PRIMARY KEY, folder_id INTEGER, rel_path TEXT,
  local_hash TEXT, remote_hash TEXT, local_mtime INTEGER, remote_mtime INTEGER,
  created_at INTEGER, resolved INTEGER DEFAULT 0, resolution TEXT DEFAULT '');
```

辅助：

- `state.db` 与日志放 `%LOCALAPPDATA%\Linas\sync\` / `~/.local/state/linas/sync/`；
- 上传临时文件放本地缓存目录（同盘），完成后 rename，避免半成品被 watcher 捕获；
- 忽略规则：服务端 `.linas-*`、`.users`、`~$*`、`.DS_Store`、`Thumbs.db` 一律忽略；
  客户端额外忽略 `state.db*`、临时上传目录。

---

## 6. 同步算法

### 6.1 启动与恢复

1. 读 `state.db`，对 `paused=0` 的文件夹恢复：先拉 `changes`，再处理 `pending_ops`。
2. `upload_id` 存在 → 用 `PATCH offset=<offset>` 续传；404/410 → 重新 init。
3. 每 10 分钟全量扫描一次（`(size,mtime)` 未变跳过，深度变化才计算 SHA-256）；
   watcher 事件只做“标记脏 + 去抖 500ms”，不直接哈希。
4. 网络失败指数退避（1s/2s/4s… 上限 60s），UI 显示最后一次错误。

### 6.2 下行（服务端 → 本地）

对每条 `change`：

| op | 本地 clean | 本地 dirty |
|---|---|---|
| create/update/restore | 下载到临时文件 → 校验 hash → 原子替换 → 更新状态 | 若本地内容 hash 相同则标 clean；否则生成冲突副本（保留本地 + 下载远端到冲突名） |
| rename/move | 若目标本地不存在：`rename`，否则冲突副本；随后按 paths 更新 `local_entries` | 同左，但先确认本地未改（`version` 匹配） |
| trash/purge/delete | 本地删除（移到系统回收站，可配置直接删）；目录删除递归处理 | 冲突：保留本地并生成 `… (冲突 …)` 副本，再应用删除？**v1：不删除本地脏文件**，仅在冲突列表提示 |

下载细节：

- 请求 `GET /download?folder=&path=`，写临时文件 `*.linas-part`；`Range` 支持断点续传（记录已收字节）；
- 完成后本地 SHA-256 与 `change.hash` 比较（空 hash 跳过比较）；
- 替换前若目标存在且本地 clean → 覆盖；若 dirty → 冲突流程。
- 目录条目（`isDir=true`）：只建目录，不下载。

### 6.3 上行（本地 → 服务端）

1. watcher/扫描发现本地变化 → 计算 size/mtime/hash → 与 `local_entries` 比较；
2. 新文件：`init(baseVersion=0, hash=本地 hash)` → 分块 → `complete`；
   - 409 → 说明远端已有同名文件：按“保留两者”生成冲突副本路径后改用新路径上传；
3. 修改文件：`baseVersion = local_entries.version`；
   - 409 → 远端已被改：生成冲突副本（远端内容先下载为 `原名 (冲突 设备 时间).ext`），
     本地文件以**新路径**上传（`baseVersion=0`），随后拉取远端变化；
4. 删除：`DELETE ... baseVersion=version`；409 → 远端已变：取消删除，恢复本地并提示；
5. 改名/移动：`rename/move ... baseVersion=version`；409 同上；
6. 目录新建：`POST /api/files/mkdir`（先于子项；服务端会保证祖先存在）。

分块上传：按服务端 `chunkSize` 顺序发 `PATCH offset`；每块成功才推进 offset；
网络中断后按 `upload_id + offset` 续传；大小/偏移错误（413）→ 重新 init（数据可能已变）。

### 6.4 冲突命名

```
原名 (冲突 <设备名> <yyyy-MM-dd HH-mm-ss>).扩展名
```

- 设备名去非法字符（`/ \ : * ? " < > |` → `_`），长度 ≤ 32；
- 同一秒多冲突追加 `-2`、`-3`；
- 冲突文件本身作为普通新文件参与同步（`baseVersion=0`），确保双方都保留；
- 客户端在「同步」页冲突列表展示双方大小/时间/hash，允许“保留本地/保留远端/两者都留”。

### 6.5 增量顺序与游标

- 严格按 `seq` 升序应用；每应用完一页才把 `cursor = nextCursor` 写入 `state.db`（崩溃可重放）；
- `pending_ops` 独立重试，不阻塞 `changes` 应用（但同一路径的上传要串行）；
- 同一路径同时有本地待上传与远端 change：以 `version` 判定，冲突优先。

### 6.6 平台细节

- **大小写**：Windows 不区分大小写，映射到服务端前统一 NFC；冲突检测按 `lower(path)`；
- **长路径**：Windows 用 `\\?\` 前缀；服务端路径上限 2048；
- **文件占用**：Windows 打开中的文件无法 rename/删除 → 重试队列，提示“文件被占用”；
- **符号链接**：不跟随（与服务器一致）；
- **权限**：只读本地文件/目录不参与上传，标记 `skipped` 并记录一次警告；
- **时间**：mtime 用 UTC 秒；FAT/exFAT 2 秒粒度导致误判时以 hash 为准。

---

## 7. UI 入口（对齐 `linas_client_plan.md` §9.3）

侧边导航新增「同步」，全部为现有壳的页面挂载：

| 区域 | 控件 | 行为 |
|---|---|---|
| 顶部 | 状态条 + 暂停全部 + 限速设置 | `GET /status`；限速先存本地（服务端限速字段已预留） |
| 空态 | 「添加同步文件夹」 | 打开配对向导 |
| 向导① | 服务器位置 | `GET /ping` 的 `roots` + 目录浏览（`GET /api/files?share=&path=`） |
| 向导② | 本地文件夹 | 系统目录选择器；拒绝盘根、与已有配对重叠 |
| 向导③ | 方向 / 忽略 | 双向/仅上传/仅下载；`.linasignore` 预览 |
| 文件夹卡片 | 状态/当前文件/速度/剩余/最近同步 | 本地引擎状态 + 轮询 `changes` |
| 文件夹卡片 | 暂停 / 立即同步 / 打开目录 / 移除 | 移除只删配对（二次确认） |
| 冲突列表 | 保留本地 / 保留远端 / 两者都留 | 展示双方大小/时间/hash |
| 日志 | 最近 200 条 + 导出 | 本地 `state.db` |

状态图标：`✓ 已同步`、`⟳ 同步中`、`⏸ 已暂停`、`⚠ 冲突`、`✕ 错误`。

---

## 8. 错误与重试

| HTTP | 含义 | 客户端动作 |
|---|---|---|
| 401 | 设备令牌无效/被吊销 | 暂停全部同步，提示重新登录/注册 |
| 403 | 无权限（只读共享/只读设备） | 跳过该操作，标记错误，不无限重试 |
| 404/410 | 上传会话过期/文件不存在 | 重新 init / 重新拉清单 |
| 409 | `baseVersion` 冲突 | 走冲突流程（§6.4），不覆盖 |
| 413 | 分块超限/超出声明大小 | 重新 init，使用服务端 `chunkSize` |
| 507 | 配额不足 | 暂停上传，通知用户 |
| 5xx/网络 | 临时失败 | 指数退避重试（上限 60s），记录日志 |

---

## 9. 安全

- 设备令牌等价于用户对文件/同步 API 的权限：只存安全存储，日志脱敏；
- 仅 HTTPS（客户端校验证书；自签场景由用户在设置中导入 CA）；
- 本地路径与服务器路径都做规范化与越界检查（拒绝 `..`、绝对路径、内部目录）；
- 冲突文件不自动删除；移除配对不动文件；
- 服务端审计已覆盖设备注册/吊销、文件夹订阅、上传/删除/冲突。

---

## 10. 测试与验收

### 10.1 客户端单测

| 用例 | 覆盖 |
|---|---|
| `SyncScanner_Basic` | 新增/修改/删除/改名识别、忽略规则、大小写映射 |
| `SyncState_Queue` | pending_ops 持久化、重启恢复、退避时间 |
| `SyncConflict_Name` | 冲突命名、去重后缀、非法字符 |
| `SyncManifest_Diff` | 清单对比只传差异 |
| `SyncUpload_Resume` | offset 续传、404 重新 init |

### 10.2 端到端（Linux + Windows 各跑一遍）

1. 首次配对 → 双向初始同步（含中文/空格/emoji 文件名、深层目录）；
2. 两端同时修改同一文件 → 两端都保留、冲突名符合规则；
3. 删除 vs 修改 → 不丢数据，冲突列表可见；
4. 大文件（≥1GB）中断续传；断网/重启后继续；
5. 文件夹改名/移动（含大量子项）；空目录同步；
6. `.linasignore` 生效；只读共享方向限制；
7. 设备吊销后立即停止并提示。

### 10.3 服务端验收（已具备）

- 单测 `Sync_*` 3 项、`Fs_*` 覆盖写/版本/回收站/检索；
- e2e：注册→配对→上传→changes→manifest→download→冲突 409→删除/移动→吊销。

---

## 11. 与服务端的分工 / 后续

| 事项 | 状态 |
|---|---|
| 设备/配对/增量/清单/下载 | 服务端已实现（P4.0） |
| 写入（上传/删除/改名/移动 + `baseVersion`） | 服务端已实现（P4.1，复用文件 API） |
| `sync.change` WebSocket 推送 | 已实现：`/ws/sync?token=`，`sync.ready` + `sync.change`；断线仍以 `changes` 补拉 |
| 只读设备（`can_write=0`）强制 | 服务端待实现；当前按用户 ACL |
| 配额/限速 | 配额已接入上传预检；限速字段已预留 |
| 客户端同步引擎 + 「同步」页 | 本文档范围（另一 agent 实现） |

**协议兼容原则**：服务端只新增字段/接口，不改变已有字段语义；客户端以 `ping.capabilities`
判断可用能力，缺失能力时降级（例如无 `ws-change` 就轮询）。

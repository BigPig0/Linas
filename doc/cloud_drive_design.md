# Linas 云盘与同步设计（P3 云盘内核 + P4 自研同步）

> 版本：1.8 ｜ 日期：2026-11-14 ｜ 状态：P3 文件内核/检索/收藏/活动完成（最近访问已移除）；P4.0 同步服务端、P4.1 同步写入已实施；客户端规格见 `sync_client_design.md`
> 关联文档：
> - `download_design.md`（P2 离线下载，已交付；§12 预留 `ImportTree` 钩子）
> - `sync_client_design.md`（P4.2 客户端实现规格：接口契约/本地状态库/同步算法/UI）
> - `linas_client_plan.md`（客户端规划，M0 已交付；本文只在其上补 UI 操作入口）
> - `design.md`（服务端分层与模块约定）
> - `../client/README.md`、`../client/docs/client_proto.md`

---

## 0. 已确认的决策

| 项 | 结论 |
|---|---|
| 路线 | **R0 基础能力 → P3 云盘内核 → P4 自研同步**（不跳步） |
| 数据真源 | **文件系统是内容真源，SQLite 是索引与变更日志的缓存** |
| 新写入路径 | 统一走 `CFileService`（`src/fs`）；旧协议写入用钩子 + 定期对账兜底 |
| 版本快照位置 | **每个根内 `.linas-versions`**（与数据同盘，hardlink/rename 快） |
| 同步白名单 | 管理员配置 `[Sync] roots`，**v1 默认只开 `@private`**，可按需加 `share:<名>` |
| 同步 UI 入口 | 客户端**侧边导航新增「同步」页**（复用既有应用壳，不新建壳） |
| 客户端形态 | 复用现有 `client/`（已并入本仓，xamlui，C++20）：**只加模块服务层与 UI 入口，不改应用壳架构** |
| 版本/回收站计费 | 默认计入配额（可配置关闭） |

---

## 1. 范围

### 做（对齐 File Browser / Nextcloud 文件核心 / Syncthing 主功能）

- 文件索引与列表：排序、过滤、分页、条目详情
- 搜索：文件名/路径（FTS5 trigram，中文子串友好）+ 过滤
- 分块上传、断点续传、大文件（>4GB）
- 版本历史：覆盖/删除前快照、列表、下载、恢复、保留策略
- 统一回收站：跨根聚合、恢复、冲突处理、保留期清理
- 收藏 / 文件活动（最近访问已移除）
- ETag / 内容哈希 / 写冲突检测（409）
- 同步：设备管理、文件夹配对、双向增量、冲突副本、断点续传、选择性同步、忽略规则、限速、暂停
- 客户端 UI：文件模块补齐云盘操作入口；新增「同步」页

### 不做（本轮明确排除）

- 日历 / 联系人 / 邮件 / Talk / Office / 联邦 / E2EE
- 移动端客户端（后续评估）
- 块级增量同步（v1 整文件 + 分块续传；CDC/rsync 类算法留 P5）
- 多人实时协同编辑
- `mount:` 外接挂载参与索引与同步（保持现状）
- 内容级搜索（PDF/Office 正文）留 P5

---

## 2. 现状与差距

| 能力 | 现状 | 差距 |
|---|---|---|
| 文件浏览 | `GET /api/files` 直接 `std::filesystem` 遍历 | 无条目 id、无 ETag/版本、无分页 |
| 上传 | 流式写临时文件后 `rename` | 无分块/断点；uvnetplus Content-Length 为 32 位 |
| 下载 | `GET /api/files/download` 支持 Range | 同上 32 位限制；无 ETag/304 |
| 共享协议 | FTP/WebDAV/SFTP/SMB 已可用 | 写入不产生变更记录 |
| 回收站 | 每共享 `.linas-trash/<batch>/{meta,item}` | 无统一索引/跨根视图；恢复冲突弱 |
| 分享链接 | `share_links` 只读、口令、过期 | 只到共享/目录级，未绑定文件条目 |
| 用户/组/ACL/配额/审计 | 已有 | 云盘需统一复用 |
| 搜索/收藏/活动/版本 | 无 | 全缺 |
| 同步 | 无 | 设备/文件夹/游标/增量/冲突/客户端全缺 |
| 客户端 | 仓库内 `client/` M0：壳 + 远控信令；文件/同步模块仅有规划 | 需补 REST 基座、文件模块、同步页 |

已核实的环境事实：

- 本机 SQLite 3.37.2：启用 FTS5（含 trigram）、JSON1。
- uvnetplus `http_base.h` 的 `m_nContentLen` 为 `uint32_t`，`SetHeader` 用 `std::stoi`。
- xamlui 控件集**没有 ListView/GridView**，列表类需用 `ItemsView`/`Repeater`/`TreeView`，或先在 xamlui 补列表控件。
- `linas_download::FinalizeTask`（`download_manager.cpp:1316`）目前用 `fs::rename` + 跨盘复制。

---

## 3. 总体架构

```
 Web 文件页 / REST API / 同步 API / 离线下载 / 共享协议
                         │
                 ┌───────▼────────┐
                 │  CFileService  │  src/fs (linas_fs)
                 │ 根解析 + ACL    │
                 │ 原子写 / 版本   │
                 │ 回收站 / 搜索   │
                 │ 索引 + 变更日志 │
                 └───────┬────────┘
        ┌────────────────┼──────────────────┐
        ▼                ▼                  ▼
   文件系统 roots      SQLite          事件总线 / WebSocket
   (@private/share:xxx fs_entries      fs.change
    )         fs_changes      sync.change
                       fs_search
```

依赖方向（下层不依赖上层）：

```
linas_core ← linas_auth / linas_storage ← linas_fs ← linas_sync / linas_webapi / linas_download
linas_fs 不依赖 linas_share
```

- 根解析与权限通过 `IRootPolicy` 注入（由 `webapi` 用 `share`/`auth` 实现后注入），避免 `fs ↔ share` 循环依赖。
- `linas_share` 通过 `fs_notify.h` 里的 `IFileChangeSink` 上报协议写操作；`fs` 不反向依赖 `share`。
- `linas_sync` 只读 `fs` 的索引与日志，写操作全部经 `CFileService`。

---

## 4. 目录与模块

```
src/fs/                      linas_fs
  fs_service.{h,cpp}         统一入口：resolve/list/stat/read/write/mkdir/delete/rename/move/copy/import
  fs_index.{h,cpp}           fs_entries CRUD、路径↔条目、inode 改名识别
  fs_journal.{h,cpp}         fs_changes 追加/游标/保留清理
  fs_version.{h,cpp}         版本快照、恢复、保留策略
  fs_trash.{h,cpp}           统一回收站（底层复用 CShareTrash 的目录布局）
  fs_search.{h,cpp}          FTS5 + LIKE 回退、过滤、重建
  fs_reconcile.{h,cpp}       启动/定时/手动对账
  fs_watch.{h,cpp}           inotify 封装（Linux 服务端；Windows 留接口）
  fs_path.{h,cpp}            根解析、路径安全、`.linas-*` 内部目录判定
  fs_notify.h                IRootPolicy / IFileChangeSink

src/sync/                    linas_sync
  sync_service.{h,cpp}       设备/文件夹/游标、changes/manifest 组装
  sync_store.{h,cpp}         sync_* 表 CRUD
  sync_upload.{h,cpp}        分块上传会话（.linas-uploads）
  sync_transfer.{h,cpp}      下载流式输出、Range、限速

client/                    # 仓库内，与 src/ 平级（独立 CMake 工程）
  core/src/rest_client.cpp   新增：REST 基座（urlencode/multipart/重试/token）
  core/src/ws_client.cpp     新增：WS 订阅（复用现有 /ws 通道）
  core/src/uploader.cpp      新增：分块上传 + 断点续传
  modules/files/             文件模块（服务层 + UI 页面）
  modules/sync/              同步模块（服务层 + UI 页面）
```

`linas_fs` 的 CMake：

```cmake
add_library(linas_fs STATIC <上述 cpp>)
target_link_libraries(linas_fs PUBLIC linas_core linas_auth linas_storage)
```

`linas_sync`：`PUBLIC linas_core linas_fs linas_auth`；
`linas_webapi` / `linas_download` 增加对 `linas_fs`（webapi 另加 `linas_sync`）的依赖。
`src/CMakeLists.txt` 在 `storage` 之后、`share` 之前插入 `add_subdirectory(fs)`，`sync` 放在 `download` 之后。

---

## 5. 数据模型

模块名 `fs` / `sync`，用 `CSchema::Migrate` 管理版本，`InitSchema` 成功后 `CSchema::Set`。

```sql
-- 文件条目：rel_path 为逻辑键；id 在改名/移动后保持稳定
CREATE TABLE fs_entries (
  id           INTEGER PRIMARY KEY AUTOINCREMENT,
  root         TEXT    NOT NULL,              -- @private | share:<名>
  owner        TEXT    NOT NULL DEFAULT '',   -- 仅 @private 有值
  rel_path     TEXT    NOT NULL,              -- 正斜杠、无前导 /
  parent_path  TEXT    NOT NULL DEFAULT '',
  name         TEXT    NOT NULL,
  kind         INTEGER NOT NULL,              -- 1=文件 2=目录
  size         INTEGER NOT NULL DEFAULT 0,
  mtime        INTEGER NOT NULL DEFAULT 0,
  inode        TEXT    NOT NULL DEFAULT '',   -- dev:ino，改名识别
  content_hash TEXT    NOT NULL DEFAULT '',   -- SHA-256（懒计算）
  hash_state   INTEGER NOT NULL DEFAULT 0,    -- 0未算 1计算中 2完整
  version      INTEGER NOT NULL DEFAULT 0,
  deleted      INTEGER NOT NULL DEFAULT 0,    -- 墓碑，供同步
  created_at   INTEGER NOT NULL DEFAULT 0,
  updated_at   INTEGER NOT NULL DEFAULT 0,
  UNIQUE(root, owner, rel_path)
);
CREATE INDEX idx_fs_parent  ON fs_entries(root, owner, parent_path, name);
CREATE INDEX idx_fs_hash    ON fs_entries(content_hash);
CREATE INDEX idx_fs_updated ON fs_entries(updated_at);

-- 变更日志：同步游标的唯一来源
CREATE TABLE fs_changes (
  seq          INTEGER PRIMARY KEY AUTOINCREMENT,
  root         TEXT    NOT NULL,
  owner        TEXT    NOT NULL DEFAULT '',
  rel_path     TEXT    NOT NULL,
  old_rel_path TEXT    NOT NULL DEFAULT '',
  entry_id     INTEGER NOT NULL,
  op           TEXT    NOT NULL,   -- create/update/delete/move/restore/trash/purge
  version      INTEGER NOT NULL,
  size         INTEGER NOT NULL DEFAULT 0,
  content_hash TEXT    NOT NULL DEFAULT '',
  source       TEXT    NOT NULL,   -- web/api/sync:<device>/share:webdav/scan/download
  device_id    TEXT    NOT NULL DEFAULT '',
  ts           INTEGER NOT NULL
);
CREATE INDEX idx_fs_changes_root ON fs_changes(root, owner, seq);

-- 版本快照（storage_path 相对根：.linas-versions/<entry_id>/<version>_<name>）
CREATE TABLE fs_versions (
  id           INTEGER PRIMARY KEY AUTOINCREMENT,
  entry_id     INTEGER NOT NULL,
  version      INTEGER NOT NULL,
  size         INTEGER NOT NULL,
  content_hash TEXT    NOT NULL DEFAULT '',
  storage_path TEXT    NOT NULL,
  created_by   TEXT    NOT NULL DEFAULT '',
  reason       TEXT    NOT NULL,   -- overwrite/delete/purge/restore/sync/manual
  created_at   INTEGER NOT NULL,
  UNIQUE(entry_id, version)
);

-- 回收站（目录布局复用 .linas-trash/<batch>/meta+item）
CREATE TABLE fs_trash (
  id            INTEGER PRIMARY KEY AUTOINCREMENT,
  entry_id      INTEGER NOT NULL,
  root          TEXT    NOT NULL,
  owner         TEXT    NOT NULL DEFAULT '',
  original_path TEXT    NOT NULL,
  trash_path    TEXT    NOT NULL,   -- 绝对路径
  size          INTEGER NOT NULL DEFAULT 0,
  deleted_by    TEXT    NOT NULL,
  deleted_at    INTEGER NOT NULL,
  expires_at    INTEGER NOT NULL DEFAULT 0
);

-- 收藏 / 最近（fs_recent 为历史遗留表，功能已移除、不再写入）
CREATE TABLE fs_favorites (
  user TEXT NOT NULL, root TEXT NOT NULL, rel_path TEXT NOT NULL,
  created_at INTEGER NOT NULL,
  PRIMARY KEY(user, root, rel_path)
);
CREATE TABLE fs_recent (
  user TEXT NOT NULL, root TEXT NOT NULL, rel_path TEXT NOT NULL,
  last_at INTEGER NOT NULL, hits INTEGER NOT NULL DEFAULT 1,
  PRIMARY KEY(user, root, rel_path)
);

-- 搜索：rowid = fs_entries.id；trigram 对中文子串友好，<3 字符回退 LIKE
CREATE VIRTUAL TABLE fs_search USING fts5(name, rel_path, tokenize='trigram');
```

约定：

- `owner` 只对 `@private` 有意义；`share:` 条目 `owner=''`，权限仍由 share ACL 决定。
- 公共空间已移除：网盘只有本人 `@private` 一个根；管理员登记的本地文件夹
  （storage_mounts, driver=local）不进入 fs 索引，由 `/api/mounts/*` 直接浏览。
- 目录也建条目（`kind=2`），才能追踪移动/删除与树形展示。
- 墓碑（`deleted=1`）保留到变更日志过期（默认 30 天），供同步端识别删除。

---

## 6. 写路径与一致性

### 6.1 统一写流程

```
resolve(root, owner, rel) → 路径安全 + ACL + 配额预检
  → 写 <root>/.linas-tmp/<uuid>
  → fsync + rename 到目标（同盘原子）
  → 覆盖/删除前把旧文件快照到 .linas-versions
  → 更新 fs_entries（id 稳定，version+1）
  → 追加 fs_changes
  → 更新 fs_search
  → 提交事务 → 发 fs.change → 审计
```

- **崩溃恢复**：文件先落盘、DB 后提交；启动时 `Reconcile` 修正“文件在、索引缺/旧”，并清理 `.linas-tmp` 残留。
- **改名识别**：对账用 `dev:ino` 匹配 → 更新 `rel_path`，不产生“删 + 建”。
- **幂等**：`fs_changes` 用 `(entry_id, version)` 天然去重；对账发现同版本只刷 mtime/size。
- **事务**：索引与日志同事务；FTS 更新放同事务内（FTS5 支持事务）。
- **批处理**：对账/重建每批 500 条提交，避免长事务阻塞 web 写入。

### 6.2 冲突控制

- 写请求可带 `If-Match: "<version>-<hash8>"`；不匹配返回 `409`，body 含当前 `version/size/mtime/etag`。
- 前端/客户端选择：覆盖 / 保留两者 / 跳过。**默认保留两者**（生成冲突副本，命名见 §9.4）。
- 不带 `If-Match` 的旧调用（现有 `www/app.js`）维持覆盖语义，但会先生成版本。

### 6.3 配额与审计

- `@private`：`CAuthManager::CheckUserQuota`；所有根：`CStorageManager::CheckWriteAllowed`；另查 `fs::space`。
- 版本与回收站是否计入配额由 `[Files] versionQuota=true` 控制（默认计入）。
- 审计：`fs.write/delete/move/restore/version/trash` 统一走 `CAuthManager::Audit`。

### 6.4 内部目录（一律隐藏 + 拒写）

| 目录 | 用途 |
|---|---|
| `.linas-tmp` | 写入临时文件 |
| `.linas-versions` | 版本快照 |
| `.linas-uploads` | 分块上传会话 |
| `.linas-downloads` | 离线下载暂存（已有） |
| `.linas-trash` | 回收站（已有，名可配） |

规则：不出现在文件页/搜索/协议目录列表/媒体扫描/回收站视图；任何接口写入 `.*` 命中内部目录一律 403。
现有 `api_server_files.cpp` 里的 `entryName == ".linas-downloads"` 判断改为统一函数 `CFsPath::IsInternal(name)`。

### 6.5 `CFileService` 写接口（P3.1 已实现）

| 方法 | 语义 |
|---|---|
| `Mkdir(root, owner, rel, out)` | 父目录必须存在；成功后索引并记 `create` |
| `WriteFile(root, owner, rel, data, hash, out)` | 写 `.linas-tmp/w-*` → fsync → rename；覆盖前快照旧内容 |
| `CommitFile(root, owner, rel, temp, hash, out)` | 分块上传收尾：把已完成临时文件原子提交，同样先快照 |
| `Rename(root, owner, from, to, overwrite, out)` | 同根改名/移动；目录整体平移后代路径，条目 id 不变 |
| `Delete(root, owner, rel, permanent)` | `permanent=false` 移入 `.linas-trash`；`true` 先快照再物理删除 |
| `ListVersions(root, owner, rel, out)` | 版本列表（墓碑条目也可查） |

约定：

- 每次写成功都会 `fs_entries.version+1` 并追加一条 `fs_changes`（`create/update/restore/rename/move/trash/purge`）。
- 临时目录固定为 `<root>/.linas-tmp`，提交失败时残留由启动对账清理。
- 覆盖写先 `hardlink` 旧文件到版本目录（跨盘退化为复制），再替换目标，因此旧版本不占双份空间。
- `Rename` 覆盖文件时，旧目标内容快照挂在**保留条目**的 id 下，保证按目标路径能查到版本。
- Web API 的 `mkdir/rename/delete/PUT upload` 已全部改走本服务；`share` 参数映射为
  空/`@files`→`@private`（本人网盘）、其它→`share:<名称>`；旧 `@public`/`@lib:` 已移除。
- 上传请求体先流式写入 `<root>/.linas-tmp/up-*`，完成后 `CommitFile` 原子落位。

### 6.6 分块上传（P3.1 已实现）

会话落盘在 `<根>/.linas-uploads/<uploadId>/`（`uploadId` 为 16 字节随机数的 hex）：

| 文件 | 内容 |
|---|---|
| `meta` | 单行 `key=value`：`root/owner/path/size/chunk/offset/hash/expires`，值中的 `%` 与控制字符按 `%XX` 转义 |
| `data` | 顺序追加的已收分块 |

协议：

1. `POST /api/files/upload/init?share=&path=`（也可写在 JSON 体里，查询参数优先）
   `{size, chunkSize, hash}` → `{uploadId, chunkSize, offset:0, expiresAt}`。
   `chunkSize` 钳制在 256KB–64MB，默认 4MB；`hash` 为整文件 SHA-256（可空）。
2. `PATCH /api/files/upload/{id}?offset=N`：请求体自动分流到 `data`，
   `offset` 必须等于会话当前偏移，否则 409 并返回真实偏移（断点续传）；
   单块超过 `chunkSize` 或超过声明大小 → 413。成功回 `{offset,size}`。
3. `POST /api/files/upload/{id}/complete`：偏移必须等于 `size`（否则 409 `upload incomplete`）；
   有 `hash` 时校验整文件 SHA-256（不符 400 `hash mismatch`，会话保留待取消）；
   通过后 `CommitFile` 原子落位并删除会话目录，返回 `{size,hash,version}`（201）。
4. `DELETE /api/files/upload/{id}`：取消并删除会话目录。

约束：

- 会话 24 小时过期，`init` 时顺带清理同根过期会话；过期后使用返回 410。
- 请求头阶段（PATCH）也要给文件服务提供用户上下文（`CFsUserScope`），
  否则根策略拿不到当前用户会判成无权。
- `complete` 失败（如 hash 不符）不会推进偏移，客户端应先 `DELETE` 再重新 `init`。
- 会话目录属内部目录，不出现在文件页/协议列表/搜索中。

---

## 7. 版本与回收站

### 7.1 版本

- 存储：`<root>/.linas-versions/<entry_id>/<version>_<safeName>`；同盘优先 `hardlink`，失败退化为复制。
- 触发：覆盖写、删除、清空回收站、同步覆盖、手动“保存版本”。
- 保留：`maxVersions=10`、`maxAgeDays=30`（`[Files]`），定时清理（1 小时一次）。
- 恢复：版本文件复制到 `.linas-tmp` → 走统一写路径 → `version+1`，日志 `restore`，原当前版本也会被快照。
- 查询/下载/恢复 API（P3.1 已实现，均在 `share`+`path` 下做与浏览一致的 ACL）：

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/api/files/versions` | `{currentVersion, versions:[{version,size,createdAt,hash,reason,createdBy}]}`（新版本在前） |
| GET | `/api/files/versions/download?version=N` | 流式下载指定版本（支持 Range），文件名加 `(vN)` 后缀 |
| POST | `/api/files/versions/restore?version=N`（或 JSON 体） | 恢复成功返回 `{version,size,hash}`；版本缺失 404，只读共享 403 |

版本快照挂在条目 id 下，因此文件改名后历史仍可查；文件被永久删除后条目变墓碑，
`ListVersions` 仍能取到 `purge` 版本。

### 7.2 回收站

- 底层沿用 `CShareTrash` 的 `.linas-trash/<batch>/{meta,item}`，`meta` 记录原相对路径（与共享侧格式一致，`CShareTrash` 可直接列出/还原）。
- 跨根聚合：`GET /api/trash/all` 汇总网盘、本人私人空间与可读共享，按删除时间倒序；
  Web 回收站提供「全部位置 / 当前位置」切换，还原/彻底删除按条目所属 `share` 操作。
- 新增 `fs_trash` 作为统一视图（跨根、按用户过滤）。
- 恢复到原路径；目标已存在返回 `409` + 冲突信息，前端选择重命名/覆盖/跳过。
- 协议删除（WebDAV DELETE、SMB 删除等）同样进回收站并记日志。

---

## 8. 服务端 API

现有 URL 全部保留，内部改走 `CFileService`；`GET /api/files` 只加字段不删字段。

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/api/files` | 已支持 `sort=name\|mtime\|size`、`order=asc\|desc`、`limit`(≤1000)/`offset`，响应含 `total`；`id/etag/hashState` 等字段随 `entry` 提供 |
| GET | `/api/files/search` | `q/share/path/type/limit/offset`（已实现，见 §8.1） |
| GET | `/api/files/entry` | 单条目详情（已实现：hash/owner/version/版本数/收藏） |
| GET | `/api/files/versions` | 版本列表（已实现） |
| GET | `/api/files/versions/download` | 下载指定版本（Range；已实现） |
| POST | `/api/files/versions/restore` | 恢复版本（已实现） |
| POST | `/api/files/favorite` | 收藏/取消（已实现） |
| GET | `/api/files/favorites` | 收藏列表（已实现） |
| GET | `/api/files/activity` | 条目/目录活动（来自 `fs_changes`，倒序；已实现） |
| POST | `/api/files/upload/init` | 分块上传初始化 → `uploadId/chunkSize/expiresAt/offset`（已实现） |
| PATCH | `/api/files/upload/{id}?offset=` | 上传分块（二进制，幂等偏移；已实现） |
| POST | `/api/files/upload/{id}/complete` | 校验 hash → 冲突检查 → 原子落位（已实现） |
| DELETE | `/api/files/upload/{id}` | 取消并清理（已实现） |
| POST | `/api/files/move` | `{from,to,baseVersion}` 同根移动/改名（已实现，设备令牌可用） |
| POST | `/api/files/conflict/resolve` | 覆盖/保留两者/跳过 |
| GET | `/api/files/stats` | 文件数/目录数/字节数（已实现） |
| GET | `/api/trash/all` | 跨根回收站聚合（网盘 + 本人私人空间 + 可读共享；每项带 `share/writable`；已实现） |
| POST | `/api/fs/reindex?share=` | 管理员按磁盘重建某个根的索引（同步执行，返回 `roots/indexed`；Web 文件页有入口） |

### 8.1 文件检索（P3.2 已实现）

`GET /api/files/search?q=<关键字>[&share=&path=&type=&limit=&offset=]`

- 关键字按**子串**匹配 `name` 或 `rel_path`，ASCII 大小写不敏感，中文按字节精确；
  `%`/`_`/`!` 均转义为字面量（`ESCAPE '!'`）。
- `share` 为空时检索范围：本人 `@private` + 该用户可读的共享；
  指定 `share` 时只搜该根（仍校验读权限）。
- `path` 限定目录前缀（含目录自身）；`type` 取 `file/dir/image/video/audio/doc/archive`，
  媒体/文档类按扩展名过滤。
- `limit` 默认 100、最大 200；`offset` 分页。响应：
  `{query,total,offset,limit,entries:[{name,path,root,share,isDir,size,mtime}]}`，
  `root` 是内部根键（`@private`/`share:x`），`share` 是前端可直接回填的
  `share` 参数（网盘为空串）。
- 已删除（墓碑）与内部目录（`.linas-*`、`.users`）不参与检索。
- 存储层当前用 `LIKE` 扫描 `fs_entries`（SQLite/MySQL 通用）；FTS5/trigram 与
  热门排序留作性能优化（10 万条目以上再评估）。

### 8.2 收藏 / 活动（最近访问已移除）

> **统一收藏改造后**，文件收藏的存储已迁移到 metadata 库的 `favorites`/`favorite_tags`
> 表（kind=file，见 `doc/design.md`「统一收藏」），支持多标签与跨页共用标签命名空间；
> fs 库的 `fs_favorites`/`fs_recent` 表不再创建（fs schema v3 为 no-op）。
> 本节保留为历史设计记录。

- 旧表：`fs_favorites(user, root, owner, rel_path, path_hash, created_at)`；
  唯一键 `path_hash = SHA1(user|root|owner|rel_path)`。
- `POST /api/files/favorite {favorite:true|false,tags?:[]}`：收藏/取消（读权限即可，
  按用户隔离）；收藏时可带标签，不传 `tags` = 沿用已有标签。
- `GET /api/files/favorites?tag=`：最多 500 条，按收藏时间倒序；返回
  `{name,path,root,share,isDir,size,mtime,version,hash,at,tags[]}`，已按当前用户
  ACL 过滤；`tag=` 按标签过滤、`tag=-` 仅「默认」。
- `GET /api/files/activity?share=&path=&limit=`：来自 `fs_changes`，支持条目或目录前缀
  （包含 `oldPath` 命中），按 `seq` 倒序，最多 200 条。
- `GET /api/files/entry`：单条目详情（含收藏状态与历史版本数），供客户端详情抽屉使用。
- `GET /api/files/stats?share=`：索引计数（文件/目录/字节）。
- Web 文件页：位置下拉底部固定「收藏夹」（横线与根路径分隔）；
  回收站只属于我的网盘，入口是网盘根目录下的伪目录（打开方式与普通文件夹一致）；收藏放在文件行「⋯」菜单与
  多选工具栏，网盘与本地文件夹都生效；分享只对文件夹开放并放在其「⋯」菜单；
  离线下载与转存任务合并到同一个「任务」弹窗；详情弹窗含最近活动；
  排序下拉与分页（200/页）；管理员可「重建索引」按磁盘内容刷新当前位置的索引。

同步 API 见 §9.2 / §9.6（前缀 `/api/sync/v1`，实现于 `api_server_sync.cpp`；
P4.0 已提供 ping/devices/folders/changes/manifest/download/status，写入接口在 P4.1）。

---

## 9. 同步协议与算法

### 9.1 拓扑与术语

```
Linux 客户端 ─┐
              ├── HTTPS/WS ──► Linas NAS（hub）
Windows 客户端 ┘
```

- **Device**：客户端设备，独立 token，可吊销。
- **SyncFolder**：白名单根下的一个目录（v1 允许 `@private` 任意子目录；`share:` 需白名单）。
- **Cursor**：`fs_changes.seq`，客户端增量拉取位置。
- **BaseVersion**：客户端上次同步到的版本，用于冲突检测。

### 9.2 协议

认证：`POST /api/sync/v1/devices`（用户会话）注册设备 → 返回设备 token（仅存哈希）；后续 `Authorization: Bearer <device-token>`。

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/ping` | 服务端版本、时间、能力集、白名单根 |
| GET | `/folders` | 本设备可见的同步文件夹与游标 |
| POST | `/folders` | 新建配对（root/relPath/direction/ignore） |
| DELETE | `/folders/{id}` | 移除配对（不影响文件） |
| GET | `/changes?folder=&cursor=&limit=` | 增量变更 |
| GET | `/manifest?folder=&cursor=&limit=` | 初始清单（一致快照：path/hash/size/mtime/version） |
| POST | `/upload/begin` | `{folder,path,size,hash,mtime,baseVersion,isDir}` → `uploadId/offset/chunkSize` 或 409 |
| PATCH | `/upload/{id}?offset=` | 分块，幂等 |
| POST | `/upload/{id}/commit` | 校验 hash → 原子落位 → `version/etag` |
| DELETE | `/upload/{id}` | 取消并清理 `.linas-uploads` |
| GET | `/download?folder=&path=&version=` | 流式下载，支持 Range/ETag |
| POST | `/delete` | `{folder,path,baseVersion}` |
| POST | `/move` | `{folder,from,to,baseVersion}` |
| GET | `/status` | 设备/文件夹状态、队列、限速 |
| WS | `sync.change` | 服务端 → 客户端变更通知（已实现：`/ws/sync?token=`，先 `sync.ready`） |

`changes` 返回示例：

```json
{
  "changes": [
    {"seq": 1024, "op": "update", "path": "a/b.txt", "oldPath": "",
     "version": 7, "size": 1234, "mtime": 1790000000, "hash": "…",
     "isDir": false, "source": "share:webdav"}
  ],
  "nextCursor": 1024, "hasMore": false, "reset": false
}
```

- `reset=true`：游标超出保留期（默认 30 天），客户端改走 `manifest` 全量对比，不阻塞。
- `manifest` 使用同一 `seq` 快照 + 分页（`cursor` 为 `seq` 上界），保证初始同步一致。

### 9.3 同步算法

客户端每路径状态：`clean / localDirty / remoteDirty / conflict / deleted`。

1. **本地扫描**：watcher 增量 + 每 10 分钟全量；`(size,mtime)` 快速判断，变化才算 SHA-256。
2. **拉取**：按 cursor 应用服务端变更；本地 clean → 下载/删除/移动；本地 dirty → 冲突处理。
3. **推送**：新增/修改 → `upload/begin` + 分块 + commit；删除 → `delete`；改名 → `move`。
4. **冲突**：永不静默覆盖，双方都保留；命名 `报告 (冲突 DESKTOP-01 2026-11-13 10-00-00).docx`。
5. **删除 vs 修改**：带 `baseVersion`，不匹配即冲突 → 恢复文件并生成冲突副本。
6. **重命名**：服务端日志已识别改名；客户端按 `move` 应用；目标存在 → 冲突。
7. **离线**：操作进本地持久队列，指数退避；重启按 `uploadId/offset` 续传。
8. **初始同步**：`manifest` 分页 + 本地扫描，按 path/hash 只传差异。
9. **大小写/编码**：统一 NFC；Windows 端大小写不敏感，冲突路径自动加后缀并提示。
10. **忽略**：`.linasignore` + 全局规则；`.linas-*`、`~$*`、`.DS_Store`、`Thumbs.db` 默认忽略；服务端同样过滤。

### 9.4 服务端表

```sql
CREATE TABLE sync_devices (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  user TEXT NOT NULL, name TEXT NOT NULL, platform TEXT NOT NULL,
  token_hash TEXT NOT NULL, created_at INTEGER NOT NULL,
  last_seen INTEGER NOT NULL DEFAULT 0, revoked INTEGER NOT NULL DEFAULT 0
);
CREATE TABLE sync_folders (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  owner TEXT NOT NULL, name TEXT NOT NULL,
  root TEXT NOT NULL,                 -- @private / share:<名>
  rel_path TEXT NOT NULL DEFAULT '',
  direction TEXT NOT NULL,            -- two-way / up / down
  ignore_json TEXT NOT NULL DEFAULT '[]',
  created_at INTEGER NOT NULL
);
CREATE TABLE sync_folder_users (
  folder_id INTEGER NOT NULL, user TEXT NOT NULL,
  can_write INTEGER NOT NULL DEFAULT 1,
  PRIMARY KEY(folder_id, user)
);
CREATE TABLE sync_cursors (
  device_id INTEGER NOT NULL, folder_id INTEGER NOT NULL,
  cursor INTEGER NOT NULL DEFAULT 0, updated_at INTEGER NOT NULL,
  PRIMARY KEY(device_id, folder_id)
);
```

### 9.5 客户端本地状态库（`state.db`）

```sql
sync_folders(id, server_folder_id, local_path, direction, cursor, paused)
local_entries(folder, rel_path, size, mtime, hash, version, etag, state)
pending_ops(id, folder, op, path, base_version, tmp_path, attempts, error)
sync_conflicts(id, folder, path, local_hash, remote_hash, created_at)
```

---

## 10. 客户端 UI 操作入口（在既有设计上增量）

### 10.1 原则

- **不改应用壳架构**：复用 `linas_client_plan.md` 的 M1 壳（侧边导航 + 模块页 + 权限过滤）。
- 每个入口都对齐现有服务端 API，客户端不新造服务端接口（同步接口除外，属本期新增）。
- 高风险操作（覆盖、删除、恢复覆盖）必须二次确认或冲突弹窗，不做“静默覆盖”。
- 长尾操作仍可引导到管理页，客户端只做高频子集。

### 10.2 文件模块（`client/modules/files`，对应规划 M5）

| 位置 | 入口 | 行为 / 对接 API | xamlui 控件 |
|---|---|---|---|
| 侧边导航「文件」 | 位置列表 | 我的网盘（`@private`，根目录含回收站）/ 本地文件夹（`mount:<id>`）/ 收藏夹 | `TreeView` + `ItemsView` |
| 顶部工具栏 | 路径面包屑 | 逐级跳转，支持粘贴路径 | `BreadcrumbBar` |
| 顶部工具栏 | 搜索框 | 当前目录 / 全局切换，输入防抖 300ms | `AutoSuggestBox` |
| 顶部工具栏 | 排序与视图 | 名称/时间/大小/类型；列表/网格 | `MenuFlyout` + `ToggleSwitch` 式分段 |
| 顶部工具栏 | 上传 | 选文件 / 选文件夹 / 拖拽；分块 + 断点续传 | 系统文件对话框 + `ProgressRing` |
| 列表项右键 | 下载 / 打开 | 单文件下载、目录打包 ZIP | `ContextMenu` |
| 列表项右键 | 重命名 | 行内编辑，冲突 409 提示 | `TextBox` + `InfoBar` |
| 列表项右键 | 删除 | 进回收站，带撤销提示 | `ContextMenu` + `InfoBar` |
| 列表项右键 | 详情 | 大小/时间/所有者/ETag/哈希/版本数/分享状态 | 右侧抽屉 `SplitView` |
| 列表项右键 | 版本历史 | 列表、下载、恢复 | `TabView` 或对话框 |
| 列表项右键 | 分享链接 | 生成/复制/撤销（`/api/share-links`） | 对话框 |
| 多选 | 批量操作 | 删除/移动/复制/下载 | 底部操作条 `CommandBar` |
| 冲突 | 冲突弹窗 | 覆盖 / 保留两者 / 跳过（默认保留两者） | `InfoBar` + 按钮组 |
| 回收站页 | 列表/恢复/清空 | 跨根聚合、恢复冲突处理 | `ItemsView` + `ContextMenu` |

> 控件缺口：xamlui 无 `ListView/GridView`。文件列表先用 `ItemsView` + `ItemContainer`（卡片/行式），
> 若需要多列排序表格，在 xamlui 仓补一个通用 `ListView`（保持框架通用，不在 client 内私造）。

### 10.3 同步页（新增页面，挂在 M1 壳的侧边导航，对应 P4.3 / M9）

| 区域 | 入口 | 行为 / 对接 API |
|---|---|---|
| 顶部状态条 | 连接/暂停全部/限速 | `/api/sync/v1/status`；暂停=本地停队列，不删配对 |
| 空态 | 「添加同步文件夹」按钮 | 打开向导 |
| 向导第 1 步 | 选服务器位置 | `GET /ping` 返回白名单根 → 目录树浏览（只允许白名单内） |
| 向导第 2 步 | 选本地文件夹 | 系统目录选择器；校验非系统盘根、非重叠路径 |
| 向导第 3 步 | 方向与忽略 | 双向 / 仅上传 / 仅下载；`.linasignore` 编辑器 |
| 文件夹卡片 | 状态/当前文件/速度/剩余/最近同步 | `/status` + WS `sync.change` 推送 |
| 文件夹卡片 | 暂停 / 立即同步 / 打开本地目录 / 移除 | 移除只删配对，不删文件（二次确认） |
| 冲突列表 | 保留本地 / 保留远端 / 两者都留 | 展示双方大小/时间/哈希 |
| 活动/日志 | 最近 200 条同步事件 | 本地 `state.db`，可导出 |

> 入口位置结论：**同步只在侧边「同步」页发起**；v1 不在文件页右键加“同步此文件夹”（后续可作为快捷入口）。

### 10.4 其他模块的入口（已有规划，仅补与云盘相关的项）

| 模块 | 入口 | 说明 |
|---|---|---|
| 应用壳（M1） | 侧边导航新增「同步」项 | 按功能权限显隐；未登录不显示 |
| 下载模块（M6） | 任务完成项「打开所在文件夹 / 在文件中显示」 | 对接离线下载 `final_path` |
| 下载模块 | 新建任务时目标位置下拉 | 复用 `[Download] roots`（`@private/mount:*/share:x`），与云盘根同一套语义 |
| 通知中心 | 冲突/配额/同步失败通知 | WS `sync.change` + `notify` |
| 设置页 | 服务器地址、账号、设备名 | 设备名用于冲突副本命名 |

### 10.5 客户端核心新增（服务层，不含新 UI 框架）

- `rest_client`：HTTPS/JSON、Bearer token、统一错误码、重试与超时；base URL 与登录态来自 M1。
- `ws_client`：订阅 `/ws`，事件 → `EventBus` → 模块页刷新。
- `uploader`：分块上传、断点续传、并发上限、本地限速。
- `sync engine`：扫描/watcher/队列/冲突/续传（M9 主体，UI 只读它的状态）。

依赖：`uvnetplus`（HTTP/WS/TLS）、`crypto`（SHA-256，R0 新增）、`ludb`/sqlite、`uvlogplus`、`util`。
client 的 CMake 需从 `$HOME/install` 查找这些库（当前只依赖 nanopb）。

---

## 11. 与现有功能集成

| 模块 | 做法 |
|---|---|
| 离线下载 | 落位（`rename`/跨盘复制）完成后调用 `CFileService::IndexTree(..., system=true)`，自动产生索引/日志；HTTP 与 BT（多子项）都适用，接口不变 |
| 共享协议 | `IFileChangeSink::Notify` 在 upload/rename/delete/move/copy 处上报；漏报由 60 秒对账兜底 |
| 媒体扫描 | 保持独立；对账把媒体文件纳入索引，文件页搜索即可覆盖 |
| 分享链接 | `share_links` 保持；新增 `entry_id` 可选列，重命名后链接仍有效 |
| 挂载（mount） | v1 不进 `fs` 与同步；文件页保持现有 mount 页 |
| 回收站 | `CShareTrash` 降为底层目录操作，`fs_trash` 做统一视图与保留策略 |

落位后的索引接口（P3.1 已实现）：

```cpp
// 扫描已存在的文件/目录树写入索引与 fs_changes；
// system=true 跳过 ACL（调用方在任务创建时已鉴权），仅做路径安全校验。
bool IndexTree(const std::string& rootKey, const std::string& owner,
               const std::string& relPath, int64_t* indexed,
               std::string& error, bool system = false);

// 把暂存文件/目录整体搬入根内（rename，跨盘退化为复制）并索引；
// 目标已存在时失败（重名后缀由调用方决定）。
bool ImportTree(const std::string& rootKey, const std::string& owner,
                const std::string& relPath, const std::string& stagingPath,
                FsEntry* out, std::string& error);
```

约定：`IndexTree` 对 inode/大小/mtime 未变的条目直接跳过，重复调用不产生日志；
`ImportTree` 用于"整目录带结构导入"，下载侧当前采用"先搬移、后 `IndexTree`"，
以便 BT 多子项与重名策略保持原有行为。

---

## 12. 配置

```ini
[Files]
; 文件索引与变更日志（关闭则退回纯文件系统浏览）
index=true
; 版本快照
versions=true
maxVersions=10
maxAgeDays=30
maxBytesPercent=10
versionQuota=true
; 回收站保留天数（0 = 永久）
trashDays=30

[Sync]
; 允许同步的根白名单（与 [Download] roots 同语义），v1 默认只开私人空间
roots=@private
; 允许的最大同步文件夹数（每用户）
maxFoldersPerUser=20
; 单块大小（字节）与上传会话过期（小时）
chunkSize=8388608
uploadExpireHours=24
; 变更日志保留天数（超期 → 客户端 reset 全量）
changeRetentionDays=30
; 全局限速（字节/秒，0 = 不限）
downloadLimit=0
uploadLimit=0
```

---

### 9.6 实现进度（P4.0）

已实现（`src/sync` + `api_server_sync.cpp`）：

| 能力 | 说明 |
|---|---|
| 设备令牌 | `POST/GET /devices`、`DELETE /devices/{id}`；token 32 字节随机，仅存 SHA-256；吊销后立即失效 |
| 文件夹配对 | `GET/POST /folders`、`DELETE /folders/{id}`；白名单 + 方向 + 每用户上限 + 重复配对拒绝 |
| 增量 | `GET /changes?folder=&cursor=&limit=`：按文件夹根/前缀过滤（含 `old_rel_path`，改名不丢），可带出 `reset` |
| 初始清单 | `GET /manifest?folder=&after=&limit=`：按 `rel_path` 升序分页 |
| 下载 | `GET /download?folder=&path=&version=`：流式 + Range，可选历史版本 |
| 状态/诊断 | `GET /ping`、`GET /status` |
| 变更推送 | `GET /ws/sync?token=`：`sync.ready` + `sync.change`（私有根只推所属用户） |

尚未实现（P4.1 剩余）：只读设备（`sync_folder_users.can_write=0`）强制、
客户端（Linux/Windows）同步模块与「同步」页（另一 agent 实现，规格见 `sync_client_design.md`）。

写入路径（P4.1 已接通，复用文件 API，设备令牌也可鉴权）：

| 操作 | 接口 | 冲突控制 |
|---|---|---|
| 新建/覆盖上传 | `POST /api/files/upload/init?share=&path=`（JSON 可带 `baseVersion`）→ `PATCH /api/files/upload/{id}?offset=` → `POST .../complete` | `complete` 校验：`baseVersion=0` 要求目标不存在；`>0` 要求版本一致，否则 409 + 当前 `version/size/mtime/hash` |
| 删除 | `DELETE /api/files?share=&path=&baseVersion=` | 版本不一致 → 409 |
| 重命名/移动 | `POST /api/files/rename`（同目录改名）/ `POST /api/files/move`（`{from,to}`，同根跨目录） | 版本不一致 → 409；禁止移到自身子目录 |

客户端拿到 409 后按 `原名 (冲突 <设备名> <时间>).扩展名` 生成副本再上传（服务端不做隐式覆盖）。

实现细节：

- 设备接口走用户会话令牌，其余接口走 `Authorization: Bearer <device-token>`；
  服务端把设备所属用户注入 `CFsUserScope`，路径与 ACL 复用文件页同一套实现。
- 游标按 `(device_id, folder_id)` 持久化；请求传 `cursor=0` 时自动续用已保存游标。
- `reset=true`：`fs_changes` 已按保留期清理（`[Sync] changeRetentionDays`），客户端应改走 `manifest`。
- Web「同步」页（`www/app.js` → `renderSync`）：设备列表/吊销、注册设备（令牌只显示一次）、
  服务端配对增删；文件夹接口同时接受用户会话与设备令牌，便于管理页预配置。

---

## 13. 安全

- 设备 token：32 字节随机，服务端只存 SHA-256；可吊销、可看最后在线；仅 HTTPS。
- 路径安全与 `fs` 同源：拒绝 `..`、绝对路径、符号链接跟随、`.linas-*` 内部目录。
- 白名单强制：`SyncFolder.root` 必须命中 `[Sync] roots`；`share:` 要求用户对该共享有读权限，写方向另需写权限。
- 只读设备：`sync_folder_users.can_write=0` 时，`upload/delete/move` 返回 403（P4.1 剩余：当前写入按用户 ACL 判定）。
- 审计：设备注册/吊销、文件夹订阅、上传/删除/冲突、批量删除。

---

## 14. 测试与验收

### 14.1 单元（沿用轻量 assert 风格）

| 用例 | 覆盖 |
|---|---|
| `Fs_Path_Roots` | `@private/share:x` 解析、越界、内部目录拒绝、`@public` 拒绝 |
| `Fs_Journal_Order` | 日志顺序、游标、墓碑、改名识别（inode） |
| `Fs_Version_Retention` | 数量/天数/比例三重保留、恢复后版本递增 |
| `Fs_Trash_Restore` | 恢复原路径、目标存在 409、跨根列表 |
| `Fs_Search_CJK` | 中文/ASCII 子串、类型与目录前缀、分页、通配符转义（当前 LIKE 实现） |
| `Fs_Conflict_KeepBoth` | `If-Match` 不匹配 409、保留两者命名 |
| `Fs_Reconcile` | 外部新增/修改/删除/改名后的索引修正 |
| `Sync_Device_Token_Lifecycle` | 注册/校验/吊销、跨用户吊销隔离（已实现） |
| `Sync_Folder_Validation` | 白名单/方向/重复/内部目录/上限（已实现） |
| `Sync_Changes_And_Manifest` | 前缀过滤、分页、游标持久化、改名 oldPath、reset（已实现） |
| `Sync_Conflict` | baseVersion 不匹配、删除 vs 修改（P4.1） |

### 14.2 e2e（沿用 `Linas/tests/e2e` 的 Python 驱动）

- 上传覆盖 → 产生版本 → 恢复
- 分块上传中断（kill 进程）→ 续传完成
- 删除进回收站 → 恢复 → 冲突恢复
- 搜索中文/英文/过滤/排序/收藏/活动
- WebDAV 外部写入 → 60 秒内文件页可见
- 下载完成经 `ImportTree` → 立即出现在索引/日志/搜索
- 大文件 5GB 上传/下载（uvnetplus 64 位）
- 双客户端同步：新建/修改/删除/改名/移动/并发修改冲突/离线/重启续传/中文空格 emoji

### 14.3 性能

| 指标 | 目标 |
|---|---|
| 10 万条目列表 | < 200ms |
| 中文子串搜索 | < 100ms |
| 10 万条目对账 | < 30s |
| 1GB 上传内存 | 平稳（不分块读入内存） |
| 局域网增量延迟 | < 2s |

### 14.4 回归

现有 `linas_unit` 205 项、下载 e2e、通知 e2e、前端冒烟/交互全部保持通过。

---

## 15. 阶段与排期

| 阶段 | 内容 | 人日 |
|---|---|---|
| **R0** | uvnetplus 64 位 Content-Length、分块请求体、下载 sink/Range/ETag、crypto SHA-256、`IFileWatcher`、内部目录统一判定 | 3–5 |
| **P3.0** | `src/fs` 骨架：根/路径/ACL、`fs_entries`、`fs_changes`、对账、只读列表/详情/搜索 API | 8–10 |
| **P3.1** | 写路径统一、分块上传、版本、回收站、配额/审计、下载 `ImportTree` 改造 | 8–10 |
| **P3.2** | FTS5 搜索、收藏/活动、Web 文件页（`www/app.js`）详情/版本/冲突/搜索 UI | 6–8 |
| **P3.3** | 协议钩子、对账优化、性能、e2e、文档、发布 | 5–7 |
| **P4.0** | 同步服务端：设备/文件夹/游标、changes/manifest、upload/download/delete/move、冲突 409、Python 客户端 e2e | 7–10 |
| **P4.1** | `client/core` REST/WS/uploader + 同步引擎（Linux 守护进程/CLI）、双客户端 e2e | 10–15 |
| **P4.2** | 文件模块 UI（M5 扩展）+ 同步页 UI（M9）、Windows 适配（watcher/服务/大小写/长路径）、打包 | 10–15 |
| **P4.3** | 选择性同步、忽略规则、限速、托盘/通知、文档与加固 | 4–7 |
| **合计** | | **61–87** |

最小可用切法：**P3.0 + P3.1 + P3.2**（云盘核心可用）→ **P4.0 + P4.1**（Linux 双向同步）→ 文件/同步 UI + Windows。

---

## 16. 风险与对策

| 风险 | 影响 | 对策 |
|---|---|---|
| 索引与文件系统漂移 | 文件页/同步看到旧数据 | 写路径统一 + 协议钩子 + 60 秒对账 + 手动 reindex |
| SQLite 写竞争 | 高并发上传卡顿 | WAL、单写线程、批量提交、短事务 |
| 版本/回收站占空间 | 磁盘膨胀 | 数量/天数/比例三重策略 + 定时清理 |
| 冲突语义复杂 | 数据丢失 | 永不覆盖 + 冲突副本 + 完整 e2e |
| uvnetplus 64 位改造 | 影响现有 HTTP | 分阶段改、保留兼容路径、全量回归 |
| 共享协议漏钩子 | 同步延迟 | 对账兜底 + 日志告警 + 手动触发 |
| xamlui 控件缺口（无 ListView） | 文件列表体验受限 | 先用 ItemsView；必要时在 xamlui 补通用列表控件 |
| Windows 差异 | 大小写/长路径/文件锁/watcher | 独立适配层 + Windows CI + 明确不支持项 |

---

## 17. 待确认（实施前最后确认）

1. 版本与回收站是否计入用户配额：默认**计入**，可用 `[Files] versionQuota=false` 关闭。
2. 冲突副本命名：默认 `原名 (冲突 <设备名> <时间>).扩展名`，与 Syncthing 风格一致。
3. 同步页 v1 是否需要“选择性同步子路径”：默认**不需要**——一个同步文件夹就是一个子目录，粒度已足够。

以上三点无异议则按 §15 顺序开工：R0 → P3.0。

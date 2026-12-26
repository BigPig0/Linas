# Linas 离线下载（BT / HTTP）设计

> 版本：1.0 ｜ 状态：已实现（D1–D4，HTTP 直链 + BT/libtorrent） ｜ 依赖：libtorrent-rasterbar 2.x（BSD-3-Clause）
>
> 本文定义 Linas「文件」页的**离线下载**能力：用户把磁力链接、`.torrent` 或
> HTTP(S) 直链交给后台任务，下载完成后落到**本人网盘**、**可写的本地文件夹**
> 或管理员白名单中的**共享目录**。引擎内嵌 libtorrent 单全局 session，**不依赖
> Transmission 进程，也不复用其代码**（Transmission 核心为 C++ / GPLv2，
> 与 Linas 的木兰宽松许可证不兼容，且不是为嵌入设计的稳定库）。

---

## 1. 目标与范围

### 1.1 目标

1. 文件页当前目录即可发起下载，任务在后台跑，关掉页面不影响。
2. 目标位置由**管理员白名单**约束：`@private`（本人网盘）、`mount:<id>`（本地
   文件夹，`mount:*` = 当前用户可写的全部本地文件夹）、
   `share:<名称>`（`[Share.<名称>]` 中定义的共享，且当前用户有写权限）。
3. 任务可暂停 / 继续 / 取消 / 删除（可选删数据），服务重启后能恢复。
4. 进度、速度、ETA、分享率通过现有 WebSocket 推送到文件页。
5. 半成品对文件页、SMB、WebDAV、FTP、SFTP、媒体扫描**不可见**。
6. 普通用户只能看见和操作自己的任务；管理员可看全部。

### 1.2 范围外（v1 明确不做）

- 不做 BT 协议自研（bencode / peer wire / DHT / uTP / 加密）。
- 不做多 session、每用户独立 session、每用户独立监听端口。
- 不迁移现有 Transmission 任务；不解析其 resume 文件。
- 不做 RSS 自动订阅、做种计划、WebSeed 优化、私有站点认证插件。
- 不做 `file://`、`ftp://`、`sftp://` 等非 HTTP(S) 的来源。
- 不做“远程 URL 由服务端代抓种子文件”（避免 SSRF）；只接受磁力与上传的种子。

### 1.3 与现有 `mount_tasks` 的区别

`src/mount` 里的 `mount_tasks` 是**网盘挂载的 HTTP 离线下载**：单任务串行、
目标必须是某个挂载点、没有 BT、没有任务持久化恢复。本模块独立实现，
不修改也不复用 `mount_tasks` 的表与调度：

| | `mount_tasks`（现有） | `download_tasks`（本设计） |
|---|---|---|
| 来源 | HTTP(S) | 磁力 / `.torrent` / HTTP(S) |
| 目标 | 挂载点内路径 | 私人空间 / 公共空间 / 共享目录 |
| 并发 | 1 个 | `maxActive` + `maxActivePerUser` |
| 引擎 | uvnetplus HTTP 客户端 | libtorrent（独立线程）+ uvnetplus HTTP 客户端 |
| 前端 | 挂载页 | 文件页 |

后续若两者交互体验趋同，可在前端合并为「下载」页的两个页签，后端仍保持独立。

---

## 2. 依赖与构建

### 2.1 libtorrent

- 版本：`libtorrent-rasterbar` 2.0.x（本机已有 2.0.9 运行库，装
  `libtorrent-rasterbar-dev` 即可）。
- 许可证：BSD-3-Clause，与 Linas 的木兰宽松许可证兼容。
- 依赖：Boost.System / OpenSSL；按工作区约定装到 `$HOME/install`。
- 只在**服务端**编译；桌面同步客户端不引入 libtorrent。
- 构建环境提示：发行版若只装了运行库（`libtorrent-rasterbar2.0`），
  还需要头文件与 `libtorrent-rasterbar.so` 链接名。可执行
  `sudo apt install libtorrent-rasterbar-dev libboost-system-dev`，
  或无 root 时把 dev 包解压到 `$HOME/install`：
  `include/libtorrent/`、`include/boost/`、`lib/libtorrent-rasterbar.so`。
  CMake 通过 `LINAS_WITH_BT`（默认 ON）自动探测，找不到时 BT 功能关闭、
  HTTP 直链不受影响。

### 2.2 CMake

```cmake
# src/download/CMakeLists.txt
add_library(linas_download STATIC
    download_manager.cpp
    download_store.cpp
    download_task.cpp
    destination.cpp
    bt_engine.cpp
    http_engine.cpp)

target_include_directories(linas_download PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(linas_download PUBLIC linas_core linas_auth linas_storage linas_share linas_mount)

# BT 可选：找不到 libtorrent 时自动关闭，其余模块不受影响
option(LINAS_WITH_BT "Enable BitTorrent downloads (libtorrent)" ON)
if(LINAS_WITH_BT)
    find_package(LibtorrentRasterbar QUIET)
    if(LibtorrentRasterbar_FOUND)
        target_compile_definitions(linas_download PUBLIC LINAS_WITH_BT=1)
        target_link_libraries(linas_download PRIVATE LibtorrentRasterbar::torrent-rasterbar)
    else()
        message(WARNING "libtorrent 未找到，离线下载仅支持 HTTP(S)")
    endif()
endif()
```

- `LINAS_WITH_BT` 未定义时：`POST /api/downloads` 对 `kind=bt` 返回
  `400 {"error":"BT 未启用"}`；HTTP 直链照常可用。
- `src/CMakeLists.txt` 增加 `add_subdirectory(download)`。
- `apps/web/main.cpp` 的模块列表追加 `download`：
  `"storage,auth,media,video,backup,share,mount,download,webapi"`。

---

## 3. 模块结构

```
src/download/
  download_manager.{h,cpp}   IModule：任务表、调度、配额预检、事件发布、重启恢复
  download_store.{h,cpp}     download_tasks / download_files 的读写（经 CDatabase）
  download_task.h            任务模型、状态枚举、状态机合法性
  destination.{h,cpp}        目标根解析（@private / mount:<id> / share:<name>）+ ACL + 路径安全
  bt_engine.{h,cpp}          libtorrent 全局 session（独立线程 + 命令队列 + 状态快照）
  http_engine.{h,cpp}        HTTP(S) 直链下载（uvnetplus 客户端，Range 续传）
src/webapi/api_server_download.cpp   REST 路由
www/app.js                   文件页「离线下载」「下载任务」入口
conf/linas.conf              [Download] 配置段
```

### 3.1 线程模型

```
libuv 主线程（Linas 事件循环）
  ├── CApiServer：/api/downloads/* 读写 SQLite、下发命令
  ├── CDownloadManager：每秒取快照 → 写 DB（每 5 秒一次）→ CEventBus 广播
  └── CHttpEngine：uvnetplus HTTP 客户端（流式写盘）

libtorrent 线程
  └── lt::session（单例）：alert 泵、torrent 句柄、resume data 存取
        ▲ 命令队列（add/pause/resume/remove/file-priority/save-resume）
        ▼ 状态快照（torrent_status 数组）
```

- **主线程绝不直接调用 libtorrent**：所有操作投递到命令队列，避免阻塞事件循环。
- 快照由 BT 线程生成（`std::vector<TorrentSnapshot>`），主线程只读拷贝。
- BT 线程内部做磁盘 I/O 与网络 I/O，失败通过 alert 转成任务错误。
- 退出时先 `session.pause()` → 保存 resume → join 线程，保证不丢进度。

### 3.2 单 session 的取舍

已确认 v1 使用**一个全局 session**：

- 共用：监听端口、DHT/PEX/LSD、UPnP/NAT-PMP、加密策略、全局限速。
- 每任务仍可独立设置：限速、顺序下载、文件选择、分享率上限。
- 用户隔离放在 **Linas 层**（owner + 目标目录 ACL），BT 网络层不区分用户。
- 用 `maxActivePerUser` 防止单个用户占满全局连接与带宽。

---

## 4. 配置

```ini
[Download]
; 是否启用离线下载
enable=true

; 目标位置白名单（逗号分隔，管理员配置，前端下拉只显示这些）
;   @private        = 本人网盘 <网盘根>/.users/<用户名>
;   mount:<id>      = 指定本地文件夹（storage_mounts，driver=local，需可写）
;   mount:*         = 当前用户可写的全部本地文件夹
;   share:<名称>    = [Share.<名称>] 定义的共享（仍需该用户有写权限）
roots=@private,mount:*

; 全局并发（0 = 不限）
maxActive=3
maxActivePerUser=1

; BT 网络
listenPort=6881
; 监听端口范围（listenPort 被占用时向后尝试；0 = 只监听 listenPort）
listenPortMax=6891
dht=true
pex=true
lsd=true
upnp=true
natpmp=true
; disabled | enabled | forced（forced = 强制加密，仅连加密 peer）
encryption=preferred

; 全局限速（字节/秒，0 = 不限）与备用限速
downloadLimit=0
uploadLimit=0
altDownloadLimit=0
altUploadLimit=0
altSpeedEnabled=false

; 完成后是否继续做种；false = 移到目标目录后停止
seedAfterComplete=false
; seedAfterComplete=true 时的分享率/时间上限，达到后再移动
seedRatioLimit=1.0
seedTimeLimit=3600

; 任务与 resume 数据目录（相对工作目录）
dataDir=./data/downloads

; 单任务默认选项（可被 API 覆盖）
defaultSequential=false
; 单个种子文件大小上限（字节）
maxTorrentBytes=10485760

; 完成/失败时经 [Notify] 通道（webhook/邮件）发送通知；未配置通道时自动忽略
notify=true

; 落点在媒体库根下时，完成后立即索引/刮削（安全空操作：非媒体文件、
; 非媒体根目录会被 CMediaLibrary::IndexFile 内部忽略）
autoIndexMedia=true
```

约定：

- `roots` 为空 = 离线下载不可用（接口返回 403）。
- `share:<名称>` 必须能在 `linas.conf`/`linas.local.conf` 里找到对应
  `[Share.<名称>]`，否则该根被忽略并记 WARN。
- 配置热更新：`CConfig::Reload()` 后由 `CDownloadManager::ApplyConfig()`
  重算白名单与全局限速；不重建 session（端口变更需重启）。

---

## 5. 数据模型

使用 `CSchema` 做版本管理（`CSchema::Set(m_db, "download", 1)`，
后续变更走 `CSchema::Migrate`）。SQL 经 `SqlDialect` 生成，保持
sqlite / mysql 兼容写法（与现有模块一致）。

```sql
CREATE TABLE IF NOT EXISTS download_tasks (
  id               INTEGER PRIMARY KEY AUTOINCREMENT,
  owner            VARCHAR(128),      -- 用户名；管理员可见全部
  kind             VARCHAR(8),        -- bt / http
  source           VARCHAR(4096),     -- magnet 链接或 HTTP URL（种子文件另存）
  info_hash        VARCHAR(64),       -- BT v1 hex；HTTP 为空
  name             VARCHAR(512),      -- 展示名 / 最终目录名
  dest_root        VARCHAR(128),      -- @private / mount:<id> / share:名称
  dest_path        VARCHAR(2048),     -- 目标根内的相对目录（'' = 根）
  staging_path     VARCHAR(2048),     -- <目标根>/.linas-downloads/<id>
  torrent_path     VARCHAR(2048),     -- 上传的 .torrent 落盘位置（BT）
  status           VARCHAR(24),       -- 见 5.1
  total_bytes      BIGINT DEFAULT 0,
  downloaded_bytes BIGINT DEFAULT 0,
  uploaded_bytes   BIGINT DEFAULT 0,
  download_rate    BIGINT DEFAULT 0,
  upload_rate      BIGINT DEFAULT 0,
  progress         INTEGER DEFAULT 0, -- 0..1000（千分比，避免浮点）
  eta_seconds      BIGINT DEFAULT -1, -- -1 = 未知
  ratio            INTEGER DEFAULT 0, -- 分享率 ×1000
  error            VARCHAR(1024),
  options_json     VARCHAR(2048),     -- sequential/limit/seed/paused…
  resume_path      VARCHAR(2048),     -- <dataDir>/resume/<id>.fastresume
  created_at       BIGINT,
  started_at       BIGINT,
  finished_at      BIGINT,
  updated_at       BIGINT,
  final_path       VARCHAR(4096)      -- 完成后落点（done 时写入；删除数据/前端跳转用）
);

CREATE INDEX IF NOT EXISTS idx_download_tasks_owner  ON download_tasks(owner, status);
CREATE INDEX IF NOT EXISTS idx_download_tasks_status ON download_tasks(status);

CREATE TABLE IF NOT EXISTS download_files (
  task_id    INTEGER,
  file_index INTEGER,
  path       VARCHAR(4096),   -- 种子内相对路径
  size       BIGINT,
  downloaded BIGINT DEFAULT 0,
  selected   INTEGER DEFAULT 1,
  PRIMARY KEY(task_id, file_index)
);
```

### 5.1 状态

| 状态 | 含义 | 允许的下一状态 |
|---|---|---|
| `queued` | 已入库，等待并发槽位 | `fetching_metadata` / `downloading` / `paused` / `cancelled` |
| `fetching_metadata` | 磁力解析中（拿不到 info dict） | `downloading` / `queued`（重启恢复）/ `failed` / `paused` / `cancelled` |
| `downloading` | 传输中 | `moving` / `queued`（重启恢复）/ `paused` / `failed` / `cancelled` |
| `paused` | 用户/配额/限速暂停，保留进度 | `queued` / `downloading` / `cancelled` |
| `moving` | 从暂存目录移到目标目录 | `done` / `failed`（保留暂存） |
| `done` | 完成；`seedAfterComplete=true` 时可能仍在做种 | — |
| `failed` | 出错，保留现场与 resume | `queued`（重试）/ `cancelled` |
| `cancelled` | 已取消，暂存已清理 | — |

状态迁移只由 `CDownloadManager` 写库；`download_task.h` 提供
`IsValidTransition(from, to)` 供单测和防御性检查。

### 5.2 持久化节奏

- 状态变更（创建、暂停、完成、失败）：立即写。
- 进度/速率：内存快照，**每 5 秒**批量 `UPDATE`，避免 SQLite 写放大。
- `downloaded_bytes` / `progress` 在 `moving` 前落一次终值。
- WebSocket 事件每秒发一次，但只发变更字段（见 8.2）。

---

## 6. 目标位置解析

### 6.1 根

`destination.cpp` 提供：

```cpp
struct DestinationRoot {
    std::string key;      // @private / mount:<id> / share:名称
    std::string label;    // 前端展示名
    std::string path;     // 绝对文件系统路径
    bool        writable; // 当前用户是否可写
};

std::vector<DestinationRoot> ListRoots(const User& user);
bool ResolveRoot(const User& user, const std::string& key,
                 DestinationRoot& out, std::string& error);
```

解析规则与 `api_server_files.cpp::ResolveSharePath` 完全一致：

| key | 路径 | 可写条件 |
|---|---|---|
| `@private` | `<Files root>/.users/<用户名>` | 用户名合法（网盘恒可写） |
| `mount:<id>` | 本地文件夹真实目录（`LocalRootPath`） | 非只读且用户有 `mount_acls` 写授权（落位前复核，权限变更 → 任务失败） |
| `share:<名称>` | `[Share.<名称>] path` | `writable=true` 且用户在该共享的 `writeUsers/writeGroups`（管理员放行） |

- 白名单 `mount:*` 展开为当前用户可写的全部本地文件夹；只读文件夹不进入下拉。
- 本地文件夹目标不写入网盘索引（无版本/回收站，由操作系统管理）；
  媒体文件落在媒体根下时仍会立即入库。

### 6.2 相对目录

- `dest.path` 只允许相对路径；归一化后必须仍在根内。
- 拒绝：`..`、绝对路径、`\` 开头的路径、包含 NUL、符号链接逃逸。
- 校验方式与现有文件 API 相同：`weakly_canonical(root / rel)`，
  再比较前缀（必须等于根或 `根 + '/'`）。
- 目标根下的 `.linas-downloads/` 与 `.users/` 不可作为 `dest.path`
  （公共空间写入私人空间目录会被拒绝）。

### 6.3 最终落点

```
<根>/<dest.path>/<任务名>/                 # BT：多文件种子保留目录结构
<根>/<dest.path>/<任务名>                  # BT：单文件种子
<根>/<dest.path>/<文件名>                  # HTTP：取 Content-Disposition 或 URL 末段
```

- 重名：追加 ` (2)`、` (3)`……，在移动时原子判定（先 `rename`，失败再递增）。
- 任务名清洗：去掉 `/ \ : * ? " < > |` 与控制字符，长度上限 200 字节；
  空名回退为 `download-<id>`。

---

## 7. 暂存、移动与配额

### 7.1 暂存目录

```
<根>/.linas-downloads/<task-id>/          # 传输中的半成品与 .torrent
<dataDir>/resume/<task-id>.fastresume     # libtorrent resume data
<dataDir>/torrents/<task-id>.torrent      # 上传的种子文件
```

- BT 线程直接把文件写到 `<根>/.linas-downloads/<task-id>/`，
  **不经过主线程**，因此大文件（>4GB）不受 uvnetplus 32 位长度限制影响。
- 现有 `share_path.h` 的 `IsInternalVPath` 已拦截 `.linas-part-*`；
  本次把 `.linas-downloads` 加入同一名单，并在：
  - `share_manager.cpp`（FTP / WebDAV / SFTP / SMB 的路径入口）
  - `api_server_files.cpp`（文件页列目录、下载、ZIP）
  - `api_server_media.cpp` / `media_scanner`（媒体扫描）
  - `CShareTrash`（回收站）
  一并按“内部路径”处理：不列、不可读写、不扫描。
- 部分 FTP/SMB 客户端会显示点目录：SMB 侧已在 `hiddenNames` 中加 `.users`，
  同样追加 `.linas-downloads`。

### 7.2 完成移动

1. 暂停该 torrent（`auto_managed=false`，停止做种）。
2. 目标目录父路径不存在则 `create_directories`。
3. 计算最终名（去重）。
4. 同盘：`fs::rename` 原子移动；跨盘：`copy_file` + `remove`，
   期间任务状态 `moving`，失败则保留暂存目录并置 `failed`。
5. 写 `finished_at`、清理 resume 与 torrent 文件、删空的暂存目录。
6. 发 `download.done` 事件（通知模块 + WebSocket）。

> `seedAfterComplete=true` 时：先不移动，继续在暂存目录做种，达到
> `seedRatioLimit`/`seedTimeLimit` 后再走上面的移动流程；期间状态仍为 `done`，
> 但 `staging_path` 保留，前端提示“做种中”。

### 7.3 配额与磁盘

三个检查点，全部复用现有能力：

| 时机 | 检查 | 失败处理 |
|---|---|---|
| 创建任务 | `CAuthManager::UserQuota` / `UserUsage`；`CStorageManager::CheckWriteAllowed(根, 0)` | 507 / 403，任务不落库 |
| 拿到元数据（BT） | 同上 + 种子总大小 | 任务 `failed`，提示超额 |
| 移动前 | 再查一次剩余空间 | 任务 `failed`，暂存保留 |

- 运行中：每 60 秒检查一次，超配额则 `paused` + `error="配额不足"`。
- 本地文件夹与共享目录不受用户配额约束（但要检查磁盘余量）。
- 私人空间计入用户配额（与现有 `UserUsage` 口径一致：私人空间 + 私有相册）。

---

## 8. Web API

统一前缀 `/api/downloads`，鉴权与现有 `/api/*` 一致（Bearer / `X-Auth-Token` /
`?token=`）。普通用户只能访问 `owner=自己` 的任务，管理员可看全部。

### 8.1 路由

| 方法 | 路径 | 权限 | 说明 |
|---|---|---|---|
| GET | `/api/downloads/roots` | 登录 | 可写目标位置 + 剩余空间 `{roots:[{key,label,freeBytes,writable}]}` |
| GET | `/api/downloads?scope=mine\|all&status=&sort=&order=&limit=&offset=` | 登录 | 任务列表；`scope=all` 仅管理员有效；返回 `{tasks,total,limit,offset,active}` |
| GET | `/api/downloads/<id>` | 登录（owner/管理员） | 详情：任务 + `files[]` + `trackers[]` + `peers[]` |
| POST | `/api/downloads` | 登录 | 新建任务（见 8.3） |
| POST | `/api/downloads/<id>/pause` | owner/管理员 | 暂停（BT：保留进度；HTTP：中止连接保留 `.part`） |
| POST | `/api/downloads/<id>/resume` | owner/管理员 | 继续（回到队列，等待并发槽位；`failed` 等价重试） |
| POST | `/api/downloads/<id>/retry` | owner/管理员 | 失败任务重试（HTTP 续传 `.part`；BT 重新加种；非 `failed` 返回 409） |
| POST | `/api/downloads/<id>/cancel` | owner/管理员 | 取消并清理暂存 |
| DELETE | `/api/downloads/<id>?deleteData=1` | owner/管理员 | 删除任务；`deleteData=1` 同时删已完成数据 |
| POST | `/api/downloads/<id>/files` | owner/管理员 | 选择文件 `{selected:[0,2,3]}`（BT；运行中亦可） |
| POST | `/api/downloads/<id>/limits` | owner/管理员 | 单任务限速 `{downloadLimit,uploadLimit}`（字节/秒） |
| POST | `/api/downloads/<id>/trackers` | owner/管理员 | BT 追加/替换 tracker `{urls:[≤100],replace?}` → `{trackers:[合并后]}`；持久化于 `options_json.extraTrackers`（重启有效），并立即 force_reannounce + 保存 resume。资源少的种子靠粘贴公开 tracker 列表补 peer（qBittorrent 导入的任务自带其原 tracker 列表） |
| POST | `/api/downloads/batch` | 登录（非只读） | 批量操作 `{action:pause\|resume\|clear,status?,deleteData?}`，仅作用于自己的任务，返回 `{action,affected}` |
| GET | `/api/downloads/session` | 管理员 | 全局会话状态：版本、端口、DHT/PEX/LSD、全局限速、连接数 |
| POST | `/api/downloads/session` | 管理员 | 修改全局限速 / 备用限速 / DHT 开关（端口需重启） |
| POST | `/api/downloads/session/port-test` | 管理员 | BT 可连接性检测：观测外部地址（external_ip_alert）、UPnP/NAT-PMP 映射结果、DHT 路由表节点数 → `{listenPort,externalIp,lanIps,nat:public\|nat\|cgnat\|unknown,upnpLog,dhtNodes,dht,advice}`。`nat=public` 公网直连；`nat=nat` 需在路由器转发 `listenPort` 的 TCP+UDP；`nat=cgnat` 运营商大内网（转发无效，只能靠 DHT/PEX 主动连接） |
| GET | `/api/downloads/import/apps` | 管理员 | 探测 qBittorrent / Transmission / Deluge 的默认备份目录（`BT_backup` / `torrents` / `state`）与配置文件中的下载目录 |
| POST | `/api/downloads/import/scan` | 管理员 | 通用导入扫描 `{dir}` 或 `{app}` → `{dir,dataDir,items:[{hash,infoHash,name,totalBytes,haveBytes,savePath,fileCount,hasResume,error}]}`；任意 `.torrent` 均可列出，有同名 `.fastresume` 时读取进度与数据目录 |
| POST | `/api/downloads/import` | 管理员 | 通用原地导入 `{dir,dataDir?,hashes?,torrent?,source?}`：所选条目有 fastresume 走保留原位，否则用 seed 所在目录/`dataDir` 作为外部数据目录；无选中条目时必须提供云端 `.torrent`（base64）或磁力地址；数据目录缺省 `dataDir` 或 `dir` |
| POST | `/api/downloads/qb/scan` | 管理员 | 扫描 qBittorrent `BT_backup` 目录 `{dir}`（支持 `~` 开头）→ `{items:[{hash,name,totalBytes,haveBytes,savePath,fileCount,error}]}`（需成对的 `<hash>.torrent` + `<hash>.fastresume`） |
| POST | `/api/downloads/qb/import` | 管理员 | 导入所选 qB 任务 `{dir,hashes:[≤64],destRoot,destPath,keepInPlace?}` → `{results:[{hash,ok,id,name,error}]}`。`keepInPlace=true`（默认）：数据保留在 qB 原目录原地校验续传，完成后原地标记（不移动）；`false`：把任务文件按 fastresume 推导的清单同盘移动到暂存区（跨盘报错）。导入前需停止 qBittorrent |
| POST | `/api/downloads` | 登录 | 新建任务（见 8.3）；管理员可附 `btDataDir`（已下载数据目录，支持 `~`）：BT 任务直接在该目录校验/续传（无 fastresume 也可，libtorrent 自动重校验已有文件；options_json 标记 externalDataDir，完成/删除不动该目录） |

### 8.2 事件（WebSocket）

复用 `CEventBus` → `CApiServer::Broadcast`，主题：

```json
{"topic":"download.task","data":{"id":12,"status":"downloading",
  "progress":437,"downloadRate":5242880,"uploadRate":131072,
  "etaSeconds":320,"totalBytes":1073741824,"downloadedBytes":469762048}}
{"topic":"download.done","data":{"id":12,"destRoot":"@private",
  "destPath":"/path/to/files/.users/wll/Movies/Some.Movie"}}
{"topic":"download.error","data":{"id":12,"name":"Some.Movie.mkv",
  "error":"磁盘空间不足"}}
```

- 每秒最多一条 `download.task`（批量数组，仅含活动任务）。
- 弹窗打开时用 `GET /api/downloads` 兜底轮询（3 秒），关闭即停。

### 8.2.1 列表参数

- `sort`：`id|name|status|progress|size|created|updated|rate`，白名单外的值回退 `id`
  （排序字段不拼接用户输入）。
- `order`：`asc` / `desc`（其它值按 `desc`）。
- `limit`：默认 500，最大 500；`offset`：默认 0，最大 1000000。
- `total`：过滤后总数（忽略分页），供前端翻页；前端每页 20 条。
- 排序统一追加 `, id DESC` 作为稳定次序，避免翻页时同值行漂移。

### 8.3 创建任务

```json
POST /api/downloads
{
  "kind": "bt",                       // bt | http
  "source": "magnet:?xt=urn:btih:...",// kind=bt 且无 torrent 时必填
  "torrent": "base64...",             // 可选：上传的 .torrent（≤ maxTorrentBytes）
  "dest": { "root": "@private", "path": "Movies" },
  "options": {
    "paused": false,
    "sequential": false,
    "downloadLimit": 0,
    "uploadLimit": 0,
    "seedAfterComplete": false,
    "userAgent": "Mozilla/5.0 ...",   // 可选（HTTP）：自定义 UA，≤256，禁止换行
    "referer": "https://site/page",   // 可选（HTTP）：Referer，≤1024，禁止换行
    "sha256": "9f86d0...",            // 可选：64 位 hex，完成后校验内容
    "direct": true,                    // 可选（BT）：直下到 dest 目录并允许续传
    "createFolder": true,              // 可选（BT direct）：多文件种子创建同名子文件夹；false 直接平铺到 dest 目录
    "resume": true                     // 可选（BT direct）：目标目录已有部分文件时续传；false 忽略已有文件从 0 重下
  }
}
```

> `direct/createFolder/resume` 也接受顶层同名键。`direct=true` 时任务直接使用
> `dest.root + dest.path` 作为下载目录（标记 `externalDataDir`），不经过内部暂存；
> `createFolder` 只影响多文件种子（单文件始终直接落盘），`resume=false` 时设置
> libtorrent `no_verify_files` 并清空已下载位图，从 0 开始覆盖下载。
> `userAgent` / `referer` 也接受顶层同名键（与其它单任务选项一致）；
> BT 任务忽略这两个字段。`sha256` 对 HTTP 直链与单文件 BT 生效，
> 多文件种子跳过校验并记 WARN。

校验顺序：

1. `enable` 与 `roots` 非空。
2. `kind` 合法；`bt` 需要 `LINAS_WITH_BT`。
3. `dest.root` 在白名单且当前用户可写。
4. `dest.path` 归一化后仍在根内，且不是内部目录。
5. `source`：
   - BT：`magnet:?xt=` 或 `torrent` base64；两者都没有 → 400。
   - HTTP：`http://` / `https://`；其他 scheme → 400。
6. 种子 base64 解码后 ≤ `maxTorrentBytes`，且能被 libtorrent 解析。
7. 配额/磁盘预检。
8. 落库 → 进入队列 → 返回 `{id, status:"queued"}`。

响应 201 + 任务对象；错误码：400（参数）、403（权限/白名单）、409（重复
`info_hash` 且同 owner 仍在活动）、507（配额/空间）。

### 8.4 去重

- 同一 owner 下相同 `info_hash` 的活动任务（非 `done/cancelled/failed`）
  返回 409 并附已有 `id`。
- 不同用户允许各自下载同一资源，但共享同一个 libtorrent torrent 句柄会增加
  复杂度，v1 **不做**跨用户共享句柄，各自独立下载。

### 8.5 通知与重试

- **完成/失败通知**：`PublishDone` / `PublishError` 除写事件总线外，还会经
  `CNotifier` 发送 `[Notify]` 通道（webhook/邮件）。标题为
  `离线下载完成: <任务名>` / `离线下载失败: <任务名>`，正文含落点或错误原因；
  未配置通道时 `CNotifier` 保持禁用，调用为无操作。可用 `[Download] notify=false`
  关闭。
- **失败重试**：仅 `failed` 状态可重试。HTTP 复用 `.part`，从已下载字节续传；
  BT 先移除引擎中的残留句柄、清空错误，再按 `resume` 文件重新加种（已下数据会
  被 libtorrent 校验复用）。重试后进入 `queued`，占用并发槽位。
- **失败现场**：失败时不清理暂存目录/`.torrent`/resume，便于重试与排查；
  用户取消或删除任务时才清理。
- **批量操作**（`POST /api/downloads/batch`）：
  - `pause`：暂停自己的活动任务（`queued/downloading/fetching_metadata`）；
  - `resume`：继续自己的可继续任务（`paused/failed`，等价逐条 resume/重试）；
  - `clear`：删除终态任务记录；`status` 为空 = 全部终态
    （`done/cancelled/failed`），指定时只能是这三种之一（否则 409）；
    `deleteData=true` 时同时删除已完成数据（沿用单任务删除的根内校验）。
  - 单次最多处理 500 条自己的任务；只读令牌返回 403。
  - 返回 `affected` 为实际处理条数（状态不匹配或已被并发修改的任务不计数）。

---

## 9. 前端交互（文件页）

> BT 下载管理已移至独立页签「BT下载」（左侧导航，普通用户可见）：
> qBittorrent WebUI 风格——左侧过滤栏（状态 / 保存位置，含计数）、
> 工具栏（新建下载、勾选后继续/暂停/删除、名称搜索）、
> 任务表（可点列头排序：任务/状态/大小/速度/进度）、底部状态条
> （全局 ↓/↑ 速度与任务数）、管理员端口检测与 BT 设置入口。
> 文件页不再提供「离线下载/任务」按钮；聚合页保留原入口。

- **任务列表**：状态筛选（含计数）、名称搜索（前端过滤）、
  勾选批量（继续 / 暂停 / 删除记录）、点击列头排序、3 秒自动刷新
  （详情展开时暂停刷新，避免覆盖正在编辑的限速/文件选择）。

### 9.1 入口

在 `www/app.js` 的 `renderFiles`（约 3146 行）工具栏追加：

```
[上传] [新建目录] [离线下载] [下载任务(2)] ...
```

- `离线下载`：打开新建弹窗。
- `下载任务(n)`：`n` = 当前用户活动任务数；点击打开任务列表。

### 9.2 新建弹窗

| 字段 | 说明 |
|---|---|
| 来源 | 页签：磁力链接 / 种子文件 / HTTP 直链 |
| 磁力 | 文本框，粘贴 `magnet:?xt=` |
| 种子 | `<input type=file accept=".torrent">`，读为 base64 上传（≤10MB） |
| HTTP | 文本框，`http(s)://` |
| 目标位置 | 下拉，来自 `GET /api/downloads/roots`；默认 `@private` 且路径 = 当前目录（若属于该根） |
| 保存到 | 当前根内的相对目录，预填文件页当前路径 |
| 选项 | 添加后暂停、顺序下载、单任务限速、完成后继续做种（含单任务分享率/时间上限） |

点击「确定」→ `POST /api/downloads` → 成功后 toast + 打开任务列表。

BT 拿到元数据后（`name` 与文件列表可用），任务行出现「选择文件」按钮；
弹窗列出文件树与大小，支持全选/反选/仅视频。

### 9.3 任务列表

表格列：任务（名称 + 目标位置）、状态、进度（进度条 + 字节/速率/剩余）、操作。

- 操作：暂停 / 继续 / 重试（仅失败）/ 取消 / 删除 / 删数据（有落点时）。
- 状态本地化：排队中 / 解析元数据 / 下载中 / 已暂停 / 落位中 / 已完成 / 失败 / 已取消。
- 筛选与排序：状态下拉（全部 + 各状态）、排序字段下拉
  （创建时间/更新时间/名称/状态/进度/大小/速率）、升降序切换；
  变更后重置到第一页并请求服务端排序（`sort/order/limit/offset`）。
- 分页：底部「上一页 / 第 N/M 页 · 共 X 条 / 下一页」，每页 20 条；
  自动刷新时若当前页越界（任务被清理）自动回退到最后一页。
- 批量：工具栏「暂停全部 / 继续全部 / 清空已结束」，仅作用于自己的任务；
  「清空已结束」有确认框，仅删记录、保留网盘数据。
- 详情展开时暂停自动刷新，避免覆盖正在编辑的限速/文件选择。
- 移动端：表格转卡片，保留进度条与暂停/继续（既有样式沿用）。

### 9.4 进度渲染

- WebSocket 事件到达时按 `id` 合并到本地状态，只重绘对应行（沿用现有
  `state` + 局部 DOM 更新方式，不整页重渲染）。
- 速率格式化复用现有 `fmtSize` / `fmtSpeed` 风格函数。
- 弹窗关闭后停止兜底轮询；WebSocket 仍持续更新计数徽标。

---

## 10. 安全

| 风险 | 处理 |
|---|---|
| 越权下载到他人目录 | `dest.root` 白名单 + 共享写权限检查 + `owner` 隔离 |
| 路径穿越 / 软链逃逸 | 相对路径归一化 + `weakly_canonical` 前缀校验；禁止目标是内部目录 |
| 通过磁力/种子写任意路径 | 文件名清洗；BT 只写 `<根>/.linas-downloads/<id>/`，不接受种子内绝对路径 |
| SSRF | 不接受“服务端去抓 URL 当种子”；HTTP 直链仅允许 `http(s)`，并阻止回环/内网地址（可配置 `allowPrivateHosts=false`） |
| 种子炸弹 | `maxTorrentBytes`；元数据文件数上限（10000）；单文件大小超配额直接失败 |
| RPC/端口暴露 | 无 RPC，无额外监听面；BT 只开 `listenPort`（默认 6881） |
| 资源滥用 | `maxActive` / `maxActivePerUser`；单任务与全局限速；每用户连接数上限 |
| 审计 | 创建/暂停/继续/取消/删除/改设置全部 `AuditLog`（用户名、任务 id、目标、来源摘要） |
| 敏感信息 | 磁力链接与 URL 记日志时截断到 200 字符；不含 passkey 的完整 tracker URL 不落日志 |

额外约定：

- 普通用户不能取消/删除他人任务（返回 403，审计记录）。
- 管理员删除任务时，若 `owner != 自己`，审计里记录实际操作者。
- `dest_root` 从 API 到落盘前**重新解析一次**，防止配置在任务运行中被改动。

---

## 11. 重启恢复

启动流程（`CDownloadManager::Start`）：

1. 读取所有 `status IN ('queued','fetching_metadata','downloading','paused','moving')`
   的任务。
2. `moving` → 回到 `downloading` 末尾阶段（若暂存目录不存在则尝试直接完成，
   否则置 `failed` 并提示“暂存目录缺失”）。
3. BT：把 `<dataDir>/torrents/<id>.torrent` + `<dataDir>/resume/<id>.fastresume`
   交给 session（`add_torrent_params` 带 `resume_data`、`save_path` 指回暂存目录），
   重新关联 `info_hash` → `id`。
4. HTTP：读 `.part` 文件大小，发带 `Range` 的续传请求。
5. `downloading` 且未超并发 → 直接恢复；否则进 `queued`。
6. 恢复失败的单个任务置 `failed`，不影响其他任务与进程启动。

约束：`.fastresume` 与 `.torrent` 是恢复的唯一依据；删除任务时一并清理。
resume 文件每 60 秒与暂停/退出时保存，崩溃最多丢 60 秒进度（BT 会重新校验）。

---

## 12. 与文件内核（P1）的衔接

> P1 已并入云盘设计：见 `doc/cloud_drive_design.md`（§6 写路径、§11 集成）。
> 其中 `ImportTree` 的签名与选项在该文档 §11 给出。

当前设计**不依赖** P1 的 `src/fs`，可独立落地。目标解析抽象为
`destination.cpp`，移动动作抽象为：

```cpp
bool FinalizeTask(CDownloadTask& task, std::string& error);
```

P1 完成后，把 `FinalizeTask` / `FinalizeBtTask` 落位后的索引动作接入
`CFileService::IndexTree(staging...)`，即可自动获得：

- `fs_changes` 变更记录（同步客户端与搜索立刻可见）
- 文件条目与版本
- 统一配额/审计
- 事件总线通知

接口保持不变，前端与 API 不需要改动。

> 实现说明（2026-11-14）：HTTP 与 BT 都在原有搬移逻辑成功后调用
> `CFileService::IndexTree(root, owner, relPath, &count, error, /*system=*/true)`，
> 生成 `fs_entries`/`fs_changes`（同一份内容重复索引会跳过，不重复记日志）。
> `ImportTree` 也已提供（整体搬入 + 索引），供后续“导入目录”类场景复用。
> fs 模块未加载时静默跳过，下载功能保持独立可用。

---

## 13. 测试计划

### 13.1 单元测试（`tests/`，沿用现有轻量 assert 风格）

| 用例 | 覆盖 |
|---|---|
| `Download_Roots_Build` | `@private` / `mount:*` / `mount:<id>` / `share:x` 解析，只读与未知项被跳过 |
| `Download_Destination_Escape` | `..`、绝对路径、软链逃逸、`.linas-downloads` 作为目标全部拒绝 |
| `Download_Name_Sanitize` | 非法字符、超长、空名回退、重名后缀 |
| `Download_State_Machine` | 合法/非法状态迁移 |
| `Download_Task_Store` | 建表、增删改查、owner 过滤、进度批量更新 |
| `Download_Quota_Check` | 配额/磁盘不足返回 507，任务不落库 |
| `Download_Magnet_Parse` | 合法/非法磁力、base64 种子大小上限 |

### 13.2 e2e（`scripts/e2e`，沿用现有 HTTP 驱动方式）

| 用例 | 步骤 |
|---|---|
| `download_http_private` | 本地 HTTP 服务提供 10MB 文件 → 下载到 `@private` → 文件出现、大小一致、暂存目录已清理 |
| `download_http_private` | 同上，目标 `@private`（落点 `<网盘根>/.users/admin/`） |
| `download_http_share` | 目标 `share:<可写共享>`；只读共享返回 403 |
| `download_http_range_resume` | 中断后继续，最终大小与 SHA-256 一致 |
| `download_pause_cancel` | 暂停 → 继续 → 取消；取消后暂存清理、状态 `cancelled` |
| `download_restart_resume` | 下载中重启 `linas-web`，任务恢复并完成 |
| `download_owner_isolation` | 用户 A 看不到/不能操作 B 的任务；管理员可见 |
| `download_hidden_staging` | 文件页/SMB/WebDAV 列表看不到 `.linas-downloads` |
| `download_quota_507` | 配额设为 1MB，下载 10MB → 507 / `failed` |
| `download_bt_magnet` | 可选（需网络与公开种子）：磁力 → 元数据 → 下载 → 移动；CI 标记为手动 |

BT 用例在 CI 默认**跳过**（无外网/不稳定），用本地做种器
（`python3 -m` 自建或 libtorrent 内置 create_torrent + 本地 tracker）做可选集成测试。

### 13.3 前端

- 冒烟：文件页出现「离线下载」「下载任务」按钮。
- 交互：新建弹窗校验（空来源、非法磁力、超 10MB 种子）、任务列表暂停/继续按钮状态、
  完成 toast、打开所在目录跳转正确。

### 13.4 性能与稳定性

- 50 个任务并发（`maxActive=3`）时，文件页列表响应 < 200ms。
- 2 秒轮询 + 1 秒事件下，前端不出现重复行或状态回跳。
- 磁盘满 / 种子损坏 / tracker 全挂 / 端口被占用：任务失败信息明确，进程不崩溃。

---

## 14. 交付计划

| 阶段 | 内容 | 产出 | 估算 |
|---|---|---|---|
| D1 | 骨架：`src/download`、`[Download]` 配置、建表、模块注册、`destination` + 单测 | 可编译、接口返回空列表 | 2–3 天 |
| D2 | HTTP 引擎 + 任务状态机 + 暂存/移动 + `/api/downloads` 基础接口 | HTTP 直链全流程 | 1 周 |
| D3 | libtorrent 引擎：单 session、磁力/种子、暂停/继续/取消、resume 恢复 | BT 全流程 | 1–1.5 周 |
| D4 | 文件页 UI：入口、新建弹窗、任务列表、WebSocket 进度 | 用户可用 | 1 周 |
| D5 | 安全/配额/隐藏路径/审计 + e2e | 达标验收 | 1 周 |
| **合计** | | | **1.5–2 人月**（最小可用：单目标 + 无文件选择/限速，3–4 周） |

---

## 15. 验收标准

1. 磁力、`.torrent`、HTTP 直链三种来源都能创建任务。
2. `@private`、`mount:<id>`、`share:<名称>` 目标都能落盘；只读或无权限返回 403；落位前本地文件夹权限被收回 → 任务失败并提示。
3. 暂停/继续/取消/删除/删除数据行为正确；重启后活动任务自动恢复并完成。
4. 进度、速度、ETA、分享率、错误信息准确，WebSocket 更新不导致前端卡顿。
5. 普通用户只能看到并操作自己的任务；管理员可看全部并改全局设置。
6. 穿越、软链逃逸、非白名单目标、内部目录目标全部被拒绝，且记审计。
7. 配额超限、磁盘满、种子损坏、tracker 不可达时给出明确错误并保留现场。
8. 半成品在文件页、SMB、WebDAV、FTP、SFTP、媒体扫描中均不可见。
9. 下载完成的文件在文件页立即可见，并能通过现有下载/预览/ZIP 正常使用。
10. `LINAS_WITH_BT=OFF` 时项目仍能编译运行，HTTP 直链可用，BT 接口返回明确错误。

---

## 16. 风险与待定

| 风险 | 说明 | 缓解 |
|---|---|---|
| libtorrent 版本与 ABI | 2.0.5（Ubuntu）与 2.0.9（PPA）行为略有差异 | CMake 要求 `>=2.0`；CI 用发行版版本 |
| 端口/NAT | 家庭网络端口映射失败影响做种与连接数 | UPnP/NAT-PMP 可开；端口测试接口给出提示 |
| SQLite 写放大 | 多任务高频 UPDATE | 5 秒批量写；WAL；索引只保留必要列 |
| 大文件 | Content-Length/Range 需 64 位 | uvnetplus 已改为 64 位（`ParseUint64`/`kContentLenUnknown`），文件页与离线下载均支持 >4GB；HTTP/2 下载限速未接入 |
| 移动跨盘 | NTFS / FUSE 上 `rename` 可能失败 | 退化为复制 + 校验大小 + 删除，期间状态 `moving` |
| 做种策略 | 默认完成后停止，可能影响私有站点分享率 | 提供 `seedAfterComplete` + 分享率/时间上限 |
| 任务重复 | 同一用户重复提交同一磁力 | 409 + 已有任务 id |

待定（后续迭代）：

- 每用户独立 session（隔离更强，资源开销更大）。
- 完成后自动刮削（若目标在媒体库根下）与自动通知模板。
- RSS 订阅与自动下载规则。
- 与「下载」页统一（BT + 挂载 HTTP 离线下载两个页签）。

---

## 17. 实现状态与偏差（D1–D4）

已落地并通过测试的部分：

- **D1 数据与规则**：`download_tasks/download_files`、状态机、目标根白名单、
  路径安全、`.linas-downloads` 内部目录隐藏/拒写。
- **D2 HTTP 直链**：`CHttpEngine`（uvnetplus 流式 bodySink、Range 续传、
  重定向、暂停/取消、进度回调）+ 队列调度 + 暂停/继续/取消/删除/限速持久化。
- **D3 BT**：`CBtEngine`（独立线程 + 命令队列 + 快照；全局单 session）。
  磁力元数据到达后落库名称/大小/文件清单；文件选择、单任务限速、全局限速、
  顺序下载；完成后暂停并移出 session，再把暂存内容移到目标位置；
  `seedAfterComplete=true` 时按分享率/时间上限继续做种后再落位。
  resume 数据每 60 秒、暂停、退出时保存，重启后自动重新加种续传。
- **D4 前端**：文件页工具栏「离线下载」「下载任务」；创建弹窗（直链/磁力/
  种子文件、目标位置与子目录、暂停/顺序/做种、限速）；任务表（进度、
  速率、ETA、暂停/继续/重试/取消/删除/删数据）；详情（单任务限速调整、
  文件选择、tracker、peer）；管理员「BT 设置」（全局限速/备用限速/DHT）；
  WebSocket `download.task` 实时刷新进度。

与初版设计的差异/补充：

1. `download_tasks` 增加 `final_path`（完成后落点；删除数据与前端跳转用），
   旧库启动时自动 `ALTER TABLE`。
2. 状态机补充 `downloading → queued`、`fetching_metadata → queued`
   （重启恢复回队列）。
3. 单 session 下同一 info-hash 不能重复加种：去重改为**全局**检查，
   返回 409「该种子已在下载队列中」（不再区分用户）。
4. HTTP 单任务限速已生效：uvnetplus 客户端新增 `CHttpRequest::SetReceiveRate`
   （令牌桶 + 超速暂停 socket 读取并定时恢复），`CHttpEngine` 在请求发起时
   设置、运行中可通过 `SetLimit` 即时调整；0 表示回落到 `[Download] downloadLimit`。
   HTTP/2 请求（`RequestH2`）暂未接入限速。
5. `fetched_metadata` 只用于磁力；`.torrent` 任务创建时即解析出名称/大小/
   info-hash，直接进入 `downloading`。
6. 做种期间任务状态显示为 `done` 但暂存目录保留；达到分享率/时间上限后
   才移动到目标目录并写入 `final_path`。
7. 单任务做种覆盖：创建任务可传 `seedRatioLimit`（0 = 不限）与
   `seedTimeLimit`（秒，0 = 不限），缺省时用 `[Download]` 全局值；
   Web 创建弹窗在「完成后继续做种」下提供两项输入。
8. 修复 uvnetplus 连接池缺陷：主动 Abort 的 HTTP 连接此前会被放回空闲池，
   下一个请求会读到未完成的响应体（`std::stoi` 抛异常导致进程退出）；
   现在 `m_bInitiateClose` 的连接一律真正关闭。HTTP 下载的暂停/续传依赖此修复。
9. e2e 新增本地 HTTP tracker + `linas-bt-seed` 做种器（仅测试构建），
   无需外网即可验证 BT 元数据、真实传输、完成落位与内容校验。
10. 完成/失败通知接入 `CNotifier`（`[Download] notify=true` 控制），
    任务详情回显单任务限速，运行中可改（Web 详情 → 保存限速）。
11. 失败任务可一键重试（`POST /api/downloads/<id>/retry`）；非失败返回 409。
12. 删除/取消任务时清理 `.linas-downloads` 空目录；暂存根不再残留。
13. P2.2：单任务 HTTP 高级项与完整性校验：`options.userAgent` /
    `options.referer` 在发请求时设置（校验长度与 CR/LF，防头注入），
    `options.sha256` 在落位前对暂存文件计算 `crypto::SHA256::FileHex` 比对，
    不一致置 `failed` 并保留现场（可删除或排查）。uvnetplus 修正：
    调用方显式设置 `User-Agent` 时不再追加默认 `uvnethttp`（避免重复头）。
14. P2.2：完成后按 `[Download] autoIndexMedia` 调用
    `CMediaLibrary::IndexFile` 立即入库（非媒体文件/非媒体根为安全空操作，
    收件箱归档逻辑复用媒体库）；`linas_download` 因此链接 `linas_media`。
15. P2.2：任务列表服务端排序/分页（白名单列 + `total`）、批量
    pause/resume/clear，Web 工具栏提供状态筛选、排序、翻页与批量按钮。

已知待办：

- HTTP/2 流式下载限速（当前限速仅 HTTP/1.x；离线下载默认走 1.1）。
- 每用户独立 libtorrent session（当前全局单 session）。
- 单任务代理：uvnetplus 代理是 `CHttpClient` 客户端级配置，暂无按请求设置，
  因此「每任务代理」需先扩展 uvnetplus；`proxy=auto` 仍为全局。
- SHA-256 校验在落位前同步计算，超大文件会占用事件循环（后续可挪线程池）。
- RSS 订阅/自动下载规则（设计为后续迭代）。
- 限速精度依赖 1 秒令牌桶；极端小值（<16KB/s）下会有可见抖动。

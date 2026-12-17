# Linas 系统设计

> 版本：0.1.0 ｜ 状态：功能可用（网盘 / 相册 / 影视 / 音乐 / 共享 / 备份 / 运维）
> 本文描述 Linas（Lithium NAS）重新设计后的系统结构、分层、模块划分与
> 约定，并记录各子系统的实现细节（与代码同步维护）。
> 当前自动化回归：`bash scripts/ci.sh`（uvnetplus 147 + Linas 单测 210 +
> e2e 455 + 通知 8 + 前端冒烟 12 页 + 前端交互 239 项 + 接口文档 122/122；
> 覆盖率 13618/18967 = 71.8%）。

## 1. 背景与目标

`MyNas` 与 `Linas` 原本是两个内容高度重合的仓库：都以一个早期的 “photo”
图库程序为起点，通过 git 子模块引用同一批基础库。本次将二者合并为 **Linas**
单仓，并重新设计为一个 NAS 系统的功能合集：

- **一个仓库**：只保留 Linas；去掉全部 git 子模块。
- **多功能合集，而非单一程序**：媒体库、存储、共享、用户、元数据、Web API、
  备份等能力各自独立成模块，可自由组合。
- **少量独立可执行程序**：发布形态为 `linas-web` + `linas-share`（普通用户）
  与 `linas-privd`（root，特权助手）；单功能调试程序默认不构建。
- **统一风格**：C++20、CMake、统一命名与目录约定。

## 2. 设计原则

1. **只从安装前缀依赖**（遵循工作区 `AGENTS.md`）：
   Linas 不引用其它项目源码，也不内置子模块；所有依赖（自研基础库与第三方库）
   统一从 `-DCMAKE_INSTALL_PREFIX` 指定的前缀（约定 `$HOME/install`）查找。
2. **网络统一走 uvnetplus**：所有网络协议基于 `uvnetplus` 实现；若缺少某协议，
   先在 `uvnetplus` 中封装，再在 Linas 中使用。Linas 内不出现原生 socket 代码。
3. **数据库统一走 ludb**：不直接调用 sqlite3 等驱动，统一经 `CDatabase`。
4. **日志统一走 uvlogplus**：统一经 `CLogger` / `LINAS_*` 宏。
5. **核心框架 + 功能模块 + 独立程序**：公共设施收敛到 core，功能各自成模块，
   程序只挑选需要的模块。
6. **分层清晰、依赖单向**：底层（core/metadata）不依赖上层；上层可依赖下层。
7. **简单优先**：初始骨架只实现必要能力，避免过度抽象；为后续扩展留出插槽。
8. **小步提交**：每完成一个可工作的功能即提交并推送。
9. **风格统一**：见第 8 节。

## 3. 总体架构

```
                         ┌───────────────────────────────────────────┐
   可执行程序            │   linas-web        linas-share             │
   (apps/)               │        linas-privd（root，特权助手）       │
                         └───────────────┬───────────────────────────┘
                                         │ AddModule(...)
                         ┌───────────────▼───────────────────────────┐
   功能模块              │ media  storage  share  auth  webapi  backup│
   (src/*)               └───────────────┬───────────────────────────┘
                                         │
                         ┌───────────────▼───────────┐   ┌───────────┐
   数据/元数据           │  metadata (sqlite)        │──▶│  ludb     │
   (src/metadata)        └───────────────┬───────────┘   └───────────┘
                                         │
                         ┌───────────────▼───────────────────────────┐
   核心框架              │ core: CApplication / IModule / CScheduler  │
   (src/core)            │       CLogger / CConfig / CDatabase        │
                         └───────────────┬───────────────────────────┘
                                         │
                         ┌───────────────▼───────────────────────────┐
   平台依赖              │ uvnetplus / uvlogplus / util / utilc /     │
                         │ crypto / libuv / sqlite3 / cJSON / ...     │
                         └───────────────────────────────────────────┘
                              （全部来自 $HOME/install）
```

## 4. 核心框架（src/core）

| 组件 | 职责 |
|---|---|
| `CApplication` | 进程运行框架：初始化日志/配置、创建 `uv` 事件循环、创建 `uvNetPlus::CNet`、按生命周期驱动模块、处理退出信号 |
| `IModule` | 功能模块生命周期接口：`Name/Init/Start/Stop` |
| `CScheduler` | 基于 `uv_timer` 的周期任务调度（`Every/Cancel`） |
| `CLogger` | 对 `uvLogPlus` 的门面，统一日志系统生命周期，提供 `LINAS_*` 宏 |
| `CConfig` | 对 `util::Settings` 的门面，按 `[Section]/key` 读取 INI 配置 |
| `CDatabase` / `CQueryResult` | 对 `ludb` 的 sqlite 封装（打开/执行/查询） |
| `CModuleRegistry` | 模块自注册表：模块在静态初始化时注册工厂，应用可按配置创建 |

`CApplication::Run()` 的流程：

```
Init(日志 → 配置 → 事件循环 → CNet)  →  AddModule(...)
Run(): 各模块 Init → 各模块 Start → uv_run() → 各模块 Stop → 关闭循环
```

模块通过 `CApplication&` 获得 `Loop()`、`Net()`、`Scheduler()`，并可用
`FindModule("name")` 在进程内互相引用（例如 webapi 聚合 storage/media/auth）。

## 5. 功能模块（src/*）

| 模块 | 库 | 说明 | 状态 |
|---|---|---|---|
| metadata | `linas_metadata` | 媒体元数据存储（sqlite 建表、增删查） | 可用 |
| media | `linas_media` | 目录扫描、文件签名识别（图片 jpg/png/bmp/tif/gif/webp/heic/avif；视频 avi/mp4/mov/mpeg/flv/webm/mkv/3gp；音频 mp3/flac/wav/ogg/aac/m4a）、EXIF（拍摄时间/GPS）、音视频时长、增量索引、缩略图（ffmpeg） | 可用 |
| storage | `linas_storage` | 磁盘/挂载点发现与容量统计 + SMART 健康后台采样与缓存 + RAID 只读状态 | 可用 |
| auth | `linas_auth` | 用户表、`SHA1(salt+password)` 口令 + NT 哈希（SMB 用）、管理员初始化、内存会话（登录/校验/注销） | 可用 |
| share | `linas_share` | FTP + WebDAV + SFTP + SMB2 服务端（浏览/下载/上传/改名/增删/复制/移动，复制/移动原子替换，路径与软链限定在共享根内）；WebDAV 同时可由 `linas-web` 以嵌入式模式挂载到同一 HTTP 端口 `/dav/` | 可用 |
| webapi | `linas_webapi` | REST API + 令牌鉴权/角色授权 + 静态前端托管 + WebSocket 进度推送 | 可用 |
| backup | `linas_backup` | 多任务备份/同步（任务持久化于 DB、周期调度、后台线程执行、镜像模式、执行结果回写 + 事件推送） | 可用 |
| video | `linas_video` | 影视/音乐库：目录解析（电影/剧集/歌手-专辑）、NFO 与本地海报、刮削（TMDB/Bangumi）、按需在线转码（fMP4）、播放进度与连播；影视与音乐使用**各自独立的表** | 可用 |
| priv | `linas_priv` / `linas_privd` | 特权助手客户端（web 侧，unix socket）/ 服务端（root，固定动词白名单）；见 `doc/privd.md` | 可用 |
| fs | `linas_fs` | 云盘内核（P3.0 骨架 + P3.1 写路径完成）：根解析/路径安全/ACL 注入、`fs_entries` 索引（`path_hash`）、`fs_changes` 变更日志与游标、目录对账/墓碑、协议变更上报 `IFileChangeSink`；原子写/改名/删除、版本快照与列表/下载/恢复（`fs_versions`）、回收站（`.linas-trash`，含跨根聚合 `/api/trash/all`）、Web 文件写接口统一接入、分块上传/断点续传（`.linas-uploads`）、离线下载落位索引（`IndexTree`/`ImportTree`）、文件检索（`/api/files/search`，LIKE 子串 + 类型过滤 + 分页）、收藏/活动/条目详情/统计；设计见 `doc/cloud_drive_design.md` | 进行中 |
| sync | `linas_sync` | 自研同步服务端（P4.0 + P4.1 写入）：设备令牌（仅存 SHA-256）/吊销、文件夹配对（白名单 + 方向 + 上限）、增量变更/初始清单/下载（Range、可选版本）、游标持久化；写入复用文件 API（设备令牌 + `baseVersion` 409 冲突检测，含上传/删除/改名/跨目录移动）、WS 变更推送（`/ws/sync`）；只读设备与客户端同步模块待开发；设计见 `doc/cloud_drive_design.md` §9 | 进行中 |

### 媒体扫描（media）

`CMediaScanner` 用 libuv 异步完成目录遍历与文件头读取，不阻塞事件循环：

```
Scan(root)
  └─ 目录队列 → uv_fs_scandir（并发上限 32）
                  ├─ 子目录 → 入队
                  └─ 文件   → uv_fs_open → uv_fs_read(前 64KB) → uv_fs_close
                                 └─ 签名识别 + EXIF 解析 → 回调
  └─ 队列空且无在途请求 → Done 回调
```

`CMediaLibrary : IModule` 组合扫描器与元数据存储：按 `scanInterval` 周期扫描，
把识别结果 upsert 进 `media` 表。

**增量扫描**：扫描前从 `media` 表读取 `path -> (mtime,size)` 索引；命中且未变化
的文件跳过重建；扫描结束后把未再出现的路径从库中删除。

**缩略图与时长**：对图片/视频用 ffmpeg（libavformat/libavcodec/libswscale）解码并
缩放，编码为 PNG 存入 `thumbDir`，路径记录到 `media.thumb`；源文件不能解码时
自动降级（无缩略图）。视频与音频还需要容器时长，落库到 `media.duration_ms` 并由 API
以 `duration`（毫秒）返回、前端显示 `m:ss`/`h:mm:ss`。

* 视频的时长与封面**共用一次容器打开**（`CThumbnailer::GenerateWithDuration`）：
  原先先 `ProbeDurationMs` 再 `Generate`，同一个大文件要 `avformat_open_input` +
  `av_stream_info` 两次（实测 1.7GB MKV 多约 13ms/个）；现在一次拿到时长和帧。
* 视频封面取 **10% 处**而非首帧（片头多是黑屏/厂标）。注意 `av_seek_frame` 的时间戳
  单位是**流时间基**（MKV 1/1000、MP4 常 1/90000），原先直接传「毫秒×1000」会跳到
  文件尾导致 seek 失败并回退首帧 —— 现已按 `av_rescale_q` 换算并保留全局时间基兜底。
  实测同一 MKV 的封面由 625 字节纯黑帧变为 71KB 真实画面，且 10%/50% 处取到不同帧
  （单测 `Media_Thumbnail_SeekPicksDifferentFrame` 覆盖）。
* 该任务通过 `uv_queue_work` 在工作线程池执行（work 只做解码/探测，after 回事件循环
  线程落库），不阻塞事件循环；缩略图已存在时只补时长，不重复解码。

**格式识别**：`CFileSignature::Detect` 按文件头识别——
图片 `jpg/png/bmp/tif/gif/webp`，ISO BMFF 品牌 `heic/heix/hevc/hevx/mif1/msf1`
→ `heic`、`avif/avis` → `avif`；视频 `avi/mpeg/flv`、EBML（`webm`/`mkv`）、
`3gp*` → `3gp`、`qt  ` → `mov`、其余 BMFF → `mp4`；音频
`flac/wav/mp3(ID3或帧同步)/aac(ADTS)/ogg`、`M4A `/`M4B ` → `m4a`。
HEIC/AVIF 只做识别（缩略图依赖 ffmpeg 的解码器，缺失时自动降级为无预览）。

**相册化（L1）**：`CMetadataStore` 增加过滤查询与分组（`Query`/`QueryMedia`/
`CountMedia(Query)`/`ListAlbums`），webapi 暴露相册视图：

- `GET /api/media/albums?by=date|day|place|type|format&minItems=` →
  `[{key,label,count,from,to,cover,coverThumb}]`。分组口径：`date`=按
  `strftime('%Y-%m')`、`day`=按日、`place`=经纬度 ~1km 网格（保留 2 位小数，
  `0.00,0.00` 显示为「无位置信息」）、`type`=照片/视频/音频、`format`=扩展名。
  时间一律取「拍摄时间优先、缺失回退 mtime」（`CASE WHEN taken>0 THEN taken
  ELSE mtime END`），封面取组内一条记录的缩略图。
- `GET /api/media` 支持过滤：`album=YYYY-MM|YYYY-MM-DD`（时间区间）、
  `place=lat,lon`（±0.005°）、`kind=image|video|audio`、`geo=1|0`、`format=`、
  `q=`（名称包含，`%`/`_` 已转义 + `ESCAPE '\'`）、`from=/to=`（unix 秒）、
  `order=time_desc|time_asc|name|size_desc`，并返回 `X-Total-Count` 响应头；
  `limit` 上限 500。相册与过滤共用同一套查询，点开相册即按同一组键过滤。
- 前端 `www/app.js`：媒体页顶部有「相册」分组选择器（月/日/地点/类型/格式），
  默认展示相册卡片（含封面与条目数），点开进入内容网格，可返回相册列表。
- 实测（`/tmp` 样例 + 真实 linas-web 进程）：5 张带 EXIF（拍摄时间 + GPS）的
  JPEG → 月相册 `2026-10:3 / 2026-09:2`、日相册 `2026-10-18:3 / 09-03:1 /
  09-02:1`、地点相册 `31.23,121.47:2 / 无位置信息:2 / 39.90,116.41:1`、
  类型 `照片:5`、格式 `jpg:5`；过滤 `geo=1→3`、`geo=0→2`、`q=2026_09→2`、
  `q=%25→0`（转义生效）、`from/to`、`order=time_asc`、`limit=2&offset=2`
  与 `X-Total-Count` 全部符合预期。

### 备份任务（backup）

任务定义持久化于 `backup_tasks` 表（名称唯一、源/目标、周期秒、镜像模式、启用、
上次执行时间/耗时/复制/删除/错误），由 `GET/POST/DELETE /api/backup/*` 管理：

- `GET  /api/backup/tasks`：列表（含运行时态 running 与上次结果；运行中附带实时进度
  `runFiles`/`runBytes`/`runCurrent`/`cancelling`）
- `POST /api/backup/tasks`：新建（`{name,source,target,interval,mirror,enabled}`）；
  校验任务名（1–64 字符、不含路径分隔符）、源/目标非空且不相同、**同名拒绝**（不使用
  REPLACE 语义，避免静默覆盖既有任务）
- `POST /api/backup/tasks/update`：修改（任务必须已存在）
- `DELETE /api/backup/tasks?name=`：删除（运行中拒绝；不删除已备份数据）
- `POST /api/backup/run`：立即执行（运行中拒绝；启用与否都可手动执行）
- `POST /api/backup/cancel`：请求取消运行中的任务（协作式，202；未运行 409）。
  复制循环在文件/块边界检查取消标志，限速睡眠也按 100ms 分片检查，通常 1s 内退出；
  取消时把已完成文件合并进增量清单（下次不重拷），记为失败「已取消」，
  **不重试、不触发失败告警**，前端以灰色「已取消」展示。

**模式**：
- `sync`（默认）：**增量**覆盖同步到 `target/`——目标目录下维护差异清单
  `.linas-backup-index`（记录 path/mtime/size），只复制新增或变化的文件，未变化文件计数为
  `skipped`（清单文件本身不参与镜像比对）；
- `mirror`：在 sync 基础上删除目标中源已不存在的条目（自底向上清理）；
- `snapshot`（版本化）：每次执行复制到 `target/YYYYmmdd-HHMMSS[-n]/`（同一秒重复执行
  自动加序号后缀），并按 `keepCount` 轮转旧版本（0 = 不限；仅轮转形如时间戳的目录，
  避免误删用户数据）。`snapshot` 与 `mirror` 互斥；`keepCount` 取值 0-1000。

**多源目录**：`source` 支持 `,` 或 `;` 分隔多个目录，按相对路径合并到目标根（同步/镜像/
版本化一致）；相对路径重复时保留先出现的源并在日志告警；任一源目录缺失即失败（便于发现
未挂载的盘）。`mirror` 清理按「所有源都不存在」判定。

**多目标（异地容灾）**：`target` 同样支持 `,` 或 `;` 分隔多个目录——任务按顺序逐个写入，
每个目标维护**各自**的 `.linas-backup-index`，增量跳过/镜像清理/限速/摘要校验都逐目标执行；
计数（复制/跳过/清理/校验/字节）为各目标操作数之和，失败时错误注明具体目标。版本化任务
在每个目标写入**同名**版本目录（所有目标都不冲突才分配时间戳名），轮转也逐目标按
`keepCount` 执行。目录组合校验升级为逐对检查：源与目标不得相同/互相包含，多个目标之间
也不得重复或互相包含（否则镜像清理会互删对方的数据）。浏览/下载/恢复用 `targetIndex`
选择第 N 个目标（默认 0，越界报错）；完整校验一次覆盖全部目标，结果合并，问题条目标注
「目标 N」。

**校验和（增量校验）**：复制采用**流式读写**（`CopyAndHash`），边复制边算**源文件**的
SHA-1 并写入清单（格式 `mtime\tsize\tsha1\tpath`，旧清单无摘要列也能读）。因此：

* `verify=true` 时只需**回读目标**与摘要比对（原先 copy 之后要把源和目标各读一遍，
  每个文件 3 次读盘 → 现在 2 次），不一致即判失败（错误含相对路径），成功计数 `lastVerified`；
* `compareContent=true` 且清单已有摘要时，mtime 变化只需读**源文件**比对摘要
  （原先读源+目标两次）；内容未变则只更新 mtime、保留摘要，计数为 `skipped`；
* 限速（每任务 `maxBytesPerSec` / 全局）改为**分块记账**，复制过程中平滑生效，
  不再「先整文件复制完再睡」；
* 清单里的摘要也是后续「长期未变文件位翻转检测」的基础（可只读目标复核，无需源）。

**完整校验（源无关）**：`POST /api/backup/verify {name}` 逐个读取**每个目标**的差异清单，
回读目标文件重算 SHA-1 并与清单摘要比对（多目标结果合并、问题标注目标序号），
**不访问源目录**，因此可离线/异地复核位翻转。结果分五类：一致 `ok`、摘要不一致 `mismatch`、缺失 `missing`、尺寸不一致
`sizeMismatch`、无法读取 `unreadable`（以上任一非零即失败并通知）；目标中清单外的文件
计入 `extra`、旧清单无摘要的条目计入 `noDigest`（只提示，不算失败）。问题条目最多保留
200 条（`problemsTruncated` 记录其余），避免损坏的大库把结果撑爆；清单里的绝对路径或
含 `..` 的条目按 `unreadable` 处理，避免被篡改的清单把校验变成任意文件探测。

**块级定位（A 方案，只比对不修复）**：每次同步/镜像备份在复制流中同时生成目标侧
`.linas-backup-blocks`（TSV，固定 4MiB 块，记录每个文件的块 SHA-1；与差异清单分开，
旧备份没有该文件时自动退化为整文件校验）。完整校验回读目标时同时核对整文件与每块摘要，
命中不一致的块以 `block\t路径\t偏移\t长度` 写入问题列表，并累计
`badBlocks/blockChecked/blockNoDigest/blockSize`；这些计数随校验历史入库，前端可查看
坏块偏移。**不读取其他目标做按块修复**，也不改动目标文件。块级清单属于内部元数据，
在浏览、镜像清理、`extra` 统计和恢复时均被排除；写清单失败只告警，不影响已完成的备份内容。
块级清单让每个文件多算一遍 SHA-1（CPU 换定位精度），旧备份中已存在但本次跳过的文件会
沿用旧块摘要。

校验在 `uv_queue_work` 工作线程执行，进度经 `uv_async` 回到事件循环并发布
`backup.verify` 事件（WebSocket）；结束后写入 `backup_verify` 表（按
`historyRetentionDays` 清理），前端任务行显示最近结果徽标，历史表可查看每个问题文件。
`GET /api/backup/verify?name=` 返回实时进度/最近结果；`GET /api/backup/verify/history`
返回历史。`[Backup] verifyMaxBytesPerSec` 限制回读速度（0 = 不限）；
`[Backup] verifyIntervalDays`（0 = 关闭，建议 30）启用定时校验：每 6 小时检查一次，
对到期任务逐个启动（一次只跑一个），避免同时读多块盘。版本化任务每次都是完整副本，
没有差异清单，暂不支持完整校验。

实测（4×64MB，机械盘）：首次复制+校验 14.7s（复制时算摘要），仅 mtime 变化的
`compareContent` 复跑 6.0s（只读源）；未变化复跑 34ms（全部 skipped）。

**高级分支的 e2e 覆盖**：`mirror`（源删除 → 目标同步删除，且删除计数 >0）、
`snapshot`（连跑 3 次后按 `keepCount` 只留 2 个版本，浏览接口同步列出 2 个）、
`verify`（SHA-1 校验计数 >0）、完整校验（干净目标通过；同尺寸改写报 `mismatch` 且
`badBlocks` 定位坏块偏移、清单外文件报 `extra`、历史入库；版本化任务被拒）、失败任务（错误原因落到任务与执行历史）、
多目标（双目标各自写入并维护清单；`targetIndex` 浏览/恢复；越界拒绝；镜像清理同时作用于
两个目标；完整校验定位到第二个目标的位翻转并标注「目标 2」）。

**执行历史**：每次执行（成功/失败、含重试）写入 `backup_history`
（task/started/finished/ok/copied/skipped/deleted/verified/bytes/error），
按 `[Backup] historyRetentionDays`（默认 90 天，0=永久）在每次执行后清理；
`GET /api/backup/history?task=&limit=` 返回倒序记录，前端「备份」页展示最近 20 次
（含复制/跳过/清理/校验/字节/耗时/错误）。任务结果新增 `lastBytes`/`lastVerified`。

**通知（Webhook / SMTP）**：`src/core/notify.{h,cpp}` —— 调用方（任意线程）只入队，
后台线程经 `CNet::Post` 投递到事件循环，由 uvnetplus 的 HTTP 客户端（Webhook，JSON POST）
或 TCP 客户端（SMTP 最小客户端：EHLO/AUTH LOGIN/MAIL/RCPT/DATA，支持隐式 TLS）发送；
发送失败仅告警，不影响主流程；队列上限 256。触发点：**备份重试用尽仍失败**、
**健康状态 ok→degraded 边沿**（磁盘空间/SMART/备份失败导致降级时各通知一次）。

**全局带宽与内容校验**：`[Backup] globalMaxBytesPerSec`（0 = 不限）为**跨任务共享**的
令牌桶（100ms 窗口结算），与每任务 `maxBytesPerSec` 叠加；`[Backup] compareContent=true`
时，清单中尺寸相同但 mtime 变化的文件会先比 SHA-1（有摘要时只读源文件），
内容未变则跳过（避免无谓重传）。

**失败重试与限速**：`retryCount`（0-10，默认 0 = 不重试）与 `retryDelaySec`（1-3600，
默认 60）——失败后按间隔调度一次性重试（同任务只保留一个重试定时器，避免叠加成周期任务），
成功或次数用尽即停止；`maxBytesPerSec`（0 = 不限）在工作线程按已复制字节节流，
避免备份打满磁盘带宽。任务列表展示重试次数/限速与上次结果。

**执行**：work 阶段在 `uv_queue_work` 工作线程做目录复制/镜像删除/版本轮转（含节流），
after 阶段回事件循环写库并发布 `backup.task` 事件（start/done/error/cancelled，webapi
转发给 WebSocket，前端在备份页自动刷新）。周期任务由 `CScheduler::Every` 驱动，
任务增删改后重建定时器。运行中通过原子计数器上报进度（文件数/字节/当前文件），
前端每 2s 轮询 `/api/backup/tasks` 只更新进度单元格（不整页重绘），并提供「取消」按钮。

**原子写入**：每个文件先写同目录 `<名字>.linas-tmp`，成功后再 `rename` 覆盖目标，
并保留源文件权限/mtime；复制失败、读取错误或取消时删除临时文件，**不会破坏已存在的
完好备份**。版本化模式同样先写 `target/.linas-tmp-<版本>/`，全部成功后再改名为正式
版本目录，失败/取消不会留下“看起来有效”的半份版本。`.linas-tmp*` 属于内部文件，
在浏览、校验“多出文件”统计与镜像比对中均被排除。

**兼容旧配置**：数据库为空且 `[Backup] enable=true` 时，用
`[Backup] source/target/interval` 自动创建一个名为 `default` 的任务（其余情况不再读配置）。

`linas-web` 现在同时加载 `backup` 模块（与 storage/media/auth 一致），
`linas-backup` 仍可用于只跑备份的部署。

### 进度推送（WebSocket）

- **核心**：`CEventBus`（`src/core/event_bus.h`）提供进程内发布/订阅，载荷为 JSON。
- **发布**：功能模块发布事件，如 media 在扫描开始/进行/结束时发布
  `media.scan` 事件（`{"state":"start|progress|done","indexed":...}`）。
- **订阅转发**：webapi 启动时订阅事件总线，并把事件广播给 `/ws` 上的
  WebSocket 客户端；客户端连接需带令牌（`?token=` 或 `Authorization` 头）。
- **控制**：客户端可发送 `{"action":"scan"}` 触发一次媒体扫描。
- 协议由 uvnetplus 提供（`CHttpServer::OnWebSocket` / `CWebSocket`）。

### 存储管理（storage）

- **磁盘**：Linux 读取 `/proc/mounts` + `statvfs`，Windows 枚举逻辑盘，
  过滤伪文件系统，输出容量与是否可移动。
- **只读监控**：存储模块只提供磁盘发现、SMART 健康采样与 RAID 状态展示；
  不提供存储池/卷、配额、挂载/卸载、磁盘休眠或 RAID 写操作：
  高风险运维（建池、扩缩容、重建阵列等）交给宿主系统的 mdadm/LVM/文件系统工具。
- **历史表**：旧库中可能残留 `pools`/`volumes`/`volume_samples`，模块已不再读写，
  确认无用后可手工 `DROP TABLE`。
### 媒体：HEIC/AVIF 缩略图与离线反向地理编码

- **缩略图回退**：ffmpeg 路径失败（HEIC/AVIF 等容器）时调用 ImageMagick
  `convert <src>[0] -auto-orient -thumbnail NxN> -strip`，保持长边 ≤ `[Media] thumbSize`
  且不裁剪（与 ffmpeg 路径一致）；工具名由 `[Media] convertBin` 配置（默认 `convert`，
  留空 = 不使用）。实测 heic/avif 均生成 256x192 缩略图。
- **离线反向地理编码**：`[Media] geoDbPath` 指向 CSV 地点表（`纬度,经度,名称`，
  `#` 注释，逗号/制表符/分号分隔），载入时建 1° 网格索引；`by=place` 相册按
  `geoRadiusKm`（默认 50km）取最近地点名；配置地点表后「按城市」相册把同一城市的
  网格合并为一个相册（key=城市名，内容检索用 `city=` 参数）。无网络依赖
  （词库由使用者提供）。

- **磁盘健康与阈值告警**：`smartctl -H -A` 解析健康结论与常用属性（温度 ID194/190、
  通电小时 ID9、重映射扇区 ID5、待映射 ID197、接口 CRC ID199；NVMe 的 Temperature/
  Power On Hours/Media and Data Integrity Errors），并按 `[Storage] smartTempWarnC`
  （默认 50）/`smartTempCritC`（默认 60）/`smartMaxReallocated`（默认 0）判定
  `health = PASSED | WARN | FAILED`（WARN 也会让 `/api/health` 变为 degraded 并给出理由）；
  `/api/storage/smart` 返回单项明细、`/api/storage/health` 返回全部磁盘缓存明细，
  `/metrics` 额外暴露 `linas_disk_temperature_celsius{device}` 与
  `linas_disk_reallocated_sectors{device}`。
- **磁盘健康采样**：`[Storage] smartInterval`（秒，0=关闭）启用后台周期采样——
  **优先经 `linas-privd` 异步逐设备读取 SMART**（普通用户读不到 SATA 的 SMART）；
  助手不可用时回落到 `uv_queue_work` 工作线程直接执行 `smartctl -H`（结果为
  「需要 root 权限读取 SMART」）。结果按设备缓存在存储模块；
  `GET /api/storage/health` 只读缓存（**不阻塞事件循环**），
  返回 device/mountPoint/available/health/detail；未安装 smartctl 时 available=false
  （前端显示「不可测」），FAILED 在「磁盘」页标红。
- **SMART**：调用 `smartctl -H <device>` 读取健康状态（未安装时 `available=false`）；
  设备路径严格校验为 `/dev/` 前缀以防命令注入。生产环境由 `linas-privd`
  以 root 执行（普通用户通常读不到 SATA 的 SMART 属性），web 侧只做展示与缓存。
- **挂载/卸载**：优先经 `linas-privd`（unix socket 白名单 RPC）执行
  `mount(2)`/`umount2(2)`；助手离线时接口返回「权限服务离线」而不是裸 EPERM。
  未加载 `priv` 模块的开发形态（如单独运行 `linas-storage`）仍在进程内直接调用。
- 通过 Web API（`/api/storage/pools|volumes`）与前端「存储」页管理。

### 共享服务（share）

- **WebDAV 同端口（嵌入式）**：`linas-web` 加载 `share` 模块时设置 `embedded=true`，
  只读取共享配置与认证，不启动 FTP/WebDAV/SFTP/SMB 监听；`webapi` 把 `CWebDavShare`
  挂到自身 HTTP 服务端，入口为 `/dav/`（兼容别名 `/webdav/`）。`CDavServer` 新增
  前缀参数：请求 `/dav/foo` 传给 handler 的路径为 `/foo`，207/LOCK 应答的 `href`
  自动带 `/dav`；Basic 认证复用共享模块。旧的 `[Share] webdavPort` 可设 0 关闭
  `linas-share` 的独立监听。
- **协议层在 uvnetplus**：FTP 使用 `uvNetPlus::Ftp`；WebDAV 使用新增的
  `uvNetPlus::WebDav`（`webdav/webdav.h`），其中实现了 DAV 方法解析
  （PROPFIND/PROPPATCH/MKCOL/COPY/MOVE/LOCK/UNLOCK）、请求头处理、
  207 Multi-Status / LOCK 应答 XML 的构造，以及鉴权回调（`Attach` 的
  `AuthHandler`：返回 false 表示已写出应答、中止处理）；SFTP 使用 uvnetplus 的
  SSH 服务端（`uvNetPlus::Ssh::CSSHServer`）与内置 SFTP v3 子系统；SMB2 使用
  uvnetplus 的 SMB 服务端（`uvNetPlus::Smb::CSmbServer`，SMB 2.0.2/2.1/3.0/3.0.2/3.1.1
  + NTLMv2 + 报文签名（2.x HMAC-SHA256 / 3.x AES-128-CMAC）+ 可选 AES-128-CCM/GCM
  加密，协议/服务端在 uvnetplus 侧实现）。
- **共享在线编辑（写回配置 + 热重载）**：`POST /api/shares`（新增）、
  `POST /api/shares/update`、`DELETE /api/shares?name=`（均为管理员）会
  **解析当前 `linas.conf` → 校验 → 原子写回（临时文件 + rename，保留其余段落与注释）**
  → 本进程若加载了 share 模块立即 `Reload()`；**其它服务进程通过配置文件变更轮询
  自动热重载**（`CShareManager::StartConfigWatch`，默认 5 秒，比对 mtime+size）。
  校验规则：名称 1-32 字符且仅字母/数字/`_-.`、非 `IPC$`、大小写不敏感唯一；
  路径非空、非文件系统根目录、已存在则必须是目录、不得与其它共享同目录；
  删除时至少保留一个共享；`createDir=true` 时自动创建目录。
  热重载关键点：`CConfig` 是 util::Settings 的**带缓存惰性读取**，因此
  `CConfig::Reload()` 会先 `util::Settings::clearCache()` 再重读文件
  （否则文件已变但读到的仍是启动时的旧值——热重载实际无效）。
  实测（linas-share + linas-web 双进程，同一配置）：新增 `media2`（services=smb）
  → 7 秒内 **SMB 枚举出现 media2 而 FTP/WebDAV 不含**；改为 `services=ftp,webdav`
  → FTP/WebDAV 出现、SMB 移除；删除 → 三个服务均移除且配置无残留。
- **细粒度权限（L3）**：共享除 `roles`（角色白名单）外新增
  `users=`（用户名白名单）与 `services=`（服务白名单：ftp/webdav/smb/sftp），
  统一由 `CShareManager::CanAccess(user, share, service)` 判定：
  服务白名单对**所有**用户（含管理员）生效；用户名白名单与角色白名单对非管理员
  生效（管理员始终可访问，与既有角色语义一致）。四处入口都带服务名：
  FTP（`Resolve`/`SharesFor`/`CanWrite` → "ftp"）、WebDAV（`Stat`/`List`/`Read`/
  `Write`/`BeginPut`/`MkCol`/`Remove`/`Copy`/`Move` 统一使用
  `Resolve(..., "webdav")` 与 `CanWrite(..., "webdav")`；此前仅入口预授权、
  `ReadRange` 与 COPY/MOVE 目的端带服务名，知道共享名的客户端可绕过）、SMB
  （`OnShareEnum`/`OnShareConnect` → "smb"）、SFTP（启动时挂载表按
  `ServiceAllowed(...,"sftp")` 过滤 + `SftpAllowed` → "sftp"）。
  实测（真实进程，4 个共享：`smbshare` 仅 smb、`bobshare` 仅 bob）：
  FTP/WebDAV/SFTP 根列表均不含 `smbshare`（直连被拒/404/[Errno 13]），SMB srvsvc
  枚举与 TREE_CONNECT 正常；`bobshare` 对 admin/bob 可见可用、对 alice 在四个
  服务上均不可见（SMB 0xc00000cc）。另以 `restricted`（services=ftp）回归：
  WebDAV 的 PROPFIND/GET/PUT/MKCOL 直连均被拒（404/409）且根列表不含，FTP 正常读取。
- **多共享 + 权限**：共享以 `[Share.<name>]` 段定义，含 `path`、`writable`、
  `roles`（允许访问的角色，空=任意已登录）。管理员可访问全部共享；写入还需
  该共享 `writable=true`。FTP 根目录列出可访问的共享；WebDAV 以 `/<share>/…`
  暴露。`CAuthManager` 提供用户校验（未注册时回退到配置的 user/password）。
- **SFTP**：`[Share] sftpPort`（默认 2022）+ `sftpRoot`（留空自动取所有共享的
  公共父目录）+ `sftpHostKey`（缺失时 `ssh-keygen` 生成）+ `sftpAuthorizedKeys`
  （公钥认证目录）。认证走 `CSSHServer::OnAuth`：口令 → `CAuthManager`；
  公钥 → `MatchAuthorizedKey(<sftpAuthorizedKeys>/<用户名>)`（用户须存在，
  目录缺失自动创建、留空关闭）；授权走
  `CSSHServer::OnSftpAccess(user, vpath, write)` → 共享前缀匹配 → `CanAccess`/
  `CanWrite`，不可访问的共享在 READDIR 中被过滤（客户端看不到），中间目录
  （通往可见共享的路径）放行以便导航；`sftpRoot` 之外的共享启动时告警且不暴露。
  回收站与 `.linas-part-*` 暂存文件同样在 `SftpAllowed` 中拒绝，READDIR 不列出、
  不可进入/读取。新增 `OnSftpPathRoot(user, vpath)`：realpath 越界检查以**所属共享根**为界（而非仅
  `sftpRoot`），共享内软链不能指向其它共享/配置文件；READDIR 不列出共享外软链。
- **SMB2**：`[Share] smbPort`（代码默认 445，样例配置 1445；0=关闭）、`smbName`
  （服务端名，留空=主机名）、`smbSigningRequired`（要求报文签名）、
  `smbEncrypt`（要求 SMB 3.x 会话加密；匿名会话被拒，故不宜与 `requireAuth=false`
  同开）。单个共享可用 `[Share.<name>] smbEncrypt=true` 单独要求加密（TREE_CONNECT
  ShareFlags）。客户端以 `\\主机\共享名` 直连。
- **SMB 网络邻居（IPC$/srvsvc）**：`[Share] smbIpc=true` 开放 IPC$ 命名管道与
  srvsvc 接口，Windows/macOS 的“网络邻居”可枚举共享：`OnShareEnum` 用
  `SharesFor(user)` 只给出该用户可见的共享（与 FTP 根目录、WebDAV 同一套角色
  规则），服务端自动追加 `IPC$`；`smbComment` 为服务器注释
  （srvsvc `NetrServerGetInfo`）。实测：impacket 以 admin 枚举到
  public/private/adminonly/IPC$，以 bob（role=user）枚举到 public/private/IPC$。
  另支持 `wkssvc`（WkstaGetInfo → `net view`/`net config` 显示的工作站信息，域/工作组名
  取 `smbDomain`）、`lsarpc`（OpenPolicy2/Close）与 srvsvc 扩展（远程时间、统计、
  连接/会话/传输枚举、共享存在性检查；共享管理与磁盘枚举明确拒绝）；`samr`/`svcctl`/
  `winreg`/`netlogon`/`eventlog` 可 bind 但调用回 fault（工具“干净失败”）。
- **SMB3.1.1 压缩（框架）**：`[Share] smbCompress=true` → `CSmbServer::SetCompressionEnabled(true)`。
  NEGOTIATE 中与客户端 `COMPRESSION_CAPABILITIES` 取交集；会话启用后 ≥1 KiB 的报文用
  `SMB2_COMPRESSION_TRANSFORM_HEADER` 封装（SMB2 头部不压缩，签名按未压缩报文计算，
  加密会话先压缩后加密）。**当前仅实现 COMPRESSION_NONE（原样存放，验证帧格式，无压缩
  收益）**：LZNT1/LZ77/LZ77+Huffman/Pattern_V1 需权威位布局与真机验收后再放行（误实现
  会破坏真实客户端数据）。实测：自环 16 MiB 往返一致且双方确实发出压缩变换报文；
  叠加会话加密亦通过；服务端未开启时不协商。默认关闭。
- **SMB2 租约（Leasing）**：`[Share] smbLeases=true` → `CSmbServer::SetLeasesEnabled(true)`
  （自动同时打开 oplock：同一套授予/断链机制）。Windows/macOS 客户端 CREATE 时默认携带
  `SMB2_CREATE_REQUEST_LEASE[_V2]`，服务端按 R/H/W 缓存位授予（缺省请求给 READ|HANDLE），
  冲突打开时发送 `SMB2_LEASE_BREAK_NOTIFICATION`（44 字节）并延迟新打开，客户端应答
  （36 字节 `SMB2_LEASE_BREAK_ACKNOWLEDGEMENT`，兼容 44 字节通知式）后继续，5 秒超时兜底。
  实测：自环 A 授予 0x07 → B 只读打开触发断链 0x07→0x03 + 延迟 + 应答后 B 完成；
  真实 impacket 客户端以 V2 上下文请求租约被授予 0x07；租约关闭时请求仍可打开但不授予缓存。
- **SMB 局域网发现（WSD + NBNS）**：`[Share] discover=true` 启动 uvnetplus 的
  `Discover::CDiscoverResponder`，让 Windows 资源管理器「网络」里直接出现本机：
  WSD（WS-Discovery，UDP `wsdPort` 默认 3702，组播 239.255.255.250）应答
  Probe/Resolve 并组播 Hello/Bye，另在 `discoverMetaPort`（默认 5357）提供
  `POST|GET /wsd` 的 GetMetadata 元数据（FriendlyName=注释、ModelName=`discoverModel`，
  资源管理器据此显示友好名）；NBNS（UDP `nbnsPort` 默认 137）应答本机名与工作组名的
  名称查询（正应答含本机 IP），供老系统与按名字访问使用。`discoverName`（空=主机名，
  SMB 开启时与 `smbName` 一致）、`discoverWorkgroup`（空=`smbDomain`）、
  `discoverComment`（空=`smbComment`）。标准端口 3702/5357 无需特权，NBNS 137 需 root，
  非 root 时仅 WSD 生效。不实现 NetBIOS Computer Browser 与 mDNS/Bonjour。
  实测：真实进程 WSD Probe → 1036 字节 ProbeMatch（含 XAddrs）、NBNS 名称/工作组查询
  → 62 字节正应答、`POST /wsd` → 200/1857 字节元数据。
- **SMB 目录监视与 oplock**：CHANGE_NOTIFY 由 uvnetplus 服务端自动支持（客户端
  监视目录后，SMB 写操作立即通知，外部改动 1 秒周期扫描通知）；`[Share]
  smbOplocks=true` 时授予客户端 oplock（客户端可缓存读写，冲突时服务端断链并等待
  应答后再完成新打开）；字节区间 LOCK（共享/独占、阻塞挂起、解锁校验）同样由
  uvnetplus 服务端自动支持。`smbSignAlgo`（auto/cmac/gmac，默认 auto 优先 GMAC）与
  `smbCiphers`（加密算法白名单，默认全部、协商优先 256-GCM）用于按机器能力调优
  （无 AES-NI 的机器可只留 128gcm）；3.1.1 的 I/O 上限为 8 MiB（2.0.2 回落 1 MiB）。认证走 `CSmbServer::OnAuth`：
  取 `CAuthManager` 存储的 NT 哈希（users 表 `ntHash` 列 = MD4(UTF-16LE(口令))，
  创建/重置口令时写入；存量用户在该用户首次口令验证成功后自动回填），未注册
  auth 模块时对回退凭据即时派生；`OnAnonymous` 在 `requireAuth=false` 时接受匿名
  （guest）会话（guest 按管理员处理，与 WebDAV 免认证语义一致）。授权走
  `OnShareConnect`：共享名（大小写不敏感）→ `CanAccess` 角色判定（不可见 =
  共享不存在 → BAD_NETWORK_NAME）→ 挂载路径 + `writable` → readOnly。
  路径安全（`..` 越界、盘符/ADS 冒号、Windows 设备名等）由 uvnetplus 的 SMB
  服务端统一拒绝（`STATUS_OBJECT_NAME_INVALID`），共享根外零落盘。
- **WebDAV 鉴权**：请求进入前由 `AuthHandler` 做 Basic 认证并在写入类方法
  （PUT/DELETE/MKCOL/COPY/MOVE/PROPPATCH/LOCK）上预判权限，越权返回 403，
  不可见路径返回 404，未认证返回 401。
- **WebDAV 复制/移动与符号链接边界**：COPY/MOVE 的源/目的共享均按 `services`
  白名单解析，目的端须可写；父集合不存在返回 409，源/目标相同或互相包含拒绝，
  回收站路径一律拒绝且不在列表中暴露。复制先写同目录 `.linas-part-copy-*` 暂存，
  全部成功后再原子替换（旧目标先挪到 `.linas-part-old-*`，失败恢复），因此覆盖是
  「替换」而不是 `fs::copy` 默认的「合并/复制到目录内」。目录复制用
  `copy_symlinks` 保留链接，不跟随链接读共享外内容；`Stat`/`Read`/`List`/写入路径
  统一做 `weakly_canonical` 边界检查，越界/悬空软链不列出、不可读、不可写、不可删，
  防止经 SFTP 创建的软链跨协议读到共享外文件。复制前按目标卷与用户配额预检。
- **FTP / SMB 软链边界**：FTP 在 `Resolve` 之后统一做 `weakly_canonical` 边界校验，
  `CWD`/`LIST`/`NLST`/`SIZE`/`RETR`/`STOR`/`APPE`/`DELE`/`RNFR`/`RNTO` 都不能经共享内
  软链进出共享；`LIST`/`NLST` 不列出越界软链，`STOR`/`APPE` 拒绝符号链接目标。
  `STOR` 另做同目录临时文件 + 完成后 `rename` 原子替换，失败/配额超限不会破坏已有目标。
  SMB 在 `SmbResolvePath` 中拒绝共享内任意一段符号链接（共享根由管理员配置，允许本身
  是软链），避免 `open`/`read`/`write` 跟随链接到共享外。FTP 应用层拒绝 STOR/APPE 时
  会关闭数据连接并清空待处理数据命令，防止异步 `OnClose` 补发 226 造成控制流响应错位。
- **拒绝访问的语义**：FTP、WebDAV、SFTP 与 SMB 都以共享为单位做访问与写入控制
  （SMB 只读共享的写入/删除/建目录在服务端返回 ACCESS_DENIED）。
- **TLS**：`[Share] tls=true` + 证书/私钥时，WebDAV 走 **HTTPS-WebDAV**（完整可用），
  FTP 走**显式 FTPS**（`AUTH TLS`，`PBSZ`/`PROT P` 数据通道加密，控制与数据通道均完整可用）。

### 鉴权中间件（webapi）

请求进入 `CApiServer::Handle` 后按顺序处理：公开接口（`/api/health`、
`/api/login`、`/api/logout`）→ 令牌校验（`Authorize`）→ 角色授权
（`HasAccess`）→ 受保护接口。令牌来源支持 `Authorization: Bearer`、
`X-Auth-Token` 与查询串 `token=`。会话由 `CAuthManager::Login/Validate/Logout/Refresh` 管理：内存缓存 + `sessions`
表持久化，进程重启后仍有效；`/api/refresh` 可续期。未注册 auth 模块时不限制，
便于单独运行 webapi。

**来源 IP 全局限速（防用户名喷洒）**：按来源地址统计失败次数（`[Auth] ipFailLimit`
默认 30 / `ipFailWindowSec` 默认 300 秒），达到阈值即锁定（`ipLockSec` 默认 300 秒，
反复触发逐次加倍、上限 1 小时），期间该来源的任何登录都返回 **429**
（「来源地址失败过于频繁，请 N 秒后再试」）并记 `ip.block` 审计；其它来源不受影响，
窗口过后自动恢复。来源地址优先取 `X-Forwarded-For`，否则用对端地址。

**口令校验（auth）**：口令复杂度校验已按需求移除——创建/重置用户（含自助改密、
引导设管）只要求口令**非空**，长度与字符类别由管理员自行把握。

**审计保留期与导出**：`[Auth] auditRetentionDays`（默认 90 天，0 = 永久）——启动时与
每日各清理一次过期记录，也可在「系统」页在线调整（写回配置并立即清理一次）。
**隐私边界（审计）**：管理员能看到“谁在什么时候做了什么动作”，但**他人的私有数据**
（动作前缀 `mount.`/`fs.`/`file.`/`album.`/`photo.`/`download.`/`sync.`）的 `target`
与 `detail` 会被替换为「（私有数据）/仅本人可见」（列表接口返回 `private=true`，
CSV 导出同样脱敏）；公共/系统类动作（登录、设置、用户、共享、备份、存储等）保持完整。
`GET /api/audit/export?from=&limit=`（仅管理员）导出 UTF-8 BOM 的 CSV
（ts/time/user/ip/action/target/ok/detail，字段按 CSV 规则转义），
`POST /api/audit/prune` 立即按保留期清理；导出与清理本身也写入审计
（`audit.export` / `audit.prune`）。前端「审计」页提供「导出 CSV」。

**用户组与权限**：`users.role` 即组名；`groups` 表默认播种 `admin/user/child/guest`，
支持自定义组增删（admin/user 系统组不可删，组内有用户不可删）。`feature_acl` 保存
功能白名单（video/music/media/files/shares/backup），`resource_acl` 保存
`video`/`music` 路径白名单；未配置即放行，admin 始终放行。管理页「用户组」可改用户组、
新建用户/组；影视/音乐路径弹窗可单独设置组/用户访问权限。后端对列表、剧集、播放、
封面、字幕、转码和进度统一按根目录过滤。

**服务端登录审计**：FTP/SFTP（口令认证）与 WebDAV（Basic）记录 `login` 审计
（`target` 为服务名）；WebDAV 记录来源 IP（HTTP 层对端地址），FTP/SFTP/SMB 目前
无来源地址（uvnetplus 的 FTP/SSH 会话未透出对端，见后续项）。SMB（NTLM）在
`OnAuth` 成功/失败各记录一条。

**登录限速（auth）**：按「用户名|来源」累计失败——5 分钟内 5 次失败即锁定
（首次 30 秒，之后逐次翻倍，上限 15 分钟）；锁定期间即使口令正确也返回 429
（`/api/login` 对锁定/限速返回 429，普通失败返回 401，响应体带剩余秒数说明）。
成功登录清零计数；失败与锁定均写入审计日志。来源地址优先取 `X-Forwarded-For`
（反代场景），否则取 uvnetplus HTTP 层透出的对端地址（`CHttpMsg::remoteAddr`，
uvnetplus 新增 `CTcpSocket::GetRemote`）。

**审计日志（auth.audit_log + `/api/audit`，仅管理员）**：记录时间/用户（操作者，
登录尝试记录被尝试的用户名）/来源 IP/动作/对象/结果/详情；动作包括
`login`（成功/失败/锁定）、`access`（越权拒绝）、`user.create|user.remove`、
`share.create|share.update|share.remove`、`backup.create|backup.update|backup.remove|
backup.run`、`pool.create|pool.remove`、`volume.create|volume.remove|volume.rename|
volume.move|volume.quota`。查询：`GET /api/audit?limit=&offset=&user=`（`user=` 按
**操作者**过滤，倒序返回，limit ≤ 500）。前端「审计」页签展示最近 200 条，顶部是
操作趋势图：`GET /api/audit/stats?days=`（仅管理员，默认 14，截断到 1-90）按**本地日期**
分桶返回 `daily[{date,total,ok,fail}]`（空白日补零）、区间合计与高频动作/用户
（前 8；匿名失败也占一个空用户名桶），前端按成功/失败叠加柱状图展示，并列出高频
动作与用户；统计只读，不产生新的审计记录。

**角色授权**：`admin` 可访问全部；`user` 仅可只读访问 `/api/disks`、
`/api/media*` 与 `/api/storage/*` 的 GET；用户管理、存储增删、`/api/system`、
`/api/logs`、`/api/shares` 仅 `admin`，越权返回 403。

**静态前端**：非 `/api` 路径由 `ServeStatic` 从 `[Web] staticDir`（默认 `./www`）
返回文件，`/` 映射到 `index.html`，并通过路径归一化防止目录穿越。
`/api/media/thumb?path=` 返回缩略图字节流（需令牌，且路径须在 `thumbDir` 内）。

### 容量/索引趋势（趋势图）

- webapi 按 `[Web] metricSampleInterval`（默认 300 秒，0=关闭）采样一次媒体条目数/媒体容量/
  磁盘总量与已用，写入元数据库 `metric_samples`（启动即采一次），并按
  `[Web] metricRetentionDays`（默认 7 天，0=永久）清理。
- `GET /api/metrics/history?hours=24&points=60`（仅管理员）返回按时间**分桶平均**后的序列
  （bucket = 区间/点数，取桶内最后一个时间戳，避免把原始点全推给前端）；
  前端「系统」页用**内联 SVG**（无外部图表依赖）绘制三张趋势图：
  媒体条目数、媒体容量、磁盘使用率。

### 分享链接（无账号可访问的只读链接）

- 存储：`src/webapi/share_links.{h,cpp}` + 独立表 `share_links`
  （token / share / path / salt+password / expires_at / created_by / created_at /
  downloads / enabled）；token 为 32 位随机十六进制，口令用随机盐 + SHA-1（与用户口令同法）。
- 管理 API（登录用户；普通用户仅能管理自己创建的链接，管理员可管理全部）：
  | 方法 | 路径 | 说明 |
  |---|---|---|
  | POST | `/api/share-links` | `{share,path,password?,expiresSec?}` → 返回 `/s/<token>` |
  | GET | `/api/share-links` | 列出（含 downloads/有效期/是否有口令） |
  | DELETE | `/api/share-links?id=` | 撤销 |
- 公开访问（**无需登录**，只读）：`GET /s/<token>` 渲染页面（目录可逐级浏览、文件可预览
  图片/视频/音频并下载），`GET /s/<token>/download?path=` 下载（Range/206）。
  口令链接：`POST /s/<token>`（表单）校验成功后下发 `linas_sl_<token>` Cookie（12 小时），
  也支持 `?pw=` 查询串（页面内链接自动携带）。
- 安全：链接禁用/过期 → 404；路径必须落在**共享内**且（链接指向子目录时）落在**链接子树内**
  → 否则 403；只读，无上传/删除/重命名；越权尝试不影响其它文件。
- 前端「文件」页新增「分享链接」弹窗：为当前共享/路径创建（口令/有效期）、列出、复制、撤销。

### 回收站（删除可还原）

- 新增 `src/share/trash.{h,cpp}`：删除 → 移入 `<共享>/<[Share] trashDir>（默认 .linas-trash）/
  <YYYYmmdd-HHMMSS[-N]>/`，其中 `meta` 记录原相对路径、`item` 为被删文件/目录（整体移动）。
  同秒多次删除自动加 `-N` 后缀，天然避免冲突；`rename` 失败（跨设备）退化为复制 + 删除；
  `[Share] trash=false` 关闭（删除即永久删除）。
- 四条删除路径统一走 `CShareManager::TrashOrDelete`：Web 文件管理器 DELETE、
  **FTP DELE/RMD**、**WebDAV DELETE**、**SMB**（uvnetplus 新增 `OnDelete` 回调，
  返回 1 表示应用已接管 → 库跳过 unlink/rmdir）。回收站不可删除自身。
- API：`GET /api/trash?share=`（列出 id/原路径/类型/大小/时间）、
  `POST /api/trash/restore {share,id}`（原路径已存在则 400，不覆盖）、
  `POST /api/trash/purge {share,id?}`（id 为空 = 清空）；均记审计（trash.restore/purge）。
- 媒体扫描跳过以 `.` 开头的目录；文件管理器列表隐藏回收站目录。
- 前端「文件」页新增「回收站」视图：共享选择、还原、彻底删除、清空。

### 传输与凭据传递（D 批）

- **HTTPS 校验证书**：uvnetplus 的 HTTP 客户端对 `https://` **默认不校验证书**
  （`Request()` 内部会 `UseTls(false)`），中间人可窃取 TMDB Key 并篡改刮削数据。
  Linas 侧凡发起 https 请求（刮削搜索/详情/海报下载）显式 `UseTls(true)`；
  仅 http（自建镜像/mock）不启用 TLS。SMTP 隐式 TLS 默认校验证书
  （`[Notify] smtpTlsVerify=false` 可关，用于自签证书场景）。
- **长期令牌不再进 URL**：媒体 URL（缩略图/封面/播放/转码/字幕/下载）改用
  **短时媒体票据**：
  * `POST /api/ticket` 签发（默认 30 分钟，票据绑定用户与角色）；
  * 票据**仅允许 GET**（`HasAccess` 按方法拦截写操作），过期即清理；
  * 前端登录后签发并每 5 分钟续期，WebSocket 握手同样用票据
    （浏览器无法为 WebSocket 设置请求头）。
  * 长期令牌只走 `Authorization` 头；`?token=` 仍兼容但不再由前端使用。
- **uvnetplus 日志脱敏**：HTTP 客户端调试日志对 `api_key/token/secret/password`
  等查询参数做脱敏（否则第三方 Key 直接落到日志文件）。

### 鉴权加固（C 批）

- **口令哈希升级为 PBKDF2**：新口令按 `PBKDF2-HMAC-SHA1(10 万次)` 派生并以
  `pbkdf2-sha1$<次数>$<hex>` 存储（此前是单轮 `SHA1(salt+口令)`，离线可秒破）；
  存量单轮 SHA1 数据在**登录成功时透明升级**，无需重置口令。
- **令牌用真随机**：会话令牌、API Token、2FA 密钥与恢复码、分享链接 token、
  公开页 Cookie 全部改用 `/dev/urandom`（`src/core/random.h`），
  不再用 `mt19937(random_device^time)`（熵仅约 32 位，可被枚举还原）。
- **来源地址默认不可伪造**：`X-Forwarded-For` **默认不采信**（此前无条件采信，
  换个头就能绕过按来源的登录限速）；确有反代时开 `[Auth] trustForwardedFor=true`，
  且只取最左侧一个地址并校验格式。
- **2FA 挑战限次**：验证码错误累计达 5 次即作废挑战（6 位码只有约 100 万组合，
  此前 5 分钟内可无限试）；2FA 被关闭后旧挑战立即失效（此前可免码通过）。
- **共享协议纳入限速、拒绝 2FA 账号**：FTP/WebDAV/SFTP/SMB 的口令登录与 Web 登录
  共用同一套失败计数；启用了 2FA 的账号**不能**用口令登录共享服务
  （协议无法承载二次验证，须改用 API Token）。
- **账号生命周期**：删除用户 → 立即吊销其全部会话与 API Token；改角色 → 吊销其会话
  （强制重新登录拿新权限）；自助改密 → 吊销该用户其它会话；
  管理员可重置口令（`POST /api/users/password`，保留角色与 2FA 材料）并改角色
  （`POST /api/users/role`）。
- **收藏与标签按用户隔离**（metadata schema v7）：`media_favorites`/`media_tags`
  增加 `user_name` 并入主键，存量数据归属首个管理员；此前任意用户可改他人标注。
- **统一收藏（metadata schema v11）**：文件与相册收藏合并为 `favorites`
  （`user,kind,key_hash,root,owner,rel_path,media_path,created_at`；kind=file 用
  `root|owner|rel` 定位、kind=media 用绝对路径，`key_hash=SHA1(user|kind|key)`）+
  `favorite_tags(key_hash,user,tag)`（一条收藏可挂多标签，无标签 = 「默认」）；
  旧 `media_favorites`/`media_tags` 直接 DROP（无存量数据，不迁移）；
  fs 库的 `fs_favorites`/`fs_recent` 同步废弃（fs schema v3 为 no-op）。
  标签是全局命名空间，文件页与相册页共用；列表接口带 `tag=` 过滤
  （`tag=-` 表示仅「默认」）。
- **Token 作用域收紧**：`ai` 范围 Token 只能由**管理员**创建（此前普通用户可自助创建，
  从而读取全部媒体路径并改写 AI 结果）；`read` 范围 Token 在接收请求体之前即被拒，
  不会落地临时文件。
- **信息泄露收敛**：`/api/files/roots` 只返回该用户可见的共享，且**绝对路径只给管理员**；
  `/api/media/config` 的 `scanDir/inboxDir/filesRoot` 同样只给管理员。
- **首次引导口令**：配置 `[Web] bootstrapToken` 后，`POST /api/bootstrap` 必须带上它
  （此前首次启动窗口内任何能访问端口的人都能创建管理员）。
- **分享链接口令限速**：公开链接的口令错误 5 分钟内累计 8 次即拒绝；会话值改用 CSPRNG
  （此前用 `std::rand()`，可预测）。

### 通知与指标的长期存储

- **界面可配**：「系统」页内嵌完整磁盘与存储管理；备份失败告警在「设置 → 备份设置」、
  通知静默期/历史保留期在「设置 → 通知设置」。统一走 `GET/POST /api/settings` 的
  `notify` 段，保存即写回 `[Notify]` 并热应用（`CNotifier::ReloadRules`），无需重启。
  阈值在健康检查时读取，所以改完下一次 `/api/health` 就按新规则判定。
- **通知历史可视化**：系统页展示最近 50 条通知（时间/级别/标题与内容/是否送达/错误说明），
  可刷新；数据来自 `notify_log`，保留期由上面的设置控制。

- **通知历史**：`notify_log` 表（ts/level/title/body/ok/error）——通知入队时写一行，
  发送完成后回填结果（webhook 的 HTTP 状态/错误）。此前告警只发出去就没了，
  事后无法追查「到底告警了什么、为什么」。
  * 查询：`GET /api/notify/history?limit=&offset=`（管理员，最多 500/页）。
  * 保留期：`[Notify] historyRetentionDays`（默认 30 天，0=永久），查询时顺带清理。
- **指标样本导出**：`metric_samples` 一直在存（`[Web] metricRetentionDays`，默认 7 天），
  但只能看聚合后的趋势图。现在可以导出**原始样本** CSV：
  `GET /api/metrics/export?from=&to=&limit=`（管理员，最多 10 万行），
  便于接入外部时序库或自己做容量分析。

### 可观测性：请求耗时 + 可配置的告警规则

- **请求耗时直方图**：`/metrics` 新增 `linas_http_request_duration_seconds`
  （Prometheus histogram，桶 5ms…5s，标签 method/path 归一化路径），
  在 HTTP 处理器入口/出口取时；异步响应（上传/转码）统计的是**处理耗时**而非完整传输耗时。
- **告警规则可配**（`[Notify]`）：
  | 键 | 默认 | 含义 |
  |---|---|---|
  | `diskFreePercent` | 10 | 磁盘可用低于该百分比即降级告警（0=不检查） |
  | `smartFail` | true | SMART 判定 FAILED 即告警 |
  | `smartWarn` | true | SMART 触发阈值（温度/重映射/待映射）即告警 |
  | `backupFail` | true | 已启用的备份任务上次失败即告警 |
  | `silenceSec` | 3600 | **静默期**：同一标题在窗口内只通知一次（0=不静默） |
- 此前阈值（磁盘 10%、SMART、备份失败）写死在代码里，且同一原因会反复通知；现在阈值可调、
  静默期可控（`CNotifier::Notify` 记录每个标题的上次发送时间）。

### 大库性能（10 万级媒体）

- **有效时间物化（最大头）**：时间线/相册排序、按月按日过滤用的一直是
  `CASE WHEN taken>0 THEN taken ELSE mtime END` 表达式 —— 无法走索引，
  10 万条下每次翻页都要**全表扫描 + 临时 B 树排序**。
  现在把它物化为 `media.taken_at` 列（写入时算好，迁移 v8 一次性回填），
  并建 `idx_media_taken_at`、`idx_media_lib_taken`（单库视图）。
  实测 10 万条（sqlite）：首页 131ms → 0.2ms，深翻页（OFFSET 50000）380ms → 6ms，
  查询计划从 `SCAN media + USE TEMP B-TREE` 变为 `SCAN media USING INDEX idx_media_taken_at`。
- **管理员不加图库过滤**：管理员可见全部图库，此前仍拼 `lib_id IN (0,1,2,…)`，
  优化器会选 lib_id 索引再排序。现在管理员直接省掉该过滤，排序走 taken_at 索引。
- **翻页计数缓存**：`X-Total-Count` 每次请求都跑一遍 `COUNT(*)`；无限滚动时
  同一组过滤条件会反复计数。现在按「过滤条件」缓存 5 秒，任何写入（新增/删除/删库）
  都会清空缓存，不会读到过期值。
- **列表页只查本页的收藏**：此前每次列表都 `SELECT path FROM media_favorites WHERE user_name=…`
  取出该用户**全部**收藏；改为 `path IN (本页若干条)`。

- **相册列表的 N+1**：封面此前是「每个分组一次 QueryMedia」（分组条件 + 排序）→
  分组多时退化成上百次全表查询。现在改为**一次窗口函数查询**取回所有分组的封面：
  `ROW_NUMBER() OVER (PARTITION BY <分组表达式> ORDER BY <时间> DESC)`，
  外层取 `rn=1`（sqlite ≥3.25 / MySQL 8 均支持）；无分组的分组不再单独查询。
- **日期分组的物化列（v9）**：`date`/`day` 相册此前用
  `strftime('%Y-%m', taken_at, 'unixepoch', 'localtime')` 分组 ——
  `'localtime'` 对**每一行**做一次时区换算，10 万条仅分组就要 550ms、
  封面窗口再要 2.5s，整页约 3.1s。现在把本地月份/日期在写入时物化为
  `taken_month`(YYYY-MM) / `taken_day`(YYYY-MM-DD) 两列（迁移 v9 一次性回填），
  并建 `idx_media_month_taken(taken_month,taken_at)`、`idx_media_day_taken`：
  * 分组统计走**覆盖索引**（`SCAN media USING COVERING INDEX`）：10 万条 550ms → 44ms；
  * 封面改用**相关子查询**按索引各取一条（`... WHERE m2.taken_month=g.grp
    ORDER BY m2.taken_at DESC LIMIT 1`），与分组统计合并成一条 SQL：
    10 万条 3.1s → 47ms（约 66 倍）。sqlite / MariaDB 均验证走索引。
- **相册列表缓存**：相册是首页高频视图，按「分组方式 + limit + minItems + 图库」缓存
  5 分钟；任何媒体写入（`UpsertMedia`/`RemoveMedia`/删库）都会清空，不会读到过期数据。
  缓存命中时整页耗时约 0.005ms。
- **搜索走索引**：原先 `name LIKE '%x%'` 必然全表扫描。现在：
  * 媒体表增加小写副本列 `name_lc`（写入与查询两侧都用 `LOWER()`，大小写规则一致）
    与索引 `idx_media_name_lc`；
  * 查询不含通配符时改用**前缀范围比较**（sqlite：`>= LOWER(?) AND < LOWER(?)||char(1114111)`；
    MySQL：`LIKE LOWER('x%')`）→ 可用索引（实测 2 万条：0.3ms vs 15ms，
    `EXPLAIN QUERY PLAN` 显示 `SEARCH media USING INDEX idx_media_name_lc`）；
  * 含 `%`/`_` 的输入仍按**字面量**处理（与既有语义一致，避免误当通配符）。
- **随用户隔离的索引**：`media_favorites(user_name)`、`media_tags(user_name, tag)`
  —— 收藏/标签过滤是 `IN (SELECT …)` 子查询，缺索引时每次列表都要扫全表。
- 回归：单测用 3000 条媒体验证「相册封面正确、分组计数之和 = 总数、前缀搜索命中且走索引」。

### 系统状态备份 / 恢复（P1）

- **动机**：备份模块只管**用户文件**；「系统炸了怎么恢复」没有一键流程
  （数据库、配置、媒体索引都在库里）。
- **导出**：`POST /api/backup/system/export {target}` → 生成
  `<target>/linas-system-<时间戳>/`，内含
  * `linas.db`：**一致性快照**（sqlite 用 `sqlite3_backup` 在线备份 API，不会带上 wal 里的半截数据；
    MySQL 用 `mysqldump --single-transaction` 导出逻辑备份），
  * `linas.conf`：当前配置文件，
  * `manifest.json`：版本/后端/内容清单。
- **恢复**：`POST /api/backup/system/import {dir}` → **不在运行中替换数据库**
  （数据库已打开时替换文件不安全），而是写入 `.linas-restore-pending` 标记，
  **下次启动**时（数据库尚未打开）应用：替换数据库文件与配置文件。
- 恢复前会校验导出目录确实含有可恢复内容（否则 400，不会写标记）。

### 用户级存储配额

- **背景**：需要表达「每个用户最多用 N GB」，并避免用户之间互相挤占私人空间。
- **实现**：
  * `users` 表增加 `quota`（字节，0 = 不限）；`POST /api/users/quota` 设置、
    `GET /api/users/usage?username=` 查询（`used/quota/free`）。
  * **统计口径**：用量 = 用户的**私人空间**（`<网盘根>/.users/<用户名>`）+
    **私有相册**（`<相册根>/.users/<用户名>`）的递归占用（跳过符号链接）；
    递归统计开销大 → 10 秒缓存。
  * **写入口拦截**：网盘上传（按 Content-Length 预检 → 507）、
    WebDAV PUT（按 Content-Length）、FTP STOR（大小未知 → 先判余量，流式按累计字节）、
    SFTP/SMB 写回调（按字节）。任一入口超限即拒绝并写审计/日志。
  * 管理员在「用户」页可设置配额（单位 GB，0 = 不限），并看到当前用量。

### 每用户传输限速（全协议）

- **数据模型**：`users` 表增加 `uploadKbps`/`downloadKbps`（KB/s，0 = 不限）；
  `POST /api/users/limits` 设置，`GET /api/users` 返回，用户页「限速」按钮编辑。
  `CAuthManager::UserLimits` 带 10 秒缓存（共享协议每条读写命令都会查询），
  改速即时失效。
- **uvnetplus 侧设施**（`throttle.h` 令牌桶 + `CTcpSocket::PauseRead/ResumeRead`）：
  * **FTP**：`CFtpServer::OnRateLimit(user)` 会话级生效 —— 下载入队按预算定时写出
    （`EndData` 延迟到队列排空），上传按块消费、超速暂停数据连接读取并定时恢复。
  * **SFTP**：`CSSHServer::OnSftpRateLimit` 通道级生效 —— 下载延迟发送 FXP_DATA；
    上传延迟回收接收窗口（WINDOW_ADJUST 欠账按速率放行），SSH 流控自然背压。
  * **SMB**：`CSmbServer::OnRateLimit` 命令级生效 —— READ/WRITE 应答延迟重放
    （100ms 节拍定时器），客户端凭据（credits）耗尽后停流。
  * **HTTP 上传**：`CHttpMsg::uploadBytesPerSec`（请求头阶段设置），bodySink 交付
    按令牌桶暂停读取；**HTTP/WebDAV 下载**：`CHttpResponse::SetSendRate`，
    应答数据入队按预算写出，`End` 延迟到排空（WebDAV GET 复用）。
- **Linas 接线**：
  * FTP/SFTP/SMB 在 `CShareManager` 启动时挂 `OnRateLimit*` 回调（KB/s → 字节/秒）。
  * WebDAV（内嵌与 linas-share 同端口）在鉴权钩子设 `uploadBytesPerSec` /
    `SetSendRate`；文件页上传在 `HandleUploadHeaders` 设置。
  * 全局兜底：`[Web] downloadMaxBytesPerSec`（原有）与 `[Web] uploadMaxBytesPerSec`
    （新增），与用户级取更严者。
- **精度说明**：令牌桶容量为 1 秒突发；SFTP 上传经由窗口背压、SMB 经由凭据延迟，
  实际速率受客户端并发与缓存影响在小范围内浮动，非逐字节精确整形。

### 图库 ACL v2：用户/组 × 读/写

- **schema**：`media_lib_users` 增加 `can_write` 列，新增 `media_lib_groups`
  表（同结构）；存量个人相册 owner 行迁移为 `can_write=1`。
- **判定**：`CMetadataStore::CanAccessLib/CanWriteLib(libId, user, role, admin)` ——
  管理员恒可见；空白名单 = 仅管理员；写含可见。`/api/media/libs/<id>/acl` 替代旧的
  `/users` 端点；`/api/media?lib=<id>` 对已删除/未授权的图库一律 403。
- **前端**：相册设置弹窗内的图库列表按用户/组勾选「可见/读写」，与共享表单同一套交互。

### 远程存储挂载（OpenList 式）

- **分层**（参考 OpenList 的 drivers → mount → VFS）：
  * `IMountDriver`：一个存储根内的 List/Stat/ReadRange/Write/Mkdir/Remove/Rename，
    全部异步回调；路径为驱动内路径（`NormalizeDriverPath` 拒绝 `..` 越界）。
  * 驱动（对齐 OpenList 的「集成各家网盘」）：
    - `local`：本地目录（目录穿越二次校验）。
    - `webdav`：PROPFIND Depth 0/1 + GET Range + PUT + MKCOL + DELETE + MOVE（Basic）。
    - `ftp`：FTP/FTPS（PASV，每次操作独立连接）。
    - `aliyun`：阿里云盘 OpenAPI（OAuth refresh_token → access_token；路径逐级解析
      file_id 并缓存；list/get/getDownloadUrl(Range)/create+part+complete/
      recycle/update/move；支持自定义 apiBase 便于镜像/测试）。
      **个人开发者限制**：阿里云盘开放平台自 2025-07-01 起暂停个人开发者申请；
      没有自有应用时可配置 `renewApi`（默认 OpenList 公共刷新服务
      `https://api.oplist.org/alicloud/renewapi`），只提供 `refresh_token` 即可。
      在线刷新会轮换 `refresh_token`，驱动通过 `SetTokenUpdateCallback` 把新令牌
      写回 `storage_mounts.config`，避免进程重启后旧令牌失效。
    - `onedrive`：Microsoft Graph（OAuth refresh_token；/me/drive 或 /drives/<id>；
      列表（@odata.nextLink 分页）/元数据/Range 下载/简单上传（>4MB 走
      createUploadSession 分片）/建目录/删除/改名与跨目录移动（PATCH））。
    - `google`：Google Drive v3（OAuth refresh_token；rootFolderId 逐级解析目录 id；
      files.list 分页/Range 下载/多段上传（≤5MB）+ 可续传分片/建目录/删除/
      PATCH 改名与 addParents/removeParents 移动；支持共享盘 driveId）。
    - `baidu`：百度网盘 xpan（OAuth refresh_token；列表/元数据/filemetas dlink
      Range 下载；4MB 分片 MD5 预上传 + create；建目录/改名/移动/删除）。
    - `sftp`：uvnetplus SFTP 客户端（host/port/账号/密码/根目录；串行任务队列；
      下载经临时文件按 Range 读取，上传经临时文件）。
    - `smb`：uvnetplus SMB2 客户端（host/port/share/账号/域/根目录；串行任务队列；
      下载/上传走内部流式回调）。
    - `s3`：S3 兼容对象存储（AWS SigV4；ListObjectsV2/GET Range/PUT/DELETE；
      目录用 `prefix/` 标记，重命名走读+写+删；pathStyle 默认开启，适配 MinIO）。
    - `123pan`：按 OpenList 的 web API 逻辑（账号登录 + 每请求 CRC32 auth-key
      签名）；列表/下载(Range)/建目录/改名/移动/删除；上传走
      `upload_request` → 返回的 S3 凭证做 SigV4 单次 PUT（≤4GB，流式）→
      `upload_complete`，`Reuse=true` 时直接完成。
    - `quark`：夸克 **Open API**（`open-api-drive.quark.cn`；`access_token` +
      AppID/SignKey 每请求 SHA256 签名，非浏览器 Cookie）；列表/下载(Range)/
      建目录/改名/移动/删除；刷新支持公共 agent 授权（device_id + refresh_token，
      无需 AppID/SignKey）或自有应用本地刷新；暂不支持上传。
    - `115`：115 网盘**官方开放平台**接口（Bearer access_token/refresh_token，
      非 Cookie 网页版）；列表/下载(Range)/建目录/改名/移动/删除；上传走
      SHA1 秒传(fileid/preid) → `/open/upload/init`（含 sign_check 二次校验）
      → `/open/upload/get_token` 取 OSS STS → OSS v1 签名 PutObject
      （x-oss-security-token + base64 callback）→ 回调 file_id。
  * `CMountManager`：`storage_mounts` 表（name/mount_path/driver/config/read_only/
    enabled/sort），按需创建驱动实例并缓存；`Resolve(mountId,path)` /
    `ResolveVirtual(vpath)`（最长前缀匹配，供后续 WebDAV 暴露复用）。
- **API/UI**：`/api/mounts*`（管理仅管理员，浏览/传输任意登录用户）；
  新增「存储」页签：挂载选择、目录导航、下载（Range/ticket）、上传、新建目录、
  重命名、删除、同挂载内复制；管理员设置弹窗按驱动动态生成配置表单
  （local root / webdav url+账号+子目录 / ftp host+port+账号+FTPS）。
- **分享链接**：挂载文件/目录可创建免登录链接（`/s/m/<token>`），支持密码、过期时间、
  最大下载次数；创建者或管理员可删除；文件下载走与登录接口相同的 Range 分块泵。
  目录链接打开免登录列表页（`?path=` 只能落在链接根内），浏览不计下载次数，实际
  文件下载才计数。
- **授权（ACL）**：`mount_acls`（mount_id/principal_type/principal/can_write）；
  仅用于**本地文件夹**（管理员登记的本机目录）：无记录 = 仅管理员可见；有记录后
  仅列出的用户/组可见，写权限需 `can_write=1` 且挂载非只读；管理员恒通过。
  外站（聚合）不参与授权分配——它是用户自己的数据，创建时写入本人可写的所有权记录，
  接口 `GET/POST /api/mounts/acl` 对非 local 挂载返回 400。
- **页面（存储）**：
  * 列表：搜索、排序（名称/大小/时间）、多选批量删除/复制/移动、列表/网格切换；
  * 复制/移动：目标目录选择器（挂载下拉 + 目录浏览 + 新建目录），支持文件与目录；
  * 上传：按钮/拖拽，进度条+取消；离线任务：进度条 + total + 自动刷新；
  * 预览：图片/视频/音频走 `?inline=1`（正确 MIME + `Content-Disposition: inline`）；
  * 打包下载：目录流式 ZIP（STORE，不落盘），上限 4GB / 65534 项；
  * 分享：统一弹窗（密码/有效期/次数 + 复制链接），目录分享为列表页；
  * 管理：驱动表单带「如何获取配置」帮助与占位提示；配置导入/导出；
  * 移动端：挂载文件列表改为卡片布局（`≤720px`）。
- **复制/移动**：文件与目录都支持（同挂载/跨挂载）。单个文件走
  「源驱动 `ReadToFile` 流式落临时文件 → 目标驱动 `WriteFile`」，内存不随文件大小
  增长（≤4GB）；目录递归建目录/复制/删除，层级上限 64，遇错停止并返回具体路径；
  移动在目标写成功后删除源（目录自底向上）。禁止复制到自身子目录；UI 支持「挂载ID:路径」。
- **离线下载任务**：`mount_tasks`（queued/running/done/failed/cancelled）；模块每 2 秒
  取一条 queued，HTTP(S) GET（跟随重定向，响应体经 uvnetplus `bodySink` 流式落临时文件，
  不整包驻留内存）→ 驱动 `WriteFile`（≤4GB），进度每 4MB/1 秒回写 `downloaded`；
  运行中不支持取消/删除；UI 提供「离线下载」与「任务」列表（取消/删除/刷新）。
  - 流式上传：服务端把请求体写入临时文件后交给 `IMountDriver::WriteFile`。
    本地驱动直接 `fs::copy_file`；WebDAV/S3/123pan/115/夸克/阿里云盘/OneDrive/
    Google Drive/百度均实现了 `WriteFile`：凭证流程完成后用
    `CCloudHttp::RequestFile`（或 `RequestMultipartFile`）按 offset/length 从
    临时文件分块读取发送，不整文件驻留内存；SFTP 直接上传落盘临时文件、SMB
    用文件流式 source 回调、FTP 用 uvnetplus `CFtpConnect::UploadFile`
    分块 STOR。单文件 ≤4GB（uvnetplus 的 Content-Length 为 32 位），超限明确返回 413。
  - **uvnetplus 修正（流式请求被自动 End）**：URL 便捷接口
    `CHttpClient::Request(url, ...)` 此前在请求回调返回后无条件 `End()`，
    会把刚开始 `Write` 的流式请求立刻标记完成，导致首块之后 `OnDrain`
    不再回调（大文件上传停在 256KB；云盘在凭证响应回调里嵌套发起 PUT 时
    更容易命中）。现在回调内已开始发送（`CHttpRequest::Started()`）时不再
    自动 End，嵌套/非嵌套的流式上传都正常，无需再把上传任务化。
- **限制**：单文件上传/复制/移动 ≤4GB；
  云盘驱动支持阿里云盘、OneDrive、Google Drive、百度网盘；另支持 WebDAV/FTP/SFTP/SMB 与 S3 对象存储挂载。
- **私有目录保护**：`<根>/.users` 私有空间在 FTP/WebDAV/SFTP/SMB 等共享协议中
  统一隐藏并拒绝访问（只经网盘/相册 API 暴露）。
- **安全**：挂载 config 只对管理员返回；只读挂载在 API 层直接拒绝写操作；
  驱动内路径统一规范化并做根目录前缀校验。

### 首页（Dashboard）与页签收敛

- **单页面 + 管理页签按角色显隐**：
  * 所有角色共用 `index.html`（不再有 admin.html 跳页；`/admin.html` 仅作旧地址
    重定向回主页）。普通用户页签：首页/影视/音乐/相册/文件/同步/备份/远程桌面/
    聚合/共享（只读）。
  * **管理内容保持独立页签、普通用户不显示**：`用户`/`系统`/`设置`/`审计` 四个
    页签只有管理员可见（`isAdmin()` = 登录角色），不并入普通用户的业务页签。
    `系统` = 运行状态/数据库维护/容量趋势/通知历史/日志/磁盘与存储管理；
    `设置` = 各模块的可配置项。
  * 共享/备份是两类角色都用的功能，共用同一页签：普通用户是只读/执行视图，
    管理按钮（共享增删改、备份任务增删改）只对管理员出现。
  * `GET /api/system` 对普通用户只返回基本信息子集
    （app/version/uptime/host/port/user/runtime.media），配置与磁盘细节仅管理员；
    `GET /api/shares` 允许任意登录用户（只读视图：不返回 path 与授权名单，
    只显示本人 canRead/canWrite）；`/api/rdesk/*` 列表/地址簿/凭据对登录用户开放，
    归属/配置/密钥仍限管理员。站点配置（通知/磁盘/存储/用户与安全/备份/文件/相册/影视/音乐/
    远控）**直接内嵌在「设置」页**：**左侧模块导航 + 右侧分节**（滚动高亮当前模块），
    配置项按所属模块归位——端口不再集中在一处，而是分别归入
    Web 服务 / 文件共享 / 局域网发现 / 远程桌面 / 下载（BT）/ 数据库 / 通知（邮件）各模块；
    底部「保存设置」常驻（sticky），一次提交所有改动，未改动的字段不提交；
    需重启服务才生效的配置（共享端口、远控端口/Key）在字段后用红色小字标注；
    共享端口（FTP/SMB/SFTP）为可编辑输入框，保存写入 `[Share]`。
    重启按钮集中在「服务操作」一节。仅管理员可见。
  * **聚合（OpenList 式外站汇集）在用户侧，不是站点配置**：设置页**不包含**聚合挂载；
    「聚合」页由用户自己添加
    （WebDAV/FTP/SFTP/SMB/S3/阿里云盘/OneDrive/Google/百度/115/夸克/123…），
    **不支持本地路径，页面上也不显示本地文件夹条目**
    （本地文件夹是管理员在控制台文件设置里登记的本机目录，只出现在「文件」页）。
    外站属于**添加者自己的用户数据**：默认 ACL=本人可写（内部作为所有权记录），
    仅本人可见（管理员不因角色获得访问权，避免看到他人的网盘凭据与内容）；
    可编辑/删除/测试自己的挂载（列表以 config 字段是否存在判定所有权）；
    外站**不提供“授权分配”**（`GET/POST /api/mounts/acl` 对非 local 挂载返回 400），
    需要共享的是本地文件夹（管理员登记后按用户/组授权）。
    后端拒绝普通用户创建或修改 `driver=local`。
    「聚合」页采用**左侧分组 + 右侧内容**的页内布局（不再用弹窗）：
    左侧按驱动类型分组列出本人外站，每个分组标题带「＋」直接进入该类型的配置表单
    （表单固定驱动、没有下拉框），条目点击切换浏览、条目上的「编辑/删除」就地管理；
    右侧是当前外站的文件浏览或配置表单，导入/导出入口在左栏底部。
    每个用户管理的是自己的挂载，互不影响。
  * **从 Linas 上传（转存的反向）**：聚合页标题操作区提供「从 Linas 上传」按钮
    （只读挂载置灰），弹出来源浏览对话框——来源可选我的网盘或本地文件夹
    （`/api/files/roots`），文件与文件夹可勾选多选，「打开」进入子目录，
    确定后按条目建上传任务（`POST /api/mounts/push`，kind=push），进度在
    「任务」弹窗与转存共用同一张表（类型列区分「上传/转存/离线下载」）。
    上传走驱动的 `WriteFile`（支持流式写入的驱动不占大内存）；目录递归并
    预计算总字节数；目标目录不存在会自动创建；来源与目标相同或互相嵌套时拒绝。

**数据可见性边界（隐私）**

| 数据 | 归属 | 本人 | 其他用户 | 管理员 |
|---|---|---|---|---|
| 聚合外站（mount，非 local） | 创建者 | 可见/可改/可删 | 不可见 | **不可见**（只按所有权/授权行判定，不因角色旁路） |
| 网盘 `@private` | 用户 | 可见/可写 | 不可见 | **不可见**（`CWebFsPolicy` 要求 owner==当前用户） |
| 私有相册（`media_libs.kind=personal`） | 用户 | 可见/可写 | 不可见 | **不可见**（`CanAccessLib`/`LibsForUser` 对 personal 不走管理员旁路） |
| 下载任务（BT/HTTP） | 用户 | 可见 | 不可见 | **不可见**（`scope=all` 不再返回他人任务） |
| 本地文件夹（`driver=local`） | 系统（管理员登记） | 按授权 | 按授权 | 可见/可管（NAS 内容属于系统管理范围） |
| 共享（NAS 路径） | 系统 | 按共享 ACL | 按共享 ACL | 可见/可管 |
| 审计记录 | 系统 | 本人记录 | — | 可见“谁做了什么动作”，他人私有数据的目标与细节脱敏 |

管理员负责的是**系统配置 + NAS 上的内容**（本地文件夹、共享、存储、用户、备份、发现等）；
用户自己的业务数据（外站、网盘、私有相册、下载/同步等）不因管理员角色而可见。
  * **普通用户可见的系统信息**：`GET /api/system` 对普通用户只返回基本信息子集
    （app/version/uptime/host/port/user/runtime.media），配置与磁盘细节仅管理员；
    `GET /api/shares` 允许任意登录用户（只读视图：不返回 path 与授权名单，
    只显示本人 canRead/canWrite）；`/api/rdesk/*` 列表/地址簿/凭据对登录用户开放，
    归属/配置/密钥仍限管理员。
  * **备份在用户门户**：备份页同时出现在用户门户与管理控制台。任务定义是全局的
    （源/目标为服务器路径），新建/编辑/删除仅管理控制台；普通用户可查看任务与
    执行/校验历史，并可手动 执行/取消/校验/浏览恢复（写操作要求可写会话，
    API Token 的 read/ticket 作用域照常拒绝）。系统状态导入/导出仅管理员。
  * **表单化交互**：原来「连续弹出多个输入框」的操作合并为单个表单弹窗
    （通用 `openFormDialog`）：新建/编辑用户（口令无默认值、用户组下拉默认普通用户）、
    新建用户组、用户限速、备份任务新建/编辑、外部图库登记、
    分享链接、挂载离线下载、API Token 等；下拉选择代替手动输入的场合一律用下拉。
- 登录后默认进入首页：系统概况（健康/版本/监听/数据库/共享端口）、功能模块概览
  （含跳转按钮）、管理员的磁盘摘要表（含磁盘设置齿轮）。
- 「磁盘」「存储」不再是独立页签：展示性内容并入首页，完整管理界面
  （SMART 健康与 RAID 只读状态）内嵌到系统页（`renderSystem` 复用
  `renderDisks`/`renderStorage`）。
- URL hash 页签集合同步更新（`#dashboard` 等）；文件/相册使用专门的设置弹窗
  （见下节「文件库与相册库」）。

### 局域网发现（WSD / NBNS）

`[Share] discover=true` 时共享模块启动 `Discover::CDiscoverResponder`（uvnetplus），
让 Windows 资源管理器「网络」自动列出本机：

- **WSD（WS-Discovery，UDP 3702 组播）**：应答 Probe/Resolve 并返回设备名与型号，
  是 Win10/11 的默认发现路径；`discoverMetaPort`（默认 5357）提供元数据（友好名/型号）。
- **NBNS（NetBIOS 名称服务，UDP 137）**：应答旧式名称查询；标准端口 <1024，非 root 时不生效。
- **广播地址自动探测**：`Discover::DetectLanIpv4()` 优先选真实网卡的 RFC1918 地址
  （192.168/10/172.16-31），跳过 loopback、169.254、198.18/15（代理 fake-ip）以及
  `tun/tap/wg/docker/br-/Meta/clash` 等虚拟网卡；组播加入与出站也绑定该网卡，
  避免多网卡/代理环境下「WSD 应答指向 198.18.0.1 之类不可达地址」。
  可用 `[Share] discoverAddress=<本机局域网 IP>` 强制指定。
- 三个端口都在设置页「局域网发现」模块中配置（与其他共享端口分开），可设为 0 关闭单个监听。
- 默认 `discover=false`（需显式开启）：Windows 自带的「网络」浏览也可直接用
  `\\<主机>\<共享名>` 访问 SMB 共享，不依赖发现。

### 文件库与相册库（根路径 + 本地文件夹 + 设置整合）

- **每个功能一个根路径**：`[Files] root` 为网盘根、`[Media] scanDir` 为相册根；
  **每个用户的网盘在根路径下自动生成**：
  * 文件网盘：`<网盘根>/.users/<用户名>`，仅本人可见（只通过 `@private` 进入；
    内部目录 `.users`/`.linas-*` 对文件 API 与本地文件夹浏览均不可见）
  * 相册私有空间：`<相册根>/.users/<用户名>`（扫描器跳过点目录，不会混入共享相册）
  * 旧的 `[Files] usersRoot` / `[Media] userRoot` 已删除（重复配置，容易与根路径不一致）
- **公共空间已删除**：网盘只有本人 `@private` 一个根；`@public`/`@files`/`@lib:`
  全部移除，旧公共空间数据不保留。
- **本地文件夹**：管理员在文件页设置或存储页登记的本机目录
  （`storage_mounts`，`driver=local`，复用挂载表/接口，无真实挂载操作）。
  文件页位置列表出现「我的网盘 + 本地文件夹」（key = `mount:<id>`）；
  读写权限按用户/组分配（`mount_acls`，前端展示 + 后端 API 校验），
  **无 ACL 行 = 仅管理员可见**；未授权用户不可见，只读授权用户写操作 403。
  设置页的本地目录列表只显示路径（文件页显示名称+路径），**不在列表里展开用户/组名单**，
  具体授权统一点「授权 / 权限」按钮在弹窗中查看与修改。
  路径约束：不得在网盘根内；包含网盘根时只能只读；本地文件夹之间不得重叠/嵌套。
  本地文件夹不进网盘索引，无版本/回收站（由操作系统管理）；
  旧 `[Files] libraries` 在启动时一次性迁移为只读本地文件夹（幂等，并给现有用户补只读授权）。
- **文件页 UI 一致**：本地文件夹与网盘共用同一套位置切换、标题操作区、面包屑、
  搜索/排序/视图切换和文件表格。上传、新建文件夹、收藏、分享（文件夹）、
  离线下载/任务、批量下载可用；操作按钮的唯一差异是网盘有「重建索引」，
  本地文件夹置灰。只读挂载的上传/新建/重命名/删除同样置灰，而不是直接隐藏。
- **位置切换不整页刷新**：文件页内切换网盘/本地文件夹、目录、排序、分页等只重绘
  `#panel` 内容（`refreshFilesView`），不经过页签骨架，因此不会闪白或重置整页。
- **位置下拉**：根路径（我的网盘 + 本地文件夹）之后用横线分隔，底部固定
  「收藏夹」；收藏同时覆盖网盘与本地文件夹。
- **收藏夹视图**：列表展示收藏的文件/目录（打开/下载/详情/取消收藏），顶部有
  标签筛选下拉（全部 / 默认 / 各标签，数据来自 `GET /api/favorites/tags?kind=file`，
  列表走 `GET /api/files/favorites?tag=`），行内在位置下方显示所属标签；
  收藏时先弹标签选择对话框（与相册页同一套统一收藏，标签全局共用）。
- **回收站**：只属于「我的网盘」，入口是网盘根目录下的一个伪目录「回收站」，
  点击行为与打开普通文件夹一致（面包屑 `我的网盘 › 回收站`，内容区展示
  还原/彻底删除），顶部栏、位置下拉等外部区域不变；
  共享/本地文件夹不显示回收站入口（本地删除仍是永久删除）。
  本地文件夹也不再提供标题区的「打包下载」，下载统一放在文件/文件夹行和多选工具栏。
- **快捷操作**：收藏与下载放在文件行的「⋯」菜单/行内操作和多选工具栏；
  分享只对文件夹开放，放在文件夹行的「⋯」菜单（不再占用标题区按钮）。
- **搜索**：输入即过滤当前列表/网格（不请求）；点输入框右侧的搜索图标（或回车）
  触发全局搜索——网盘走索引检索，本地文件夹递归搜索（`/api/mounts/search`，
  仅 driver=local，深度/数量有上限）。
- **列表/网格切换**：只改变展示方式并复用已加载的数据（不重新请求）；
  网盘根目录的网格视图同样显示当前内容（含回收站卡片）。
- **任务入口统一**：离线下载与转存任务共用一个「任务」弹窗和同一张表格
  （类型/任务/状态/进度/操作，按创建时间排序）；弹窗不再放「新建下载/刷新/
  BT 设置/关闭」按钮与提示文字（Esc 或点击遮罩关闭），筛选与批量操作按钮
  采用文件页同款小按钮；本地文件夹与网盘使用同一个离线下载对话框（可切换保存位置）。
- **相册本地库**：相册设置中直接登记外部图库（原「图库管理」按钮并入设置），
  仍为只读索引 + 用户/组读与可管理授权。
- **设置整合**：相册页、文件页各只保留一个「⚙ 设置」按钮——
  相册：本地库（扫描根/周期/缩略图/增量）+ 外部图库 + 私有空间说明；
  文件：网盘根 + 本地文件夹列表（添加/删除/授权；网盘恒可写）。影视/音乐设置同为单一按钮（库路径 + 刮削）。
  端口按模块分散在各自设置节中（Web 服务 / 文件共享 / 局域网发现 / 远程桌面 / 下载 / 数据库 / 通知），
  保存后按提示重启对应服务（重启项标红）；全局重启按钮位于「服务操作」一节。
  局域网发现一节带「启用局域网发现」开关
  （写 `[Share] discover`，需重启共享服务），关闭时 WSD/NBNS/元数据三个端口都不监听。
  RustDesk 一节除可编辑的信令/中继/API 三个基础端口外，还以只读方式列出
  自动派生的 **信令−1（NAT 测试/在线查询）**、**信令+2（WS 信令）**、
  **中继+2（WS 中继）**，随基础端口输入实时刷新；六个监听端口不可重复。

### 数据安全：扫描不得误删、刮削不得被覆盖

- **扫描未完成 = 不清理**：影视库与相册在扫描时若某个根**未能完整遍历**（掉线、未挂载、
  权限不足、遍历异常），该根的条目**一律保留**，绝不当作"文件已删除"清理。
  * 影视库：`RemoveMissing(seen, protectedRoots)`；扫描异常（`ok=false`）时只清理已扫全的根。
  * 相册：外部图库路径不可达 → 记入受保护列表；某根本次扫到 0 条但库中仍有条目 → 同样保护
    （否则拔盘一次就会把照片连同收藏/标签/AI 结果一起清空）。
- **刮削结果不被重扫覆盖**：条目被刮削过（`scraped_at>0`）时，扫描写入用
  `CASE WHEN scraped_at>0 THEN <旧值> ELSE <新值> END`，简介/评分/类型/海报/标题/年份
  以刮削结果为准（此前每次重扫都会把 TMDB/Bangumi 的数据清空，且因 `scraped_at` 未清空
  而不会自动重刮，等于永久丢失）。
- **音频标签落库**：音乐独立 `audio_items` 表，`Upsert` 的 UPDATE 写 `artist/album/track_no`，
  且**仅在新值非空时**写入（避免重扫清空已补全的标签/封面）。
- **列表 limit 语义**：`limit>500` 截断到 500（原先会静默变成 60，导致"补全全部曲目"
  一类大批量任务只处理 60 条）；音乐库补全改为分页遍历。
- **备份源/目标不得互相包含**：源在目标内时 `mirror` 清理会删掉源数据，目标在源内会无限
  递归 —— 两者均在建任务/改任务时被拒（400）。

### 回收站与重复检测的权限收口（安全）

- **回收站只由回收站 API 管理**：`.linas-trash` 目录在文件管理器（Web/FTP/WebDAV/SFTP/SMB）
  中**不可见、不可写、不可删**——写入类请求一律 403/拒绝；删除类请求直接拒绝。
- **SMB 保留名/前缀与软链收口**：`SmbShareInfo::hiddenNames` 由 Linas 填入 `trashDir`，
  `hiddenPrefixes` 填入 `.linas-part-`；SMB 服务端在 CREATE/RENAME 与目录枚举中按共享
  大小写策略拒绝/隐藏这些名字与暂存前缀。共享内任意一段符号链接由 `SmbResolvePath`
  直接拒绝（共享根由管理员配置，允许本身是软链），`open`/`read`/`write` 不会跟随链接
  到共享外。
- **还原防路径穿越**：还原目标 = 批次 `meta` 里的原路径，**必须**落在共享根内
  （canonical 校验）；批次 id 必须形如 `YYYYMMDD-HHMMSS[-N]`（拒绝 `..` 与任意目录名）；
  批次目录必须真实位于回收站根下。伪造批次无法把文件写到共享之外。
- **清空只删合法批次**：`purge`（id 为空）只删除形如批次名的目录；回收站根若是符号链接则拒绝
  （否则会删到共享之外）。
- **重复检测仅管理员**：去重扫描/删除会作用于磁盘文件，`/api/media/dedup*` 一律要求
  `admin`（前端仅管理员可见该入口）。
- **前端输出转义**：所有来自服务端的文本（文件名、标签、相册名、人物名、审计字段、
  刮削结果、错误信息）进入 `innerHTML` 前统一走 `esc()`；审计里的原始用户名由
  后端收敛（去控制字符 + 限长）。

### 共享 v2：协议专属共享 + 显式读写 ACL

- **协议专属**：每个 `[Share.<name>]` 只启用一种协议（`protocol=ftp|smb|sftp|webdav`），
  旧的 `services=` 多协议组合与 `[Share] root` 单共享回退已删除；同一目录允许以
  不同协议分别共享（同协议内仍拒绝重复目录）。
- **显式授权、默认拒绝**：授权字段为 `readUsers`/`writeUsers`/`readGroups`/`writeGroups`
  （组名对应用户 role）。`ShareAllows`/`ShareAllowsWrite` 按白名单判定，
  **空白名单 = 无人可访问（管理员也不例外）**；write 隐含 read，管理员仅保留
  `/api/shares` 的管理可见性（`canRead`/`canWrite` 为派生值，不是旁路）。
- **配置写回**：`WriteSharesToConfig` 重写全部 `[Share.*]` 段（旧字段残留一并清除），
  删除共享允许删到 0 个；`ParseSharesFromConfig` 跳过无 `protocol` 的旧式段。
- **网盘与共享分离**：`/api/files/*` 以 `@private` 伪共享承载本人网盘，
  伪共享按当前用户动态构造读写授权（用户网盘**恒可写**，供客户端上传/改名/删除）；
  `DedupRootsFor` 只把 **webdav 协议**共享纳入去重范围。
- **WebDAV 分区回到共享页**：共享页按 FTP/SMB/SFTP/WebDAV 四个分区管理，
  WebDAV 共享通过内嵌在 linas-web 的 `/dav/`、`/webdav/` 入口提供；
  授权表单按用户/组勾选「可见/读写」，SMB 分区额外提供「要求加密」。

### 共享/下载：并发上限、限速、ZIP 打包

- **并发传输上限**：`[Share] maxConcurrentTransfers`（0 = 不限）——FTP 上传/下载与
  WebDAV PUT 通过 `CShareManager::BeginTransfer/EndTransfer` 计数，超限时 FTP 回
  `450 并发传输数已达上限（N）`、WebDAV 以 507 拒绝；传输结束（含中断）自动释放。
- **下载限速**：`[Web] downloadMaxBytesPerSec`（0 = 不限）作用于文件下载与备份下载；
  通过「块大小 + 泵间隔」节流（默认块 256KB；限速时块 = 速率/4、间隔 = 块/速率），
  不阻塞事件循环。实测 1MB/s 下 300KB 文件 0.269s（约 1.09MB/s）。
- **ZIP 打包下载**：`GET /api/files/zip?share=&path=` —— 流式 ZIP（STORE 不压缩、
  data descriptor 承载 CRC/大小），边读边发、不落盘、不整体载入内存；单 tick 受发送队列
  积压与块大小约束；排除回收站与内部清单文件。前端在文件页可直接下载目录。
  实现要点：`CZipStream` 以 `shared_from_this` 持有自身直到流结束（否则处理器返回后
  泵会访问已销毁对象——本次修复的一处悬垂）。
- **转封装与可选压缩**：`POST /api/media/remux {path}` 默认只重排容器（`-c copy` 语义，
  把 mkv/avi/mov 里的 H.264/AAC 流转成 mp4，速度接近磁盘拷贝）；`compress=true` 时复用
  在线转码管线（libx264 + AAC，纯 CPU）重编码为 H.264/AAC 的 fragmented MP4，可选
  `maxHeight`（默认 720，0 = 保持原高）、`videoBitrateKbps`（默认 2000）、
  `audioBitrateKbps`（默认 128），适合源编码浏览器不支持或体积过大的文件。
  输出为同目录 `<主名>.compressed.mp4`（冲突追加序号），绝不覆盖源文件；完成后自动
  增量扫描收录，失败删除半成品。`GET /api/media/remux` 返回进行中的任务路径。

### 影视库（Plex 式：电影 / 剧集 / 进度）

第三套独立数据：只扫 `[Video] roots`（可多个，逗号分隔，只读即可），与相册、网盘互不相干。
管理面「影视」/「音乐」页提供「库路径」对话框，可列出、添加多个目录、删除并设置每个路径的
组/用户权限；保存后写回 `[Video] roots`/`[Audio] roots` 并触发重新扫描（仅管理员）。
影视视图下拉和音乐分组下拉都有「按路径」：先显示当前用户可见的路径卡片与条目数；
音乐页点路径节点直接进入该路径的曲目列表（文件夹式浏览，也是默认分组），
影视页点路径后按该根目录过滤影片/剧集；路径权限由功能 ACL + resource ACL 共同决定。

- **识别**（`src/video/video_parser.*`，纯逻辑、可单测）：不联网刮削，从目录/文件名解析。
  - 电影：`白蛇：缘起.BD.1080p.mkv`、`[阿丽塔：战斗天使].Alita.Battle.Angel.2019.…`、
    `变相怪杰2：面具之子.特效中英字幕.…2005.BD1080P.mkv`、`《片名》720p.BD中文字幕.mp4`
    → 片名 + 年份（剔除分辨率/编码/语言/发布组标记，`Top176` 这类榜单前缀）。
  - 剧集：`生活大爆炸/第1季/生活大爆炸第1季第10集.mkv`、`Show/Season 01/S01E02.mkv`、
    `Show/第2季/第03集.mkv`、`Show/EP07.mkv` → 剧名（去 `EP` 后缀）+ 季 + 集，统一显示 `SxxExx`。
  - **中文/合集目录**：支持 `[08]`、`【11】`、`第64集/话/回/期`、`SE01.02`、`SE01` 季目录；
    `霹雳...Ⅱ05.rmvb` 这类「目录名+集号」用父目录回显识别。
  - **剧名清洗**：优先取文件名里集号之前的部分（`[WEBHD]海尔兄弟20周年纪念版第064集`
    → `海尔兄弟`，`Tom.and.Jerry.EP01` → `Tom and Jerry`），否则用目录名并去掉括号组
    （`迪迦奥特曼（国日双语）（52集全）1080P` → `迪迦奥特曼`）、平台前缀（BBC/CCTV）、
    宣传后缀（20周年纪念版/全集/完整版）与词尾发布标记。
  - **电影不误判**：`[2020]` 年份、`1080P/2160P` 分辨率、`流浪地球2` 这类续集数字仍按电影。
  - **同目录特别篇**：`【组】【捷德奥特曼】【奥特胶囊导航01】` → `捷德奥特曼 - 奥特胶囊导航01`；
    书名号片名内的 `[国语]` 语言标签会去掉。
  - **跳过样片/预告/花絮/广告**：`sample`、`trailer`、`预告`、`花絮`、`NCOP/NCED`、
    `www.`/`HDBTHD` 等（避免同片名垃圾条目），扫描完成后清理。
  - **重复集去重**：同一 `series_key + season + episode` 只保留最早入库的一条
    （同集的中英音轨/不同合集会被合并），进度/片单一并清理。
  - **单集缩略图**：剧集详情按需异步抽帧到 `data/posters/e-<id>.png`（首次先用剧集海报），
    不覆盖刮削海报。
- **元数据**：本地 `movie.nfo` / `tvshow.nfo` / `<影片>.nfo`（Kodi XML：title/plot/year/genre/
  rating/poster）；封面优先本地 `poster.jpg|folder.jpg|<name>-poster.jpg`，缺失时用 ffmpeg
  **取 10% 处的帧**生成（片头多为黑屏/厂标），并顺手探测时长。
- **状态**：影视使用 `video_items`（路径/类型/片名/年份/季/集/简介/类型/评分/封面/时长/
  size/mtime/added_at）+ `video_progress`；音乐使用独立的 `audio_items`（路径/歌名/歌手/
  专辑/曲目号/封面/时长/size/mtime/added_at）+ `audio_progress`。schema module 分别为
  `video` / `audio`。两类业务互不查询对方的表，也不再需要 `kind` 过滤。
  `added_at` 保留首次入库时间（用于「最近添加」），重扫不会刷新它。
- **API**：列表/状态/重扫/剧集/单集/封面/播放（Range）/字幕/进度（≥95% 自动看完），
  见 `doc/api.md`「影视库」。进度按用户隔离；播放走原文件直连（不转码）。
- **字幕**：同名字幕文件（`<stem>.srt/.vtt/.ass/.ssa`，含 `<stem>.zh.srt`）自动列出；
  `.srt` 在服务端转成 **WebVTT** 供浏览器 `<track>`；`.ass/.ssa` 只列出（浏览器不支持）。
- **前端（P0–P2）**：
  * **首页**：最近添加/最近播放/我的片单/电影/剧集 横向卡片行（可「查看全部」）；
    影视页只保留「最近播放」一个播放记录栏目（不再单独显示「继续观看」）；
    影视请求只查 `video_items`，音乐在独立的 `audio_items` 表，不会混入影视页；
  * **详情**：电影=背景图+海报+简介/评分/类型+播放/片单/刷新元数据；剧集=剧级简介 +
    季选择器 + 集列表（缩略图/进度/时长）；
  * **卡片**：评分徽标、已看/进度、悬停简介与快捷播放、「⋯」菜单（播放/详情/片单/标记已看/刷新）；
  * **筛选**：电影支持类型/年份/排序（最近/评分/年份/名称）与「加载更多」；
  * **手动匹配**：详情页「手动匹配」输入正确片名/剧名 → 搜索 TMDB 候选 → 选中后写回；
    电影更新单条，剧集一次更新整剧所有集（不改用户目录里的剧名，避免合并错季）；
  * **发现**：详情页按需拉 TMDB 演职员/预告片/相似推荐（`/api/videos/discover`）；
  * **剧集**：类型/年份/评分排序筛选；剧集级片单（`video_series_watchlist`）；
    「剧集片单」首页行；单集缩略图（`/api/videos/episode-thumb`）；
  * **播放器**：画质/倍速/字幕选择、画中画/全屏、快捷键（空格/←→/F/M/N/Esc）、
    续播提示与「从头播放」、下一集浮层（5 秒自动播放，可取消）；每 10 秒上报进度。
  * 搜索同时匹配标题/剧名/简介/类型；电影/剧集都支持类型/年份/排序筛选。

**最近播放与剧集联播**

- **最近播放**：`GET /api/videos/played` 按 `video_progress.updated_at` 倒序返回，
  **包含已看完**的条目；前端影视页只保留这一个播放记录栏目。
- **剧集联播**：`GET /api/videos/item?id=` 额外返回 `nextEpisodeId/nextEpisodeLabel` —
  同剧内按「季、集、路径」排序的下一条（同季优先，跨季自动衔接，**不会跨剧**；最后一集不返回）。
  播放器播完后：若「连播」勾选（默认开）→ 显示 3 秒倒计时并自动播下一集（点视频可取消）；
  也可点「下一集」立即切换。进度仍按每集独立记录。

**用户私有相册（自建相册按用户隔离）**

- **动机**：此前「自建相册」对所有登录用户共享同一批照片（只有外部图库按授权隔离），
  与网盘的私人空间隔离不一致 —— A 用户上传的照片 B 用户也能看见。
- **实现**：
  * 私有相册根固定为 `<相册根>/.users`：**普通用户**的上传归档到
    `<相册根>/.users/<用户名>/YYYY/MM/`，并按需创建一条 `media_libs(kind='personal')` 记录
    + 一条 `media_lib_users` 授权（仅本人）→ 复用既有的图库 ACL 机制。
  * 上传归属随**上传队列**传递：队列行格式 `<绝对路径>\t<用户名>`（旧格式无归属 = 共享相册）；
    WebDAV 上传时写入当前用户（FTP/SMB 未接队列，走周期扫描 → 共享相册）。
  * 归属文件在**收件箱**时由队列路径直接归档到本人相册（周期归档等待 10 秒稳定期，
    给队列留出窗口，避免抢先把文件放进共享相册）。
  * **管理员的上传仍进共享相册**（历史行为；管理员本就可见全部内容）。
  * 访问控制沿用图库 ACL：本人可见自己的私有相册，他人 403；**管理员也不可见他人的
    `kind=personal` 相册**（`CanAccessLib`/`LibsForUser` 对 personal 不走管理员旁路，
    只按授权行判定）；管理员只额外可见 `external`（NAS 上登记的图库）。
  * 账号被删除后，其私有相册的索引在启动时清理（磁盘文件保留，由管理员自行处理）。
- **图库种类**：`media_libs` 增加 `kind` 列（`external`=管理员登记 / `personal`=用户私有），
  `GET /api/media/libs` 返回 `kind` 供前端区分展示。

**外部图库（管理员登记 + 按用户授权）**

除了「用户上传的相册」（`[Media] scanDir`，对所有登录用户可见），管理员还可以登记
**服务器上已有的图片目录**，并指定哪些用户能看：

- 表结构（metadata schema v6）：`media_libs(id,name,path,created_at)`、
  `media_lib_users(lib_id,user_name)`、`media` 增加 `lib_id`（0 = 自建相册；>0 = 外部图库）。
- 扫描：`ScanNow()` 顺序扫描「自建相册 + 所有外部图库」，每个根带自己的 `lib_id` 入库；
  全部扫完后统一清理已消失条目。**外部图库是只读索引**：不写、不移动、不删除磁盘文件
  （删除图库只删索引与授权）。
- 权限收口（该 403 的一定 403）：
  * `GET /api/media`、`/api/media/albums` 默认只查「我可访问的图库」；`?lib=<id>` 需有权限；
  * `GET /api/media/file` 与 `/api/media/thumb` 先按路径/缩略图查所属图库再判定，
    未授权一律 **403**（未索引的路径也是 403，不泄露索引状态）；
  * 收藏/标签同样校验图库权限。
- 用户可见范围：自建相册（lib 0）对所有登录用户；外部图库默认**仅管理员**，
  `POST /api/media/libs/<id>/users` 授权后普通用户才能看到/读取。
- 前端：相册页「相册」下拉新增「按路径」，按媒体文件的真实目录分组，点入后用 `dir` 过滤；
  文件页新增「路径视图」，以卡片列出所有可见根目录和当前目录下的子目录/文件，可切回列表视图。
- 前端：相册页「图库」下拉（全部 / 我的相册 / 已授权库）；管理员在相册设置弹窗中支持
  登记目录、查看条目数、逐个授权、删除索引（并明确提示磁盘文件不受影响）。

**音乐库（独立存储）**：`[Audio] roots=` 扫描音频（mp3/flac/m4a/aac/ogg/opus/wav/ape/wma）；
「音乐」页的「库路径」可管理多个音乐目录，保存后立即重新扫描。
音乐写入独立的 `audio_items` / `audio_progress` 表（schema module = `audio`），
与影视的 `video_items` / `video_progress` 完全解耦：扫描、列表、进度、继续收听各自独立。
旧版本存放在 `video_items(kind='audio')` 的曲目与进度会在首次启动时一次性迁移到音频表。

- 命名解析（`ParseAudioPath`）：`Artist/Album/NN - Title.ext`；也支持 `Artist - Title.ext`；
  前导曲目号去掉并写入 `track_no`。
- 标签优先：用 libavformat 读 `title/artist/album/album_artist/track` 覆盖文件名推断，
  并抽取 **内嵌封面**（`AV_DISPOSITION_ATTACHED_PIC`）到 `posterDir/a-<id>.jpg`；同时探测时长。
- API：`GET /api/videos?kind=audio`（含 `album=`/`artist=` 过滤）、
  `GET /api/videos/albums?by=album|artist`（曲目数 + 封面；未打标签的曲目归入
  「未分类 / 未知歌手」，避免平铺目录或无标签文件在分组视图里完全看不到）。
- 前端：「音乐」页 = 专辑/歌手/路径网格 → 曲目列表 → 复用播放器（请求带 `kind=audio`，
  读写的都是音乐表）；
  默认分组为「按路径」：先按根目录统计，点节点直接列出该路径全部曲目；
  「按专辑/歌手」未打标签的曲目归入「未分类 / 未知歌手」。
  分组封面取分组内第一张**真正带海报**的曲目（`FirstCoverId`），避免 404 破图。
- 路径选择：设置页与表单里所有「服务器路径」输入框旁有「浏览」按钮，打开
  `GET /api/fs/browse`（管理员）目录浏览器弹窗（类桌面文件选择器）——
  Windows 根视图=「此电脑」（盘符列表，WINDOWS_IMPL 编译分支），Linux 起始=用户 home；
  支持面包屑/上级/主页/根目录、手输路径「转到」，选定后回填输入框
  （备份源/目标等支持逗号分隔多个的字段为追加）。

**刮削与转码的真实链路验证（e2e）**：

- e2e 内置一个本地 mock provider，**按真实 TMDB v3 的响应格式**返回
  `search/movie`、`search/tv`、`movie/{id}`、`tv/{id}` 与海报图片 →
  校验刮削写回的简介/题材/评分/海报与 API Key 传递（避免 mock 与真实结构不一致
  造成的「假通过」）。
- 转码用**真实 libx264** 编码：校验输出为 fragmented MP4（`ftyp`/`moov`/`moof`）、
  尺寸按 `maxHeight` 等比缩放（300x80 → 150x40）且有实际数据量。

**在线转码（`src/video/transcoder.*`）**：

- `GET /api/videos/transcode?id=&maxHeight=720&vBitrate=2000&aBitrate=128&start=秒`
  → 实时解码 → 缩放 → **libx264** 编码 H.264 + AAC → 封装成 **fragmented MP4**
  （`movflags=frag_keyframe+empty_moov+default_base_moof`），通过分块 HTTP 边转边发，
  浏览器可直接播放（Chrome/Edge 等支持渐进式 fMP4）。
- 架构：生产者线程跑 ffmpeg 链路，队列上限 4MB 做背压；事件循环每 15ms 取数据写响应；
  连接断开（`OnClose`）立即 `Cancel()`，不继续烧 CPU。
- 编码器配置要点：`AV_CODEC_FLAG_GLOBAL_HEADER`（SPS/PPS 进 avcC，否则 mp4 解不出来）、
  音频用 `AVAudioFifo` 切成恰好 `frame_size` 的帧（AAC 硬性要求）。
- **能力与边界**：纯 CPU 软编，不依赖 `/dev/dri`；本机（4 核、无硬编）转 4K 会很慢，
  但功能可用，**换到高性能机器即可实时**；构建未带 ffmpeg/x264 时接口返回 **501**，
  前端据此提示"这台机器不支持转码"。

**明确不做（与 Plex 的差别）**：
1. **可选自动联网刮削**：`[Metadata] autoScrape=true` 且 provider/Key 可用时，
   扫描到新片目后后台补缺失元数据；也可在设置页关闭，改为纯手动。TMDB 访问令牌/Key、provider、
   语言均可在影视页 ⚙ 设置中写入 `linas.conf`；本机无可达外网时仍用 NFO/本地图片/抽帧替代
   （TMDB / Bangumi 双 provider，base URL 可换镜像/反代，见 `doc/install.md`「在线刮削」）；
2. **不做"后台预转码"**：不批量生成转码副本（占空间、与本机性能无关）；
   只做**按需在线转码**（点播时才转，见上）——4K HEVC/DoVi 在浏览器里通过转码可看，
   本机慢、换强机就能实时；能直连播放的编码仍优先直连（不浪费 CPU）；
3. 无 DLNA / 客户端 App / 合集 / 预告片 / 多版本（Plex 的生态能力）。

### 两套存储：网盘（文件）与相册（照片/视频）

**刻意分开**，互不扫描、互不混杂：

| | 网盘（文件页） | 相册（媒体页） |
|---|---|---|
| 根目录 | `[Files] root`（默认 `./files`） | `[Media] scanDir`（默认 `./photos`） |
| 上传位置 | **用户自己选**（当前目录，可新建/多级） | **系统决定**：`<scanDir>/YYYY/MM/` |
| 入口 | `/api/files/*`（`share=` 留空）、FTP/SFTP/SMB/WebDAV 共享 | 收件箱自动归档 + `/api/media/*` 浏览 |
| 内容 | 任意文件（含图片/视频，但**不进相册**） | 仅图片/视频（含 EXIF/GPS/缩略图/AI 标注） |
| 删除 | 进 `<根>/.linas-trash` | 不提供删除（走文件页或归档前处理） |

- 网盘是一个**单一根**的伪共享：`ResolveSharePath` 对空共享名返回 `[Files] root` 的
  `ShareDef`（任一登录用户对自己的私人空间恒可写），因此现有
  上传/下载/Range/建目录/改名/删除/打包 ZIP/回收站全部复用，无需第二套代码。
- **私人空间隔离**：`ResolveSharePath` 对 `share=@private` 只返回
  `<网盘根>/.users/<当前用户名>`，
  目录不存在时按需创建；用户名在建号时即校验为 `[A-Za-z0-9._-]`（避免路径穿越/跨平台问题），
  因此**无法**通过参数读到别人的目录；回收站也各自独立（`<私人目录>/.linas-trash`）。
- **相册自动归档**：`[Media] inboxDir`（默认 `./inbox`）是收件箱；
  `linas-web` 每 5 秒扫描一次，对稳定 ≥3 秒的媒体文件按**拍摄时间**
  （EXIF `DateTimeOriginal`，缺失用 mtime）移动到 `<scanDir>/YYYY/MM/`，
  重名自动 `name-2.jpg`，跨盘退化为复制+删除，随后立即入库（含缩略图/时长）并清空空目录。
- 手机端只需把 WebDAV 指向一个以 `inboxDir` 为根的共享（默认 conf 已提供 `[Share.inbox]`，
  仅开 `services=webdav`），App 里随便建不建子目录都行 —— 最终位置由系统决定。
- **路径一律绝对化**：`[Media] scanDir`/`thumbDir` 在初始化时按工作目录转绝对路径（并建目录），
  DB 里只存绝对路径；`/api/media/file` 与 `/api/media/thumb` 对配置根与实际路径都先规范化
  再判包含 —— 否则相对配置（出厂默认 `./photos`）在跨进程/换 cwd 后会失效。
- **去重覆盖网盘**：去重扫描不再是「媒体索引里的文件」，而是**按当前用户可见的根**
  递归枚举：相册 + 本人网盘 + 可访问的本地文件夹 + 该用户可读的共享（根的包含关系会去重，
  避免重复统计）。结果按用户隔离（换人必须自己再扫）；删除时按「文件所属的根」
  移入对应 `.linas-trash`，并有范围校验（不允许删范围外的文件）。
- **去重两阶段哈希**：整文件 SHA-1 要读完全部内容，而同尺寸文件里绝大多数不是重复项。
  现在先用**快速哈希**（首尾各 256KB + 大小的 SHA-1）预筛，只有快速哈希也相同的
  才做整文件 SHA-1；快速哈希只用于**缩小范围**，最终分组仍以整文件摘要为准，
  结论不受碰撞影响。实测 8 个 64MB 同尺寸不同内容的文件：4.1s → 0.10s（约 40 倍）；
  有真重复时只对那一组整文件比对（2 个 64MB 文件 2.8s，含首次冷读）。
- **回收站保留期**：`[Share] trashRetentionDays`（默认 30，0=不清理）。每 6 小时清理一次，
  覆盖相册/每个用户的网盘/本地文件夹/各共享；也可 `POST /api/trash/prune` 立即执行。
  只删除目录名符合 `YYYYMMDD-HHMMSS` 的条目，其它目录不碰。
- `/api/files/roots` 给前端返回「我的网盘 + 可访问的本地文件夹」（带 `capabilities`）；
  `/api/media/config` 返回
  `{scanDir,inboxDir,inboxShare,autoOrganize,filesRoot}`，前端据此显示相册上传按钮。

### 手机相册自动上传（WebDAV）

手机端用第三方自动上传 App（Android：FolderSync / Autosync；iOS：PhotoSync / Documents）
走 **WebDAV**（或 SMB/SFTP）即可，Linas 侧为此补齐四点：

1. **WebDAV 接受 API Token**：`Basic <用户>:<full 权限 Token>` 可替代主口令
   （口令路径不变；Token 长度 64 且归属必须与用户名一致；`read`/`ai` 权限的 Token 不放行）。
   手机上只存 Token，丢失可单独撤销。
2. **自动创建父目录**：PUT 到 `2026/10/xx.jpg` 会自动 `create_directories`，
   便于 App 用「按日期建目录」模板。
3. **上传即索引**：PUT 先写点文件临时名 `.linas-part-*`（扫描器跳过点文件），
   成功后 `rename` 落到目标并**追加到上传队列**（`[Media] uploadQueue`，默认
   `./data/media-queue.txt`）；`linas-web` 每 2 秒消费队列，单文件探测后立即入库
   （含 EXIF/GPS/缩略图），不再依赖 `scanInterval`（默认 300 秒）。
   跨进程用队列而不是调用模块：`linas-share` 不加载 media 模块。
4. **幂等 + 原子**：重复上传同内容 → 逐字节比对（SHA-1）后丢弃临时文件、返回 **204**；
   内容不同 → 原子 rename 覆盖；中断 → 删除临时文件，绝不留下半截文件被扫描。

### AI 识别结果（外挂 AI，Linas 只存不算）

定位：**Linas 不做机器视觉**。人物/物体/场景相册的数据来自外部 AI 程序（本机或远端），
由它通过 HTTP 拉清单、取图、回写结果；Linas 负责存储、去重、过期判定与展示。
完整契约见 `doc/ai-api.md`，参考客户端 `scripts/ai-sync-example.py`。

- **数据模型**（metadata schema v5，`media` 增加 `path_hash` 并回填）：
  `ai_models`（name/version/kind）、`media_ai`（path_hash/model/kind/label/score/box/
  extra/src_size/src_mtime，`UNIQUE(path_hash,model,kind,label,box)` 保证幂等）、
  `people`（person_key/model/name/cover_path，`UNIQUE(model,person_key)`）、
  `media_people`（person_id/path_hash/box）。
- **过期判定**：结果里记录分析时的 `src_size/src_mtime`；与当前文件不一致即视为过期，
  自动重新出现在待分析清单（无需额外标记列，`AI stats` 的 `stale` 由同一规则算出）。
- **API**：`GET/POST /api/ai/models`、`GET /api/ai/media`（keyset + `since` + 跳过已完成）、
  `POST /api/ai/results`（单条/批量 ≤500，校验版本，不一致返回 400 + 当前 size/mtime）、
  `DELETE /api/ai/results`、`GET /api/ai/stats`。
- **权限**：新增 Token scope `ai` —— 只允许 `GET /api/media*` 与 `/api/ai/*`，其余一律 403
  （实测：`/api/users`、`/api/settings`、`/api/trash` 均被拒）。
- **展示**：`/api/media/albums?by=person|object|scene`、`/api/media?person=<id>`、
  `?ai=<kind>[:<label>]`；媒体条目带 `ai` 标签数组（face 已命名时显示名字）；
  `/api/media/people` 列表与改名/合并接口（人工纠正聚类）。
- **触发方式**：Pull（AI 侧主动拉，Linas 不需要出站网络）；不实现 Push 以避免额外依赖。
- **前端**：相册下拉新增「按人物 / 按物体 / 按场景」；人物相册用卡片（封面 + 名字 + 张数），
  未命名人物显示「未命名」；工具栏「人物管理」弹窗支持**改名**与**合并**（人工纠正聚类）；
  媒体条目显示 AI 标签（`face:张三 · object:cat`）。
  大相册改为**分页 + 滚动加载**（每页 120，IntersectionObserver 预取 600px，
  无 IO 时退化为「加载更多」按钮），并用 `X-Total-Count` 显示「共 N 项（已显示 M）」。

### 存储健康：SMART 采样 / RAID 只读状态

- **SMART**：`GET /api/storage/smart?device=` 返回单盘健康与明细；
  `GET /api/storage/health` 返回全部磁盘的后台采样缓存；
  `[Storage] smartInterval`（秒，0=关闭）控制采样周期，设备路径严格校验 `/dev/` 前缀。
- **RAID 状态**：`GET /api/storage/raid` 解析 `[Storage] mdstatPath`（默认 /proc/mdstat）
  的阵列名/级别/状态/成员数（`[n/m]` 与 `[UU_]` 判定 degraded/inactive），并用
  `mdadm --detail --scan` 补充明细（不存在则跳过）；无 mdstat 时返回 `note` 而非报错；
  只读，不提供创建/重建/移除等写操作。
- 可测性：`ListRaidFrom(path)` 为纯解析入口，单测覆盖健康/降级/inactive；
  系统页的 RAID 表降级橙色、inactive 红色。
- 已移除：SMART 自检触发与历史、磁盘休眠/唤醒、挂载/卸载、存储池/卷与配额 API。

### 认证增强：会话管理 / API Token / 两步验证

- **会话管理**：`sessions` 增加 `ip/createdAt/lastSeenAt`（旧库 ALTER 迁移）；
  `GET /api/sessions` 返回不透明 id（令牌 SHA-1 前 16 位，**不暴露原令牌**）、用户、来源、
  最近活动、过期时间与 `current` 标记；`DELETE /api/sessions?id=` 踢下线
  （普通用户仅自己，管理员可踢任意，立即从内存与库中移除）。校验时对 lastSeenAt
  做 60 秒节流更新，避免每请求一次写库。
- **API Token**：表 `api_tokens`（名称/用户/范围/前缀/盐+摘要/过期/最近使用），
  令牌 64 位十六进制，仅创建时返回一次，库中只存 `SHA1(salt+token)`；
  `scope=read` 的 Token **仅允许 GET**（写操作 403），`full` 等同会话；
  `Validate()` 会话未命中后按前缀+摘要匹配 Token（过期自动删除），并节流记录 lastUsedAt。
- **两步验证（TOTP）**：`users` 增加 `totpSecret/totpEnabled/recoveryCodes`；
  `POST /api/2fa/setup`（Base32 密钥 + otpauth URL）→ `POST /api/2fa/enable`（校验 6 位码，
  返回 8 个一次性恢复码）→ 登录第一步返回 `{need2fa, challenge}`（5 分钟、一次性），
  `POST /api/login/2fa {challenge, code|恢复码}` 换取令牌；`POST /api/2fa/disable` 需口令+验证码。
  TOTP 为自研 HMAC-SHA1（RFC 6238，30 秒步长、±1 步容差），已与独立的 Python 实现对拍。
- 前端：头部「安全设置」弹窗——登录会话（含来源/最近活动/退出）、API Token
  （新建只读或完整、仅显示一次、撤销）、两步验证（密钥/otpauth/验证码/恢复码/关闭）。

### 个人资料与自助改密

- `GET /api/profile`：当前用户（username/role/sessionTtl）；
- `GET/PUT /api/profile/preferences`：主题、强调色与聚合页分组顺序
  （`{theme,accent,mountGroups,configured}`），存 `user_prefs` 表，跟随账号；
  `localStorage` 只作首屏缓存与旧数据迁移；
- `POST /api/password`：`{oldPassword,newPassword}`——校验原口令后重置**自己的**
  口令（同时更新 NT 哈希，SMB 立即生效），原口令错误/新口令为空返回 400 并说明原因；
  只能修改自己（不接收用户名参数）。成功与失败均记审计（`user.password`）。
- 前端头部显示当前用户，「修改密码」弹窗（原密码/新密码/确认，前端先校验两次一致）。

### 文件管理器（Web 端按共享浏览/上传/下载/改删）

- 权限：新增 `src/share/share_access.{h,cpp}`（`ShareServiceAllowed`/`ShareAllows`/
  `ShareAllowsWrite`），`CShareManager` 与 webapi 共用同一套规则（`linas-web` 通常不加载
  share 模块，仍能按 `roles/users/services/writable` 判定）。
- API（任意登录用户，逐共享判定）：
  | 方法 | 路径 | 说明 |
  |---|---|---|
  | GET | `/api/files?share=&path=` | 列目录（目录在前，含 size/mtime；返回 `writable`） |
  | GET | `/api/files/download?share=&path=` | 下载（带 Range/206，`Content-Disposition`） |
  | PUT | `/api/files/upload?share=&path=` | 上传：请求头阶段接管请求体流式写临时文件，完成后原子改名 |
  | POST | `/api/files/mkdir?share=&path=` | 新建目录 |
  | POST | `/api/files/rename?share=&path=` | 重命名（body `newName`） |
  | DELETE | `/api/files?share=&path=` | 删除（目录递归；禁止删共享根） |
- 安全：相对路径 `weakly_canonical` 归一化并校验仍在共享根内（越界 403）；共享不存在/无权 404；
  只读共享的写操作 403。上传前按 `Content-Length` 做用户私人空间配额预检（不足 507，请求体不接收）；
  上传中断（客户端断开）自动删除临时文件。所有写操作记审计（files.upload/mkdir/rename/delete）。
- 前端「文件」页：共享选择、面包屑、上一级、新建目录、多文件上传、下载/重命名/删除。

### Web 媒体页交互（搜索 / 排序 / 通知）

- **工具栏（文件页同款布局）**：第一行 = 位置下拉（全部 / 相册 / 收藏 / 各本地文件夹图库，
  「共享相册」更名为「相册」）+ 上传、创建文件夹（在选中的本地文件夹图库内建目录）、
  重复文件；第二行 = 左侧当前位置文本，右侧搜索（内嵌图标）、分组、排序、
  网格/列表切换、刷新、人物管理（按人物分组时）、多选、标签。相册列表与内容
  均支持网格/列表两种视图，切换只改展示并复用已加载数据。
- **时间轴**：改为普通布局（不再 sticky），滚动相册列表时不会悬浮遮挡封面；
  「跳转」下拉仍按月份滚动定位。
- **搜索**：工具栏新增文件名搜索框，走已有的 `q` 前缀匹配（`name_lc` 索引，不区分大小写），
  输入 300ms 防抖后自动查询；搜索时暂时忽略当前相册分组，清空搜索后回到相册列表。
  无结果时提示「按文件名前缀匹配」，避免用户误以为是全文搜索。
- **排序**：新增 `order` 下拉（最新/最早/名称/大小），与 `q`、图库、收藏、标签过滤可叠加。
- **收藏与标签（统一收藏）**：点击星标/「收藏」先弹出标签选择对话框（勾选已有标签 +
  新建标签，不选 = 归入「默认」，可多标签），确定后 `POST /api/media/favorite`（带 `tags`）；
  已收藏的星标再点一次直接取消收藏（无需对话框）。收藏在卡片/列表上就地更新，
  不触发整页重绘；灯箱内的标签编辑已移除（标签编辑统一走收藏对话框）。
- **收藏视图**：位置下拉选「收藏」渲染 kind=media 的统一收藏列表
  （`GET /api/media/favorites?tag=`），支持标签筛选（全部 / 默认 / 各标签）、
  网格/列表切换与取消收藏；只显示媒体收藏，文件收藏在文件页的收藏夹里显示。
- **统一通知**：`toast()` 取代全部 67 处原生 `alert()`（失败文案自动红色并延长展示，
  长文本可滚动、可手动关闭）；`modalConfirm()`/`modalPrompt()` 取代原生 `confirm()`/`prompt()`
  （支持 Enter/Esc、危险操作红色按钮）。原生对话框会阻塞页面且无法在移动端主线程外关闭。
- 顺带修复：相册列表视图此前只绑定「立即扫描」，上传/重复文件/图库管理等按钮点了没反应；
  现统一由 `bindMediaActions()` 在列表与内容两种视图绑定。
- 自动化：`scripts/frontend_interact.js` 覆盖搜索参数、排序切换、空状态、收藏就地更新、
  通知/确认框行为（当前 239 项）。

### Web 移动端与上传体验

- **响应式（≤720px）**：导航改为单行横向滑动（隐藏滚动条），头部状态换行；
  卡片边距收窄、表格改为块级横向滚动（`white-space: nowrap`），宽表不撑破页面；
  弹窗统一 `94vw`、操作按钮换行；相册/影视网格缩小最小列宽；toast 左右贴边。
- **上传进度与取消**：媒体收件箱与文件管理器共用 `uploadFilesWithProgress()`，
  改用 `XMLHttpRequest`（fetch 无法读取上传进度）逐文件顺序上传，显示总字节进度、
  当前文件百分比与「取消」；取消会 `abort()` 当前请求，已成功的文件保留；
  失败只提示该文件并继续后续文件。Bearer 令牌、401 回登录页、服务端 `{error}`
  解析与 `api()` 保持一致。
- **灯箱手势**：移动端左滑下一张、右滑上一张、下滑关闭；滑动距离/方向/时长
  （>800ms 不触发）由纯函数 `lightboxSwipeAction()` 判定，便于单测；视频/音频控件上的
  触摸不拦截，`touch-action: pan-y pinch-zoom` 保留纵向滚动与双指缩放。
- 自动化：`scripts/frontend_interact.js` 覆盖上传进度/失败/取消与手势判定（当前 239 项）。

### Web 媒体多选与批量操作

- **多选模式**：相册内容/搜索结果工具栏的「多选」按钮进入选择态，卡片左上角显示勾选
  标记，点击切换；Shift 点击按锚点范围选择/取消；「全选已加载」只作用于当前已分页
  加载的条目（避免未加载的大相册一次性全选）。
- **吸顶操作条**：显示已选数量，提供收藏（先选标签，对话框同单卡）、取消收藏；批量走
  `POST /api/media/batch`（一次请求，≤500 项，favorite 时 `tags` 作用于全部选中项），
  后端逐项校验图库权限并返回 `{updated, failed[]}`；前端只对成功项就地更新星标，
  失败项提示数量，不再逐项发请求。原「追加标签/清空标签」按钮已移除
  （标签统一在收藏时选择）。
- **状态一致性**：切换相册/搜索/排序/图库时清空选择；在「收藏」视图批量取消收藏后
  重新查询，避免卡片仍显示但已不满足筛选条件；取消收藏导致卡片移除时
  同步从选择集合删除。
- 自动化：`scripts/frontend_interact.js` 覆盖多选切换、Shift 范围、批量请求体、
  成功/部分失败就地更新（239 项）；e2e 覆盖批量收藏/追加标签/清空/取消、不存在路径
  与非法参数。

### Web 媒体时间轴跳转

- **索引口径**：仅「按月 / 按日」分组生成时间轴。`timelineYears()` 从相册键
  （`YYYY-MM` / `YYYY-MM-DD`）提取月份，按年归组；同一月的多个按日相册把 `count`
  累加，因此按日视图里也能看到整月数量。非日期键（地点/类型/人物等）直接忽略。
- **展示与交互**：相册列表顶部显示吸顶时间轴条，`<optgroup>` 按年分组、选项为月份与
  条目数；不足 3 个月时不显示，避免小相册库出现无用控件。选择月份后平滑滚动到该月
  第一张相册卡片，并用 `scroll-margin-top` 避开吸顶条、短暂高亮目标卡片。
- 自动化：`scripts/frontend_interact.js` 覆盖跨年月聚合、按日计数累加、排序、
  非日期分组与月份过少隐藏（当前 239 项）。

### Web 灯箱相邻预加载

- `lightboxNeighborUrls()` 只返回前后各一张 `kind=image` 的原图地址，切换灯箱后用
  `new Image()` 异步预取（`decoding=async`）；视频不预取整文件，避免在 NAS 上提前
  拉取大文件，首尾项与相邻视频自动跳过。Node 交互测试无 `Image` 时直接跳过预取。
- 自动化：交互测试覆盖中间/首项/末项与视频邻居（当前 239 项）。

### Web 拖拽上传

- 媒体页/文件页把文件拖到内容面板即上传：媒体页进入 `[Media] inboxDir` 收件箱，
  文件页进入当前共享的当前目录；复用 `uploadFilesWithProgress()`，进度、取消、401
  与错误提示与其他入口一致，不新增上传通道。
- 拖入时面板显示虚线框与固定提示；`dragover` 阻止浏览器直接打开文件，其他页签
  不接受文件。4 秒后刷新相册/文件列表前会检查页签，用户已切走时不再强制跳回。
- 自动化：交互测试覆盖事件绑定、drop 默认行为与页签路由（当前 239 项）。

### Web 外壳布局（固定侧栏 + 页内滚动）

- **桌面端**：`.app-shell` 固定 `100dvh` 且 `overflow:hidden`，`body` 不再滚动；
  顶栏常驻且 `flex:none`（固定 `--topbar-h`，不随页面内容多少被压缩），
  `#panel` 是唯一的页面滚动容器（自带滚动条并稳定预留宽度）。
  因此侧栏不会随页面内容上下移动，顶栏高度在所有页面一致。
- **侧栏收起**：不是整条隐藏，而是变成 `64px` 图标栏；品牌标记、每个页签图标、
  退出图标仍可见，文字/分组标题隐藏，图标用 `title` 做悬浮提示。
  `.side-nav` 自身 `overflow-y:auto`，导航过长时只在侧栏内部滚动。
- **聚合/设置分栏页**：`#panel.has-split` 改为填充剩余高度，内部
  `.mounts-main` / `.settings-page` 各自滚动。
- **移动端**（≤900px）：保持 `body` 滚动与抽屉式侧栏，收起=完全移出屏幕。

### Web URL 状态与滚动位置记忆

- **可分享的地址**：页签写入 `#<tab>`；相册页附带 `by/album/q/order/lib/fav/tag`，
  文件页附带 `share/path`。页签切换用 `pushState` 留一条历史记录（可前进/后退），
  筛选/路径变化用 `replaceState` 同步（不产生大量历史）；两者都不会触发
  `hashchange` 循环，手输地址与书签则由 `hashchange` 反向解析并重载。
- **解析与校验**：`parseHash()` 只接受白名单页签；`applyHash()` 对非法的分组/排序值
  回退到默认（按月/最新），未知页签不改当前视图。媒体/文件页缺省参数会重置为该页
  默认视图；登录后 `showMain()` 会重新应用当前 hash，登录页改地址也能生效。
- **滚动记忆**：`loadTab()` 在离开前把页面滚动容器的 `scrollTop` 存进
  `state.scrollPos[tab]`，渲染完成后仅在页签切换时恢复；相册进入内容、文件页进入
  目录/上级/切换共享时回到顶部。
- 自动化：交互测试覆盖 hash 往返/编码/非法值回退与滚动位置取整/归零（当前 239 项）。

### Web 全局快捷键

- `Alt+1…9` 切换前 9 个页签（磁盘 … 用户；非管理员访问用户页会提示），
  `Alt+T` 深浅主题，`/` 聚焦相册/影视/音乐的搜索框，`?` 打开快捷键帮助。
  macOS 的 Alt+数字会生成特殊字符，额外按 `event.code` 的 `Digit1..9` 兜底。
- 输入框/下拉聚焦时忽略 `/` 与 `?`；弹窗/灯箱打开时除主题切换外不响应快捷键，
  避免在遮挡层后面切页或聚焦。页签快捷键与点击共用 `goTab()`，同样走 `pushState`。
- 帮助弹窗复用 `.modal` 样式（`<kbd>` 键帽），`Esc`/「知道了」/点遮罩关闭，并计入
  `openModalCount`，灯箱的 Esc 不会穿透。
- 自动化：交互测试覆盖按键映射、输入态忽略、搜索框映射与未登录保护（当前 239 项）。

### Web 骨架屏

- `loadTab()` 在接口返回前按目标页结构渲染骨架：相册/影视/音乐/共享为卡片网格，
  文件页为表格行，管理页为标题+统计块+表格；影视/音乐库内部异步加载也复用同一套。
- `role="status"` + `aria-label="加载中"` 提供读屏语义；shimmer 在
  `prefers-reduced-motion: reduce` 下关闭。颜色走 `--bg-soft/--line`，深色主题自动适配。
- 骨架只在首屏/切页出现；搜索、排序、翻页等轻量刷新仍保留旧内容，避免闪烁。
- 自动化：交互测试覆盖卡片/表格/管理页骨架与加载语义（当前 239 项）。

### Web 安全响应头与 CSP

- 所有 HTTP 应答统一带 `X-Content-Type-Options: nosniff`、`X-Frame-Options: DENY`、
  `Referrer-Policy: no-referrer`、`Permissions-Policy`（禁用相机/麦克风/定位/支付）、
  `Cross-Origin-Resource-Policy: same-origin` 与 CSP：
  `default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline';
  img-src 'self' data: blob:; media-src 'self' blob:; connect-src 'self' ws: wss:;
  object-src 'none'; base-uri 'self'; form-action 'self'; frame-ancestors 'none'`。
- 主题首屏脚本移到 `www/theme-init.js`（同步加载，仍在样式表之前），管理页无内联
  `<script>`/内联事件，因此脚本可只允许同源；动态 `style` 属性与分享页 `<style>`
  仍需 `style-src 'unsafe-inline'`。
- `SendJson/SendBinary/SendHtml` 与流式响应（文件 Range、转码、字幕、ZIP、301）
  都显式追加安全头；`SetSecurityHeaders()` 在请求入口兜底（覆盖 `/metrics` 与 HTTP/2）。
- 自动化：`scripts/check_csp.py` 静态检查内联脚本/事件与头定义；e2e 校验首页/JSON
  的 nosniff/DENY/Referrer/CSP（当前 455 项）。

### Web 深色主题

- **首屏无闪白**：`index.html` 在 `<link rel="stylesheet">` 之前同步加载
  `/theme-init.js`，读取 `localStorage.linas_theme`；没有记录时默认「纸感」，
  把 `data-theme` 写到 `<html>` 上。app.js 只负责同步按钮图标，
  避免脚本加载前先渲染一帧浅色（外部脚本也更符合 `script-src 'self'`）。
- **账号级偏好**：主题、强调色与聚合页左侧分组顺序存
  `user_prefs(user_name,skey,value)`，登录后由 `GET /api/profile/preferences`
  对齐并以服务端为准（服务端无记录时把本机值上传）；修改时先写 `localStorage`
  立即生效，再防抖 `PUT` 回数据库。
- **变量化配色**：新增 `--bg-soft/--accent-action/--danger/--good/--warn/--ai/--shadow`
  等变量，卡片、输入框、表格、弹窗、toast、趋势卡片、状态色全部走变量；深色主题在
  `html[data-theme="dark"]` 覆盖，并用 `color-scheme: dark` 让滚动条与原生控件跟随。
  按钮底色单独用 `--accent-action`（保证白字对比度），文字/描边用更亮的 `--accent`。
- **局部适配**：缩略图星标在深色下改半透明黑底；SVG 趋势图网格/刻度改用
  `.chart-grid`/`.chart-label` 类；灯箱、日志区保持原有深色，不随主题反转。
  顺带补充 `:focus-visible` 键盘焦点描边。
- **切换与持久化**：头部主题按钮打开「主题与配色」弹窗（4 套主题 + 强调色 + 自定义）；
  修改先写 `localStorage` 立即生效，再防抖同步到账号偏好（`user_prefs`）；
  同时更新 `<meta name="theme-color">`（移动端地址栏），`persist=false` 用于恢复，不重复写。
- 自动化：`scripts/frontend_interact.js` 覆盖应用/切换/持久化与 `persist=false`
  （当前 239 项）。

### WebDAV 大文件流式上传

- uvnetplus 提供 `CHttpServer::OnRequestHeaders` + `CHttpMsg::bodySink`（请求体逐块交付），
  WebDAV 侧经 `IDavHandler::BeginPut/WritePut/EndPut` 边收边写：`BeginPut` 先按
  `Content-Length` 做用户私人空间配额预检（不足 → **507**，请求体不被接收），随后分块落盘，
  `EndPut` 收尾（失败时删除半成品）。**chunked（无 Content-Length）同样流式**：
  块长度行/块扩展/尾部头均由 HTTP 层状态机解析，数据块直接交付 `bodySink`；
  `BeginPut` 收到长度 0（未知）时只检查「是否还有余量」。上限 64MB 的整体缓冲路径
  仅用于非 PUT 的普通请求。
- `[Web] keepAliveSec` 与 `[Share] webdavKeepAliveSec`（默认 0 = 不回收）：HTTP 层默认
  20 秒的空闲回收会在长传输中切断连接，故默认关闭（长上传/下载可自行配置）。
- 实测：1GiB WebDAV PUT 成功（Content-Length 与 chunked 两种，RSS 8.5MB→11.9MB，内容一致）；
  600MiB、2MiB/20MiB「头部与请求体同一次发出」均 201；chunked 边界用例（1 字节块、
  块扩展+尾部头、逐字节发送、空体）全部 201；chunked 超配额 → 507 且无残留；
  API 侧 70MB 缓冲式 POST 仍 413。

### 需重启项的优雅重启

`POST /api/settings/restart`（仅管理员）body `{"target":"share"|"web"|"all"}`：

- **share**：通过**控制套接字**主动通知独立的 `linas-share`（`<config>.share.sock`，
  0600，按行 JSON：`{"op":"reload"}` / `{"op":"status"}`），不再使用 `.restart`
  标记文件轮询。独立进程收到后执行 `CShareManager::RestartServices()`——关闭并重建
  FTP/WebDAV/SFTP/SMB 监听、重读 `[Share]` 配置与共享定义（端口/加密/签名等随之生效），
  并把**生效端口**随应答返回；web 等待应答（3 秒超时），失败返回 503 并说明原因。
  重启后仍把生效端口写入 `<config>.share-state`，供 `/api/settings` 的
  `restartRequired.shareLive` 跨进程读取。正在进行中的传输会中断。
  * 本进程非嵌入式（即进程本身就是 `linas-share`）时直接在本进程重启；
  * `linas-web` 内嵌 share 时先重载内嵌视图，再通知独立进程。
- **web**：应答写完后 0.4 秒重启 HTTP 监听（重读 `[Web] host/port`），并用
  `Listening()` 校验（最多 10 次 × 300ms 重建）以覆盖「同端口快速重建」；
  WebSocket 客户端会断开，页面需重连。
- **all**：两者都执行。
- **app**：等待 0.5 秒后优雅退出进程，由 systemd（`Restart=always`）拉起；
  远程桌面实际监听 6 个端口（API、UDP/TCP 信令、信令−1 NAT 测试、中继、信令+2 WS 信令、
  中继+2 WS 中继），后三个由基础端口派生，改基础端口后同样需要重启本进程；
  BT/数据库/SMTP 等只能在进程启动时绑定的端口靠它生效。
- 前端「设置 → 服务操作」与「系统」页提供「重启共享服务」「重启 Web 监听」
  「重启 linas-web」按钮；各模块的端口字段旁显示配置端口与当前生效端口。

### 运行时设置（在线修改 + 热应用）

`GET /api/settings`（仅管理员）返回**可在线修改**项与当前值，以及需重启才能生效的项；
`ports` 对象集中给出所有可配置端口（Web、共享、远程桌面、BT、数据库、SMTP）。
`POST /api/settings` 校验后**写回 linas.conf**（保留其余段落与注释，原子替换）并**立即热应用**：

| 字段 | 生效方式 |
|---|---|
| `media.scanDir` / `scanInterval` / `incremental` / `thumbSize` | 媒体模块重读设置并重建扫描定时器；`scanDir` 变化时立即重扫（相册根 = `scanDir`；**外部图库**是登记在案的额外根，见「外部图库」小节） |
| `storage.pollInterval` / `smartInterval` | 存储模块重建容量采集与 SMART 采样定时器 |
| `web.sessionTtl` | 立即用于新签发的令牌 |
| `metadata.provider` / `tmdbAccessToken` / `tmdbApiKey` / `tmdbLanguage` / `autoScrape` | 影视设置页的「⚙ 设置」弹窗；令牌与 Key 二选一，令牌优先 |
| `auth.auditRetentionDays` | 立即生效（保留期调整后立即清理一次） |
| 端口字段（`webPort`/`tlsRedirectPort`、`ftpPort`/`smbPort`/`sftpPort`/`webdavPort`/`wsdPort`/`nbnsPort`/`discoverMetaPort`、`rdeskPort`/`rdeskRelayPort`/`rdeskApiPort`、`btPort`/`btPortMax`、`dbPort`、`smtpPort`） | 只写配置；设置页保存后按组重启（Web / 共享服务 / linas-web）使其生效。端口校验 0-65535（必要项 1-65535），信令≠中继、BT 上限≥起始 |

校验：`scanDir` 必须存在且为目录；周期 0-86400 秒；缩略图 0-4096 px；
会话 60 秒-30 天；端口 0-65535（必要项 1-65535）；
未提供任何可改字段返回 400。每次修改写入审计
（`settings.update`，含被改字段）并记录日志。前端各功能页的「⚙ 设置」按钮
（仅管理员可见）分别打开磁盘/存储/共享/影视/相册/备份/用户/系统设置弹窗；
保存即热应用，并显示需重启项。

### 指标与健康（Prometheus + 健康检查）

- `GET /metrics`：Prometheus 文本格式（`text/plain; version=0.0.4`）。凭据 =
  `[Web] metricsToken`（固定令牌，建议）或管理员会话令牌；未授权返回 401。
  指标：`linas_info`（应用/版本）、`linas_uptime_seconds`、`linas_module_up{name}`、
  `linas_degraded`（0/1）、`linas_media_files`/`linas_media_bytes`、
  `linas_storage_pools`/`linas_storage_volumes`、`linas_disk_total_bytes{mount}`/
  `linas_disk_free_bytes{mount}`、`linas_backup_tasks`/`linas_backup_last_run_timestamp{task}`/
  `linas_backup_last_copied{task}`/`linas_backup_last_error{task}`、
  `linas_http_requests_total{method,path,status}`（路径归一化到已知端点，其余归并
  `/api/other`，避免基数爆炸；抓取本身不计入）。
- `GET /api/health`（公开）：`status` = `ok` / `degraded`，`issues[]` 列出原因——
  任一磁盘可用 <10%、SMART FAILED、启用的备份任务上次失败、数据库 quick_check 失败
  即视为 degraded；`warnings[]` 放可修复项（目前仅缩略图缺失，不降级）；`db` 给
  完整性/缩略图检查缓存。另含 app/version/uptime/modules/media。
  前端「系统」页显示该状态、原因与警告。
- 修复：未匹配的 `/api/*` 此前返回空 200，现统一 404（`response.statusCode` 也在
  写头时同步，便于指标/日志观测）。

### 数据库维护与诊断（SQLite）

- 每日维护（首次延迟 5 分钟、之后每 24 小时；`uv` 定时器在事件循环内执行）：
  `PRAGMA optimize` + `PRAGMA quick_check` + 缩略图缺失统计；结果缓存到
  `m_dbHealth`，`/api/health` 只读缓存，不在每次健康轮询里跑检查。
- `GET /api/system/db`（管理员）：文件/WAL/SHM 大小、页/空闲页、journal 模式、
  缓存的 quick_check 结果与缩略图缺失统计。
- `POST /api/system/db/maintain`（管理员）`{action}`：
  - `check`：`PRAGMA quick_check` + 缩略图存在性扫描，刷新健康缓存；
  - `optimize`：`PRAGMA optimize`（附被动 WAL checkpoint）；
  - `vacuum`：`VACUUM` 回收空闲页（会短暂独占数据库；失败返回 400 与原因）。
  非 SQLite 后端仅 `check` 可用，`optimize`/`vacuum` 返回「仅 sqlite 支持」。
- 健康判定：quick_check 失败 → `degraded`（复用既有的降级通知边沿）；
  缩略图缺失只进 `warnings[]`，不降级。
- 前端「系统」页「数据库维护」卡片显示概要 + 三个按钮：VACUUM 前异步确认，
  执行期间按钮置灰；完成后重渲染并 toast 结果。
- 覆盖：单测 `Media_DatabaseMaintenance`；e2e 校验诊断读取、check/optimize/vacuum、
  未登录 401。

### 系统状态 / 日志 / 共享现状（管理视图）

用于「系统」与「共享」两个页签（均为管理员接口）：

- `GET /api/system`：程序名/版本/运行时长/监听地址、**本进程已加载的模块**，
  以及配置摘要（数据库后端与库名、日志文件、媒体扫描目录/周期/缩略图尺寸、
  共享服务端口与开关（FTP/WebDAV/SFTP/SMB、`smbEncrypt`/`smbOplocks`/`smbLeases`/
  `smbCompress`/`smbIpc`/`smbDomain`、局域网发现与 WSD/NBNS 端口）、Web 静态目录与会话 TTL）
  与运行时概览（媒体条目数、磁盘数）。
- `GET /api/logs?lines=N`（N ≤ 500）：从**滚动日志文件尾部**回看最多 256 KiB 取最后 N 行；
  日志文件由日志配置（`appender.<name>.fileName`）在 `CApplication::Init` 时解析
  （`CApplication::LogFilePath()`），避免把日志配置读进业务配置。
- `GET /api/shares`：**以配置文件为准**列出共享（本进程未必加载 share 模块）：
  名称/路径/是否存在/读写/角色白名单/用户白名单/`services` 白名单/SMB 共享级加密，
  并按 L3 口径给出逐服务可见性派生（`visible.{ftp,webdav,smb,sftp}`）。

### 数据模型

当前表（按模块归属，schema 版本由 `schema_version` 表按模块管理）：

| 模块 | 表 |
|---|---|
| metadata | `media`（含 `thumb`/`duration_ms`/`lib_id`/`path_hash`）、`favorites`、`favorite_tags`（统一收藏，按用户）、`media_libs`、`media_lib_users`、`ai_models`、`media_ai`、`people`、`media_people`、`metric_samples` |
| auth | `users`（含 `ntHash`/`totpSecret`/`totpEnabled`/`recoveryCodes`）、`sessions`、`api_tokens`、`user_prefs`、`audit_log` |
| storage | 无（池/卷/配额已移除；旧库残留的空表可手工清理） |
| backup | `backup_tasks`、`backup_history` |
| video | `video_items`、`video_progress`（影视）；`audio_items`、`audio_progress`（音乐，独立表） |
| webapi | `share_links` |
| core | `schema_version` |

口令哈希列存 `pbkdf2-sha1$<次数>$<hex>`（存量单轮 SHA1 在登录时透明升级）；
收藏与标签按用户隔离（`user_name` 入主键）。

## 6. 进程划分（apps）

**发布形态只有 3 个可执行程序**：两个常驻业务进程（普通用户）+ 一个特权助手（root）。
其余 `linas-media` / `linas-storage` / `linas-rdesk` 只是单功能调试形态，
默认**不构建、不安装**（`-DLINAS_BUILD_DEV_APPS=ON` 才构建）。

| 程序 | 运行用户 | 注册模块 | 用途 |
|---|---|---|---|
| `linas-web` | 普通用户（如 `linas`） | storage + fs + sync + auth + media + video + backup + share(embedded) + mount + download + rdesk + priv + webapi | Web 管理服务（网盘/相册/影视/音乐/备份/远程桌面/管理面），WebDAV 内嵌 `/dav` |
| `linas-share` | 普通用户（如 `linas`，**系统级 unit**） | auth + share | FTP/SFTP/WebDAV/SMB2/局域网发现；仅授予 `CAP_NET_BIND_SERVICE` 绑定 21/22/137/445 |
| `linas-privd` | **root**（极小） | 无（不加载业务模块） | 特权动作代理：mount/umount/mkfs/mdadm/SMART/hdparm/LED |
| `linas-media` 等 | — | 单模块 | 仅调试构建（`LINAS_BUILD_DEV_APPS=ON`） |

每个程序是约 20 行的 `main.cpp`：解析参数、创建 `CApplication`、
`AddModulesFromConfig("<默认模块列表>")`、`Run()`（`linas-privd` 是独立最小
进程，只创建事件循环 + unix socket，不读配置、不碰数据库）。

### 进程与权限模型

**为什么不用 fork / master-worker**：`systemd` 已经是 supervisor，提供重启、
限权、日志、资源限制；fork 模型需要自研 listen fd 继承、SQLite 跨 fork 重开、
日志句柄重开、信号与优雅重载、worker 崩溃退避，收益为零。因此三个程序都是
**独立 systemd unit**，各自单进程、单事件循环。

**权限边界**（最小特权）：

- `linas-web`、`linas-share` 永远不以 root 运行；文件读写以服务账号身份进行。
- 只有 `linas-privd` 以 root 运行，且**只做**：
  `mount / umount / mkfs / mdadm / smart / sleep(hdparm -y) / led`。
  媒体扫描、转码、备份、路径解析、FTP/SMB 协议处理等**绝不放进 root 进程**。
- 低端口（445/21/137）用 systemd `AmbientCapabilities=CAP_NET_BIND_SERVICE`
  或 socket activation，不需要 root。注意：`systemd --user` **不能**授予该能力，
  因此 `linas-share` 需要系统级 unit（仍以普通账号运行）；若本机 Samba 占用
  445/139/137，需先停用 `smbd/nmbd`。

**SMB 与标准端口**：SMB2 与 FTP/SFTP/WebDAV/发现一起留在 `linas-share`，
但该服务必须以**系统级 unit** 运行（`User=linas` + `AmbientCapabilities=CAP_NET_BIND_SERVICE`），
否则无法绑定 445/21/22/137。进程身份仍是普通账号，文件天然属于服务账号。
Samba 账号通过一次性迁移 `linas-share --import-samba-users`（root 执行）把
`pdbedit -L -w` 的 NT 哈希写入 Linas 用户表，之后不再依赖运行中的 Samba；
未知用户可按 `[Smb] guest=true` 映射为访客，共享再用 `guestOk/guestWrite` 控制。

**配置只有一个写入者**：配置文件属主为服务账号，**只有 `linas-web` 写**
（`CConfigWriter::SetValues`）。`linas-share` 只读 + 轮询/通知热重载；
`linas-privd` 无状态，不读配置、不写配置、不碰数据库。web → share 的重载通知
走非特权通道（unix socket 或 SIGHUP），不经过 root 进程。

**`linas-privd` 接口**（详见 `doc/privd.md`）：

- 监听 `/run/linas/priv.sock`（`0660 root:linas`），不监听任何 TCP 端口；
- `SO_PEERCRED` 校验对端 uid/gid，只接受服务账号与 root；
- 协议为按行分隔的 JSON：`{"id","op","...参数"}` → `{"id","ok","data"|"error"}`；
- 只接受**固定动词 + 类型化参数**，不接受 shell 字符串；设备路径按
  `/sys/block` 白名单校验（拒绝软链/`..`），挂载点拒绝系统关键目录；
- 磁盘操作串行执行（`uv_queue_work`，同一时刻一个任务），不阻塞事件循环；
- 审计由 `linas-web` 写，助手只返回结构化结果。

**迁移阶段**（每步可独立上线/回滚）：

- **P0**：安装列表收敛为 `linas-web` + `linas-share`（调试程序改可选构建）；
- **P1**：`linas-privd` + 存储特权操作（mount/umount/SMART）走 RPC；
- **P2（已完成）**：共享重载改为 web 主动通知（控制套接字），去掉 `.restart` 文件轮询；
- **P3（可选）**：低端口 socket activation、SMB 每连接线程化。

**模块自注册**：模块用 `LINAS_REGISTER_MODULE("name", CType)` 在静态初始化时
注册工厂；`AddModulesFromConfig` 读取 `[Core] modules`（逗号分隔）创建模块，
缺省时使用程序内置的默认列表。由于注册发生在静态库的静态初始化阶段，程序需
整档链接模块库（`apps/CMakeLists.txt` 已用 `--whole-archive` 处理）。
这样既能让每个功能独立部署，也能用一个进程按配置组合多个功能。

**健康检查**：`/api/health` 返回应用名、版本、运行时长、当前启用的模块列表与
媒体数量。**前端页签**（11 个）：磁盘 / 共享 / 存储 / 影视 / 音乐 / 相册 / 文件 /
备份 / 用户 / 系统 / 审计（共享为现状视图，系统为服务状态 + 日志尾部；
「用户」页仅管理员可见）。

## 7. 构建与依赖

- 顶层 `CMakeLists.txt` 设置 C++20、输出目录、编译选项，`include(LinasDeps)` 后
  构建 `src/` 与 `apps/`。
- `cmake/LinasDeps.cmake` 从前缀查找全部依赖，生成两个 INTERFACE 目标：
  - `linas_platform`：公共头文件目录 + 常用库（UV/日志/网络/工具/加密/序列化/TLS）。
  - `linas_database`：`ludb` + sqlite 后端（后端需整档链接 `--whole-archive`）。
- 说明：`libuvnetplus.a` 以 `USE_TLS=ON` 编译，消费方必须一致定义 `USE_TLS`；
  其内部开启了 redis/amqp/sip，因此还需链接 hiredis/rabbitmq/osip。
- 体积：静态链接的 ffmpeg 使可执行文件偏大；发布版默认剥离符号表
  （`-s`，约 130MB → 27MB），并可用 `-DLINAS_WITH_THUMBNAILS=OFF` 完全去掉
  ffmpeg（约 5.4MB）。同时启用 `-ffunction-sections/-fdata-sections` 与
  `--gc-sections` 回收未用代码。

```bash
cmake -S Linas -B build/Linas -DCMAKE_INSTALL_PREFIX=$HOME/install \
      -DCMAKE_BUILD_TYPE=Release
cmake --build build/Linas      # 不加 -j

# 需要单功能调试程序时再加：-DLINAS_BUILD_DEV_APPS=ON
```

## 8. 代码风格规范

- **语言**：C++20，禁止编译期扩展（`CXX_EXTENSIONS OFF`）。
- **头文件**：`#pragma once`，头文件与源文件同目录、同名。
- **命名空间**：统一 `linas`。
- **命名**：类 `CXxx`、接口 `IXxx`、成员变量 `m_camelCase`、常量 `kXxx`、
  方法 `PascalCase()`、局部变量 `camelCase`。
- **头文件包含顺序**：自身头 → 本项目头 → 第三方头 → 标准库。
- **注释**：中文，说明“为什么/约定”，不复述代码。
- **错误处理**：`Init()` 返回 `bool` 表示成败；日志使用 `LINAS_*` 宏。

## 9. 配置

`conf/linas.conf`（INI，`key=value`，等号两侧无空格）按模块分 section：
`[Core]`、`[Database]`、`[Media]`、`[Video]`、`[Audio]`、`[Metadata]`、`[Files]`、
`[Storage]`、`[Priv]`、`[Share]`、`[Share.<name>]`（每个共享一段）、`[Web]`、`[Auth]`、
`[Backup]`、`[Notify]`。
`conf/uvlogplus.properties` 为日志配置（控制台 + 滚动文件）。

## 9·五、数据库后端与工程化

- **MySQL/MariaDB 后端可用（本机真机验收）**：
  * 之前的 MySQL 支持是「声称支持、实则不可用」：`Escape()` 只倍写单引号（MySQL 默认
    把 `\` 当转义符）→ 连接建立时统一 `SET SESSION sql_mode=...NO_BACKSLASH_ESCAPES`；
    `CREATE INDEX IF NOT EXISTS` 在 MySQL 8 不被支持 → 索引被静默跳过（全部缺失 →
    查询退化为全表扫描）→ 改为方言化的 `EnsureIndex()`（先查存在性再建）；
    `COLLATE NOCASE` 是 sqlite 语法 → 改为方言化的 `CaseInsensitiveOrder()`。
  * 验收：本机 MariaDB 10.6 上跑通建表（22 张表）、索引、媒体扫描/相册分组、收藏与标签
    （含中文）、备份任务、分享链接、票据、存储与审计等全部接口。
  * 注意：MariaDB 的 `'user'@'%'` **不匹配** 解析为 localhost 的连接，需另建
    `'user'@'localhost'` 账号。
- **webapi 按域拆分**：`src/webapi/api_server.cpp` 原为 6360 行单文件，拆成
  `api_server.cpp`（核心：生命周期/鉴权/路由分派）+ `api_server_media.cpp`
  （相册/AI/去重/转封装）+ `api_server_video.cpp`（影视/音乐/字幕）
  + `api_server_files.cpp`（文件管理器/回收站/分享链接/公开页）
  + `api_server_admin.cpp`（用户/会话/Token/2FA/设置/审计/系统/存储/备份），
  共用助手抽到 `api_server_util.h`（全部 inline）。
  拆分是纯结构改动：函数集合与行为不变，由 455 项 e2e 与前端冒烟守住。
- **前端冒烟（`scripts/frontend_smoke.js`）**：在 Node 里用最小 DOM/网络桩加载
  `www/app.js` 并逐页渲染（磁盘/存储/相册/影视/音乐/文件/回收站/共享/系统/审计/
  备份/用户），任何未声明变量或渲染期异常都会让 CI 失败。
  这道门禁能抓住历史上出现过的问题：`renderStorage` 用了 `renderMedia` 里声明的 `raid`、
  `renderTrash` 用了 `renderFiles` 里声明的 `rootInfo` —— 严格模式下直接 ReferenceError，
  整页崩且没有任何自动化能发现。
- **CI 硬门禁**：端到端/通知用例所需的可执行文件缺失时**直接判失败**（此前是静默跳过
  却仍打印「全部通过」）。
- **缩略图原子写**：先写 `*.tmp` 再 `rename`，崩溃不会留下半截 PNG 被当成有效缩略图。
- **索引补齐**：`media(path_hash)`（每次原图鉴权都要按 path_hash 查）此前无索引。

### 管理面 HTTPS（P0）

- **问题**：管理面此前只有明文 HTTP（`[Web]` 段里虽有 `tls`/`tlsCert`/`tlsKey` 键，
  但 webapi 从未读取它们）——管理员口令与长期令牌在网络上明文传输。
- **实现**：`[Web] tls=true` + `tlsCert`/`tlsKey`（可选 `tlsCa`）→ 监听即启用 TLS
  （uvnetplus 的 HTTP 服务端 `UseTls/SetCrtFile/SetKeyFile`）；缺证书时**退回 HTTP 并
  记错误日志**（不静默失败也不拒绝启动）。另提供 `tlsRedirectPort`：额外的纯 HTTP 端口，
  把 `http://` 请求 **301** 跳到 `https://`（Host 头取客户端主机名，端口用配置端口）。
- **配套**：分享链接的口令 Cookie 在 TLS 下自动加 `Secure`；`/api/system` 与
  `/api/settings` 增加 `scheme`/`tls`/`tlsRedirectPort`，便于确认是否生效；
  `scripts/gen-cert.sh` 生成自签证书（SAN 自动包含 CN/localhost/127.0.0.1 与
  本机主机名、全部本机 IP，可用额外参数补充 DDNS 域名等；浏览器不报名称不匹配；
  自签证书仍需客户端导入信任库才会显示「安全」）。
- **验证**：e2e 起第二个实例（自签证书）→ `https://` 请求 200、`http://` 跳转端口 301
  且 Location 指向 https。

### 收尾优化（F 批）

- **在线转码限并发 + 断开即停**：`[Video] maxConcurrentTranscores`（默认 2）限制同时
  转码数（超出 503）——此前任意登录用户可无限开流，每个流占满所有核（`thread_count=0`）；
  连接断开时 `OnClose` 现在会**同时停掉定时器**（此前定时器继续访问已销毁的 response
  对象 → use-after-free）。
- **收件箱归档移出事件循环**：探测与移动是阻塞 IO（跨盘复制、文件头解析），现在放到
  `uv_queue_work` 工作线程，事件循环只负责入库与缩略图（`m_inboxBusy` 防重入）。
- **工作线程池可配**：`[Core] threadPoolSize`（默认 8）→ `UV_THREADPOOL_SIZE`
  （libuv 默认只有 4 个线程，扫描/缩略图/海报/备份/转封装共用）。
- **修 ColumnExists 的列位错配**：sqlite 的 `PRAGMA table_info` 把**列名放在第 2 列**
  （第 1 列是 cid），而调用方按"第 1 列是列名"读取 → 越界访问（本次实测导致
  linas-share 段错误）。方言层改为 `SELECT name FROM pragma_table_info(...) WHERE name=...`
  （与 MySQL 的 information_schema 布局一致），所有加列判断统一走 `ColumnExists()`。

## 10. 已知问题

- **uvnetplus FTP 命令表越界（已修复）**：`ftp_common.cpp` 中 `szFtpCmd`
  数组少一项（缺 `"CONN"`），而 `FTP_CMD_COUNT` 为 37，导致收到未知命令时
  越界读取并崩溃。本次已在 `uvnetplus` 源码补齐 `"CONN"` 并重新安装。
- **未知 FTP 命令沿用上一条命令（已修复）**：`ParseCommand` 未识别命令时不
  重置 `cmd`，会沿用上一条命令（如把 `EPSV` 当作 `PWD` 响应）。已在
  `uvnetplus` 中未识别时置为 `CONN`。
- **FTPS 数据通道丢数据（已修复）**：TLS 引擎的 `ProcessRecv` 在同一个读取循环中
  先解出应用数据、随后读到 `PEER_CLOSE_NOTIFY` 时直接 `return false`，丢弃了已解密的
  数据（对端把数据与 close_notify 合并在同一段发送时表现为上传文件 0 字节）。
  已在 uvnetplus 修复：先交付已解密数据，再把 close_notify 按优雅 EOF 处理
  （新增 `CTcpSocketImpl::remoteClose()`，与明文 EOF 路径一致）。FTPS 控制+数据通道
  现已完整可用（小文件与 2MB 文件上传/下载 md5 校验一致）。
- `util::Settings` 在缺键时向控制台打印 `No key/section` 调试信息，属上游行为。

## 11. 路线图与待办（2026-10-26）

> 当前自动化回归：`bash scripts/ci.sh`（uvnetplus 147 用例 + Linas 单测 169 +
> e2e 455 项 + 通知 8 项 + 前端冒烟 12 页 + 前端交互 239 项 + 接口文档 122/122；
> 覆盖率 13618/18967 = 71.8%）。

### 11.1 已完成（摘要）

- **共享协议安全边界**：WebDAV / FTP / SFTP / SMB 统一以共享根为界：
  - WebDAV/FTP 拒绝越界软链，列表隐藏回收站与 `.linas-part-*`；`CShareManager::Resolve`
    统一拒绝 `IsInternalVPath`，因此知道完整路径也无法 GET/RETR/PUT/DELETE 暂存文件；
    FTP `STOR` 写临时文件后原子替换，失败/配额超限不破坏已有目标；
  - FTP 支持 `REST` 断点续传：`RETR` 从偏移读取，`STOR` 先把目标前缀复制到临时文件
    再从偏移写入并原子替换；偏移超界返回 550，失败不留下临时文件；
  - SFTP 用 `OnSftpPathRoot` 把 realpath 校验从 `sftpRoot` 收到所属共享根，跨共享软链
    不可读写/列举；回收站与暂存文件由 `SftpAllowed` 拒绝；
  - SMB 用 `SmbShareInfo::hiddenNames` 隐藏回收站、`hiddenPrefixes` 隐藏
    `.linas-part-*` 暂存文件，`SmbResolvePath` 拒绝共享内任意软链；
  - e2e 已覆盖四协议（SMB/SFTP 依赖 impacket/paramiko，缺失时自动跳过）。
- **刮削可靠性**：TMDB 搜索结果按「标题（含 original_title/name）+ 年份」打分择优
  （阈值 75，目录名包含候选名 85），不再盲取第一条；中文标题不强制带 year；
  单次 List 上限 500 → 队列分页遍历；请求 60 秒看门狗防止回调丢失永久卡住队列；
  刮削客户端加载系统 CA 并处理 TLS 1.3 NewSessionTicket。
- **外部元数据出站代理 v1**：`[Metadata] proxy=auto|direct|env|http://...`，
  默认本机 `127.0.0.1:7890`；uvnetplus 支持 HTTP 绝对 URI、HTTPS CONNECT、Basic
  认证、代理超时与 `auto` 直连回退（显式代理不回退）；已接入 TMDB/Bangumi 搜索、
  详情与海报下载，e2e 用 mock HTTP 代理校验绝对 URI/认证头。SOCKS5 与 `NO_PROXY`
  仍在待办。
- **工程化**：单元测试框架/167 用例、e2e 冒烟（含通知通道）、`scripts/ci.sh`、
  前端冒烟（`scripts/frontend_smoke.js`：在 Node 里加载 app.js 并渲染各页面，
  抓住未声明变量这类只在浏览器暴露的缺陷）、
  pre-push 钩子、GitHub Actions 模板、systemd 与安装脚本、schema 版本、
  首次启动引导、`doc/api.md` 与覆盖校验、SMB e2e（impacket）均已落地。
  覆盖率统计与硬门禁（`scripts/coverage.sh`：合计 ≥55%、单文件 ≥20%，当前 71.8%，
  无 <30% 文件；`--no-gate` 仅报告）、发行包（`scripts/package.sh`）、前端静态一致性
  检查均已落地；GitHub Actions 每周一 03:00 UTC 定时跑覆盖率并归档 HTML 报告。
- **媒体**：扫描/识别/EXIF/时长/缩略图（含 HEIC·AVIF）/8 种相册（月/日/地点/类型/格式/人物/物体/场景）/地点反查/原文件 Range/
  灯箱/标签收藏/重复检测/转封装（含可选压缩）/文件名搜索与排序/多选批量操作/时间轴跳转 均已实现。
- **存储**：磁盘容量/SMART 明细与阈值/RAID 只读状态 已实现；池/卷/配额/自检/休眠已移除。
- **共享**：FTP/FTPS/WebDAV/HTTPS-DAV/SFTP/SMB2（租约/压缩框架/IPC$/发现；WebDAV 已支持
  `Range`（206/416、只读所需区间，大文件不再整读入内存））+
  三维授权 + 在线编辑 + 回收站 + 分享链接 + 并发上限 + 下载限速 + ZIP 打包 +
  FTP `REST` 断点续传 已实现。
- **认证**：角色/令牌/限速（账号+IP）/口令校验（仅非空）/审计与导出/自助改密/会话管理/
  API Token（只读范围）/2FA（TOTP+恢复码）/用户级配额/审计图表（按天趋势 + 高频
  动作/用户）已实现。
- **备份**：多任务/周期/镜像/版本化轮转/增量清单/SHA-1 校验/重试/限速/历史/
  浏览下载恢复/全局带宽/内容校验/完整校验（只读目标复核位翻转）/块级坏块定位/定时校验/通知/
  多目标（异地容灾，逐目标写入与校验）/协作式取消与实时进度/原子写入（临时文件+rename，
  版本化暂存目录）已实现。
- **运维可见性**：/metrics、趋势图、健康检查、审计、通知、告警规则配置化（阈值/静默期）、
  指标长期存储、安全响应头/CSP、数据库维护（每日 `PRAGMA optimize` + `quick_check` +
  缩略图缺失统计、手动 `VACUUM`）已实现。
- **前端体验**：媒体搜索/排序、收藏与标签就地更新、toast 通知、异步确认/输入框、
  移动端响应式、上传进度/取消、灯箱手势与相邻预加载、多选批量操作、深色主题、
  时间轴跳转、拖拽上传、URL 状态与滚动位置记忆、全局快捷键、骨架屏 已落地。

### 11.2 待办（按优先级）

1. **元数据 HTTPS 证书**：uvnetplus 的 TLS 客户端默认只带测试 CA，刮削客户端需显式
   加载系统 CA（`[Metadata] tlsCaFile`，默认 `/etc/ssl/certs/ca-certificates.crt`，
   并自动尝试 `/etc/ssl/cert.pem` 等常见路径），否则 TMDB/Bangumi 会报
   `X509 - Certificate verification failed`。
2. **外部元数据出站代理后续增强**：v1 已落地（见 11.1），待补 SOCKS5、
   代理自身 `https://`、`NO_PROXY`；真实 TMDB/Bangumi 网络验证仍受域名可达性、
   证书链与部署代理环境影响。
3. **FTP/SFTP/SMB 按字节限速**：需 uvnetplus 读写暂停钩子（当前只有下载限速）。
4. **LDAP/AD**：需目录服务环境。
5. **真实浏览器视觉/响应式验收**：当前环境无桌面浏览器。
6. **SMB 真机验收**：impacket 协议级 e2e 已覆盖；Windows/macOS 原生挂载、DFS、
   持久句柄、MultiChannel、压缩算法、3.1.1 GMAC/256 位、srvsvc/lsarpc 降级等
   仍待真机/权威参照，见 `uvnetplus/doc/todo.md` 与 `uvnetplus/doc/smb_design.md` §9。
7. **存储硬件项**：RAID 组装/停止、文件系统创建/格式化、磁盘 LED/定位（需 root 真机）。
8. **AI 人脸/场景识别**：需模型依赖，暂缓；当前由外部 AI 服务经 `/api/ai/*` 回写。

### 11.3 明确不做

- NFS；DLNA/客户端 App/合集/预告片/多版本（Plex 生态项）；后台预转码（只做按需转码）；
  自动刮削默认仅补新片目，仍不预刮削整库（可配置 `autoScrape` 开关）。

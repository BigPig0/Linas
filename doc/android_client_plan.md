# Linas Android 客户端方案（Kotlin / Compose）

> 版本：2026-12-22（P0–P94 代码落地）
> 关联：`linas_client_plan.md`（客户端总体规划，M8 为 Android 评估）、`api.md`（接口参考）
> 代码：`android/`（独立 Gradle 工程，与 `client/`、`src/`、`apps/` 平级）

## 1. 结论

- **不复用 xamlui**：其 Android 后端只是合成骨架；Android 端用 Kotlin + Compose 独立实现。
- **不移植 `client/core` 的 HTTP/WS**：那是阻塞式 POSIX socket 且只有 `http://`；
  Android 端 REST 用 OkHttp，WebSocket 用 OkHttp WS。
- **`client/core` 只在远控模块复用**（NDK 编译 arm64-v8a / x86_64）：rendezvous 信令、中继、
  Message 协议、nanopb/cJSON 都已是平台无关代码（`proto/gen/*.pb.c` 已入库，
  构建时不需要 protoc）。
- 服务端零改动：全部能力都有既有 REST/WS 接口。

## 2. 为什么这样分层

| 层 | 选型 | 理由 |
|---|---|---|
| UI | Jetpack Compose + Material3 | 原生体验；与桌面端 UI 无绑定 |
| 网络 | OkHttp 4.12 | HTTP/2、连接池、范围请求、DownloadManager 兼容 |
| JSON | kotlinx.serialization | 编译期序列化，字段容错（`ignoreUnknownKeys`） |
| 令牌 | Keystore AES-GCM + SharedPreferences | 不引入已废弃的 security-crypto |
| 播放 | Media3 ExoPlayer 1.4.1（已接入） | 原生支持 Range；配合服务端转码兜底 |
| 远控 | NDK + `client/core` + MediaCodec | 协议已实现；VP8 用系统解码器，省一个 libvpx |

## 3. 接口映射（含两套根路径）

| 能力 | 我的网盘/共享根 | 本地文件夹（`mount:<id>`） |
|---|---|---|
| 位置列表 | `GET /api/files/roots`（两种根都在这里返回） | 同左 |
| 列目录 | `GET /api/files?share=&path=` | `GET /api/mounts/list?mount=&path=` |
| 下载 | `GET /api/files/download` | `GET /api/mounts/download` |
| 上传 | `PUT /api/files/upload` | `PUT /api/mounts/upload` |
| 新建目录 | `POST /api/files/mkdir?share=&path=` | `POST /api/mounts/mkdir` `{mount,path}` |
| 重命名 | `POST /api/files/rename?share=&path=` + `{newName}` | `POST /api/mounts/rename` `{mount,path,newName}` |
| 删除 | `DELETE /api/files?share=&path=` | `POST /api/mounts/delete` `{mount,path}` |

`/api/files` **不解析** `mount:` 前缀（服务端只有收藏接口特判），所以客户端必须在
`core-api` 里按根类型分流——这是最容易踩的坑。

其他关键点：

- 登录：`POST /api/login`；两步验证时返回 `{need2fa:true, challenge}`，再走
  `POST /api/login/2fa {challenge,code}`（该接口只返回 token，角色需 `GET /api/profile`）。
- 媒体类 GET（缩略图/海报/播放/转码）两种凭据都行：`Authorization: Bearer` 头，
  或 `POST /api/ticket` 后拼 `?ticket=`（票据只允许 GET）。客户端统一用**请求头**
  （Coil 与 ExoPlayer 共用带令牌拦截器的 OkHttp），因为票据默认只有 1800 秒，
  长片播放或长时间浏览会中途失效。
- WS 通知：`/ws?token=<token>`（浏览器不能给 WS 设头，服务端因此支持 query 令牌）。
  客户端复用带令牌拦截器的 OkHttp（`EventStream`），订阅者消失后 5 秒断开，
  断线 3 秒重连；目前用于下载任务实时刷新（`download.task/done/error`）
  与文件目录刷新（`fs.change`）。
- 离线下载目标位置来自 `GET /api/downloads/roots`（key 是 `@private`/`share:名称`/`mount:2`），
  与 `/api/files/roots` 不是同一份清单，别混用。
- 分享链接只认共享名（服务端 `ResolveSharePath`）：`share` 填根 key（`@private` 或共享名），
  本地文件夹 `mount:` 根不支持；返回的 `url` 是 `/s/<token>` 相对路径，客户端拼上服务器地址。
- 照片备份用 `MediaStore.Images` 的 `(DATE_ADDED, _ID)` 做游标（同秒多张也不会漏），
  成功后推进，失败停在该张；上传走 `PUT /api/files/upload`，按 `年-月` 分子目录。
  `ContentObserver` 只是加速路径，6 小时周期任务兜底；只支持网盘/共享根（`mount:` 根不行）。
- 查询串按 form-urlencoded 解析：`+` 会被还原成空格，客户端编码时统一替换为 `%20`。

## 4. 阶段计划

| 阶段 | 内容 | 状态 |
|---|---|---|
| P0 | 工程骨架、登录/2FA、令牌持久化、应用壳 | 代码完成 |
| P1 | 文件：位置/浏览/上传/下载/目录/重命名/删除 | 代码完成 |
| P2 | 相册（缩略图+大图）、影视/音乐（ExoPlayer + 进度上报） | 代码完成 |
| P3 | 下载任务、WS 通知、分享链接 | 代码完成 |
| P4 | 照片自动备份（ContentObserver + WorkManager） | 代码完成 |
| P5 | 远程桌面（NDK 复用 `client/core`） | 代码完成（待真机验证） |
| P6 | 回收站（跨根列表、还原、彻底删除/清空） | 代码完成 |
| P7 | 大文件分块上传（init/PATCH/complete，失败续传） | 代码完成 |
| P8 | 分享链接自定义有效期与详情页 | 代码完成 |
| P9 | 相册收藏与标签过滤 | 代码完成 |
| P10 | 播放器字幕与音轨选择 | 代码完成 |
| P11 | 相册按人物筛选 | 代码完成 |
| P12 | 播放器画质档位（原画/720p/1080p） | 代码完成 |
| P13 | 自签证书信任（TOFU 指纹固定） | 代码完成 |
| P14 | 相册按月份分组 | 代码完成 |
| P15 | 远控双指缩放（本地视图 + 锚点缩放） | 代码完成 |
| P16 | 相册录像（缩略图/时长角标/原文件播放） | 代码完成 |
| P17 | JVM 单元测试（core-api + app 纯逻辑） | 代码完成 |
| P18 | 远控多显示器/剪贴板双向/远端声音 + WS 中继分帧对齐 | 代码完成 |
| P19 | 音乐页：专辑/歌手分组 + 歌词（LRC 同步高亮 / 在线搜歌词） | 代码完成 |
| P20 | 账号安全：修改密码 + 登录设备管理 + 两步验证（TOTP） | 代码完成 |
| P21 | 文件搜索 + 目录 ZIP 打包下载 + 文件收藏与标签 | 代码完成 |
| P22 | 影视快捷视图（继续观看/最近播放/片单）+ 播放器片单与下一集 | 代码完成 |
| P23 | 文件历史版本（查看 / 下载 / 恢复） | 代码完成 |
| P24 | 剧集视图（剧集列表 / 详情选集 / 剧集片单） | 代码完成 |
| P25 | API 令牌管理（列表 / 创建 / 撤销） | 代码完成 |
| P26 | 相册搜索与筛选（关键字 / 格式 / 定位 / 相册分组） | 代码完成 |
| P27 | 音乐继续收听/最近播放与连播（上一首/下一首、自动续播） | 代码完成 |
| P28 | 相册多选与批量收藏/取消收藏（/api/media/batch） | 代码完成 |
| P29 | 影视/音乐搜索，影视排序与类型/年份筛选 | 代码完成 |
| P30 | 文件目录排序（名称/时间/大小，升降序） | 代码完成 |
| P31 | 剧集视图搜索与排序（最新/名称/评分/集数） | 代码完成 |
| P32 | 离线下载批量操作（全部暂停/继续、清理终态任务） | 代码完成 |
| P33 | 离线下载任务详情与单任务限速、BT 文件选择 | 代码完成 |
| P34 | 文件「移动到…」（目录选择器，/api/files/move） | 代码完成 |
| P35 | 目录多选与批量删除（回收站） | 代码完成 |
| P36 | 目录属性与最近活动（/api/files/stats、/api/files/activity） | 代码完成 |
| P37 | 播放器演职员/预告片/相似推荐（/api/videos/discover） | 代码完成 |
| P38 | 相册地点分组按城市过滤（修正 place/city 语义） | 代码完成 |
| P39 | 音乐播放模式（顺序/循环/随机/单曲） | 代码完成 |
| P40 | 外观：主题跟随系统/浅色/深色（本地保存） | 代码完成 |
| P41 | 影视库扫描状态与手动重扫（/api/videos/status、rescan） | 代码完成 |
| P42 | 影视库路径筛选（/api/videos/paths，root=） | 代码完成 |
| P43 | 手动匹配元数据与单条重新刮削（scrape/item、search、apply） | 代码完成 |
| P44 | 挂载点分享链接（/api/mounts/links） | 代码完成 |
| P45 | 挂载点离线下载与任务列表（/api/mounts/tasks） | 代码完成 |
| P46 | 挂载点转存/上传/跨挂载复制与传输任务（/api/mounts/save、push、copy） | 代码完成 |
| P47 | 相册录像转封装/压缩为 MP4 与任务状态（/api/media/remux） | 代码完成 |
| P48 | 人物改名与合并（/api/media/people/<id>） | 代码完成 |
| P49 | 影视批量在线刮削与刮削状态（/api/videos/scrape、scrape/status） | 代码完成 |
| P50 | 存储与磁盘页：容量、SMART 健康/明细与 RAID 状态（/api/disks、/api/storage/*） | 代码完成 |
| P51 | 服务器备份任务页：查看/立即执行/取消/完整校验与历史（/api/backup/tasks、run、cancel、verify、history） | 代码完成 |
| P52 | 单条目属性弹窗：网盘/共享文件与挂载点条目（/api/files/entry、/api/mounts/stat） | 代码完成 |
| P53 | 相册手动扫描与扫描进度（/api/media/scan + WS media.scan） | 代码完成 |
| P54 | 备份内容浏览/下载/恢复（/api/backup/browse、download、restore + WS backup.restore） | 代码完成 |
| P55 | 服务器信息页：健康状态与基本信息（/api/health、/api/system） | 代码完成 |
| P56 | 备份校验历史：校验结果弹窗附最近校验记录（/api/backup/verify/history） | 代码完成 |
| P57 | 影视/音乐「最近添加」快捷视图（/api/videos/recent） | 代码完成 |
| P58 | 挂载点管理：列表/新增/编辑/删除/连接测试（/api/mounts、update、test） | 代码完成 |
| P59 | 协议共享只读列表（/api/shares 普通用户视图） | 代码完成 |
| P60 | 备份任务/校验 WebSocket 事件实时刷新（backup.task/backup.verify） | 代码完成 |
| P61 | 服务器信息页展示媒体整理配置（/api/media/config） | 代码完成 |
| P62 | 远程桌面官方地址簿列表与连接（/api/rdesk/addressbook） | 代码完成 |
| P63 | 挂载点搜索（/api/mounts/search，本地文件夹挂载） | 代码完成 |
| P64 | 远控设备管理：重命名/移除注册表设备与地址簿移除 | 代码完成 |
| P65 | 挂载授权码换令牌（阿里云盘/百度网盘/夸克，/api/mounts/*/token） | 代码完成 |
| P66 | 夸克公共应用授权（agent/start + agent/poll 自动填入令牌与设备 ID） | 代码完成 |
| P67 | 剧集详情单集缩略图（/api/videos/episode-thumb，首次回退海报并异步抽帧） | 代码完成 |
| P68 | 相册灯箱改用服务端预览图（/api/media/preview，失败回退原文件） | 代码完成 |
| P69 | 会话自动续期（启动与回到前台调用 /api/refresh，失效退回登录） | 代码完成 |
| P70 | 外部图库内新建文件夹（/api/media/libs/folder，成功后自动扫描收录） | 代码完成 |
| P71 | 相册大图信息条显示原始分辨率（列表 width×height 字段） | 代码完成 |
| P72 | 相册列表排序（最新/最早/名称/大小，/api/media?order=） | 代码完成 |
| P73 | 相册大图/录像「下载」原文件到系统下载目录（DownloadManager + Bearer） | 代码完成 |
| P74 | 相册筛选新增「按日」与「AI 场景」分组（/api/media/albums?by=day|scene） | 代码完成 |
| P75 | 网盘文件搜索结果分页「加载更多」（/api/files/search offset/limit） | 代码完成 |
| P76 | 相册手动「上传到相册」收件箱（多选图片/视频，/api/media/config + files/upload） | 代码完成 |
| P77 | 文件页支持多选上传（顺序上传，逐文件进度/失败计数） | 代码完成 |
| P78 | 相册筛选新增「按路径」分组（/api/media/albums?by=path + /api/media?dir=） | 代码完成 |
| P79 | 文件页多选批量下载（文件原样下载、目录打包 ZIP） | 代码完成 |
| P80 | 相册多选批量下载原文件，并补齐 Android 9 及以下下载存储权限 | 代码完成 |
| P81 | 文件页多选批量移动（MoveDialog 复用，跳过自身/子目录） | 代码完成 |
| P82 | 相册批量收藏支持自定义标签（FavoriteTagDialog 抽到 ui/common） | 代码完成 |
| P83 | 视频播放器倍速（0.5x–2.0x，切条目复位 1.0x） | 代码完成 |
| P84 | 相册灯箱已收藏图片可编辑收藏标签 | 代码完成 |
| P85 | 影视/剧集/音乐列表条目可标记已看/未看（已听/未听） | 代码完成 |
| P86 | 文件收藏列表可编辑收藏标签 | 代码完成 |
| P87 | 回收站多选批量还原/彻底删除 | 代码完成 |
| P88 | 剧集详情支持全部集标记已看/未看 | 代码完成 |
| P89 | 视频播放倍速本机持久化（跨集/重启保留） | 代码完成 |
| P90 | 离线下载任务状态筛选、排序与分页加载（/api/downloads status/sort/order/offset） | 代码完成 |
| P91 | 新建离线下载高级选项（限速、请求头、SHA-256、顺序下载与做种） | 代码完成 |
| P92 | 分块上传跨进程恢复（会话/offset/SAF 持久 URI，启动后可继续或放弃） | 代码完成 |
| P93 | 离线下载做种上限（分享率/时长自定义与详情展示、请求头/SHA-256 详情回显） | 代码完成 |
| P94 | 照片备份「仅充电时上传」开关（WorkManager 充电约束，设置变更即时更新） | 代码完成 |

## 5. 风险与待决

| 风险 | 说明 / 对策 |
|---|---|
| 自签证书 | 已做 TOFU（P13）：登录失败且是证书问题时，登录页可读取并确认服务器证书指纹；信任后按指纹固定，换服务器/换证书会重新询问。 |
| 明文 HTTP | 局域网可用；公网必须 TLS。 |
| 上传分块 | 新文件 ≥4 MB 走 `upload/init` + `PATCH` + `complete`，分块失败按服务端 `offset` 续传；覆盖已有文件仍用整文件 PUT（分块会话是「新建」语义，同名会 409）。会话 id、offset 与 SAF 持久读权限落盘（`linas_upload_session`），App 重启/进程被杀后顶栏可「继续/放弃」，服务端会话保留 24 小时；若 provider 不支持持久 URI 权限，重启后继续会提示重新选择文件。 |
| 后台长连接 | Doze 会断开 WS：只在前台/前台服务保持，任务用 WorkManager。当前 WS 只由界面订阅者驱动（`WhileSubscribed`），离开界面即断开，断线按 3 秒间隔重连。 |
| WS 广播粒度 | 服务端 `/ws` 把事件总线全部话题广播给所有连接（含其他用户的 `fs.change` 路径）。客户端只按话题刷新，但若要彻底隔离需服务端按用户过滤。 |
| 离线下载权限 | 普通用户只能看到自己的任务；`/api/downloads/session`、`qb/*` 属管理员接口，客户端不接。只读令牌不能建任务。 |
| 照片备份 | 开启后从最早的水位线开始按 100 张/批补传（首次 = 整个相册）；同名文件直接覆盖，「重新备份全部」会产生重复流量；`mount:` 根不支持。相册权限被拒时开关不会打开。 |
| 视频兼容 | 优先原文件流（Range/206）；播放器报错自动切 `/api/videos/transcode`（H.264/AAC，720p）并从当前位置续播，顶部显示「转码」。 |
| 播放进度 | 每 10 秒 POST `/api/videos/progress`，退出播放时补报一次；服务端按 95% 自动标记看完。 |
| 远控打洞 | 蜂窝网络 UDP 打洞成功率低，按中继 21117 为主路径设计；触控坐标按 VP8 关键帧解出的分辨率归一化（`PeerInfo.displays` 是 nanopb 回调字段，暂未解析）。 |
| 远控 TLS | Android 原生库不带 OpenSSL，只支持 `ws://`；`https` 部署的远程桌面用不了，需要后续把 `RDCORE_TLS` 打开并交叉编译 OpenSSL。 |
| 16KB 页 | Android 15+ 要求 native 库 16KB 对齐，NDK 用 r27+ 构建。 |
| 回收站 | 每个条目是一个删除批次（`YYYYMMDD-HHMMSS[-N]`），记录原相对路径；本地文件夹（`mount:`）没有回收站。还原到已存在同名文件/目录的位置会失败。 |

### P5 落地要点（远程桌面）

- 原生库 `liblinasrd.so`：`android/app/src/main/cpp/` 只编
  `rdesk_link/rdesk_session/ws_client/net/random` + `proto/gen/*.pb.c`，
  不编 `http_client/linas_api`（它们依赖 OpenSSL + cJSON，Android 的 REST 走 OkHttp）。
  因此不定义 `RDCORE_TLS`：`ws_client` 走纯 `ws://` 分支，与「暂不支持自签证书」一致。
- nanopb 运行时（0.4.9）随 App 一起编在 `cpp/thirdparty/nanopb/`，版本必须与
  `client/core/proto/gen/*.pb.h` 的 `PB_PROTO_HEADER_VERSION=40` 一致。
- 连接参数从 `http.baseUrl` 拆（host/port/前缀），鉴权用登录令牌走
  `/ws/id?token=` 与 `/ws/relay?token=`；设备列表与免密 hash 用
  `GET /api/rdesk/peers`、`GET /api/rdesk/credentials`（普通用户即可，服务端按 owner 过滤）。
  `https` 部署会把 `tls=true` 传给原生层，但 Android 构建没带 TLS，
  会直接报「此构建未启用 wss」——远程桌面目前只支持 `http`/局域网。
- 只声明 VP8 解码能力（`DecoderCaps.vp8 = true`），把协商钉死在 VP8；画面用
  `MediaCodec`（`video/x-vnd.on2.vp8`）解到 `SurfaceView`，分辨率取 VP8 关键帧头
  （`0x9d 0x01 0x2a` + 14bit 宽高），变化时重建解码器。
- 视频帧解析：`VideoFrame.vp8s.frames[].data` 在 nanopb 里是回调字段，走默认解码会被
  跳过；`rdesk_session.cpp` 里按 protobuf 线格式手工拆帧，每帧单独喂解码器。
  每批帧后回 `Misc.video_received`，否则被控端不再推流。
- 输入：`MouseEvent` 坐标按「被控端逻辑分辨率像素」发送，当前用 VP8 解出的分辨率
  换算（P18 起 `PeerInfo.displays` 已手工解析）；轻点 = 左键、拖动 = 按住左键、
  「右键」开关后轻点 = 右键；文本走 `KeyEvent.seq` 通道。
- 鼠标掩码与滚轮语义按官方 web 客户端（`www/rdesk-web/js/dist/index.js` 的
  `send_mouse`）确认：`mask = type | (button << 3)`（低 3 位是事件类型，**不是**反过来），
  滚轮是 `type=3` 且增量放在 `y` 轴（`{"type":"wheel","y":-1}`），界面用右侧上下按钮
  发送 ±1。
- 多显示器 / 剪贴板 / 音频已在 P18 补上（见下）；双指缩放已做（P15，本地视图缩放）。

### P6 落地要点（回收站）

- 列表用 `GET /api/trash/all`（网盘 + 当前用户可读共享，服务端跨根汇总、按 `ts` 倒序、
  上限 1000 条），一次拿齐 `share` 与批次 `id`；`mount:` 本地文件夹没有回收站，不在列表中。
- 还原 `POST /api/trash/restore?share=<根 key>`、彻底删除 `POST /api/trash/purge?share=<根 key>`，
  请求体都是 `{id}`；清空某个根传空 `id`。服务端校验批次名格式，原位置已有同名文件时
  还原返回 400（错误文案直接显示在 Snackbar）。
- 条目按 `share` 分组；只有 `writable=true` 的条目显示菜单、才显示分组的「清空」。
  `enabled=false`（服务端关闭回收站）时顶部提示「新的删除会直接永久删除」。
- `/api/trash/prune` 是管理员接口，客户端不接。

### P7 落地要点（分块上传）

- 只对 `@private`/共享根生效：`/api/files/upload/*` 走 `MapShareToFsRoot`，`mount:` 仍是整文件 PUT。
- 新文件且 ≥4 MB 才建会话（小文件省掉 init/complete 两次往返）；当前目录列表里已有同名文件时
  直接走 PUT 覆盖——会话以 `baseVersion=0`（期望新建）提交，目标已存在会 409。
- 每个分块 `PATCH /api/files/upload/{id}?offset=`（默认 4 MB，服务端会夹到 256 KB–64 MB）。
  失败自动重试 3 次；若服务端已写入但响应丢失，409 响应里的 `offset` 就是续传点。
  彻底失败时 `DELETE` 会话，避免 `.linas-uploads` 残留。
- 界面上传中显示文件名与百分比，期间禁用再次上传；服务端自行计算 SHA-256，客户端不传 hash。
- 跨进程恢复（App 重启后接着传）尚未做：需要持久化 `uploadId` + SAF 持久读权限。

### P8 落地要点（分享链接）

- 创建链接时可选永久 / 7 天 / 30 天 / 自定义天数（1–365）。服务端 `expiresSec` 上限
  365 天，超过按永久处理，客户端提前限制，避免“填了却不生效”。
- 「我的 → 分享链接」点击条目打开详情：完整 URL、目标位置、状态（有效/已过期/已失效）、
  创建者与时间、到期时间、下载次数、是否有口令；可复制或撤销。
- 服务端没有单独的访问明细接口，`downloads` 是唯一的统计字段（每次公开下载 +1）。

### P9 落地要点（相册收藏）

- 收藏统一走 `POST /api/media/favorite`（kind=media）；不传 `tags` 沿用已有标签，传空数组归入「默认」。
  相册页顶栏第一枚 chip 切「收藏」视图，再按 `/api/favorites/tags?kind=media` 的标签过滤
  （`全部标签` / `默认`(tag=`-`) / 具体标签）。
- 全屏大图右上角心形按钮收藏/取消；处在某个标签过滤下时，新收藏归入该标签。
  取消收藏立即从收藏视图移除该条并刷新标签计数。
- 收藏列表服务端上限 500 条且无分页，客户端一次拉完；列表项不返回 `favorite` 字段，
  由客户端补成 true，否则心形会显示成未收藏。
- 标签只能通过「收藏时带上」产生，服务端没有改名/删除标签的接口，客户端也暂不提供。

### P10 落地要点（播放器字幕/音轨）

- 播放器打开时拉 `/api/videos/item`：字幕清单（外挂 + 内嵌）、容器音轨、默认音轨是否可解、
  总时长。图形字幕（PGS/VobSub）`webPlayable=false`，不进菜单。
- 字幕用 ExoPlayer 的 `SubtitleConfiguration`（`text/vtt`，服务端已把 SRT/ASS 转好）；
  字幕地址带令牌，由同一个 OkHttp 数据源加载。换字幕会重建 `MediaItem` 并从当前位置续播。
  转码流从 0 计时，字幕 URL 带 `offset=<起始秒>` 平移对齐（内嵌字幕服务端支持）。
- 音轨：菜单只在容器有多条音轨时出现。选非默认音轨走 `/api/videos/transcode?video=copy
  &audioStream=<序号>`（视频直通，只把选中音轨转 AAC）；默认音轨解不了（TrueHD/DTS/AC3）时
  也直接切这个通道，避免「有画面没声音」。
- 画质档位：顶栏菜单可选「原画（直通）/ 720p / 1080p」。选转码档位后换源并从当前位置续播；
  原文件解不了时自动降到 720p，仍失败才提示错误。`video=copy`（只修音轨）时忽略档位。

### P11 落地要点（相册人物）

- 相册页顶部加一行人脸聚类头像（`/api/media/people`：id/name/count/coverThumb），
  点选后列表按 `?person=<id>` 过滤，再点一次取消；与图库筛选互斥。
- 头像用覆盖到圆形裁切里（`/api/media/thumb?path=`），没有封面时显示名字首字。
- 人物列表不随图库筛选变化（服务端 `ListPeople` 是全局的），改名/合并属于管理操作，客户端不接。

### P13 落地要点（自签证书）

- 登录报证书错误（`SSLException` / `CertificateException`）时，登录页出现「查看并信任服务器证书」：
  用一次**不校验**的 TLS 连接取叶子证书，显示 SHA-256 指纹（大写、冒号分隔，与
  `openssl x509 -noout -fingerprint -sha256 -in cert.pem` 一致），确认后保存。
- 校验逻辑（`CertTrust`）：先走系统信任链（公共 CA 与用户安装的 CA 都正常）；只有系统链拒绝时，
  才接受「证书链里存在指纹 == 已信任指纹」的情况。指纹按 `host:port` 绑定，换服务器自动失效。
- 指纹固定时允许域名不匹配（自签证书常以 IP/CN=localhost 签发），身份由指纹而不是域名保证。
- 关键点：信任状态是可变的字段，**不需要重建 OkHttpClient**，Coil 缩略图与 ExoPlayer 播放
  复用的客户端在握手时读到新指纹即可生效。
- 远控（原生 `client/core`）不支持 TLS，与自签证书无关。

### P14 落地要点（相册按月分组）

- 网格默认按月份分段（顶栏「按月」chip 可关）。时间取 `taken`，缺省 `mtime`，都没有归入
  「未知时间」；月份标题跨满 3 列（`GridItemSpan(maxLineSpan)`）。
- 分组是**连续切分**（只在相邻项月份变化时插入标题），所以滚动加载翻页时同一月份
  会自然接上，不会出现两个同名标题；查看器下标仍用原始列表下标。
- 收藏视图不分组（服务端按收藏时间排序，语义不同）。

### P15 落地要点（远控双指缩放）

- 手势统一在一个自定义 `pointerInput` 里处理：单指超 touchSlop 后按下左键拖动、
  未移动的短按 = 单击（「右键」开关时为右键）；出现第二根手指立即结束远端拖动，
  转为本地缩放（以双指中点为锚）与平移，松开时不再发送鼠标事件，避免误触。
- 缩放范围 1–8 倍，`graphicsLayer` 只作用于 SurfaceView（minSdk 26，合成器缩放）；
  命中测试会把触点换算回未缩放坐标，因此鼠标映射保持 `x/宽` 不变。
  平移上限 `(scale-1)*size/2`，缩回 1 倍自动复位；工具条「1:1」一键还原。
- 双指缩放结束后剩下的最后一根手指只消费事件、不发鼠标，直到全部抬起。

### P16 落地要点（相册录像）

- 相册顶栏在「收藏」旁加「照片 / 视频」切换，对应 `/api/media?kind=image|video`；
  服务端扫描时已给视频生成缩略图并探测时长，客户端直接用 `thumb` 与 `duration`。
- 录像格子上叠加播放角标与时长；点击不走看图器，而是弹全屏 ExoPlayer 播原文件
  （`/api/media/file?path=`，Range/206，复用带令牌的 OkHttp），失败只提示不转码。
- 收藏列表服务端不带 `kind`，客户端按 `format`（服务端按文件签名识别出的扩展名）判断录像；
  收藏视图里图片仍进看图器（看图器的列表已过滤掉录像，下标重新映射）。

### P17 落地要点（单元测试）

- 不引测试框架以外的依赖（只加 `junit:junit:4.13.2` 的 `testImplementation`）：
  - `core-api`：`FsPaths`（child/parent/display）、`CertTrust.hostOf`、
    `CertTrust.fingerprint`（内嵌一张固定自签证书，断言等于 openssl 输出的 SHA-256）、
    `VideoDetail`/`UploadInit`/`UploadChunk` 的 JSON 解码。
  - `app`：`formatSize`/`formatEta`/`formatDuration`（临时切 Locale.US 避免小数点差异）、
    `monthSections`（跨页同月合并、taken/mtime/未知时间）、`isVideoItem`、`indexOfImage`。
- 为了让纯逻辑脱离 Compose 可测：相册分组/录像判断抽到 `ui/media/MediaGrouping.kt`，
  `formatDuration` 从 `VideosScreen.kt` 挪到 `ui/common/Format.kt`。
- 运行：`./gradlew :core-api:testDebugUnitTest :app:testDebugUnitTest`（需 JDK 17）。

### P18 落地要点（远控多显示器 / 剪贴板 / 音频）

先纠正一条旧结论：多显示器、剪贴板、音频都是**主控↔被控端的 E2E Message**，
Linas 服务端（`src/rdesk` 信令 hbbs + 中继 hbbr）配对后裸字节透明转发，**不需要任何服务端改动**；
官方被控端本身支持这三项。真正的缺口在两处：

1. **`client/core` 的 WS 中继分帧与 Linas 服务端不一致**（12-10 令牌化改造引入）：
   服务端 `/ws/relay` 桥约定「每条 WS 二进制消息 = 一条裸 protobuf」，由服务端与 TCP 侧
   BytesCodec 长度头互转（浏览器端就是这协议）；而 rdcore 的 `RdeskSession` 与 `RdeskLink`
   各套了一层 `FrameEncode`，导致发出去三重分帧、收回来把裸 protobuf 当长度头解析。
   P18 把 `RdeskLink` 改成裸 protobuf 一条一 WS 消息（去掉 `FrameEncode` 与接收缓冲），
   会话层 `Send*` 直接交 protobuf 字节 —— 桌面客户端与 Android 同时修复。
2. **协议能力**（`client/core`）：
   - 显示器：`PeerInfo.displays` / `current_display` 手工线格式解析（`rdesk_proto.cpp`）；
     `SendSwitchDisplay` 发 `Misc.switch_display{display}`（宽高留 0 不改远端分辨率）；
     处理被控端回的 `Misc.switch_display`（切换完成/分辨率变化）。
   - 剪贴板：接收 `Message.clipboard`(16) 与 `Message.multi_clipboards`(28) 的 Text 条目，
     `compress=true` 时 zstd 解压（随包单文件 `client/core/thirdparty/zstddeclib.c`，BSD/GPLv2）；
     发送 `Message.clipboard`，`content` 改为 nanopb 回调字段，文本不再受旧 16KB 限制。
     `SendClipboardEnabled` 发 `Misc.option.disable_clipboard = No/Yes`。
   - 音频：处理 `Misc.audio_format`（采样率/声道）与 `Message.audio_frame`（Opus 10ms 包，
     data 为回调字段手工提取）；`SendAudioEnabled` 发 `Misc.option.disable_audio = No/Yes`。
   - 新增 `client/tools/rdesk_proto_test.cpp`（`rdesk-proto-test`）：线格式解析、zstd 解压、
     大文本剪贴板往返、音频帧提取全部断言覆盖。

Android 侧：
- 多显示器：登录后状态条出现显示器下拉（`PeerInfo.displays` 标签含分辨率）；点选发切换，
  被控端回 `Misc.switch_display` 后更新，VP8 关键帧分辨率变化时解码器自动重建。
- 剪贴板：工具条「剪贴板」开关。前台时挂 `OnPrimaryClipChangedListener` 监听本机变化
  （变化才读，避免轮询触发系统剪贴板提示；登录后也同步一次当前剪贴板），发给被控端；
  收到被控端文本写入系统剪贴板并记下避免回声。Android 10+ 后台不能读剪贴板，切后台自动停。
- 音频：工具条「声音」开关（默认开）。`RdeskAudioPlayer`（Kotlin）：
  MediaCodec `audio/opus`（`csd-0` 带 OpusHead）解 10ms Opus 包 → AudioTrack 播 PCM 16bit，
  泵线程只入队（最多 120 包，丢旧防延迟），格式变/关闭时重建或释放。

### P19 落地要点（音乐分组与歌词）

- 音乐页顶部分组 chip：歌曲 / 专辑 / 歌手。专辑/歌手来自 `GET /api/videos/albums?by=album|artist`
  （JSON 数组：key/name/artist/trackCount/hasPoster/coverId；未打标签归入 `__untagged__`，
  服务端已给显示名「未分类」/「未知歌手」）。分组封面用 `coverId` 取
  `/api/videos/poster?kind=audio&id=`。点开分组后按 `?kind=audio&album=<key>` 或
  `&artist=<key>` 列曲目（专辑内服务端默认按曲目号排序），顶部返回键/系统返回都能退回分组。
- 播放器（音乐）：自动取 `GET /api/videos/lyrics?id=`（库里已存的或同名 `.lrc`），
  默认显示歌词面板，顶栏「封面/歌词」切换；LRC 带时间戳时每 300ms 读播放位置高亮当前行并
  自动滚动，纯文本歌词居中可滚。没有歌词时显示「暂无歌词」+「在线搜索歌词」
  （`POST /api/videos/lyrics/scrape {id}`，网易云刮削并落库）。
- 歌词解析 `ui/videos/Lyrics.kt` 是纯函数（LRC 多时间标签/元信息标签/小数位、纯文本、
  二分查当前行），有 JVM 单测 `LyricsTest`。

### P21 落地要点（文件搜索 / ZIP / 收藏）

- **搜索**：`GET /api/files/search?share=@private&q=&path=`（只搜本人网盘，不带共享，避免跳出文件页的根模型）。
  「位置」页搜索整个网盘，网盘目录页搜索当前目录（`path` 前缀）；结果显示名称、路径、大小，
  点目录关闭搜索并跳到该位置，点文件走下载（Android 9 及以下先要存储权限）。
- **目录 ZIP**：目录 ⋮ 菜单「打包下载（ZIP）」，网盘走 `/api/files/zip?share=&path=`，
  本地文件夹走 `/api/mounts/zip?mount=&path=`；DownloadManager 直接下载为 `<目录名>.zip`
  （授权头放请求头）。
- **文件收藏（统一收藏 kind=file）**：条目 ⋮「收藏…」弹标签输入（逗号/中文逗号/顿号分隔，
  不填 = 默认；`FileTags.parseFileTags` 纯函数 + JVM 单测）；「位置」页星标进入收藏页，
  按 `/api/favorites/tags?kind=file` 的标签 chip 过滤（含「默认」`-`），条目显示所在路径、
  大小与标签，缺失条目标红「已不存在」；点目录进入对应位置、点文件下载，⋮ 可取消收藏。

### P20 落地要点（账号安全）

- 「我的」新增三个入口：
  - **修改密码**：`POST /api/password {oldPassword,newPassword}`，两次输入一致才可提交；
    成功后服务端会吊销该用户其它会话（当前会话保留）。
  - **登录设备**：`GET /api/sessions` 列出在线会话（IP、用户/角色、登录/最近/到期时间，
    当前设备带标记且不可下线），非当前条目可 `DELETE /api/sessions?id=` 踢下线；
    普通用户只看到自己的会话（服务端按角色裁剪）。
  - **两步验证**：`POST /api/2fa/status` 查状态；未启用时 `POST /api/2fa/setup` 生成
    TOTP 密钥与 otpauth 链接（可选中复制），输入 6 位验证码 `POST /api/2fa/enable` 启用，
    成功后一次性展示恢复码（可复制）；已启用时用「当前密码 + 6 位验证码」
    `POST /api/2fa/disable` 关闭。服务端已启用时再 setup 返回 409 会以错误提示呈现。

### P22 落地要点（影视快捷视图与下一集）

- 影视 tab 顶部 chip：全部 / 继续观看 / 最近播放 / 片单，分别走
  `/api/videos?kind=&...`、`/api/videos/continue?limit=20`、`/api/videos/played?limit=40`、
  `/api/videos/watchlist?limit=100`（后三者服务端返回数组、不分页）。
- 播放器（视频）顶栏：
  - 「片单 / 已加」：详情里 `watchlisted` 为准，点按 `POST /api/videos/watchlist {id,add}`；
    在片单视图里移出时同步从当前列表移除。剧集级片单（`{seriesKey,add}`）在剧集详情接。
  - 「下一集」：`/api/videos/item` 返回的 `nextEpisodeId` 非空时显示；点按取
    `/api/videos/item?id=<next>` 解成列表条目后替换 `playing`，PlayerScreen 按 `item.id`
    重建播放器并从下一集的续播进度开始。
- 空态按筛选给出对应文案；切回影视/音乐 tab 时筛选与分组自动复位。

### P23 落地要点（文件历史版本）

- 仅当根声明 `capabilities.versions=true`（本人网盘）且条目是文件时，⋮ 菜单出现「历史版本…」。
- 弹窗列出 `GET /api/files/versions`` 的版本（版本号、时间、大小、原因、操作者），每个版本可
  「下载」（`/api/files/versions/download`，DownloadManager 带授权头，文件名 `<主名> (vN).<扩展名>`，
  存储权限走与普通下载相同的检查）或「恢复」（`POST /api/files/versions/restore {version}`，
  二次确认；成功后刷新当前目录并重新拉版本列表）。
- 本地文件夹（`capabilities.versions=false`）不显示该菜单。

### P24 落地点（剧集视图）

- 影视 tab 顶部 chips 增加「剧集」：`GET /api/videos/series`（JSON 数组，字段
  key/name/episodeCount/seasonCount/rating/hasPoster/posterUrl），两列卡片展示（2:3 海报）。
- 点剧集进入详情：`GET /api/videos/series/<key>`（路径参数需 URL 编码）返回
  `{key,name,watchlisted,plot,genres,rating,year,nextEpisodeId,episodes[]}`；
  episodes 为 `VideoToJson` + 本人进度。详情页头部显示剧名/年份/评分/类型/简介与「加入片单/已加片单」
  （`POST /api/videos/watchlist {seriesKey, add:1|0}`），下方按服务端顺序（季/集）列集，
  每行显示 `SxxEyy`、时长、已看百分比/已看完；点集直接播放（沿用播放器与自动「下一集」）。
- 修正 P22 的片单请求体：服务端用 `JsonUint` 读 `add`（只认数字/数字字符串），
  单条目与剧集片单都改为发送 `1/0`（此前布尔会被当成 0，点「加入片单」实际变成移出）。

### P25 落地要点（API 令牌）

- 「我的 → API 令牌」：`GET /api/api-tokens` 列表（名称、权限 full/read/ai、前缀、
  创建/最近使用/到期时间）；「新建令牌」可选权限（只读 / 完全访问；`ai` 仅管理员
  服务端拒绝，客户端不提供）与有效期（永久 / 30 / 90 / 365 天），
  `POST /api/api-tokens {name,scope,expiresSec}` 返回的完整令牌只在弹框里显示一次
  （可复制），关闭即丢弃；列表项「撤销」二次确认后 `DELETE /api/api-tokens?id=`。

### P26 落地点（相册搜索与筛选）

- 相册顶部搜索框（服务端 `?q=` 文件名 LIKE，键盘搜索键/回车提交）；右侧「筛选」chip 显示生效项数。
- 筛选弹窗：相册分组三档（按日期 `by=date`、按地点 `by=place`、AI 标签 `by=object`），
  列表来自 `GET /api/media/albums`（key/label/count…），选中后自动映射成服务端过滤参数：
  date/day → `album=`；place → `place=lat,lon`；object/scene/label → `ai=<kind>:<label>`；
  再点同一项 = 取消。格式 chips（照片 jpg/png/heic/webp/gif/avif/tif/bmp，录像 mp4/mov/…）
  与「只看带定位的照片」（`geo=1`）。
- 生效筛选以 chips 显示在顶部（点掉即取消 / 「清空筛选」一次清空），进入收藏视图时一并清掉。
- 按月分组时每个月份头右侧有「只看本月」，用 `album=yyyy-MM` 精确过滤（键口径 = 服务端
  物化的 `taken_month`，本地时区）。
- 大图查看器底部新增信息条：拍摄时间 · 坐标 · AI 标签（`MediaItem` 新增 `latitude/longitude/ai`）。

### P27 落地点（音乐快捷视图与连播）

- 音乐页 chips 增「继续收听」「最近播放」：`GET /api/videos/continue?kind=audio`、
  `GET /api/videos/played?kind=audio`（服务端按用户返回进度），与「歌曲/专辑/歌手」互斥，
  切分组即回到全部歌曲。
- 曲目行右侧除时长外补「已听 N%」/「已听完」（`positionMs`/`durationMs`）。
- 播放器（音乐）：顶栏「上一首 / 下一首」按当前列表顺序切换（到边界置灰），
  单曲 `STATE_ENDED` 自动续下一首；视频仍走「下一集」（`nextEpisodeId`）。
- 播放进度沿用 10 秒一次 + 离开补报，列表进度即时回填。

### P28 落地点（相册多选批量收藏）

- 相册顶部「多选」chip 进入选择模式：缩略图右上角出现圆形勾选标记，点击即选中/取消
  （不再打开大图/播放），操作条显示「已选 N / 全选 / 收藏 / 取消收藏」。
- 批量请求 `POST /api/media/batch {action:favorite|unfavorite, paths[]}`（服务端上限 500，
  客户端「全选」只取已加载的前 500 条）；返回 `{ok,action,updated,failed[]}`，
  `failed` 里的路径不改状态并提示「完成 X 张，失败 Y 张」。
- 成功后清空选择并退出多选；收藏视图里批量取消收藏会同步把条目从列表与总数里去掉。
- 切换图库/人物/相册/照片-录像/退出多选时清空当前选择，避免带着看不见的旧选中项操作。

### P29 落地点（影视搜索与筛选）

- 影视/音乐两个 tab 顶部都有搜索框（`/api/videos?q=` 匹配标题/简介等，键盘搜索键提交）。
- 影视「筛选」弹窗：排序（默认 / 最新添加 / 评分 / 年份 / 标题，对应 `sort=`）、
  类型与年份（`genre=`/`year=`，选项来自 `GET /api/videos/facets`，音乐无分面）。
- 生效的排序/类型/年份以 chips 显示，可单项取消或「清空筛选」；搜索或改筛选会先退出
  「继续观看/最近播放/片单」与剧集详情（这些视图不吃这些参数）。
- 切影视/音乐 tab 时清空搜索与筛选，避免把一部片的筛选带到音乐库。

### P30 落地点（文件目录排序）

- 目录页标题栏新增「排序」菜单：名称 / 修改时间 / 大小；同一项再选一次切升/降序
  （名称默认升序，时间/大小默认降序），菜单里用 ↑/↓ 标记当前方向。
- 排序在客户端完成（`sortEntries`）：目录永远在前，同级按所选键排序并以名称兜底，
  本地挂载点（`/api/mounts/list`）与网盘目录共用同一套顺序。
- 换目录/刷新（含 `fs.change` 静默刷新）沿用当前排序，不重置为用户默认。

### P31 落地点（剧集搜索与排序）

- 剧集视图（影视 → 剧集）顶部搜索框：`GET /api/videos/series?q=`（匹配剧名），
  下方排序 chips：最新（默认，`sort=` 空）/ 名称（`name_asc`）/ 评分（`rating_desc`）/
  集数（`episodes_desc`）。
- 进入某部剧的详情/选集时隐藏这两个控件（避免误以为能过滤分集）；
  空结果按是否有关键字显示「没有匹配的剧集 / 暂无剧集」。

### P32 落地点（离线下载批量操作）

- 任务标题栏右上「更多」菜单：全部暂停（`{action:pause}`）、全部继续（`{action:resume}`）、
  清理终态任务（`{action:clear}`，覆盖已完成/已取消/失败）、清理并删除对应文件
  （`{action:clear, deleteData:true}`，二次确认弹框）。
- 服务端只对状态匹配的任务生效（暂停只看排队/下载中/取元数据，继续只看暂停/失败），
  返回 `{action,affected}`；客户端提示后静默刷新，沿用事件通道（download.*）的增量刷新。

### P33 落地点（下载任务详情）

- 任务行「更多 → 详情」打开详情弹窗，走 `GET /api/downloads/{id}`：状态、保存位置、
  最终/暂存路径、完整来源、已下载/总量、上行下行速度、分享率、ETA、BT 状态（做种）、
  创建/开始/完成/更新时间。
- 限速：详情内「调整限速」两个输入框按 KB/s 填写（0 = 跟随全局），保存走
  `POST /api/downloads/{id}/limits`（服务端按字节/秒存 `downloadLimit`/`uploadLimit`，
  BT 立即生效、HTTP 走客户端接收限速）。
- BT 文件勾选：文件清单带每项大小与已下载比例，勾选变化走
  `POST /api/downloads/{id}/files`（`selected` 为索引数组；至少留一个文件，已完成任务
  重新勾选会补齐缺失部分）；peer（地址/客户端/进度/速率/做种，最多列 20 条）与
  tracker（最多 10 条）只读展示。
- 详情打开期间跟随列表刷新（300ms 事件合并 + 3 秒轮询）同步更新。

### P34 落地点（文件移动）

- 文件/目录「更多 → 移动到…」弹目录选择器：显示目标 root 与当前路径，逐级进入子目录、
  「上一级」返回，底部「移动到此」执行；目录清单只读（`api.list` 过滤 `isDir`），
  不改变后台当前浏览目录。
- 走 `POST /api/files/move`（body `{from,to}`，同 root 内相对路径）；服务端不做覆盖，
  目标已存在时报错并显示。
- 挂载点（`mount:`）没有移动接口，入口在挂载点内隐藏；不允许把文件夹移进自身内部，
  目标与当前位置相同直接提示「已经在该目录」。

### P35 落地点（目录多选批量删除）

- 文件行「更多 → 多选」进入多选：标题栏换成「已选 N 项 / 全选·取消全选 / 删除」，
  每行前置勾选框，点整行即切换选中；返回键先退出多选。
- 删除二次确认后逐个调用 `DELETE /api/files?share=&path=`（服务端只有单文件删除），
  完成提示「已删除 N 项」或「已删除 N 项，M 项失败」并刷新当前目录。
- 只读位置不显示「多选」入口；换目录（或从搜索/收藏跳转）时清空选择，`fs.change`
  的静默刷新保留当前选择。

### P36 落地点（目录属性与最近活动）

- 目录行「更多 → 属性与最近活动」：`GET /api/files/stats` 拿递归统计
  （文件数 / 子文件夹数 / 总大小）；`GET /api/files/activity?limit=30` 拿最近变更，
  op 映射为中文（新建/修改/删除/移动/还原/移入回收站/彻底删除），move 显示
  「原路径 → 新路径」，附时间、来源（web/api/sync/download 等）与大小。
- 弹窗内并行读取，统计失败单独提示；活动读取失败时留空不影响统计展示。
- 挂载点没有 stats/activity 接口，入口只在网盘/共享目录显示。

### P37 落地点（演职员与推荐）

- 视频播放器顶栏新增「ⓘ」按钮（音乐不显示），弹窗走 `GET /api/videos/discover?id=`：
  演职员（最多 12 位，带角色）、预告片（YouTube 链接，点按用系统浏览器打开）、
  相似推荐（最多 12 部，显示 TMDB 海报、年份与评分，仅展示不能在本地播放）。
- 服务端未启用元数据刮削时接口返回 400，弹窗显示原因（"服务端可能未启用刮削"），
  不阻塞播放。相似推荐的海报直接使用 TMDB 图片地址（`tmdbImageBase`）。

### P38 落地点（地点分组的城市语义）

- 服务端地点表（`[Media] geoDbPath`）启用时，`/api/media/albums?by=place` 返回的
  `key` 是**城市名**（带合并后的条数/封面），否则是 `lat,lon` 网格。
- 客户端此前一律用 `place=` 过滤，城市键没有逗号 → 服务端忽略条件、返回全部照片。
  新增 `placeFilterOf(key)`：含逗号走 `place=lat,lon`，否则走 `city=城市名`
  （`/api/media` 的 `city=` 会按地点表把该城市的全部网格合并过滤）。
- 界面沿用地点分组面板与生效筛选 chips，无需额外控件；服务端未配置地点表时
  `city=` 返回 503（提示「未配置地点表」），网格键不受影响。

### P39 落地点（音乐播放模式）

- 音乐播放器顶栏新增模式按钮，点击在「顺序 / 循环 / 随机 / 单曲」间循环（会话内保持，
  切歌不重置）：
  - 顺序：放完按列表下一首（到结尾停）；
  - 循环：到结尾回到列表第一首（`playFirst`）；
  - 随机：`playRandom` 从当前列表随机换一首其它歌曲；
  - 单曲：`seekTo(0)` 重播当前曲目。
- 视频不受影响（剧集仍用「下一集」手动切换）。

### P40 落地点（外观主题）

- `ui/theme/Theme.kt` 新增 `ThemeMode`（跟随系统/浅色/深色）与 `AppTheme`：
  用 `SharedPreferences("linas-ui")` 保存 `themeMode`，`mode` 是 Compose 状态，
  `darkTheme()` 在跟随系统时读 `isSystemInDarkTheme()`。
- `MainActivity` 在 `setContent` 里 `AppTheme.load(context)`，把 `AppTheme.darkTheme()`
  传给 `LinasTheme`；「我的 → 外观」三选一（RadioButton），选中即生效。
- 主题偏好只存本机（服务端 `/api/profile/preferences` 的 theme 是 Web 主题，不复用）。

### P41 落地点（库扫描状态）

- `GET /api/videos/status` → `{scanning,progress,movies,episodes,roots}`；影视页
  在快捷视图上方显示一行状态：扫描中显示「扫描中 N%」+ 进度条，空闲显示
  「电影 X · 剧集 Y」与「重新扫描」按钮。
- 扫描期间 `refreshLibrary()` 每 3 秒轮询一次，结束即停（最多 200 轮 ≈ 10 分钟，
  防服务端卡住）；下拉刷新（`refresh()`）会同时刷新列表与状态。
- `POST /api/videos/rescan`：已在扫描时服务端返回 409「扫描已在进行中」，
  用错误条提示；成功后本地先把状态切成扫描中再开始轮询。
- 音乐页不显示（音乐库共用同一扫描器，切回影视页即刷新）。

### P42 落地点（库路径筛选）

- `GET /api/videos/paths?kind=video|audio` → `{path,count,movies,episodes,kind}`；
  可见路径多于 1 个时，「全部 / 剧集」视图（非剧集详情）加一行 chips：
  「全部库」+ 每条路径（目录短名 + 条目数），选中走 `root=`。
- `root=` 透传给 `/api/videos`（列表/搜索/筛选）、`/api/videos/series`（剧集列表）、
  `/api/videos/albums`（专辑/歌手分组）；快捷视图（继续观看/最近播放/片单）
  不吃 root，选中路径前先退回「全部」。
- 切换影视/音乐 tab 清空 `rootFilter` 并重拉该 kind 的路径；`refresh()` 也重拉路径。
- 目录短名取最后一级（根目录 "/" 原样显示），重名路径仍可按 chip 顺序区分。

### P43 落地点（元数据刷新与手动匹配）

- 「演职员与推荐」弹窗底部加两个操作：
  - 「刷新元数据」→ `POST /api/videos/scrape/item {id}`（202 后台执行，提示稍后重开可见）；
  - 「手动匹配…」→ 输入名称/年份（默认剧集名或标题 + 条目年份）→
    `GET /api/videos/scrape/search?id=&q=&year=` 列候选（TMDB 海报、原名、年份、评分、简介）→
    点候选调 `POST /api/videos/scrape/apply {id,tmdbId}`，返回 `{ok,updated}`
    （剧集=整剧所有集，成功提示「已更新 N 个条目」并自动重载演职员/推荐）。
- 未启用刮削时三个接口都返回 400「未启用元数据刮削」，在弹窗内按失败提示，不影响播放。

### P44 落地点（挂载点分享链接）

- 服务端挂载点（`root.isMount == true`）不支持 `/api/share-links`，另走
  `/api/mounts/links`（`{mount,path,password,expireSec,maxDownloads}` → `{token,url}`，
  url 为相对地址 `/s/m/<token>`）。
- 文件页挂载点内条目的「更多 → 创建分享链接」：`canShareEntry()` 对挂载点看
  `mountId != null`，分享弹窗多一个「最大下载次数（0=不限）」输入，确认后调
  `createMountShareLink()` 并把结果塞进原 `shareLink` 走同一个结果弹窗（复制/口令提示）。
- 「我的 → 分享链接」列表在普通分享下方追加「挂载点分享」分组（`GET /api/mounts/links`）：
  显示 `挂载 #id 路径`、完整 URL、过期时间与「下载 x/y 次」，点按复制，菜单撤销
  （`DELETE /api/mounts/links?token=`）。旧服务端没有该接口时分组为空、不影响原列表。
- 服务端权限按挂载 ACL 的分享位（`kAclShare`）校验，无权时返回 403 用错误条提示。

### P45 落地点（挂载点离线下载）

- 挂载点目录标题下加「离线下载 / 任务」两个按钮：
  - 「离线下载」需可写且 `root.mountId != null`：输入 http/https 地址后
    `POST /api/mounts/tasks {url,mount,path}` 加到当前目录；
  - 「任务」打开任务弹窗：`GET /api/mounts/tasks` 列表，按状态显示中文
    （排队中 / 下载中 N% 或已下载大小 / 已完成 · 大小 / 失败 / 已取消），
    排队与运行中显示进度条，失败显示 error；可按状态「取消」
    （`POST /api/mounts/tasks/cancel {id}`，仅排队/运行中）或「删除」
    （`DELETE /api/mounts/tasks?id=`，运行中隐藏），弹窗内可「刷新」。
- 权限按挂载 ACL（上传位）与归属校验，失败由错误条提示。

### P46 落地点（挂载点转存/上传/跨挂载复制）

- 挂载点内条目「更多」新增：
  - 「转存到我的空间…」→ 选目标根（`@private`/可写共享/本地文件夹）+ 目标目录 →
    `POST /api/mounts/save {mount,path,root,dir}`，返回 `{id,name,path,target}`，
    提示「已开始转存」；源目录包含目标等约束由服务端 400 拒绝。
  - 「复制/移动到挂载…」→ 选目标挂载（含当前挂载）+ 目标目录 + 「移动（不勾=复制）」→
    `POST /api/mounts/copy {mount,from,to,fromMount,toMount,move}`（同/跨挂载，
    单文件 ≤4GB，可写位校验）。
- 挂载点目录标题下按钮改为横向可滚动的四项：「离线下载 / 离线任务 / 从网盘上传 / 传输任务」：
  - 「从网盘上传」→ 选来源根（我的网盘或本地文件夹，排除当前挂载）+ 一行一个相对路径
    （最多 64 项）→ `POST /api/mounts/push {mount,path,root,paths}`，返回 `{jobs:[{id,name}]}`；
  - 「传输任务」→ `GET /api/mounts/save/tasks` 列出转存/上传任务：
    类型中文（转存到空间/上传到挂载）、名称、`source → target`、状态中文、
    已完成/总量（`formatSize`）与时间，进行中显示进度条并每 2 秒自动刷新（最多 300 轮），
    失败显示 `error`，弹窗内可「刷新」。
- 服务端在内存保留任务 24 小时（终态），重启后清空。

### P47 落地点（录像转封装/压缩）

- 相册录像播放器（`MediaVideoDialog`）顶栏加「转封装」「压缩…」：
  - 「转封装」→ `POST /api/media/remux {path,compress:false}`（只重排容器为 mp4，
    输出 `<主名>.mp4` / `<主名>.remux.mp4`，不覆盖已有文件）；
  - 「压缩…」→ 弹窗选最大高度（480p/720p/1080p/原高=0）并填视频码率（200–20000 kbps，
    默认 2000）与音频码率（32–512 kbps，默认 128），越界禁用确认 →
    `POST /api/media/remux {path,compress:true,maxHeight,videoBitrateKbps,audioBitrateKbps}`
    （libx264+AAC，输出 `<主名>.compressed.mp4`）。
- 处理中的文件在顶栏显示「后台处理中」并禁用两个按钮（409「正在处理」用错误条提示）。
- 状态维护：`MediaViewModel` 启动时与打开录像时调 `GET /api/media/remux`（`{active:[...]}`），
  并订阅 WS `media.remux` 事件（`{state,path,output,error}`）：完成提示文件名，
  失败显示原因，同时从 `remuxActive` 移除。需要 ffmpeg 构建；未启用时服务端报错由错误条显示。

### P48 落地点（人物管理）

- 相册人物条首项加「管理」chip，打开「人物管理」弹窗：列出全部人物（姓名 + 照片数），
  每行可「改名」（输入新名称 → `POST /api/media/people/<id> {name}`）或
  「合并…」（从其他人物中勾选目标 → `POST /api/media/people/<id> {mergeInto}`，
  来源/目标相同或无效由服务端 400 拒绝）。
- 改名成功后刷新人物列表；合并成功后刷新人物列表，若当前正按来源人物过滤则切到目标人物
  并重载网格，若正按目标过滤则重载网格，否则仅刷新人物条。

### P49 落地点（批量在线刮削）

- 影视库状态条空闲时加「刮削…」按钮（刮削进行中禁用）→ 弹窗：
  - 显示刮削源 provider，`enabled=false` 时红字提示「服务端未启用元数据刮削」并禁用确认；
  - 「仅缺元数据的条目（取消=全部重刮）」勾选（默认勾选）；
  - 单次条数上限（1–1000，默认 200，越界禁用确认）；
  - 确认调 `POST /api/videos/scrape {missingOnly,limit}`，失败（未启用/进行中）走错误条。
- `VideosViewModel.refreshLibrary()` 同时拉 `GET /api/videos/status` 与
  `GET /api/videos/scrape/status`：库扫描或刮削任一进行中时每 3 秒轮询（最多 200 轮 / 10 分钟）；
  刮削进行中在状态条下方显示「刮削中 done/total（失败 N）」与进度条，
  弹窗内显示 `lastError`。

### P50 落地点（存储与磁盘）

- 「我的」页新增「存储与磁盘」入口（`StorageScreen` + `StorageViewModel`）：
  - 磁盘容量：`GET /api/disks`（name/mountPoint/fsType/total/free/removable），
    显示已用/总量、可用空间、使用率进度条与可移动标记；
  - 健康摘要：`GET /api/storage/health` 合并到各磁盘行（SMART 状态、温度、重映射/待映射扇区，
    非 PASSED/OK 用错误色）；「SMART 详情」按需调 `GET /api/storage/smart?device=` 弹窗显示
    型号、通电小时、重映射/待映射/介质错误与说明（异步采样期间显示进度）；
  - RAID：`GET /api/storage/raid` 只读展示阵列名、级别、状态（clean/active 用主题色）、
    设备 active/total 与 detail，附服务端 note；无阵列表提示。
- 三个接口各自独立容错（某一项失败保留其他数据并弹错误条），顶栏可刷新。
- 均为登录可访问的普通用户接口，未接管理员专用接口。

### P51 落地点（服务器备份）

- 「我的」页新增「服务器备份」（`ServerBackupScreen` + `ServerBackupViewModel`），
  与本地「照片备份」分开；只接普通用户可用的接口，新建/修改/删除任务仍留给管理员：
  - 任务列表 `GET /api/backup/tasks`：名称、启停/版本化/镜像/写后校验标签、
    `source → target`、上次执行时间/耗时/复制/跳过/清理/字节/校验/重试数、上次错误；
    运行中显示文件数/已传字节/当前文件进度条，校验中显示「完整校验中…」；
  - 操作：`POST /api/backup/run {name}` 立即执行、`POST /api/backup/cancel {name}` 取消、
    `POST /api/backup/verify {name}` 启动完整校验（`verify=true` 且非运行时显示）；
  - 「历史」→ `GET /api/backup/history?task=&limit=100` 弹窗列出每次成功/失败与计数；
  - 「校验结果」→ `GET /api/backup/verify?name=` 弹窗显示 running 进度、okAll、
    不一致/缺失/大小不符/无摘要/不可读/多余/坏块计数与 problems 明细（最多 100 条）；
  - 有任务运行或校验中时每 2 秒轮询任务列表（最多 150 轮 / 5 分钟）。
- `/api/backup/verify/history` 已在 `LinasApi` 预留，后续恢复/浏览页可复用。

### P52 落地点（单条目属性）

- 网盘/共享文件行菜单加「属性」→ `GET /api/files/entry?share=&path=` 弹窗显示
  名称、类型、大小、修改时间、位置（share/root）、路径、所有者、版本、历史版本数、
  SHA-1 与是否收藏（挂载点目录菜单也加「属性」，走 `GET /api/mounts/stat`，
  仅显示名称/类型/大小/修改时间/路径）。
- 非挂载目录仍保留原「属性与最近活动」（stats + activity），不重复展示。

### P53 落地点（相册手动扫描）

- 相册页 chip 行最前加「扫描」（扫描中变为「扫描中 N」并禁用）→ `POST /api/media/scan`；
  扫描中 chip 行下方显示进度条与「新增/跳过/移除」计数。
- `MediaViewModel` 订阅 WS `media.scan`：`start`/`progress` 更新计数与扫描态，
  `organized` 有移动时提示「已自动整理 N 个文件」，`done` 结束扫描、提示结果并刷新图库/人物/列表。
- 启动失败（模块不可用等）由错误条提示。

### P54 落地点（备份浏览/恢复）

- 「服务器备份」任务行加「浏览」→ 进入备份内容页（`GET /api/backup/browse?task=&version=&path=&targetIndex=`）：
  - 版本化任务自动选最新版本并用 chips 切换（服务端 `needsVersion` + `versions`），目录逐级进入、路径可回退；
  - 文件行「下载」→ `GET /api/backup/download`（DownloadManager 附 Bearer 令牌，落到系统下载目录）；
  - 文件/目录行「恢复」与「恢复此目录…/恢复全部…」→ `POST /api/backup/restore`
    `{task,version,paths,target,overwrite,targetIndex}`，弹窗填服务器目标目录并选择是否覆盖，
    空 paths 由 `[""]` 表示整个备份；
  - 订阅 WS `backup.restore`：完成提示恢复/跳过/失败计数，失败走错误条。
- 浏览页返回键先回上级目录，到根再退出浏览；任务列表按钮行改为横向可滚动，避免窄屏溢出。

### P55 落地点（服务器信息）

- 「我的」页新增「服务器信息」（`ServerInfoScreen` + `ServerInfoViewModel`）：
  - `GET /api/health`（公开）：status 正常/降级（降级用错误色）、issues/warnings 逐条、
    数据库 quickCheck 与检查时间、缩略图缺失数；
  - `GET /api/system`（普通用户子集）：app/version、运行时长（天/小时/分）、
    scheme://host:port、TLS 与是否要求登录、当前用户、媒体条目数；
  - 两接口独立容错（一个失败保留另一个并弹错误条），顶栏可刷新。

### P56 落地点（备份校验历史）

- 校验结果弹窗打开时并行请求 `GET /api/backup/verify/history?task=&limit=30`，
  弹窗底部列出最近 20 次校验：通过/有问题、完成时间、总数、坏块与问题计数（问题计数为
  不一致+缺失+不可读+多余）；历史加载失败不影响当前校验结果展示。

### P57 落地点（最近添加）

- `LinasApi.videosRecent(kind, days=30, limit=24)` → `GET /api/videos/recent`；
- 影视快捷 chips 增加「最近添加」（`videoFilter = "recent"`），音乐快捷 chips 增加「最近添加」
  （`audioFilter = "recent"`），均为不分页列表，空结果给出「最近 30 天没有新增…」提示。

### P58 落地点（挂载点管理）

- 「我的 → 挂载点管理」（`MountsScreen` + `MountsViewModel`）：
  - `GET /api/mounts` 列出可见挂载；本地文件夹（`driver=local`）标注「由管理员配置」不提供操作；
    自己的外站挂载显示驱动、地址/主机、只读/停用标记，提供「测试 / 编辑 / 删除」；
  - 「添加」/「编辑」弹窗：名称 + 驱动 chips（与网页端 `MOUNT_DRIVERS` 一致的 12 种外站驱动，
    字段默认值/密码框/勾选项同网页端），保存时把字段编码成 JSON 字符串写进 `config`；
    新增自动生成 `/m/<时间36进制><随机4位>` 作为 `mountPath`，编辑保留原值；`readOnly`/`enabled`
    以 0/1 数字提交（服务端 `JsonUint` 只认数字/字符串）；
  - 「测试」走 `POST /api/mounts/test {id}`（最长等读超时 60 秒），结果弹窗显示成功/失败与 detail；
  - 删除前弹窗确认（只移除配置不动远端文件）；保存失败错误显示在编辑弹窗内，其余错误/结果走 Snackbar。

### P59 落地点（协议共享只读列表）

- `GET /api/shares` 在分享链接页底部单列「可访问的协议共享」分组：共享名、协议标签
  （SMB/FTP/SFTP/WebDAV）、只读/可读写、SMB 加密、允许来宾与「服务器目录不可用」提示；
  不含任何创建/修改/删除入口（协议共享管理仅管理员）。
- 分享链接页空状态判断同时考虑协议共享列表；该接口失败不影响外链与挂载点分享展示。

### P60 落地点（备份 WS 事件）

- `ServerBackupViewModel` 新增 `observeBackupEvents()`，订阅 `backup.task` 与 `backup.verify`：
  - `backup.task`：`start/retry` 立即把对应任务标为运行中并重启轮询；`done/cancelled/error`
    提示复制/删除数量或失败原因后刷新任务列表；
  - `backup.verify`：校验弹窗打开时按事件实时更新进度（total/checked/ok/坏块等计数与错误），
    `done/error` 时结束进度显示并重拉校验历史（保留原有轮询兜底）；
  - `WsEvent` 新增 `bool(key)` 便捷读取布尔字段。

### P61 落地点（媒体整理配置）

- `GET /api/media/config` 接入 `LinasApi.mediaConfig()`，普通用户只读 `inboxShare` 与
  `autoOrganize`（不展示服务器绝对路径）；
- 「我的 → 服务器信息」新增「媒体整理」区：自动整理开关；开启时显示收件箱共享名，
  为空则提示尚未映射到共享；接口失败不影响健康/基本信息的展示（保留旧值）。

### P62 落地点（远程桌面地址簿）

- `GET /api/rdesk/addressbook` 接入 `LinasApi.rdeskAddressBook()`；
  `RdeskAddressEntry`/`RdeskAddressBookResponse` 模型（id/alias/hostname/platform/note/tags/在线会话态）；
- 远程桌面设备页在原设备列表下方新增「地址簿」分组（失败不影响设备列表），
  条目复用设备行（标题/ID/在线状态/会话中）并可直接连接（有免密 hash 免密码，否则弹密码框）；
- 空状态判断同时考虑地址簿；设备行抽成私有 `RdeskPeerRow`。

### P63 落地点（挂载点搜索）

- `GET /api/mounts/search?mount=&path=&q=&limit=` 接入 `LinasApi.mountSearch()`；
  挂载点 browsed 目录工具栏显示搜索按钮（此前只对非挂载根显示）；
- `FilesViewModel.submitSearch` 按当前根分流：挂载根走挂载搜索并把命中路径拼上搜索起点前缀，
  否则仍走 `/api/files/search`；错误（如非本地文件夹驱动的「不支持递归搜索」）走错误条；
- 搜索页占位/空提示区分网盘与挂载点；
- `MountSearchEntry`/`MountSearchResult` 模型。

### P64 落地点（远控设备管理）

- `LinasApi` 新增 `rdeskSetAlias(id, alias)`（`/api/rdesk/alias`）、
  `rdeskDeletePeer(id)`（`/api/rdesk/peers/delete`，`{ids:[id]}`）与
  `rdeskAddressBookDelete(id)`（`/api/rdesk/addressbook/delete`，`{ids:[id]}`）；
  owner 可管理自己的设备（服务端权限同 Web：owner 或管理员）。
- 远控设备行与地址簿行右上角加「⋮」菜单：
  - 注册表设备：重命名（空别名清除）、移除（确认框提示免密凭据一并清除，重新上线会再次注册）；
  - 地址簿条目：移除（确认框提示不影响被控端）。
- `RdeskDevicesViewModel` 新增 busy 与三个操作方法，成功后重拉列表；失败走错误条。

### P65 落地点（挂载授权码换令牌）

- `LinasApi` 新增 `mountAliyunToken` / `mountBaiduToken` / `mountQuarkToken`：
  分别 POST `/api/mounts/{aliyun,baidu,quark}/token`，请求体与网页端一致
  （阿里云盘 `clientId/clientSecret/code/redirectUri`、百度 `appKey/secretKey/code`、
  夸克 `appId/signKey/code/redirectUri`），解析 `{refreshToken, accessToken?, expiresIn}`；
- 挂载编辑弹窗在阿里云盘/百度网盘/夸克驱动下提供「授权码（code）」输入与「换取并填入令牌」：
  校验当前表单必填字段后请求，成功后把 `refreshToken`（以及非空 `accessToken`）写入对应字段，
  失败显示错误且不清空表单；换取中禁用驱动切换与按钮，防止结果串到其它驱动。

### P66 落地点（夸克公共应用授权）

- `LinasApi` 新增 `mountQuarkAgentStart()`（POST `/api/mounts/quark/agent/start`）与
  `mountQuarkAgentPoll(session)`（GET `/api/mounts/quark/agent/poll?session=`）：
  返回 `{session,url,deviceId}` 与 `{status,refreshToken,accessToken,deviceId,detail}`；
- 夸克驱动表单补充 `redirectUri` 与 `deviceId` 字段（此前授权码换令牌缺少回调地址，公共授权
  需要持久化设备 ID）；`MountsViewModel` 增加 `startQuarkAgent()` / `pollQuarkAgent()` 包装；
- 夸克编辑弹窗新增「公共应用授权（推荐，无需 AppID/SignKey）」区：
  - 「生成授权链接」调 start，自动尝试用浏览器打开授权页并保留「打开夸克授权页」入口；
  - `LaunchedEffect` 每 1.5 秒轮询（网络失败改 2.5 秒重试），`waiting` 显示等待，
    `ok` 时自动填入 `refreshToken`（及可选 `accessToken`、`deviceId`）并清空自有应用字段，
    `expired`/`error` 停止并提示；离开弹窗、切换驱动或重新生成时取消旧轮询；
  - 成功后按钮恢复为「生成授权链接」，提示保存挂载；
- 自有应用「授权码换取令牌」成功后清空 `deviceId` 与 `renewApi`，避免与公共授权模式混用；
  两种授权进行中互斥禁用按钮。

### P67 落地点（单集缩略图）

- `LinasApi.episodeThumbUrl(item)` 接入 `/api/videos/episode-thumb?id=`，只对
  `kind=episode` 且 `hasPoster` 的条目返回地址（避免无封面的 404 占位）；
- 剧集详情每集左侧显示 96dp 宽 16:9 圆角缩略图，URL 在进入列表时附 `r=<时间戳>`
  破坏 Coil 缓存（服务端首次回剧集海报并异步抽帧，重进列表即可看到单集画面）；
  无封面的条目保持原文字行布局。

### P68 落地点（相册灯箱预览图）

- `LinasApi.mediaPreviewUrl(item)` 接入 `/api/media/preview?src=`：服务端生成长边
  ≤ `previewSize`（默认 2560）的渐进式 JPEG，小图/GIF 直通原文件；
- 相册灯箱大图优先加载预览图，减少超大照片的解码内存与等待；`AsyncImage.onError`
  时按条目切换到原文件 `/api/media/file` 兜底（不支持预览的格式或生成失败仍可看原图）；
- 灯箱翻页仍按条目 `path` 保存回退状态，切换图片不会把兜底状态带到下一张。

### P69 落地点（会话自动续期）

- `LinasApi.refresh()` 接入 `POST /api/refresh`，读取 `{expiresIn,expireAt}`（续期
  同一令牌，不改变令牌本身；有效会话在启动时恢复为完整 `sessionTtl`）；
- 启动恢复会话时先续期再探测 `/api/profile`：续期返回 401 直接清会话回登录页；
  网络临时失败仍保留令牌，与原「探测失败不误清」行为一致；
- `AppRoot` 监听前台 `ON_START` 调用 `AppViewModel.refreshSession()`：回到前台即续期，
  并发时去重；已失效（401）退回登录页并提示「会话已过期，请重新登录」，其它失败静默，
  下次回前台再试（会话有效期默认 24 小时，见 /api/profile）。

### P70 落地点（外部图库内新建文件夹）

- `LinasApi.mediaLibMkdir(lib, name)` 接入 `POST /api/media/libs/folder`
  `{lib,name}`，支持子路径（如 `2026/春节`），服务端按图库写权限（`CanWriteLib`）校验；
- 相册顶部工具条仅在选中外部图库（`selectedLib != null`）时显示「新建文件夹」，
  弹窗输入名称后创建；成功后提示并调用 `POST /api/media/scan` 自动扫描收录媒体，
  失败（如无写权限 403、路径非法 400）走统一错误提示；
- 普通用户的 `/api/media/libs` 响应不下发 ACL/写权限标记，入口对选中图库可见，
  服务端拒绝时提示错误（与网页端行为一致）。

### P71 落地点（大图信息条分辨率）

- `MediaItem` 补齐服务端 `/api/media` 下发的 `width`/`height`（已按 EXIF 方向校正，
  老记录缺失为 0）；
- `mediaCaption()` 在有尺寸时追加 `宽×高`（如 `4032×3024`，位于拍摄时间与坐标之间），
  缺失尺寸的条目自动省略该段；同步补充 `MediaGroupingTest` 覆盖。

### P72 落地点（相册列表排序）

- `LinasApi.media()` 增加 `order` 参数，按服务端口径传 `time_desc` / `time_asc` /
  `name` / `size_desc`（默认 `time_desc`）；
- 相册搜索行新增排序下拉（「最新 / 最早 / 名称 / 大小」），切换后清空列表并从第一页重拉；
  并发响应按当前 `order` 校验，旧排序的结果会被丢弃；
- 收藏视图使用独立接口 `/api/media/favorites`（服务端固定顺序），不显示排序入口；
  `clearFilters()` 不重置排序；`MediaGroupingTest` 补充排序标签映射断言。

### P73 落地点（相册原文件下载）

- `AppContainer` 暴露 `appContext` 供系统服务使用；
- `MediaViewModel.download(item)` 用 `DownloadManager` 请求 `/api/media/file?path=...`，
  附 `Authorization: Bearer`（与文件/备份下载一致），保存到公共「下载」目录并显示完成通知；
- 大图灯箱顶栏与录像播放顶栏新增「下载」按钮，下载的是原始文件而非预览图；
  未登录/系统下载服务不可用时走统一错误提示。

### P74 落地点（按日与 AI 场景相册）

- 相册筛选面板的分组方式改为可横向滚动的选项条，在原有「按日期 / 按地点 / AI 标签」
  基础上新增「按日」（`by=day`，键为 `YYYY-MM-DD`，走 `/api/media?album=`）与
  「AI 场景」（`by=scene`，走 `/api/media?ai=scene:<key>`），与服务端已有分组口径一致；
- 新选项复用既有 `/api/media/albums` 与列表加载逻辑，无需额外接口；已选相册在筛选
  激活条上照常显示并可一键取消。

### P75 落地点（文件搜索结果分页）

- `FilesViewModel.loadMoreSearch()` 按已加载条数作为 `offset` 调
  `/api/files/search?share=@private&offset=&limit=100`，结果追加到 `searchHits`；
  响应前校验搜索页仍打开且关键字/目录未变，切换搜索后旧响应丢弃；
- 搜索结果列表底部在 `已加载 < total` 时显示「加载更多（n/total）」，加载中显示进度条；
  挂载点搜索（`/api/mounts/search` 无 offset 参数）不提供分页，超出时提示缩小搜索范围。

### P76 落地点（相册手动上传收件箱）

- 抽出公共的 `readPickedFile(resolver, uri)`（`ui/common/UploadPicker.kt`），文件页上传与
  相册上传共用系统文件选择器的显示名/大小读取；
- 相册工具条新增「上传到相册」（收藏视图隐藏）：系统文件选择器可多选 `image/*`/`video/*`，
  `MediaViewModel.uploadToInbox()` 先取 `/api/media/config` 的 `inboxShare`，再逐个
  `PUT /api/files/upload?share=<inboxShare>&path=<文件名>`，由服务端按拍摄时间归档；
- 上传期间按钮显示「上传中 n/total」并禁用重复进入，完成后提示成功/失败数量；
  未配置收件箱共享时提示错误；单文件整传（不走分块/断点续传）。

### P77 落地点（文件页多选上传）

- 文件页上传入口改为系统文件选择器多选（`OpenMultipleDocuments`），
  `FilesViewModel.upload(uris)` 逐个顺序上传；大文件仍按原有规则走分块/断点续传，
  其余走整文件 PUT，单个文件失败不中断后续文件，最后汇总成功/失败数量；
- 上传期间禁用上传按钮，进度条显示当前文件名与百分比；整文件 PUT 没有字节回调，
  显示不确定进度条与当前文件名；`finally` 中统一复位上传状态。

### P78 落地点（相册按路径分组）

- 筛选弹窗的相册分组新增「按路径」，调用 `/api/media/albums?by=path` 获取各目录分组；
- 选中后 `/api/media` 以 `dir=<目录>` 精确过滤，`LinasApi.media()` 增加 `dir` 参数；
- 分组键是完整目录路径，筛选激活条按原样显示并支持一键取消。

### P79 落地点（文件页多选批量下载）

- 目录多选工具条新增「下载」：文件按原文件入队 `DownloadManager`，目录按 ZIP 打包下载，
  一次统一提示「已开始下载 N 项」；沿用文件页 Android 9 及以下的存储权限申请；
- `enqueueDownload()` 返回是否成功入队并支持 `notify=false`，批量入口按入队成功数汇总；
- 批量下载不自动退出多选以外的失败重试/重名处理，保持与单文件下载一致。

### P80 落地点（相册批量下载与下载权限）

- 相册多选工具条新增「下载」：`MediaViewModel.batchDownload()` 为选中条目逐个入队
  `DownloadManager`（Bearer 头、保存到系统「下载」目录），完成后退出多选并提示数量；
- 抽出 `enqueueMediaDownload()` 供单个/批量下载共用；
- 相册单图、录像播放器和批量下载统一在 Android 9 及以下申请 `WRITE_EXTERNAL_STORAGE`
  后再入队，与文件页下载权限逻辑一致；拒绝授权时不发起下载。

### P81 落地点（文件页多选批量移动）

- 目录多选工具条在可写且非挂载点根时显示「移动」：`FilesViewModel.moveSelected()`
  逐个 `POST /api/files/move`，跳过已在目标目录的项和移入自身/子目录的文件夹；
- 复用 `MoveDialog`，显示主体由单个 `entry` 改为 `subject` 文本（单个显示文件名、批量显示「已选 N 项」）；
- 汇总成功/跳过/失败数并退出多选刷新目录，首个失败原因写 `error`。

### P82 落地点（相册批量收藏自定义标签）

- 相册多选工具条点「收藏」先弹标签输入框（`FavoriteTagDialog` 抽到 `ui/common`，
  与文件收藏共用 `parseFileTags()`），确认后把标签传 `MediaViewModel.batchFavorite(favorite, tags)`；
- 取消收藏仍直接调用不带标签的 `batchFavorite(false)`；空标签归入服务端「默认」；
- 提交成功后的列表与计数更新逻辑不变。

### P83 落地点（视频播放器倍速）

- 视频顶栏新增「倍速」：0.5x / 0.75x / 1.0x（原速）/ 1.25x / 1.5x / 2.0x，
  `exoPlayer.setPlaybackSpeed(speed)`；当前非原速时按钮显示 `1.5x` 等实际值；
- 倍速状态按条目 `remember(item.kind, item.id)`，切上/下一集自动回 1.0x；仅视频条目显示入口。
  （P89 起改为本机持久化，见下）

### P84 落地点（相册灯箱编辑收藏标签）

- `FavoriteTagDialog` 增加 `initial` 参数并预填已有标签；灯箱顶栏在已收藏时显示「标签」，
  确认后 `MediaViewModel.setFavoriteTags()` 调 `/api/media/favorite {favorite:true,tags}`；
- 本地同步更新条目标签；收藏视图下重新拉取标签列表与当前列表，避免旧标签过滤残留。

### P85 落地点（影视列表标记已看/未看）

- `VideoRow`、`EpisodeRow`、`AudioRow` 末尾加 ⋮ 菜单「标记已看/未看」（音乐为已听/未听），
  调用 `/api/videos/progress`（`ProgressBody` 增加 `watched`，默认 false 不影响原进度上报）；
- `VideosViewModel.setWatched()` 标记已看时写 `positionMs=durationMs, watched=true`，
  未看时写 `positionMs=0, watched=false`，并同步更新列表与剧集详情中的该条目；
- 影视行在 `watched` 时显示「已看完」，音乐行显示「已听完」。

### P86 落地点（文件收藏编辑标签）

- 文件收藏列表条目 ⋮ 新增「编辑标签」，复用带 `initial` 的 `FavoriteTagDialog` 预填原标签；
- `FilesViewModel.retagFavorite()` 调 `/api/files/favorite {favorite:true,tags}` 并刷新收藏列表与标签计数。

### P87 落地点（回收站多选批量操作）

- 回收站顶栏可进入「多选」：按 `share/id` 作为唯一 key 选择可写条目，支持全选/取消全选；
- `TrashViewModel.restoreSelected()/purgeSelected()` 逐项调用 `/api/trash/restore|purge`，
  汇总成功/失败数并刷新列表，首个失败原因写 `error`；批量还原/彻底删除前均有确认弹窗；
- 只读条目不可选；退出多选或操作完成后清空选择。

### P88 落地点（剧集全部标记已看/未看）

- 剧集详情标题行新增「全标已看/全标未看」（全部集 watched 时切为「全标未看」）；
- `VideosViewModel.setEpisodesWatched()` 逐集调用 `/api/videos/progress` 写
  `watched` 与对应 `positionMs`，成功后同步剧集详情及列表中匹配条目，失败集保留原状态并提示失败数。

### P89 落地点（播放倍速持久化）

- 视频倍速写入本机 `SharedPreferences("linas_player")` 的 `speed`（0.5–2.0 范围校验），
  切换集数与重启 App 后沿用上次选择；音乐条目仍不显示倍速入口。

### P90 落地点（离线下载筛选/排序/分页）

- `LinasApi.downloads()` 增加 `status/sort/order` 参数；`DownloadsUiState` 记录当前筛选、排序、
  服务端总数与加载更多状态；列表按 100 条一页请求，底部「加载更多」按 `offset` 追加并去重；
- 顶部状态筛选（全部/下载中/已暂停/已完成/失败/已取消/排队中/获取元数据/整理文件）与
  排序菜单（最新/最早/名称/大小/进度/速度）切换时重置到第一页；
- 筛选或排序变化后丢弃旧请求结果；列表刷新/轮询保留已加载页数，并继续通过 WS 事件与
  3 秒轮询更新当前页任务；`downloadSortParams()/downloadSortLabel()` 由单测覆盖。

### P91 落地点（新建离线下载高级选项）

- 新建下载弹窗增加可展开的「高级选项」：下载限速（KB/s，0=默认跟随全局）、BT 上传限速、
  HTTP User-Agent / Referer / 完成后的 SHA-256 校验、BT 顺序下载与完成后继续做种；
- `DownloadOptions` 与 `LinasApi.createDownload()` 透传 `sequential/downloadLimit/uploadLimit/
  seedAfterComplete/userAgent/referer/sha256`；做种分享率/时长沿用服务端配置（不传 `-1` 之外的值），
  `btDataDir` 仅管理员，客户端不接；
- 客户端提交前校验限速为非负整数（防止 KB/s→字节/秒溢出）、SHA-256 为 64 位十六进制并转小写，
  非法时禁用「添加」；按任务类型只提交对应字段（HTTP 不传 BT 选项，BT 不传请求头/校验值）；
  `kbpsToBytes()/normalizeSha256()` 由 `DownloadQueryTest` 覆盖。

### P92 落地点（分块上传跨进程恢复）

- `UploadResume` + `LinasApi.uploadResumable(resume=..., onSession=...)` 支持复用已有 uploadId，
  首次 init 后回调会话信息；失败不再自动取消服务端会话，由调用方决定保留或清理，并新增公开
  `cancelUpload()` 供「放弃」/退回整文件覆盖时调用；
- `PendingUpload`（uploadId/rootKey/path/name/size/chunkSize/offset/expiresAt/uri）与
  `UploadSessionStore`（SharedPreferences `linas_upload_session`）持久化当前分块会话；
  URI 通过 `takePersistableUriPermission` 持久读权限，清理时 `releasePersistableUriPermission`；
- 文件页顶部在非上传状态显示「未完成上传：名称 · 已传 x%」，提供「继续/放弃」：
  - 继续走 `resumePending()`，复用会话与 offset；网络/5xx 失败保留待续传，404/410（过期）或
    其它 4xx 清理；409（目标已存在）取消会话并退回整文件 PUT 覆盖；
  - 放弃尽力 `DELETE /api/files/upload/{id}` 并释放本地记录与 URI 权限；
- 上传进度每完成一块更新本地 offset；批量上传中途出现可续传失败时保留该会话并停止后续文件；
  `PendingUpload.isUsable()` 的过期/字段校验由 `UploadSessionTest` 覆盖。

### P93 落地点（离线下载做种上限与详情回显）

- `DownloadOptions` 增加可空 `seedRatioLimit: Double?`/`seedTimeLimit: Int?`，null 序列化为 JSON
  `null`，服务端 `ParseCreateBody` 仅按数字读取，因此留空不发送数值即沿用全局；
  仅在 BT 任务提交这两个字段（HTTP 忽略，服务端不报负数错误）；
- 新建弹窗 BT 高级选项增加「做种分享率上限」（非负小数，留空=全局，0=不限）与
  「做种时长 小时/分钟」（留空=全局，0=不限）；本地校验非法/溢出（`parseSeedRatio`/
  `parseSeedTimeLimit`，由 `DownloadQueryTest` 覆盖），非法时禁用「添加」；
- `DownloadDetail` 增加 `userAgent/referer/sha256` 可空字段；详情展示 BT 做种上限
  （`seedLimitText`：负值=全局，0=不限，否则比例两位小数/时长小时分钟）与存在的
  UA/Referer/SHA-256。

### P94 落地点（照片备份仅充电时上传）

- `BackupPrefs.chargingOnly`（SharedPreferences `linas_backup` 的 `charging_only`）持久化开关；
- `PhotoBackup.constraints()` 增加 `setRequiresCharging(chargingOnly)`，周期任务用 `UPDATE`
  更新约束、立即任务重建请求，切换后已排队工作项按新约束执行；
- `BackupUiState.chargingOnly` + `BackupViewModel.setChargingOnly()` 落盘并
  `PhotoBackup.reconcile()`；照片备份页「仅充电时上传」开关（未接电源时等待充电再传）。

## 6. 未定事项

- 应用包名（当前 `com.linas.client`）与发布签名方式。
- 是否做平板/横屏自适应（文件表格视图）。
- 照片备份与 `/api/sync/v1` 的关系（当前是独立上传 + 本地游标，不做服务端去重）。
- 远控是只做主控端，还是同时提供被控能力。

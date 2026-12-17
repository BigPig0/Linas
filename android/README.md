# Linas Android 客户端

Linas NAS 的原生 Android 客户端（Kotlin + Jetpack Compose），普通用户视角：
登录、浏览文件、上传/下载、新建目录、重命名、删除、相册、影视/音乐播放、
离线下载、分享链接。服务端**零改动**，全部走既有 REST API（`../doc/api.md`）。

这不是 `client/` 目录里那个 C++/xamlui 桌面端的移植——xamlui 的 Android 后端目前
只是骨架，因此 Android 端独立用 Kotlin 实现；只有远程桌面模块通过 NDK 复用
`client/core` 的协议代码（见 `../doc/android_client_plan.md`）。

## 构建

前置：

- JDK 17（AGP 8.7 基线）
- Android SDK：`platforms;android-35`、`build-tools;35.0.0`、`platform-tools`
- NDK（远程桌面必需，建议 r27+；AGP 会用 SDK 里已安装的版本）+ CMake
  （`sdkmanager "ndk;27.0.12077973" "cmake;3.22.1"`）。SDK 里装了多个 NDK 时
  可在 `app/build.gradle.kts` 指定 `ndkVersion`。

```bash
# 1) 指定 SDK（三选一）
export ANDROID_HOME=$HOME/Android/Sdk        # 或写 local.properties: sdk.dir=...
# 2) 构建
cd Linas/android
./gradlew :app:assembleDebug
# 3) 安装（真机）
adb install -r app/build/outputs/apk/debug/app-debug.apk
# 4) JVM 单元测试（纯逻辑：路径/指纹/序列化/格式化/相册分组）
./gradlew :core-api:testDebugUnitTest :app:testDebugUnitTest
```

首次构建会下载 Gradle 8.9 与依赖（约 1GB）；`gradle.properties` 已按低内存机器
调过（`-Xmx1536m`、`-Dorg.gradle.parallel=false`、Kotlin 编译在进程内）。

版本锁定在 `build.gradle.kts`：AGP 8.7.3 / Gradle 8.9 / Kotlin 2.0.21 /
Compose BOM 2024.10.01 / OkHttp 4.12.0 / kotlinx-serialization 1.7.3 /
Coil 2.7.0 / Media3 1.4.1 / WorkManager 2.9.1。`compileSdk=35`、`minSdk=26`、`targetSdk=35`。

## 服务器地址与 HTTPS

- 登录页只填 `IP:端口` 也会自动补 `http://`。
- Android 9+ 默认禁止明文流量：`res/xml/network_security_config.xml` 允许明文，
  方便局域网 NAS；公网部署请用服务端 TLS（`USE_TLS` + `tlsRedirectPort`）。
- **自签证书**：App 默认只信任系统 CA。握手失败时登录页提供「查看并信任服务器证书」，
  核对 SHA-256 指纹后按指纹固定（TOFU），详见下方「自签证书」一节。

## 目录结构

```
android/
  app/        应用壳：登录 / 文件 / 相册 / 影视 / 下载 / 我的（含照片备份、分享链接、远程桌面）
    src/main/cpp/          远控 JNI 桥 + 随包编译的 nanopb（liblinasrd.so）
  core-api/   REST 客户端（OkHttp + kotlinx.serialization）、WS 事件流与令牌存储
```

远控原生库只编 `client/core` 的会话部分（`rdesk_link` / `rdesk_session` /
`ws_client` / `net` / `random` + 已入库的 `proto/gen/*.pb.c`），不含
`http_client`/`linas_api`，因此**不需要 OpenSSL 与 cJSON**，只支持 `ws://`
（与远控原生层不支持 TLS 一致）。ABI 只编 `arm64-v8a` 与 `x86_64`。

`core-api` 里两个关键约定（对齐服务端实现，容易踩）：

- `@private` 等网盘/共享根 → `/api/files*`；
- `mount:<id>` 本地文件夹根 → `/api/mounts/*`（`/api/files` 不解析 `mount:`）。

令牌用 Android Keystore 的 AES-GCM 加密后存 SharedPreferences（不上传、不明文）。

## 当前范围（P0–P48）

已实现：

- 登录（含两步验证 `/api/login/2fa`）、令牌持久化、启动时校验 `/api/profile`、退出登录
- 位置列表（`/api/files/roots`，含本地文件夹与只读标记）
- 目录浏览（返回键逐级返回）、空目录提示
- 下载：系统 DownloadManager + Bearer 头，保存到「下载」目录并显示通知
- 上传：系统文件选择器；网盘/共享的新文件 ≥4 MB 走分块上传
  （`upload/init` + `PATCH` + `complete`，失败按服务端 offset 续传），其余流式 PUT；
  上传中显示文件名与百分比
- 新建目录、重命名、删除（文件进回收站）；目录打包下载（ZIP，网盘/本地文件夹都支持）
- 文件搜索（本人网盘：位置页搜整个网盘，网盘目录页搜当前目录；结果点目录跳转、点文件下载）
- 文件收藏：「位置」页星标进入收藏列表（按标签过滤、默认/自定义标签），目录 ⋮「收藏…」
  填标签，收藏页可取消收藏；条目点目录进入、点文件下载
- 文件历史版本（网盘）：文件 ⋮「历史版本…」查看版本列表，可下载指定版本或恢复为历史版本
- 相册：照片/视频切换、图库筛选、人物筛选（人脸聚类头像，人物条「管理」可改名/合并）、按月分组（可关）、
  相册搜索与筛选（关键字/格式/仅带定位/日期/地点（城市或 ~1km 网格）/AI 标签）、
  多选批量收藏、三列缩略图（录像带播放角标与时长）、滚动翻页、全屏大图（原文件）与录像播放（原文件）、
  收藏视图（按标签过滤，全屏里点心形收藏/取消，收藏时归入当前标签）
- 影视/音乐：切换、海报与列表、续播位置、ExoPlayer 播放；
  影视/音乐搜索，影视可按最新/评分/年份/标题排序与类型/年份筛选（分面来自服务端）；
  影视页顶部显示库状态（扫描进度、电影/剧集条目数）并可手动「重新扫描」；
  多个库路径时可按路径筛选（列表/剧集/专辑分组都支持）；
  影视页快捷视图（全部 / 剧集 / 继续观看 / 最近播放 / 片单），剧集列表（可搜索、按最新/名称/评分/集数排序）与详情选集
  （按季/集列集、剧集片单），播放器可加入/移出片单、剧集有「下一集」按钮；
  音乐页按专辑/歌手分组浏览（点击查看分组内曲目）、「继续收听 / 最近播放」快捷视图、
  曲目行显示收听进度，播放器可上一首/下一首并自动续播、播放模式（顺序/循环/随机/单曲）、显示歌词
  （LRC 同步高亮，支持在线搜歌词）；字幕选择（外挂 + 内嵌文本，图形字幕跳过）、
  容器多音轨切换、画质档位（原画/720p/1080p），默认音轨解不了时自动改「视频直通 + 音频转 AAC」
- 相册录像播放器可「转封装」为 MP4 或「压缩…」（选高度与码率，libx264+AAC 重编码），
  后台处理中会禁用按钮，完成/失败由 WS 事件提示
- 播放器「ⓘ」可看 TMDB 演职员、预告片（跳转浏览器）与相似推荐（需服务端启用刮削），
  并可「刷新元数据」或「手动匹配」（按名称/年份搜候选并应用，剧集=整剧）
- 播放失败自动回落 `/api/videos/transcode`；每 10 秒上报进度
- 离线下载：HTTP 直链/磁力、目标位置与子目录、暂停/继续/重试/取消/删除、
  全部暂停/继续与清理终态任务（`/api/downloads/batch`）、任务详情（完整来源/路径/时间、
  单任务限速、BT 文件勾选、peer 与 tracker），
  进度靠 `/ws` 的 `download.*` 事件实时刷新，断线时 3 秒轮询兜底
- 分享链接：文件/目录菜单直接创建（口令、永久/7 天/30 天/自定义 1–365 天），
  「我的 → 分享链接」统一复制与撤销，点条目看详情（状态、创建/到期时间、下载次数）；
  挂载点内条目也可创建免登录分享（可设口令/有效期/最大下载次数），列表单列「挂载点分享」分组；
  挂载点目录可发起离线下载（http/https）并查看/取消/删除任务；
  挂载条目可「转存到我的空间」或「复制/移动到挂载」（同/跨挂载，复制或移动），
  挂载目录可「从网盘上传」多条相对路径，并在「传输任务」查看进度/失败原因（进行中自动刷新）；
  其他设备改动文件时当前目录按 `fs.change` 自动刷新
- 照片自动备份：「我的 → 照片备份」开启后，拍照/截图后自动上传到选定网盘/共享根，
  按「年-月」分目录（首次开启会按时间顺序补传已有照片）；可选仅 Wi-Fi、立即备份、
  重新备份全部，显示上次时间与最近错误
- 远程桌面：「我的 → 远程桌面」列出本服务器登记的电脑（`/api/rdesk/peers`，
  普通用户只看自己的设备），有免密凭据直接连、没有则输密码；VP8 画面用
  MediaCodec 解到 SurfaceView，轻点=左键、拖动=按住左键、「右键」开关=右键、
  双指捏合=本地缩放（工具条「1:1」还原）、右侧按钮滚动、「键盘」可发送任意文本（含中文）；
  多显示器切换（状态条下拉）、剪贴板双向同步（工具条开关，前台生效）、远端声音播放（Opus）
- 回收站：「我的 → 回收站」按根分组列出 `/api/trash/all`（网盘 + 可读共享，
  时间倒序），可还原到原位置、彻底删除单条或清空某个根的回收站
- 账号安全（「我的」）：修改密码（其它会话自动下线）、登录设备（查看在线会话并踢下线）、
  两步验证（查看/启用 TOTP：展示密钥与链接、验证码确认、一次性恢复码；口令+验证码关闭）、
  API 令牌（只读/完全访问、可选有效期，创建时一次性显示完整令牌，可撤销）
- 外观（「我的 → 外观」）：主题跟随系统/浅色/深色，选择只存本机

未实现（按 `../doc/android_client_plan.md` 的阶段推进）：

- 播放：投屏（需 Google Cast，自建 NAS 场景不适用）

## 自签证书

App 默认只信任系统 CA。若服务器用自签证书（https），登录会提示证书无法验证：
点「查看并信任服务器证书」，把弹框里的 SHA-256 指纹与服务器上
`openssl x509 -noout -fingerprint -sha256 -in <证书>` 的输出核对一致后再信任。
信任按 `host:port` + 证书指纹记录；服务器换证书或换地址会重新询问。

## 约定

- 路径/名称一律 URL 编码（`+` 换成 `%20`），服务端按 form-urlencoded 解析。
- 上传必须已知文件长度（服务端按声明长度接管请求体）；SAF 拿不到大小时会提示失败。
- 下载重名文件由 DownloadManager 处理；若目标已存在可能失败，后续改用 MediaStore。
- 媒体 GET 用 `Authorization` 头而不是 `?ticket=`：票据默认 30 分钟，长片会中途失效。
  Coil 与 ExoPlayer 都复用 `HttpEngine` 里的带令牌拦截器的 OkHttp 客户端。
- WS（`/ws`）同样用请求头鉴权（服务端支持 `?token=` 只是给浏览器用）。
  事件流只由界面订阅者驱动：无人订阅 5 秒后断开，异常时 3 秒重连。
- 离线下载的目标位置来自 `/api/downloads/roots`，与 `/api/files/roots` 是两份清单；
  分享链接只支持网盘/共享根，本地文件夹（`mount:`）根不出现该菜单项。
- 照片备份的游标是 `(DATE_ADDED, _ID)`：同一秒可能有多张照片，只比秒会在批次边界漏图。
  观察者只是加速，周期任务（6 小时）兜底；`mount:` 根不支持自动备份。
- 分块上传只用于网盘/共享根的新文件（≥4 MB）；覆盖已有文件仍走整文件 PUT，因为分块会话是
  「新建」语义（`baseVersion=0`，同名会 409）。失败重试可按 409 响应里的 `offset` 续传，
  但 App 重启后不会自动续传（`uploadId` 未持久化）。
- 回收站条目是「删除批次」：`id` 形如 `YYYYMMDD-HHMMSS[-N]`，还原/彻底删除必须同时带
  `share`（根 key）与 `id`；`/api/trash/all` 已把两者合在一起返回。清空某个根用
  `POST /api/trash/purge` + 空 `id`。本地文件夹（`mount:`）没有回收站；保留期清理
  （`/api/trash/prune`）是管理员接口，客户端不接。
- 远控只声明 VP8 解码能力，被控端会按 VP8 推流；分辨率从 VP8 关键帧头取，
  切换显示器/缩放时自动重建解码器。触摸坐标按这个分辨率换算成远端像素。
  鼠标掩码是 `type | (button << 3)`，滚轮用 `type=3` 且增量放 `y` 轴；
  远程桌面目前只支持 `http`（原生库未带 TLS，`https` 部署会提示不支持）。

# Linas Android 客户端

Linas NAS 的原生 Android 客户端（Kotlin + Jetpack Compose），普通用户视角：
登录、浏览文件、上传/下载、新建目录、重命名、删除、相册、影视/音乐播放、
离线下载、分享链接。服务端**零改动**，全部走既有 REST API（`../doc/api.md`）。

这不是 `client/` 目录里那个 C++/xamlui 桌面端的移植——xamlui 的 Android 后端目前
只是骨架，因此 Android 端独立用 Kotlin 实现；只有后续的远程桌面模块才会通过 NDK
复用 `client/core` 的协议代码（见 `../doc/android_client_plan.md`）。

## 构建

前置：

- JDK 17（AGP 8.7 基线）
- Android SDK：`platforms;android-35`、`build-tools;35.0.0`、`platform-tools`
- 不需要 NDK（当前范围不含远控）

```bash
# 1) 指定 SDK（三选一）
export ANDROID_HOME=$HOME/Android/Sdk        # 或写 local.properties: sdk.dir=...
# 2) 构建
cd Linas/android
./gradlew :app:assembleDebug
# 3) 安装（真机）
adb install -r app/build/outputs/apk/debug/app-debug.apk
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
- **自签证书暂不支持**：App 只信任系统 CA。Android 7+ 用户手动安装的 CA 对 App
  不生效，所以自签 HTTPS 会握手失败——这是下一步要补的信任流程。

## 目录结构

```
android/
  app/        应用壳：登录 / 文件 / 相册 / 影视 / 下载 / 我的（含照片备份、分享链接）
  core-api/   REST 客户端（OkHttp + kotlinx.serialization）、WS 事件流与令牌存储
```

`core-api` 里两个关键约定（对齐服务端实现，容易踩）：

- `@private` 等网盘/共享根 → `/api/files*`；
- `mount:<id>` 本地文件夹根 → `/api/mounts/*`（`/api/files` 不解析 `mount:`）。

令牌用 Android Keystore 的 AES-GCM 加密后存 SharedPreferences（不上传、不明文）。

## 当前范围（P0 + P1 + P2 + P3 + P4）

已实现：

- 登录（含两步验证 `/api/login/2fa`）、令牌持久化、启动时校验 `/api/profile`、退出登录
- 位置列表（`/api/files/roots`，含本地文件夹与只读标记）
- 目录浏览（返回键逐级返回）、空目录提示
- 下载：系统 DownloadManager + Bearer 头，保存到「下载」目录并显示通知
- 上传：系统文件选择器，流式 PUT（`/api/files/upload`、`/api/mounts/upload`）
- 新建目录、重命名、删除（文件进回收站）
- 相册：图库筛选、三列缩略图、滚动翻页、全屏大图（原文件）
- 影视/音乐：切换、海报与列表、续播位置、ExoPlayer 播放
- 播放失败自动回落 `/api/videos/transcode`；每 10 秒上报进度
- 离线下载：HTTP 直链/磁力、目标位置与子目录、暂停/继续/重试/取消/删除，
  进度靠 `/ws` 的 `download.*` 事件实时刷新，断线时 3 秒轮询兜底
- 分享链接：文件/目录菜单直接创建（口令、7/30 天有效期），「我的 → 分享链接」里
  统一复制与撤销；其他设备改动文件时当前目录按 `fs.change` 自动刷新
- 照片自动备份：「我的 → 照片备份」开启后，拍照/截图后自动上传到选定网盘/共享根，
  按「年-月」分目录（首次开启会按时间顺序补传已有照片）；可选仅 Wi-Fi、立即备份、
  重新备份全部，显示上次时间与最近错误

未实现（按 `../doc/android_client_plan.md` 的阶段推进）：

- 分享链接的自定义有效期与访问统计详情页
- 相册：收藏/标签、按日期或人物分组、视频缩略图
- 播放：字幕、音轨/清晰度切换、投屏
- 断点续传（`/api/files/upload/init` + `PATCH` + `/complete`）
- 回收站视图与恢复
- 远程桌面（NDK 复用 `client/core`）
- 自签证书信任、单元测试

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

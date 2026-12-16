# Linas

## 地址

* https://github.com/BigPig0/Linas
* https://gitee.com/BigPig0/Linas

## 说明

Lithium NAS —— 私有 NAS 系统的功能合集。Linas 不是单一程序，而是一组功能模块（媒体库、存储、文件共享、用户认证、元数据、Web API、备份、下载、同步、远程桌面……）以及一组独立可执行程序。每个功能既可单独运行，也可组合在一个进程中（例如 `linas-web`）。

许可证：木兰宽松许可证第 2 版（MulanPSL-2.0）。

## 模块

| 模块 | 说明 |
|---|---|
| `src/core` | 核心框架：应用/模块生命周期、日志、配置、调度、数据库封装 |
| `src/auth` | 用户、角色与认证 |
| `src/metadata` | 媒体元数据存储（SQLite） |
| `src/media` | 媒体库：扫描、签名识别、EXIF、缩略图、索引 |
| `src/video` | 影视/音乐库：扫描、刮削、按需转码、播放进度 |
| `src/storage` | 磁盘发现、存储池/卷管理、配额、SMART、挂载 |
| `src/share` | 文件共享：FTP/FTPS、WebDAV/HTTPS-DAV、SFTP、SMB2 |
| `src/fs` | 文件系统操作、回收站 |
| `src/download` | 下载任务 |
| `src/sync` | 同步 |
| `src/backup` | 备份 |
| `src/mount` | 挂载管理 |
| `src/rdesk` | 远程桌面服务 |
| `src/webapi` | REST Web API、WebSocket 进度推送 |
| `apps/` | 独立程序：`linas-media`、`linas-storage`、`linas-share`、`linas-web`、`linas-rdesk` |
| `client/` | 跨平台客户端（独立 CMake 工程）：`linas-client` 主应用与 `linas-host` 设备代理 |
| `www/` | 内置静态管理前端 |

## 编译

要求：CMake ≥ 3.14、C++20；所有依赖从安装前缀查找（不引用其他项目源码路径）。

依赖顺序：libuv / pugixml / cJSON / mbedtls / sqlite3 / lua / luapp / hiredis / rabbitmq-c / osip → utilc / crypto / util / uvlogplus → uvnetplus / ludb → Linas。

```bash
# Windows（PowerShell）
$ROOT="<源码目录>"; $INSTALL="<安装目录>"
cmake -S $ROOT/Linas -B $ROOT/build/Linas `
      -DCMAKE_INSTALL_PREFIX=$INSTALL -DCMAKE_BUILD_TYPE=Release
cmake --build $ROOT/build/Linas --config Release

# Linux
ROOT=/path/to/code; INSTALL=/path/to/install
cmake -S $ROOT/Linas -B $ROOT/build/Linas \
      -DCMAKE_INSTALL_PREFIX=$INSTALL -DCMAKE_BUILD_TYPE=Release
cmake --build $ROOT/build/Linas -j$(nproc)
```

产物位于 `build/Linas/bin/`。可选编译项：

| 选项 | 默认 | 说明 |
|---|---|---|
| `-DLINAS_WITH_THUMBNAILS=OFF` | ON | `linas-media` 关闭缩略图、不再链接 ffmpeg（体积显著减小；`linas-web` 转码仍依赖 ffmpeg） |
| `-DLINAS_STRIP=OFF` | ON | 保留发布版符号表（默认剥离） |

## 第三方

* libuv：跨平台异步 I/O 与事件循环。https://github.com/libuv/libuv
* uvnetplus：全部网络协议底座。https://gitee.com/ztwlla/uvnetplus
* ludb：数据库访问层。https://gitee.com/ztwlla/ludb
* uvlogplus：日志库。https://gitee.com/ztwlla/uvlogplus
* util：C++ 基础工具库。https://gitee.com/ztwlla/util
* utilc：C 基础工具库。https://gitee.com/ztwlla/utilc
* crypto：哈希/编码算法库。https://gitee.com/ztwlla/crypto
* pugixml：XML 解析。https://github.com/zeux/pugixml
* cJSON：JSON 解析。https://github.com/DaveGamble/cJSON
* mbedtls：TLS / SSH 加密。https://github.com/Mbed-TLS/mbedtls
* SQLite3：元数据与配置存储。https://www.sqlite.org/
* Lua：脚本引擎。https://www.lua.org/
* luapp：Lua 的纯头文件 C++ 扩展（对象绑定与 STL 集成，随 thirdparty 一并构建）。https://gitee.com/ztwlla/thirdparty
* hiredis：Redis 客户端。https://github.com/redis/hiredis
* rabbitmq-c：AMQP 客户端。https://github.com/alanxz/rabbitmq-c
* oSIP：SIP 协议栈。https://www.gnu.org/software/osip/
* ffmpeg：缩略图与转码（可选）。http://ffmpeg.org/
* libtorrent：BT 离线下载引擎（可选）。https://github.com/arvidn/libtorrent

## 部署

Linas 以**目录前缀**方式部署（默认 `/opt/linas`），不依赖包管理器：

```text
<前缀>/
├── bin/     linas-web  linas-share  linas-media  linas-storage
├── conf/    linas.conf  uvlogplus.properties  authorized_keys.d/
├── www/     管理前端
├── doc/     设计/安装/API 文档
├── data/    SQLite、缩略图、缓存
└── log/     滚动日志
```

支持发行包安装（`install.sh --prefix /opt/linas --with-systemd`）或源码构建后 `cmake --install` 到暂存目录再安装。升级只替换 `bin/`、`www/`、`doc/`，保留 `conf/` 与 `data/`。完整步骤见 [doc/install.md](doc/install.md)。

## 配置说明

主配置为 `conf/linas.conf`（INI），主要段落：

| 段落 | 说明 |
|---|---|
| `[Core]` | 模块列表、数据目录、日志等 |
| `[Database]` | 数据库类型与路径 |
| `[Video]` / `[Audio]` / `[Media]` | 影视/音乐/媒体扫描、转码、缩略图 |
| `[Metadata]` | 元数据存储 |
| `[Files]` / `[Download]` / `[Sync]` | 文件、下载、同步 |
| `[Storage]` | 存储池/卷、磁盘 |
| `[Share]` | FTP/FTPS、WebDAV、SFTP、SMB2 端口与 TLS |
| `[Share.<name>]` | 单个共享：`path`、`writable`、`roles` |
| `[Web]` | HTTP 端口、静态目录、鉴权开关 |
| `[Auth]` | 用户与令牌 |
| `[Backup]` / `[Notify]` / `[RDesk]` | 备份、通知、远程桌面 |

日志配置为 `conf/uvlogplus.properties`。模块通过 `[Core] modules` 覆盖默认列表（逗号分隔）；`/api/health` 会返回当前启用的模块。

共享认证：FTP 用 USER/PASS，WebDAV 用 Basic，SFTP 用 SSH 口令或公钥，SMB 用 NTLM 口令。SFTP 公钥目录由 `[Share] sftpAuthorizedKeys` 指定（默认 `./conf/authorized_keys.d`）。

## 使用说明

在 `Linas/` 目录下运行（以使用默认 `./conf/...`）：

```bash
../build/Linas/bin/linas-media      # 扫描 ./media 并索引到 ./data/linas.db
../build/Linas/bin/linas-web        # Web 管理服务 http://127.0.0.1:8080/
../build/Linas/bin/linas-web --config ./conf/linas.conf
```

* 管理台：浏览器访问 `http://host:8080/`，登录后可管理相册、影视、音乐、文件/回收站、共享、存储、备份、用户、审计与系统设置。
* API：公开接口为 `/api/health`、`/api/login`、`/api/logout`、`/api/refresh`；其余接口需 `Authorization: Bearer <token>`（也支持 `X-Auth-Token` 或 `?token=`）。
* 共享协议：FTP/FTPS、WebDAV/HTTPS-DAV（与 `linas-web` 同端口 `/dav/`）、SFTP（默认 2022）、SMB2（默认 1445）。
* WebSocket：`ws://host:8080/ws?token=<token>` 推送后台任务进度，发送 `{"action":"scan"}` 可触发扫描。
* 完整 API 列表见 [doc/api.md](doc/api.md)。

## 文档

* [系统设计与路线图](doc/design.md)
* [部署与配置](doc/install.md)
* [测试与覆盖率基线](doc/testing.md)
* [完整 Web API](doc/api.md)
* [AI API](doc/ai-api.md)
* [网盘设计](doc/cloud_drive_design.md)
* [下载设计](doc/download_design.md)
* [同步客户端设计](doc/sync_client_design.md)
* [客户端规划](doc/linas_client_plan.md)

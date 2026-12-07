# 安装与部署

Linas 以**目录前缀**方式部署，不依赖包管理器：所有文件落在同一个前缀下
（默认 `/opt/linas`），配置与数据分目录，升级只替换程序与前端，**不动 conf 与 data**。

```
<前缀>/
├── bin/            linas-web  linas-share  linas-privd
│                   （调试构建才有 linas-media / linas-storage / linas-rdesk）
├── conf/           linas.conf  uvlogplus.properties  authorized_keys.d/
├── www/            管理前端（静态文件）
├── doc/            design.md  api.md  testing.md  install.md
├── data/           SQLite 数据库、缩略图、缓存
└── log/            滚动日志（uvlogplus）
```

> 前缀布局与 systemd 单元的 `WorkingDirectory=/opt/linas` 一致；
> 相对路径配置（`./data/linas.db`、`./www`、`./log/linas.log`）都以该目录为基准。

## 一、从发行包安装（推荐）

```bash
tar -xJf linas-<版本>-<日期>-x86_64.tar.xz
cd linas-<版本>-<日期>-x86_64

# 先校验（包内 SHA256SUMS）
sha256sum -c SHA256SUMS

# 系统级安装（创建 linas 用户、安装并启用 systemd 单元）
sudo ./install.sh --prefix /opt/linas --with-systemd

# 或者用户目录安装（无需 root，也不装 systemd）
./install.sh --prefix ~/linas --no-user
```

安装脚本的约定：

| 行为 | 说明 |
|---|---|
| `bin/`、`www/`、`doc/` | 每次安装**覆盖**（程序与前端随包更新） |
| `conf/` | **只补缺失文件**，已有配置一律保留（升级安全） |
| `data/`、`log/`、`conf/authorized_keys.d/` | 不存在则创建；不删除任何内容 |
| `--with-systemd` | 把单元模板里的 `/opt/linas` 替换为实际前缀，装入 `/etc/systemd/system` 并 `daemon-reload` |
| `--no-user` | 跳过创建 `linas` 系统用户（非 root 时自动跳过） |

## 二、从源码构建并安装

```bash
ROOT=/path/to/code
cmake -S $ROOT/Linas -B $ROOT/build/Linas \
      -DCMAKE_INSTALL_PREFIX=$HOME/install -DCMAKE_BUILD_TYPE=Release
cmake --build $ROOT/build/Linas -j1
cmake --install $ROOT/build/Linas --prefix /tmp/linas-stage   # 生成标准前缀布局
$ROOT/Linas/packaging/install.sh --prefix /opt/linas --src /tmp/linas-stage --with-systemd
```

打包发行版：`bash scripts/package.sh`（产物在 `dist/`，含 `prefix/`、`install.sh`、
`SHA256SUMS`、`README`）。

## 三、首次启动

```bash
# systemd（linas-privd 是 root 特权助手，必须先于 web/share 启动）
sudo systemctl enable --now linas-privd linas-web linas-share
systemctl status linas-privd linas-web

# 或手工前台运行（便于看日志）
cd /opt/linas
./bin/linas-web   --config conf/linas.conf --log-config conf/uvlogplus.properties
./bin/linas-share --config conf/linas.conf --log-config conf/uvlogplus.properties
# 特权助手（可选；不启动时存储挂载/SMART/休眠接口返回「权限服务离线」）
sudo ./bin/linas-privd --socket /run/linas/priv.sock --socket-group linas --allow-uid $(id -u linas)
```

- 浏览器打开 `http://<主机>:8080/`。
- `[Auth] adminPassword` **留空**（默认）→ 首次访问显示「首次设置」，创建管理员口令；
  该入口在存在任何用户后自动关闭（再提交返回 409）。
- 若在 conf 里显式写了 `adminPassword=...`，启动时会直接创建该管理员（兼容旧部署）。
- SFTP 主机密钥 `conf/ssh_host_rsa_key` 在首次启动时用 `ssh-keygen` 自动生成
  （发行包**不**内置私钥）。

## 四、端口

> WebDAV 已内嵌到 `linas-web`，不再需要单独的 `linas-share` 8081 监听：
> 直连 `http://<Web主机>:<Web端口>/dav/`（或 `/webdav/`）。`[Share] webdavPort=0`
> 表示旧独立 WebDAV 监听关闭；需要兼容旧部署时才设为非 0。

| 服务 | 默认端口 | 配置项 |
|---|---|---|
| Web 管理 / HTTP API | 8080 | `[Web] port` |
| WebDAV | 与 Web 同端口 `/dav/`（`/webdav/` 别名） | 内嵌在 `linas-web`；`[Share] webdavPort=0` 关闭旧独立监听 |
| FTP | 2121 | `[Share] ftpPort` |
| SFTP | 2022 | `[Share] sftpPort` |
| SMB | 445（`linas-share`，系统级 unit + 能力） | `[Share] smbPort` |

端口置 `0` 表示不启动该服务。

### 低端口与 systemd（445 / 21 / 137 / 22）

绑定 <1024 端口需要 `CAP_NET_BIND_SERVICE`，**`systemd --user` 无法授予该能力**。
要把 SMB 放在 445、FTP 放在 21、NBNS 放在 137，请用**系统级 unit** 运行
`linas-share`（`User=linas`（或你的服务账号），仍然不是 root）：

```ini
[Service]
User=linas
Group=linas
AmbientCapabilities=CAP_NET_BIND_SERVICE
CapabilityBoundingSet=CAP_NET_BIND_SERVICE
NoNewPrivileges=true
```

`packaging/systemd/linas-share.service` 已包含这两行，安装时把前缀/用户替换为实际值即可。

SMB 445、FTP 21、NBNS 137 都由 **`linas-share`** 监听，但必须把
`linas-share` 安装为**系统级 unit**（`User=linas` + `AmbientCapabilities=CAP_NET_BIND_SERVICE`），
`systemd --user` 无法授予该能力。进程仍是普通账号，文件不会变成 root 属主。

Samba 账号迁移（root 执行一次，需 Samba 的 passdb 仍在）：

```bash
sudo -u linas /opt/linas/bin/linas-share --config /opt/linas/conf/linas.conf --import-samba-users
```

它把 `pdbedit -L -w` 的系统账号 NT 哈希写入 Linas 用户表（角色由
`[Smb] systemUserRole` 决定），之后 SMB 直接用系统口令认证，**不再依赖运行中的
Samba**。这些账号的 Web/FTP 口令登录默认不可用（未存 PBKDF2 口令），需要时在
管理页为同名账号设置口令。未知用户名按 `[Smb] guest=true` 映射为访客，
共享用 `guestOk/guestWrite` 控制读写。

注意冲突：**发行版自带的 Samba（smbd/nmbd）会占用 445/139/137**。如果用
`linas-share` 提供 SMB，请先停用它们：

```bash
sudo systemctl disable --now smbd nmbd
```

否则 `linas-share` 的 SMB 监听会失败（其它协议不受影响），而 445 实际仍由 Samba 提供。
`linas-web` 只监听高位端口，继续用用户级 unit 即可。

SMB 由 `linas-share`（系统级 unit + 能力）监听 445，账号策略：

| Samba 配置 | Linas 等价项 |
|---|---|
| `passdb backend = tdbsam` + `valid users = <smb用户>` | `linas-share --import-samba-users`（root，一次性）导入系统账号 NT 哈希 |
| `map to guest = bad user` | `[Smb] guest=true`：未知用户名（不是口令错误）降级为 guest 会话 |
| `public = yes` / `guest ok` | 共享 `guestOk=true`（写权限再加 `guestWrite=true`） |
| `force user/group = <smb用户>` | `linas-share` 本身以服务账号运行，文件天然属于该账号 |

切换步骤（会中断 SMB 连接）：

```bash
sudo systemctl disable --now smbd nmbd          # 释放 445/139/137
sudo systemctl enable --now linas-share         # 系统级 unit（User=linas + CAP_NET_BIND_SERVICE）
```

长期完全移除 Samba 前，请确认导入已完成；之后删除 Samba 不影响 SMB 登录。
如需 Web/FTP 也用同一账号，请在管理页为同名账号设置口令。

## 五、升级

```bash
# 停服务（share 与 web 有 PartOf 关系，停 web 会一起停）
sudo systemctl stop linas-web

# 解压新包并安装到同一前缀：conf 保留，data 不动
sudo ./install.sh --prefix /opt/linas --with-systemd
sudo systemctl start linas-web
```

- 数据库结构由 `schema_version` 表按模块记录版本，启动时**幂等**升级（新增表/列）。
  升级前建议备份：`sqlite3 data/linas.db ".backup '/path/linas-$(date +%F).db'"`。
- 前端资源（`www/`）随包覆盖，浏览器可能缓存旧 JS：强制刷新（Ctrl+F5）即可。

## 六、卸载

```bash
sudo systemctl disable --now linas-web linas-share
sudo rm -f /etc/systemd/system/linas-{web,share,privd}.service
sudo systemctl daemon-reload
# 先备份 data/ 与 conf/，再删除前缀
sudo rm -rf /opt/linas
```

## 六·五、文件页的两个入口（我的网盘 / 本地文件夹）

- **我的网盘**：`<网盘根>/.users/<用户名>/`，只有本人可见（管理员也看不到别人的），
  适合存个人文档；每个用户首次进入时自动创建。
  旧「公共空间」（`[Files] root` 直接共享）已移除。
- **本地文件夹**：管理员在文件页「设置」（或存储页）登记的本机目录
  （默认 `<前缀>/files/` 之外的真实路径），出现在文件页位置列表；
  读写权限按用户分配（「授权」），未授权用户不可见。
  本地文件夹没有版本/回收站，由操作系统自身管理；可增删登记、不影响磁盘文件。
- 两者都支持：浏览、下载（Range）、目录 ZIP 打包下载、分享链接；
  可写时还支持上传、新建目录、改名、删除。
- 回收站保留期：`[Share] trashRetentionDays`（默认 30 天，0 = 不自动清理）；
  到期条目由服务每 6 小时清理，也可 `POST /api/trash/prune` 立即执行。

> 想给网盘更大配额/独立磁盘，把 `[Files] root` 指到别的盘即可（用户目录在
> `<root>/.users/` 下自动生成）；需要协议访问（SMB/FTP）时，在 `[Share]` 里单独加一个
> 指向该目录的共享。

## 六·六、影视库（Plex 式）

```ini
[Video]
; 电影/剧集根目录（可多个，逗号分隔；只读即可）
roots=/path/to/videos/movie,/path/to/videos/tv
posterDir=./data/posters      ; 抽帧封面缓存
scanInterval=3600             ; 秒；0 = 只在启动扫一次
```

- 扫描完成后在「影视」页看到海报墙；**首次会为缺封面的片子抽帧**（每部几百毫秒，
  几百部需要几分钟，后台串行执行，不影响使用）。
- 元数据优先读本地 `movie.nfo` / `tvshow.nfo` / `<影片>.nfo` 与 `poster.jpg` / `folder.jpg`。
  没有 NFO 时用文件名/目录名解析（支持 `第N季`/`第N集`、`SxxExx`、`1x02`、`EP07`）。
- 播放是**原文件直连**（支持 Range/拖动）。浏览器只能播它支持的编码：
  H.264/VP9/AV1 一般可以，**4K HEVC/杜比视界这类大概率不能**（无硬件转码）。
  需要时先用相册页的「转封装」换成 mp4，或用支持该编码的播放器/客户端打开同一文件。
- 字幕：与视频同名的 `.srt`/`.vtt` 会自动出现在播放器字幕菜单里（`.srt` 服务端转 VTT）。
- **最近播放 / 连播**：视图选「最近播放」按播放时间倒序（含已看完）；剧集播完会倒计时
  3 秒自动播下一集（播放器里可取消「连播」或点「下一集」手动切换）。
- **在线转码**：播放器右上「画质」可选 *原画（直连）* 或 *1080p/720p/480p（转码）*。
  转码是纯 CPU 的 libx264+AAC，**本机弱就会卡/变慢，换高性能机器即可实时**；
  构建未带 ffmpeg/x264 时接口返回 501（页面会提示本机不支持）。

### 在线刮削（可选）

在线刮削默认关闭，需在「影视」页 ⚙ 设置中填写 TMDB 访问令牌或 API Key（二选一，令牌优先），选择 provider；
`[Metadata] autoScrape=true` 时扫描到新片目后自动补缺失元数据，也可关闭后只在
用户点「刮削元数据」或调用 `POST /api/videos/scrape` 时联网。本地 NFO、
`poster.jpg`/`folder.jpg` 与抽帧封面优先。

```ini
[Metadata]
; tmdb | bangumi | off
provider=tmdb
; v4 访问令牌与 v3 API Key 二选一；两者都填时令牌优先
tmdbAccessToken=
tmdbApiKey=你的 API Key
; 国内访问不稳时可换成镜像/自建反代
tmdbApiBase=https://api.themoviedb.org/3
tmdbImageBase=https://image.tmdb.org/t/p
tmdbLanguage=zh-CN
; Bangumi 一般无需 Key，适合动画/日剧/电影
; provider=bangumi
; bangumiApiBase=https://api.bgm.tv
; bangumiUserAgent=linas/0.1 (nas; metadata scraper)
```

- TMDB 需要自己的 API Key 或访问令牌，建议直接在「影视 → ⚙ 设置」填写并保存；海报下载与搜索/详情走同一组 Base，换镜像时两个 Base 都要改。
- 「用户」页可管理 admin/user/child/guest 及自定义组；「功能权限」控制相册/文件/共享/影视/音乐/备份；影视/音乐「库路径」每一行可单独设置组/用户访问权限。
- 出站代理（v1）只作用于 TMDB/Bangumi 搜索、详情与海报下载，不影响入站共享服务：

```ini
[Metadata]
; auto（默认）= 尝试本机 http://127.0.0.1:7890，TCP 连接失败时回退直连并告警
; direct     = 强制直连
; env        = 读取 HTTPS_PROXY / HTTP_PROXY / ALL_PROXY
; http://... = 显式代理；支持 user:pass@host:port；显式代理失败不会回退
proxy=auto
; proxy=http://127.0.0.1:7890
; proxy=env
; proxy=direct
```

- v1 代理自身只支持 `http://`（HTTPS 目标由 `CONNECT` 建隧道），SOCKS5 延后；
  `auto` 的回退只发生在代理 TCP 连接失败/超时，`CONNECT` 被代理拒绝（如 407）
  不会静默绕过。`NO_PROXY` 暂未实现。

## 六·七、音乐库

```ini
[Audio]
; 音乐根目录（可多个，逗号分隔）
roots=/path/to/videos/audios
```

- 目录结构建议 `歌手/专辑/NN - 歌名.ext`；有标签（mp3/flac/m4a 的 title/artist/album）时
  以标签为准，内嵌封面会自动抽出来当专辑封面。
- 影视/音乐页面右上角「库路径」可在页面上添加多个目录或删除已有目录（管理员）；
  保存后会自动触发重新扫描，不必手工改 conf。
- 「音乐」页按专辑/歌手分组，点进去是曲目列表，播放与影视库同一套播放器（支持进度、
  继续收听、Range 拖动）。

## 六·七、存储挂载（OpenList 式网盘集成）

「存储」页可把外部存储挂到 Linas 中统一浏览/传输（管理入口：存储页「⚙ 设置」）：

| 驱动 | 配置 |
|---|---|
| 本地目录 | 服务器绝对路径（只读/读写由挂载设置决定） |
| WebDAV | 基地址（含路径）+ 用户名/密码 + 可选子目录 |
| FTP / FTPS | 主机/端口/账号/密码 + 可选根目录 |
| 阿里云盘 | refresh_token + 应用 client_id/client_secret（或直接 access_token）；可选 drive_id / rootFileId |
| OneDrive | refresh_token + 应用 client_id/client_secret（或 access_token）；tenant（默认 common）/ driveId / 子目录 |
| Google Drive | refresh_token + 应用 client_id/client_secret（或 access_token）；rootFolderId（默认 root）/ 共享盘 driveId |
| 百度网盘 | refresh_token + 应用 client_id/client_secret（或 access_token）；rootDir（默认 /） |
| SFTP | 主机/端口/账号/密码 + 可选根目录 |
| SMB | 主机/端口/共享名/账号/域 + 可选共享内子目录 |
| S3 对象存储 | Endpoint/Region/Bucket/AccessKey/SecretKey + 可选前缀；pathStyle 默认开启（MinIO） |
| 123pan | 账号/密码（或 token）+ 可选 rootParentId；列表/下载/上传/建目录/改名/移动/删除 |
| 夸克网盘 | Cookie（__pus/__puus 等）+ 可选 rootParentId；列表/下载/上传/建目录/改名/移动/删除 |
| 115 网盘 | 开放平台 access_token（+ 可选 refresh_token 自动续期）+ 可选 rootParentId；列表/下载/上传(秒传/OSS)/建目录/改名/移动/删除 |

- 操作：浏览、下载（Range）、上传、新建目录、重命名、删除、同/跨挂载复制与移动
  （文件/目录）、离线下载（HTTP/HTTPS，≤4GB）与免登录分享链接。
- 每个挂载可设为**只读**；管理接口仅管理员，浏览/传输默认对登录用户开放，
  可在「设置 → 授权」里按用户/组收敛读写权限（空 = 不限制）。
- 存储页支持搜索/排序/多选、目录复制/移动、拖拽上传、离线任务进度、在线预览
  （图片/视频/音频）与目录打包下载；移动端为卡片布局。
- 阿里云盘使用官方 OpenAPI；`apiBase` 可改为镜像地址（默认 `https://openapi.alipan.com`）。
- OneDrive 使用 Microsoft Graph（`/me/drive`，可指定 `driveId`）；`apiBase`/`oauthBase`
  可指向代理或测试服务。
- 限制：全部内置驱动（本地/WebDAV/FTP/SFTP/SMB/S3/123pan/115/夸克/
  阿里云盘/OneDrive/Google Drive/百度）均支持 ≤4GB 流式上传（分块 PUT/multipart/STOR）；
  单文件复制/移动 ≤4GB（目录按单文件计）。

## 六·八、外部图库（管理员登记 + 按用户授权）

除了用户上传的相册，管理员可以把服务器上已有的图片目录挂进来（例如 `Plex 照片库` 的路径）：

1. 「相册」页 →「⚙ 设置」→「登记目录…」，填名称与**绝对路径**；
2. 点「保存并扫描」（或等下一次周期扫描）后出现「图库」下拉；
3. 默认**仅管理员可见**；在设置里点「授权」，按用户/组勾选可见与可管理即可放开；
4. 「删除索引」只删数据库记录与授权，**磁盘文件不会被删除**。

> 外部图库是**只读**的：Linas 只索引与展示，不会往里写文件，也不参与上传/回收站。

## 七、手机相册自动上传

Linas 不提供手机 App，但可以**直接用第三方自动上传 App**（走 WebDAV），不必装 Nextcloud。

1. **创建一个专用 Token**（不要用主口令）：
   Web 界面 →「安全设置 → API Token → 新建」，范围选 **完整**，有效期按需（0 = 永久）。
   记下一次性显示的 64 位 Token。
2. **App 里填 WebDAV**（Android：FolderSync / Autosync / PhotoSync；iOS：PhotoSync / Documents）：

   | 字段 | 值 |
   |---|---|
   | 服务器 / URL | `http://<主机>:8090/dav/inbox`（经 nginx 时用 `/webdav/inbox`） |
   | 用户名 | `admin`（必须与 Token 归属一致） |
   | 密码 | 上一步的 **Token**（不是登录口令） |
   | 远程目录 | `/inbox`（**收件箱**；建不建子目录都行，最终位置由系统决定） |
   | 上传时机 | 仅 Wi-Fi、仅充电、后台定时 —— 按 App 能力设置 |

3. **行为说明**（两套存储：网盘 `./files` 与相册 `./photos` 完全分开）：
   - 上传进的是**收件箱** `./inbox`；系统每 5 秒按**拍摄时间**（EXIF，缺失用文件时间）
     移动到 `./photos/YYYY/MM/`，重名自动加 `-2`，随后立即入库；
   - 归档后**2–5 秒内**出现在「媒体」相册（不必等目录扫描）；
   - 网盘（「文件」页的“我的文件”）里的图片**不会**出现在相册，反之亦然；
   - EXIF 拍摄时间与 GPS 会被解析（用于「按地点」相册）；
   - 同一个文件重复上传会返回 204 并被忽略（App 重试不会产生副本）；
   - 上传中的临时文件是点文件（`.linas-part-*`），不会进相册，也不会被误索引；
   - 想在手机端只读，就再建一个「只读」Token 用于浏览类 App。

> 也支持 SMB（Android 兼容性最好）与 SFTP；但 **SFTP/SMB 上传不会触发即时索引**，
> 要等下一次目录扫描（`[Media] scanInterval`，默认 300 秒），建议手机上传用 WebDAV。

## 八、常见问题

| 现象 | 排查 |
|---|---|
| 启动即退出 | `log/linas.log` 末尾；多为 conf 语法（section/键拼写）或数据库不可写 |
| 8080 被占用 | 改 `[Web] port`，或 `ss -ltnp \| grep 8080` 找到占用进程 |
| 首次访问没有「首次设置」 | 数据库里已有用户；用现有账号登录，或在 `data/` 备份后重建库 |
| SFTP 起不来 | 缺 `ssh-keygen`；安装 `openssh-client` 或手工生成 PEM 私钥到 `conf/ssh_host_rsa_key` |
| FTP/SMB 端口绑定失败 | 1024 以下端口需 root 或 `CAP_NET_BIND_SERVICE`（systemd 单元已配） |
| 上传报 507 | 触发硬配额：查看「存储 → 卷」的 enforce 设置与剩余空间 |


## 八、MySQL / MariaDB 后端（可选）

Linas 的元数据默认用 sqlite；也可切换到 MySQL/MariaDB（表结构由程序自动创建）：

```ini
[Database]
backend=mysql
host=127.0.0.1
port=3306
dbname=linas
user=linas
password=你的口令
```

要点：

- 连接建立时会自动 `SET SESSION sql_mode=...NO_BACKSLASH_ESCAPES`（否则反斜杠转义会让
  字符串拼接出现注入风险）；索引按方言创建（MySQL 8 不支持
  `CREATE INDEX IF NOT EXISTS`）。
- **MariaDB 的 `'user'@'%'` 不匹配解析为 localhost 的连接**，需另建 `'user'@'localhost'` 账号。
- 验收方式（需本机有 MySQL/MariaDB）：

  ```bash
  python3 tests/e2e/smoke.py --web ../build/Linas/bin/linas-web \
      --share ../build/Linas/bin/linas-share --conf conf/linas.conf --www www \
      --db-backend mysql --db-host 127.0.0.1 --db-port 3306 \
      --db-name linas --db-user linas --db-password 你的口令
  ```

  该模式跑的是与 sqlite 完全相同的 453 项用例（建表、索引、扫描、相册分组、
  收藏标签、备份、分享链接、票据、存储、审计等）。


## 九、管理面 HTTPS（推荐开启）

管理面承载**管理员口令与长期令牌**，默认走明文 HTTP。对外出网或有其它设备能嗅探
局域网时，建议开启 TLS：

```bash
# 1) 生成自签名证书（自动带上本机主机名与全部本机 IP 的 SAN，浏览器不会报「名称不匹配」）
bash scripts/gen-cert.sh ./conf nas.local 3650
#    如已有正式证书，把 linas.crt / linas.key 换成自己的即可
```

```ini
# 2) conf/linas.conf 的 [Web] 段
[Web]
tls=true
tlsCert=./conf/linas.crt
tlsKey=./conf/linas.key
; 可选：额外的纯 HTTP 端口，把 http 请求 301 跳到 HTTPS（需与 port 不同）
tlsRedirectPort=8080
```

```bash
# 3) 重启 Web 监听（管理面「系统 → 重启 Web 监听」，或重启进程）
```

要点：

- 证书/私钥路径由配置给出；私钥建议权限 600（脚本已自动 chmod）。
- **为什么有的电脑显示「不安全」、有的正常？** 自签证书不被客户端默认信任：
  - 已把 `linas.crt` 导入「受信任的根证书颁发机构」的电脑 → 显示正常；
  - 点过「高级 → 继续前往」的浏览器会记住例外，之后也能打开（但地址栏仍有警示样式）；
  - 其余没导入过证书的电脑一律警告——这是自签证书的预期行为，不是配置错误。
  - 另一类是「名称不匹配」：浏览器按**访问时用的地址**匹配证书 SAN。
    `gen-cert.sh` 已自动把本机主机名与全部本机 IP 写进 SAN；若通过路由器端口映射、
    DDNS 域名等其它地址访问，用脚本的额外参数补上（如 `DNS:nas.example.com IP:10.0.0.5`），
    否则即使导入证书也会报不安全。
  - 要让**所有**电脑无警告：每台导入 `linas.crt`，或改用受信任 CA 的正式证书
    （公网域名可用 Let's Encrypt 自动续期）。
- 证书必须在重装系统/重新生成后重新分发给客户端；SAN 变化（换 IP/域名）时需重新生成。
- 开启后管理面所有请求（含 WebSocket）都走 TLS/WSS；前端无需改动。
- 分享链接的口令 Cookie 会自动带上 `Secure` 标记。
- `GET /api/system` 与 `GET /api/settings` 会返回 `scheme`/`tls`，便于确认是否生效。
- 共享服务侧的 TLS（FTPS / HTTPS-WebDAV）是**另一套**配置，在 `[Share]` 段
  （`tls`/`tlsCert`/`tlsKey`），两者互不影响。

### 用 Let's Encrypt + nginx 反代（外网入口推荐形态）

家里宽带 80/443 被封、或不想让管理面直接暴露时，标准形态是
**nginx 终结 TLS、内部明文反代**（不需要给 linas-web 再配证书）：

```
浏览器 ──TLS(LE证书)──> nginx 8443 ──明文 HTTP──> linas-web 127.0.0.1:8090
```

`/etc/nginx/sites-available/linas-https.conf` 已包含这套结构
（`/linas/` 子路径 → 8090，WebSocket Upgrade 透传，`client_max_body_size 0` +
`proxy_request_buffering off` 保证大文件上传不分块落盘）：

```nginx
server {
    server_name nas.example.com;
    listen 8443 ssl;
    ssl_certificate     /etc/letsencrypt/live/nas.example.com/fullchain.pem;
    ssl_certificate_key /etc/letsencrypt/live/nas.example.com/privkey.pem;
    include /etc/nginx/snippets/linas.conf;   # /linas/ -> 127.0.0.1:8090
    ...
}
```

证书签发与续期一条命令（需 root；前提：域名公网解析到出口，
路由器把**外部 80** 转发到本机 80 供 HTTP-01 验证）：

```bash
sudo bash scripts/letsencrypt-setup.sh nas.example.com /var/www/html
```

脚本做的事：`certbot certonly --webroot` 签发 → 把站点 `ssl_certificate(→fullchain.pem)`
与 `ssl_certificate_key(→privkey.pem)` 换成 LE 路径（`nginx -t` 失败自动回滚）→
reload nginx → 安装续期 deploy 钩子（续期后自动 reload）。Ubuntu 的 `certbot.timer`
每天两次自动检查，到期前 30 天续期，全程无需人工。

反代相关配置要点：

- nginx 传了 `X-Forwarded-For/Proto`；后端默认**不信任** XFF（防伪造绕过登录限速）。
  确信只经 nginx 暴露时可开 `[Auth] trustForwardedFor=true`，让登录限速看到真实
  来源 IP；8090 仍直接暴露给局域网时不要开（局域网可伪造该头）。
- 内部明文段只在内网/本机回环传输；token 在外网段始终走 TLS。
- 8090 的 `tlsRedirectPort` 等管理面 TLS 配置在此形态下保持关闭（`tls=false`）。

### 拿不到 Let's Encrypt 时的兜底：自签 + 客户端导入

Let's Encrypt 三种验证方式的前提：HTTP-01 要**外部 80**、TLS-ALPN-01 要**外部 443**、
DNS-01 要能给域名加 **TXT 记录**。家庭宽带 80/443 双封 + 花生壳壳域名
（`*.oray-ddns.example` 无 DNS 记录管理权限）时，**任何受信任 CA 的证书都办不了**——
这不是配置问题，是公网 CA 行业规则的硬约束。此时：

```bash
# 1) 生成自签证书（SAN 自动含域名 + 本机主机名 + 全部本机 IP，外网域名与内网 IP 都匹配）
sudo mkdir -p /etc/nginx/ssl/linas
sudo bash scripts/gen-cert.sh /etc/nginx/ssl/linas nas.example.com 3650

# 2) nginx 8443 站点换用新证书（替换后 nginx -t 失败可从 .bak 恢复）
sudo cp /etc/nginx/sites-available/linas-https.conf{,.bak}
sudo sed -i \
  -e 's#^\(\s*ssl_certificate\s\+\).\+;\$#\1/etc/nginx/ssl/linas/linas.crt;#' \
  -e 's#^\(\s*ssl_certificate_key\s\+\).\+;\$#\1/etc/nginx/ssl/linas/linas.key;#' \
  /etc/nginx/sites-available/linas-https.conf
sudo nginx -t && sudo systemctl reload nginx

# 3) 把 /etc/nginx/ssl/linas/linas.crt 导入每台客户端（见下方）
```

**客户端导入**（导入后所有浏览器都显示「安全」，有效期 10 年）：

- Windows：双击 `linas.crt` → 安装证书 → 存储位置选「本地计算机」→
  「将所有的证书都放入下列存储」→ 浏览选「受信任的根证书颁发机构」；
  或管理员 PowerShell：`Import-Certificate -FilePath .\linas.crt -CertStoreLocation Cert:\LocalMachine\Root`
- macOS：双击导入「钥匙串访问」→ 系统钥匙串 → 双击该证书 → 信任 →
  「使用此证书时」选「始终信任」
- Android：设置 → 安全 → 加密与凭据 → 安装证书 → CA 证书（Chrome 浏览网页可用）
- iOS：用 AirDrop/文件分享把 crt 发到手机 → 设置里出现「已下载描述文件」→ 安装 →
  再到 设置 → 通用 → 关于本机 → 证书信任设置 → 打开完整信任

注意：重装系统/换 IP/重新生成证书后需重新分发；换 IP 只需重新生成（SAN 会带上新 IP）
并重新导入。若花生壳控制台确实提供了壳域名的 DNS 解析管理（可加 TXT 记录），
可以改用 `acme.sh --dns` 手动 DNS 验证走 Let's Encrypt，但壳域名通常没有这个入口。


## 十、用户私有相册（按用户隔离）

默认「自建相册」对所有登录用户共享。若希望每个用户的照片**只有自己能看到**，
配置用户相册根目录：

```ini
[Media]
; 留空 = 不启用（所有上传进共享相册，历史行为）
userRoot=/media/photos-users
```

启用后：

- **普通用户**经 WebDAV 收件箱上传的照片 → 归档到 `<userRoot>/<用户名>/YYYY/MM/`，
  只有本人可见（管理端「相册 → 图库」里会出现「<用户名>的相册」）；
- **管理员**的上传仍进共享相册（管理员可见全部内容）；
- 未启用时行为与之前完全一致（升级安全）。


## 十一、用户级存储配额

除「卷硬配额」外，还可给**每个用户**单独设存储上限（防止一个人占满整个卷）：

- 管理面「用户」页 → 目标用户 →「设置配额」→ 输入 GB（0 = 不限）；
  页面会先显示该用户当前用量（私人空间 + 私有相册）。
- 生效范围：网盘上传、WebDAV/FTP/SFTP/SMB 写入；超限的请求会被拒绝
  （Web 上传返回 507，FTP 返回 552）。
- 也可直接调接口：

  ```bash
  curl -X POST http://<nas>:8080/api/users/quota \
       -H "Authorization: Bearer <管理员令牌>" -H "Content-Type: application/json" \
       -d '{"username":"alice","quota":10737418240}'   # 10 GB
  ```


## 十二、系统状态备份 / 恢复

除了用户文件备份，还可以整体导出**系统状态**（数据库 + 配置文件）：

```bash
curl -X POST http://<nas>:8080/api/backup/system/export \
     -H "Authorization: Bearer <管理员令牌>" -H "Content-Type: application/json" \
     -d '{"target":"/mnt/backup/system"}'
```

会生成 `/mnt/backup/system/linas-system-<时间戳>/`，内含 `linas.db`（一致性快照）、
`linas.conf` 与 `manifest.json` —— 直接打包带走即可。

恢复：

```bash
curl -X POST http://<nas>:8080/api/backup/system/import \
     -H "Authorization: Bearer <管理员令牌>" -H "Content-Type: application/json" \
     -d '{"dir":"/mnt/backup/system/linas-system-20260101-120000"}'
systemctl restart linas-web linas-share     # 恢复在下次启动时生效
```

> 恢复接口只写「待恢复」标记，**下次启动**才应用（此时数据库尚未打开，替换是安全的）。
> 恢复会覆盖当前的数据库与配置，请先做一次导出留底。

## 十三、Nginx 子路径反向代理（/linas）

如果 Linas 不直接暴露 8090，而是挂在现有 nginx 的 `/linas/` 下：

```nginx
location = /linas { return 301 /linas/; }
location ^~ /linas/ {
    proxy_pass http://127.0.0.1:8090/;   # 末尾 / 必须保留
    ...
}
```

仓库已提供可直接使用的 snippet 和安装脚本：

```bash
# 以 root 执行；会备份 default 与 myconfig，检查 nginx 配置失败会自动回滚
sudo packaging/nginx/enable-linas.sh
```

脚本安装 `/etc/nginx/snippets/linas.conf`，并在 `sites-available/default`（80 端口）
和 `sites-available/myconfig`（8000 端口）的 server 段中加入 include。
`/linas` 的跳转使用相对 `Location: /linas/`（`absolute_redirect off`），因此路由器把
外部端口转发到本机 8000 时，不会把内部端口 8000 写回浏览器。之后访问：

```text
http://<主机>/linas/
http://<主机>:8000/linas/
```

前端使用绝对 `/api/`、`/ws`、`/app.js` 路径，snippet 用 `sub_filter` 把它们改写到
`/linas/` 下（同时处理 API JSON 中的地址、视频/字幕、公开分享 `/s/` 链接），并转发
WebSocket Upgrade 与大文件流式请求。若后续修改了前端资源路径，请同步维护
`packaging/nginx/linas.conf`。

也可以只把上述 snippet 的 `location` 块手工粘贴到某个 `server { ... }` 中，效果相同。

### 静态服务主页与 Mihomo 子路径

`packaging/nginx/enable-portal.sh` 会安装一个纯静态服务入口页到
`/var/www/html/index.html`，并由 nginx 直接提供（不经过后端）：

```bash
sudo packaging/nginx/enable-portal.sh
```

主页包含以下相对链接：

- `/linas/`：Linas 管理
- `/mihomo/ui/`：Mihomo / MetaCubeXD 控制台
- `/transmission/`：Transmission
- `/openlist/`：OpenList
- `/portainer/`：Portainer
- `/webdav/`：Linas 同端口 WebDAV
- `/nextcloud/`：Docker 部署的 Nextcloud（容器映射 `127.0.0.1:8081`）
- `/routesetting/`：`192.168.2.1` 路由器管理界面（LuCI）

原来 `myconfig` 中 `location /` 指向 `127.0.0.1:9090`（Mihomo）的规则会改为静态主页；
Mihomo 统一迁移到 `/mihomo/`，控制台为 `/mihomo/ui/`，API 例如 `/mihomo/version`。
脚本会在 80 端口的 `default` 站点补齐原 8000 站点的服务路径，因此两个入口看到的是同一套主页。
Nextcloud 代理使用容器映射的 `127.0.0.1:8081`，并设置 `Host $http_host` 保留外部映射端口。
Nextcloud 容器内已配置 `overwritewebroot=/nextcloud`（可用 `occ config:system:set` 设置），
因此登录跳转和静态资源会带 `/nextcloud/` 前缀；外部端口变化不会导致跳到内部 8081。
路由器代理 `/routesetting/` 会把上游 `/luci-static/`、`/cgi-bin/` 等绝对路径改写到前缀下，
并使用相对跳转，避免暴露 Nginx 内部监听端口。
它同样会备份配置、执行 `nginx -t`，失败时回滚。

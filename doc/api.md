# Web API 参考

> 校验：`python3 scripts/check_api_docs.py`（缺任一路由即失败，已接入 `scripts/ci.sh`）。
>
> 约定：除标注「公开」者外，所有 `/api/*` 需要 `Authorization: Bearer <token>`
> （也接受 `X-Auth-Token` 头或 `?token=` 查询参数，便于浏览器直接访问媒体/下载）。
> 标记「管理员」的接口对普通用户返回 403。

## WebDAV（与 Web 同端口）

WebDAV 不使用 `/api/*` 和 Bearer 令牌，入口为 `http://<主机>:<Web端口>/dav/`
（`/webdav/` 为兼容别名），使用 HTTP Basic 认证；协议方法与共享权限同下方说明。
旧的独立 `[Share] webdavPort` 默认已关闭（0）。

## 认证与个人

| 方法 | 路径 | 权限 | 说明 |
|---|---|---|---|
| POST | `/api/login` | 公开 | `{username,password}` → `{token,expiresIn,username,role}`；失败 401，限速时 429 |
| POST | `/api/logout` | 登录 | 注销当前令牌 |
| POST | `/api/refresh` | 登录 | 续期 → `{expiresIn,expireAt}` |
| GET | `/api/profile` | 登录 | 当前用户 `{username,role,sessionTtl}` |
| GET | `/api/profile/preferences` | 登录 | 当前用户界面偏好 `{theme,accent,mountGroups,configured}` |
| PUT | `/api/profile/preferences` | 登录 | 保存界面偏好 `{theme,accent,mountGroups?}`（空字符串 = 恢复默认；仅影响自己） |
| POST | `/api/password` | 登录 | 自助改密 `{oldPassword,newPassword}`（改后吊销该用户其它会话） |
| GET | `/api/bootstrap` | 公开 | 是否需要首次引导 `{needed}` |
| POST | `/api/bootstrap` | 公开（仅无用户时） | 创建首个管理员；已初始化返回 409；配置 `[Web] bootstrapToken` 时须带 `token` |
| GET | `/api/sessions` | 登录 | 在线会话列表（id 为令牌摘要前缀；普通用户仅自己，管理员全部） |
| DELETE | `/api/sessions?id=` | 登录 | 踢下线（普通用户仅自己，管理员可踢任意） |
| GET | `/api/api-tokens` | 登录 | API Token 列表（仅显示前缀） |
| POST | `/api/ticket` | 登录 | 签发**媒体票据** `{ticket,expiresAt,ttl}`（短时、仅 GET；媒体 URL 用它，避免长期令牌进 URL） |
| GET | 媒体类接口（`/api/media/file`、`/api/media/thumb`、`/api/videos/poster|stream|transcode` 等） | 票据 | 也可用 `?ticket=<票据>` 代替请求头令牌（仅 GET） |
| POST | `/api/api-tokens` | 登录 | 创建 `{name,scope:full|read|ai,expiresSec}` |
| DELETE | `/api/api-tokens?id=` | 登录 | 撤销 |
| POST | `/api/2fa/status` | 登录 | 当前用户 2FA 是否启用 |
| POST | `/api/2fa/setup` | 登录 | 生成 TOTP 密钥与 otpauth URL（未启用时） |
| POST | `/api/2fa/enable` | 登录 | 用一次验证码确认启用，返回恢复码 |
| POST | `/api/2fa/disable` | 登录 | 关闭（需口令） |
| POST | `/api/login/2fa` | 公开 | 二步登录 `{challenge,code}` |

## 系统与运维

| 方法 | 路径 | 权限 | 说明 |
|---|---|---|---|
| GET | `/api/health` | 公开 | `status=ok|degraded`、`issues[]`、`warnings[]`、`db`（quick_check/缩略图缺失）、模块/媒体计数 |
| GET | `/api/fs/browse?path=` | 管理员 | 浏览服务器目录（只列子目录，上限 500）。`path` 为空 = 起始视图：Windows「此电脑」（盘符列表）/ Linux 用户 home。返回 `{platform,home,path,name,parent,dirs[]}`。前端路径选择弹窗用 |
| GET | `/api/system` | 登录 | 运行状态 + 配置摘要 + `schema`（普通用户仅基本信息子集：app/version/uptime/host/port/user/runtime.media；配置/磁盘/模块细节仅管理员） |
| GET | `/api/system/db` | 管理员 | 数据库诊断：文件/WAL 大小、页/空闲页、journal、缓存的 quick_check 与缩略图缺失 |
| POST | `/api/system/db/maintain` | 管理员 | `{action:"check"\|"optimize"\|"vacuum"}`；check 跑 quick_check+缩略图扫描，optimize/vacuum 仅 SQLite |
| GET | `/api/logs?lines=` | 管理员 | 日志尾部（≤500 行，回看 ≤256KiB） |
| GET | `/api/settings` | 管理员 | 可在线修改项 + 需重启项 + 生效端口（含 `metadata`：provider/tmdbAccessToken/tmdbApiKey/tmdbLanguage/autoScrape；`notify` 段）
| POST | `/api/settings` | 管理员 | 修改 media/storage/web/auth/metadata/files/share/rdesk/download/database 设置并热应用；metadata 支持 provider/tmdbAccessToken/tmdbApiKey/tmdbLanguage/autoScrape（令牌优先）；端口字段：webPort/tlsRedirectPort（重启 Web）、ftpPort/smbPort/sftpPort/webdavPort/wsdPort/nbnsPort/discoverMetaPort/discover（重启共享服务；0=禁用，FTP 除外；discover 为局域网发现开关）、rdeskPort/rdeskRelayPort/rdeskApiPort（另自动占用 信令−1、信令+2、中继+2，六个监听端口不得重复）、btPort/btPortMax、dbPort、smtpPort（重启 linas-web） |
| POST | `/api/settings/restart` | 管理员 | `{target:"share"|"web"|"all"|"app"}` 优雅重启；`app` = 退出进程由 systemd 拉起（端口类设置的最终生效方式） |
| GET | `/metrics` | metricsToken 或管理员令牌 | Prometheus 文本指标（含 `linas_http_request_duration_seconds` 耗时直方图） |
| GET | `/api/metrics/history?hours=&points=` | 管理员 | 容量/索引趋势（分桶平均） |
| GET | `/api/metrics/export?from=&to=&limit=` | 管理员 | 指标样本导出（CSV：ts,media_files,media_bytes,disk_used,disk_total） |
| GET | `/api/notify/history?limit=&offset=` | 管理员 | 通知历史（长期存储；含 level/title/body/ok/error） |
| GET | `/api/metrics/history?scope=volume&name=&hours=` | 管理员 | 卷用量趋势（used/total 采样） |
| GET | `/api/audit?limit=&offset=&user=` | 管理员 | 审计记录 |
| GET | `/api/audit/stats?days=14` | 管理员 | 审计统计（按本地日期分桶 + 高频动作/用户，图表用；days 截断到 1-90） |
| GET | `/api/audit/export?from=&limit=` | 管理员 | 导出 CSV（UTF-8 BOM） |
| POST | `/api/audit/prune` | 管理员 | 按保留期立即清理 |

## 用户

| 方法 | 路径 | 权限 | 说明 |
|---|---|---|---|
| GET | `/api/users` | 管理员 | 用户列表 |
| POST | `/api/users/password` | 管理员 | 重置口令 `{username,password}`（保留角色与 2FA 材料，并吊销其会话） |
| POST | `/api/users/role` | 管理员 | 改角色 `{username,role}`（改后吊销其会话，强制重新登录） |
| POST | `/api/users/quota` | 管理员 | 设置用户存储配额 `{username,quota}`（字节，0 = 不限；写入口据此拦截） |
| POST | `/api/users/limits` | 管理员 | 设置用户传输限速 `{username,uploadKbps,downloadKbps}`（KB/s，0 = 不限；HTTP 下载已强制） |
| GET | `/api/users/usage?username=` | 管理员 | 用户用量 `{used,quota,free}`（私人空间 + 私有相册） |
| POST | `/api/users` | 管理员 | 创建 `{username,password,role}`（口令只要求非空）；重置口令用 `/api/users/password` |
| DELETE | `/api/users?name=` | 管理员 | 删除用户（同时吊销其会话与 API Token） |
| GET | `/api/groups` | 管理员 | 用户组列表（默认 admin/user/child/guest 及自定义组） |
| POST | `/api/groups` | 管理员 | 新建组 `{name,description}` |
| DELETE | `/api/groups?name=` | 管理员 | 删除组（admin/user 不可删；组内不能有用户） |
| GET | `/api/permissions` | 管理员 | 功能 ACL 与影视/音乐路径 ACL |
| POST | `/api/permissions` | 管理员 | 设置功能 ACL `{feature,groups,users}`；空列表 = 不限制 |
| POST | `/api/permissions/resource` | 管理员 | 设置路径 ACL `{feature:"video"|"music",resource,groups,users}` |

## 存储挂载（OpenList 式）

| 方法 | 路径 | 权限 | 说明 |
|---|---|---|---|
| GET | `/api/mounts` | 登录 | 挂载列表（管理员含 config；非管理员不含敏感配置） |
| POST | `/api/mounts` | 登录 | 新增挂载 `{name,mountPath,driver,config,readOnly,enabled,sort}`；登录用户可添加自己的网盘（创建后 ACL=本人可写，仅本人与管理员可见）；`driver=local` 仅管理员 |
| POST | `/api/mounts/update` | 管理员或所有者 | 修改挂载（字段同上 + id）；非管理员只能改自己的网盘（不得改为 local） |
| POST | `/api/mounts/update` | 管理员 | 修改挂载（字段同上 + id） |
| DELETE | `/api/mounts?id=` | 管理员或所有者 | 删除挂载（不动远端文件；非管理员仅限自己的网盘） |
| POST | `/api/mounts/test` | 管理员或所有者 | 连接测试 `{id}` → `{ok,detail}` |
| GET | `/api/mounts/list?mount=&path=` | 登录 | 列目录：`{mount,name,readOnly,entries:[{name,isDir,size,mtime}]}` |
| GET | `/api/mounts/stat?mount=&path=` | 登录 | 单条目属性 |
| GET | `/api/mounts/download?mount=&path=` | 登录（支持 ticket） | 下载（Range/206） |
| PUT | `/api/mounts/upload?mount=&path=` | 登录（需读写挂载） | 上传（内置驱动 ≤4GB 流式） |
| GET | `/api/mounts/download?mount=&path=&inline=` | 登录（需可读挂载） | 下载/预览（`inline=1` 返回正确 MIME + inline） |
| GET | `/api/mounts/zip?mount=&path=` | 登录（需可读挂载） | 目录流式 ZIP（≤4GB / 65534 项） |
| POST | `/api/mounts/mkdir` | 登录（需读写） | `{mount,path}` |
| POST | `/api/mounts/rename` | 登录（需读写） | `{mount,path,newName}` |
| POST | `/api/mounts/delete` | 登录（需读写） | `{mount,path}` |
| POST | `/api/mounts/copy` | 登录（需读写） | `{mount,from,to,fromMount?,toMount?,move?}`（同/跨挂载，文件/目录，单文件≤4GB） |
| GET | `/api/mounts/acl?mount=` | 管理员 | 挂载授权列表 `[{type,name,write}]` |
| POST | `/api/mounts/acl` | 管理员 | `{mount,acls:[{type,name,write}]}`（本地文件夹：空数组 = 仅管理员可见；远程挂载：空数组 = 恢复所有登录用户可访问） |
| POST | `/api/mounts/links` | 登录 | 创建免登录分享 `{mount,path,password,expireSec,maxDownloads}` → `{token,url}` |
| GET | `/api/mounts/links` | 登录 | 分享链接列表（管理员看全部，普通用户看自己创建的） |
| DELETE | `/api/mounts/links?token=` | 登录 | 删除分享链接（创建者或管理员） |
| GET | `/s/m/<token>?password=` | 公开 | 分享链接下载（Range；校验密码/过期/次数） |
| POST | `/api/mounts/save` | 登录（需读写） | 转存：把挂载内的文件/目录复制进 Linas `{mount,path,root,dir}`（root=@private 或 mount:本地文件夹；后台任务，返回 `{id}`） |
| POST | `/api/mounts/push` | 登录（需读写） | 从 Linas 上传：把我的网盘/本地文件夹里的条目上传到挂载 `{mount,path(目标目录),root,paths:[≤64]}`（目录递归；后台任务，返回 `{jobs:[{id,name}]}`；来源与目标相同/互相嵌套 → 400） |
| GET | `/api/mounts/save?id=` / `/api/mounts/save/tasks` | 登录 | 转存/上传任务状态与列表（`kind`=save/push；管理员看全部，普通用户看自己的） |
| POST | `/api/mounts/tasks` | 登录（需读写） | 离线下载 `{url,mount,path}`（http/https；≤4GB；加入队列） |
| GET | `/api/mounts/tasks` | 登录 | 任务列表（管理员全部，普通用户自己的；含 status/downloaded/error） |
| POST | `/api/mounts/tasks/cancel` | 登录 | 取消排队任务 `{id}`（运行中暂不支持取消） |
| DELETE | `/api/mounts/tasks?id=` | 登录 | 删除任务记录（运行中不可删） |

## 存储

| 方法 | 路径 | 权限 | 说明 |
|---|---|---|---|
| GET | `/api/disks` | 登录 | 磁盘/挂载点与容量 |
| GET | `/api/storage/smart?device=` | 登录 | 单盘 SMART 明细（按需采样；经 linas-privd） |
| GET | `/api/storage/health` | 登录 | 全部磁盘的 SMART 缓存（温度/重映射/待映射） |
| GET | `/api/storage/raid` | 登录 | RAID 只读状态（解析 /proc/mdstat + mdadm） |

## 共享

| 方法 | 路径 | 权限 | 说明 |
|---|---|---|---|
| GET | `/api/shares` | 登录 | 共享列表（管理员：`path`/授权名单/`canRead/canWrite`；普通用户：只读视图，仅 `canRead/canWrite`，无 path 与授权名单） |
| POST | `/api/shares` | 管理员 | 新建协议专属共享 `{name,path,protocol,readUsers,writeUsers,readGroups,writeGroups,smbEncrypt,createDir}`（每个共享只启用一种协议 ftp/smb/sftp/webdav；空白名单 = 无人可访问；入库热重载，并通过 privd 同步对应 systemd 实例） |
| POST | `/api/shares/update` | 管理员 | 修改共享（字段同上；同一目录可用不同协议分别共享；同步新旧协议的 systemd 实例） |
| DELETE | `/api/shares?name=` | 管理员 | 删除共享定义（目录保留；允许删到 0 个；同步对应 systemd 实例） |

共享页按 FTP / SMB / SFTP 三类展示和新建；每类单独填写地址、勾选用户。WebDAV 配置暂不在共享页（后端兼容入口保留），网盘页面当前使用 `/api/files/*` HTTP REST 传文件。

## 文件管理器 / 回收站 / 分享链接

| 方法 | 路径 | 权限 | 说明 |
|---|---|---|---|
| GET | `/api/files/roots` | 登录 | 可用位置：「我的网盘」（`key="@private"`，`<网盘根>/.users/<用户名>`）+ 该用户可访问的本地文件夹（`key="mount:<id>"`，附 `capabilities`）。共享不出现在文件页 |
| GET | `/api/files?share=&path=` | 登录 | 列目录。`share=` 留空或 `=@private` = 本人网盘（`<网盘根>/.users/<用户名>`）；否则按共享 ACL（仅同步/搜索等内部用途；文件页用 `/api/mounts/*` 浏览本地文件夹） |
| GET | `/api/files/download?share=&path=` | 同上 | 下载（Range/206、Content-Disposition） |
| PUT | `/api/files/upload?share=&path=` | 同上（需可写） | 流式上传（请求头阶段接管；配额预检 507） |
| POST | `/api/files/upload/init` | 同上 | 创建分块上传会话 `{share,path,size,chunkSize?}` → `{uploadId,chunkSize,offset,expiresAt}`（会话 24 小时，`chunkSize` 256 KB–64 MB） |
| PATCH | `/api/files/upload/{id}?offset=` | 同上 | 顺序追加一块（≤ `chunkSize`），返回已确认的 `{offset,size}`；偏移不符 409 + 当前 `offset` |
| POST | `/api/files/upload/{id}/complete` | 同上 | 校验大小/SHA-256 后原子落位；缺块 409；目标已存在 409（新建会话 `baseVersion=0`，覆盖请用 PUT） |
| DELETE | `/api/files/upload/{id}` | 同上 | 取消会话并删除临时数据 |
| POST | `/api/files/mkdir?share=&path=` | 同上 | 新建目录 |
| POST | `/api/files/rename?share=&path=` | 同上 | 重命名 `{newName}` |
| DELETE | `/api/files?share=&path=` | 同上 | 删除（进回收站；`trash=false` 时永久删除） |
| GET | `/api/files/zip?share=&path=` | 同上 | 目录打包下载（流式 ZIP，不落盘） |
| GET | `/api/trash?share=` | 同上（需可读） | 回收站条目（`entries`: `id/path/isDir/size/ts`） |
| GET | `/api/trash/all` | 登录 | 跨根汇总（网盘 + 可读共享，时间倒序，上限 1000；条目附 `share`/`writable`） |
| POST | `/api/trash/restore?share=` | 同上（需可写） | 还原 `{id}`；目标已存在 → 400；**id 必须是 `YYYYMMDD-HHMMSS[-N]` 批次名**，伪造批次或越界原路径 → 400 |
| POST | `/api/trash/purge?share=` | 同上 | 彻底删除 `{id}`（id 为空 = 清空；只清理合法批次目录） |
| POST | `/api/trash/prune` | 管理员 | 立即清理所有根中超过 `[Share] trashRetentionDays` 的条目 |
| GET | `/api/share-links` | 登录 | 链接列表（普通用户仅自己） |
| POST | `/api/share-links` | 登录（需读权限） | 创建 `{share,path,password?,expiresSec?}` |
| DELETE | `/api/share-links?id=` | 登录（本人或管理员） | 撤销 |
| GET | `/s/<token>` | 公开 | 分享页（目录浏览/文件预览；口令链接先表单） |
| GET | `/s/<token>/download?path=` | 公开 | 分享下载（Range/206） |
| POST | `/api/files/favorite?share=&path=` | 登录 | 收藏/取消 `{share,path,favorite,tags?:[]}`（统一收藏，见「统一收藏」；不传 `tags` = 沿用已有标签，收藏时传空数组 = 归入「默认」） |
| GET | `/api/files/favorites?tag=` | 登录 | 文件收藏列表（`tag=` 按标签过滤、`tag=-` 仅「默认」；含挂载 ACL 校验与当前名称/大小/时间解析；**按用户隔离**） |
| GET | `/api/files/search?q=&share=&path=&type=&limit=&offset=` | 登录 | 搜索文件（`q` 必填；`share` 缺省搜本人网盘 + 可读共享，`share=@private` 只搜本人网盘；`path` 根下前缀过滤；`type=dir|file|image|video|audio|doc|archive`），返回 `{query,total,offset,limit,entries:[{name,path,root,share,isDir,size,mtime}]}` |
| GET | `/api/files/entry?share=&path=` | 登录 | 单条目详情 `{name,path,root,share,owner,isDir,size,mtime,version,hash,favorite,versionCount,id}` |
| GET | `/api/files/versions?share=&path=` | 登录（`capabilities.versions`） | 文件历史版本列表 `{share,path,currentVersion,versions:[{version,size,createdAt,hash,reason,createdBy}]}` |
| POST | `/api/files/versions/restore?share=&path=` | 同上（需可写） | 恢复历史版本 `{version}` → `{ok,version,size,hash}` |
| GET | `/api/files/versions/download?share=&path=&version=` | 登录（需可读） | 下载指定历史版本（Range/206，文件名带 `(vN)`） |

## 统一收藏（文件 + 相册）

> 收藏与标签集中在 metadata 库的 `favorites` / `favorite_tags` 表（schema v11），
> 文件页收藏（kind=file）与相册页收藏（kind=media）共用同一套标签命名空间；
> 旧 `media_favorites` / `media_tags` 表已废弃。

| 方法 | 路径 | 权限 | 说明 |
|---|---|---|---|
| GET | `/api/favorites/tags?kind=` | 登录 | 当前用户的收藏标签清单 `[{tag,count}]`（`kind=file|media` 可选，缺省为全部；count 只统计该类型下带此标签的收藏数） |

- **定位键**：kind=file 用 `root|owner|rel` 组合（root=share/mount key）；kind=media 用媒体绝对路径；
  `key_hash = SHA1(user|kind|key)`，同一收藏可挂多个标签（`favorite_tags`，无标签 = 「默认」）。
- **分页面显示**：文件页收藏视图只列 kind=file，相册页收藏视图只列 kind=media；标签全局共用。

## 媒体

| 方法 | 路径 | 权限 | 说明 |
|---|---|---|---|
| GET | `/api/media?limit=&offset=&q=&format=&kind=&from=&to=&geo=&album=&place=&city=&person=&ai=&lib=&order=&dir=` | 登录 | 媒体列表（`X-Total-Count` 返回总数；`q=` 文件名 LIKE、`format=` 扩展名、`geo=1|0` 是否带 GPS、`album=YYYY-MM|YYYY-MM-DD`、`place=lat,lon`（~1km 网格）、`city=` 城市（需地点表）、`ai=<kind>[:<label>]`、`person=<id>`、`lib=<id>`、`dir=<目录>`；**仅返回有权限的图库**） |
| GET | `/api/media/config` | 登录 | 相册配置 `{scanDir,inboxDir,inboxShare,autoOrganize,filesRoot}` |
| POST | `/api/media/scan` | 登录 | 立即扫描（自建相册 + 所有外部图库） |
| GET | `/api/media/libs` | 登录 | 图库列表 `{id,name,kind,count}`（`kind`=external/personal；管理员含 path 与 read/write 用户组授权；普通用户只看已授权） |
| POST | `/api/media/libs` | 管理员 | 登记外部图库 `{name,path}`（只读索引，不动文件） |
| DELETE | `/api/media/libs?id=` | 管理员 | 删除图库索引与授权（**磁盘文件保留**） |
| POST | `/api/media/libs/<id>/acl` | 管理员 | 授权 `{readUsers,writeUsers,readGroups,writeGroups}`（写含可见；空 = 仅管理员） |
| GET | `/api/media/albums?by=date|day|place|type|format|person|object|scene&limit=&minItems=` | 登录 | 相册分组（place 离线反查；person/object/scene 来自 AI 结果） |
| GET | `/api/media/thumb?path=` | 登录 | 缩略图（限制在 thumbDir 内） |
| GET | `/api/media/file?path=` | 登录 | 原文件（Range/206；限制在 scanDir 内） |
| POST | `/api/media/favorite` | 登录 | 收藏/取消 `{path,favorite,tags?:[]}`（统一收藏 kind=media；不传 `tags` = 沿用已有标签，传空数组 = 归入「默认」；**按用户隔离**） |
| GET | `/api/media/favorites?tag=` | 登录 | 媒体收藏列表（`tag=` 按标签过滤、`tag=-` 仅「默认」；条目含 path/name/format/size/taken/thumb/tags） |
| POST | `/api/media/batch` | 登录 | 批量 `{action:favorite|unfavorite,paths:[],tags?:[]}`（favorite 时 `tags` 作用于全部选中项；paths ≤500、tags ≤32；逐项校验权限，返回 `{updated,failed[]}`） |
| POST | `/api/media/remux` | 登录 | 转封装为 mp4（`{path}`，后台执行；默认只重排容器不重新编码；`compress=true` 用 libx264+AAC 重编码，可选 `maxHeight`(默认 720，0=原高)/`videoBitrateKbps`(2000)/`audioBitrateKbps`(128)，输出 `<主名>.compressed.mp4`；不覆盖已有文件） |
| GET | `/api/media/remux` | 登录 | 进行中的转封装任务列表 |
| GET | `/api/media/people` | 登录 | 人物列表（id/key/name/cover/coverThumb/count） |
| POST | `/api/media/people/<id>` | 登录 | 改名 `{name}` 或合并 `{mergeInto}`（人工纠正聚类） |
| POST | `/api/media/dedup/scan` | **管理员** | 启动重复文件扫描（size 分组 → SHA-1；后台线程；会作用于磁盘文件） |
| GET | `/api/media/dedup` | **管理员** | 扫描状态与分组结果 `{running,processed,total,groups[]}` |
| POST | `/api/media/dedup/delete` | **管理员** | 删除选定重复项 `{paths:[]}`（优先移入回收站） |

## 影视库（Plex 式：电影 / 剧集）

> 与相册、网盘是**三套独立数据**：影视库只扫 `[Video] roots`，相册只扫 `[Media] scanDir`，
> 网盘只认 `[Files]`。详情见 `doc/design.md`「影视库」。

| 方法 | 路径 | 权限 | 说明 |
|---|---|---|---|
| GET | `/api/videos?kind=&q=&sort=&limit=&offset=&album=&artist=&root=&genre=&year=` | 登录 | 列表 `{total,items[]}`（含本人进度/简介/评分/类型）；`sort=mtime_desc\|added_desc\|rating_desc\|year_desc\|year_asc\|name_asc`；`kind=audio` 即音乐库 |
| GET | `/api/videos/status` | 登录 | `{scanning,progress,movies,episodes,roots}` |
| GET | `/api/videos/paths?kind=video|audio` | 登录 | 当前用户可见的路径及条目数（按路径分类视图） |
| GET | `/api/videos/roots` | 管理员 | 影视/音乐库路径 `{video:[],audio:[],videoAcl,audioAcl,scanning}` |
| POST | `/api/videos/roots` | 管理员 | 修改库路径 `{video?:[],audio?:[]}`（目录须存在，最多各 64 个；页面保存后会触发重新扫描） |
| POST | `/api/videos/rescan` | 登录 | 触发后台扫描（202；进行中 409） |
| POST | `/api/videos/scrape` | 登录 | 在线刮削元数据 `{missingOnly?,limit?}`（provider 见 `[Metadata]`） |
| POST | `/api/videos/scrape/item` | 登录 | 只刮削单个条目 `{id}`（详情页「刷新元数据」） |
| GET | `/api/videos/scrape/search?id=&q=&year=` | 登录 | 手动匹配：按输入名称搜索候选（电影/剧集自动判断） |
| POST | `/api/videos/scrape/apply` | 登录 | `{id,tmdbId}` 应用选中的候选（剧集=整剧所有集） |

| GET | `/api/videos/scrape/status` | 登录 | `{enabled,provider,running,total,done,failed,lastError}` |
| GET | `/api/videos/series?q=&limit=&genre=&year=&sort=` | 登录 | 剧集汇总（季数/集数/封面色/评分）；`sort=latest\|name_asc\|rating_desc\|episodes_desc` |
| GET | `/api/videos/series/<key>` | 登录 | 某剧全部集（按季/集排序，含本人进度）+ 剧级 `plot/genres/rating/year/nextEpisodeId/watchlisted` |
| GET | `/api/videos/series/poster?key=` | 登录 | 剧集封面 |
| GET | `/api/videos/albums?by=album\|artist&limit=&root=` | 登录 | 音乐专辑/歌手汇总（曲目数、封面；可按路径过滤）。未打标签的曲目归入 `key=__untagged__`、`name=未分类/未知歌手` 的分组；用该 key 查 `/api/videos?album=`/`artist=` 可列出这些曲目 |
| GET | `/api/videos/recent?days=&limit=&kind=` | 登录 | 最近入库；默认影视（`video_items`），`kind=audio` 查音乐（`audio_items`） |
| GET | `/api/videos/continue?limit=&kind=` | 登录 | 继续观看/收听（有进度、未看完）；默认影视，`kind=audio` 查音乐 |
| GET | `/api/videos/played?limit=&kind=` | 登录 | **最近播放**（按播放时间倒序，含已看完）；默认影视，`kind=audio` 查音乐 |
| GET | `/api/videos/item?id=&kind=` | 登录 | 详情 + 本人进度 + 字幕列表 + **下一集**（`nextEpisodeId`/`nextEpisodeLabel`）+ `watchlisted`；`kind=audio` 查音乐表 |
| GET | `/api/videos/facets?kind=` | 登录 | 筛选分面 `{genres:[],years:[]}` |
| GET | `/api/videos/discover?id=` | 登录 | TMDB 详情页扩展 `{cast:[],trailer?,similar:[]}`（按需查询） |
| GET | `/api/videos/watchlist?limit=&kind=` | 登录 | 我的片单（含本人进度）；`kind=series` 返回剧集片单 |
| POST | `/api/videos/watchlist` | 登录 | `{id,add}` 加入/移出条目；`{seriesKey,add}` 加入/移出剧集 |
| GET | `/api/videos/episode-thumb?id=` | 登录 | 单集缩略图（首次返回剧集海报并异步抽帧，之后返回 `e-<id>.png`） |
| GET | `/api/videos/poster?id=&kind=` | 登录 | 封面（抽帧生成或本地 poster.jpg）；`kind=audio` 查音乐封面 |
| GET | `/api/videos/stream?id=&kind=` | 登录 | 原文件播放（支持 Range/206）；`kind=audio` 查音乐表 |
| GET | `/api/videos/transcode?id=&maxHeight=&vBitrate=&aBitrate=&start=&video=copy&audioStream=` | 登录 | **在线转码**为 H.264/AAC 的 fMP4（分块流式）；`video=copy` 只修音轨（视频直通）、`audioStream=<ffprobe 流序号>` 指定容器音轨；无编码器时 501 |
| GET | `/api/videos/subtitle?id=&index=` | 登录 | 外挂字幕；SRT 自动转 WebVTT |
| POST | `/api/videos/progress` | 登录 | `{id,kind,positionMs,durationMs,watched}`；`kind=audio` 写音乐进度；≥95% 自动标记看完 |

## AI 识别结果（外部 AI 回写）

> 完整契约（字段语义、幂等与过期判定、参考客户端）见 `doc/ai-api.md`。
> 用 `scope=ai` 的 Token 调用：只能读 `/api/media*` 与读写 `/api/ai/*`。

| 方法 | 路径 | 权限 | 说明 |
|---|---|---|---|
| GET | `/api/ai/models` | ai | 已注册模型（name/version/kind/createdAt） |
| POST | `/api/ai/models` | ai | 注册模型 `{name,version,kind}` |
| GET | `/api/ai/media?model=&since=&after=&limit=` | ai | 待分析清单（`model` 非空时跳过已按当前版本分析过的；keyset 分页） |
| POST | `/api/ai/results` | ai | 回写结果：单条或 `{results:[...]}`；校验 `size/mtime` 与当前文件一致 |
| DELETE | `/api/ai/results?path=&model=` | ai | 清空某文件某模型（`model` 为空 = 全部模型） |
| GET | `/api/ai/stats` | ai | `{media,models:[{model,analyzed,stale}]}` |

## 备份

| 方法 | 路径 | 权限 | 说明 |
|---|---|---|---|
| GET | `/api/backup/tasks` | 登录 | 任务列表（含上次结果/重试/限速/校验数；运行中附带实时进度 `runFiles`/`runBytes`/`runCurrent`/`cancelling`） |
| POST | `/api/backup/tasks` | 管理员 | 新建 `{name,source,target,interval,mirror,snapshot,keepCount,retryCount,retryDelaySec,maxBytesPerSec,verify,enabled}`；`source`/`target` 支持 `,`/`;` 分隔多个（多目标逐个写入，校验/清理逐目标执行） |
| POST | `/api/backup/tasks/update` | 管理员 | 修改 |
| DELETE | `/api/backup/tasks?name=` | 管理员 | 删除 |
| POST | `/api/backup/run` | 登录 | 立即执行 `{name}` → 202 |
| POST | `/api/backup/cancel` | 登录 | 请求取消运行中的任务 `{name}` → 202；未运行 409。取消记为失败「已取消」，不重试/不告警；半成品临时文件会删除 |
| GET | `/api/backup/history?task=&limit=&offset=` | 登录 | 执行历史 |
| POST | `/api/backup/system/export` | 管理员 | 导出**系统状态**（数据库快照 + 配置 + 清单）到 `{target}`，返回导出目录 |
| POST | `/api/backup/system/import` | 管理员 | 准备恢复系统状态 `{dir}`（写入标记，**下次启动**时应用） |
| GET | `/api/backup/browse?task=&version=&path=&targetIndex=` | 登录 | 浏览备份内容（同步目标/版本目录；`targetIndex` 选多目标中的第 N 个，默认 0；返回 versions/entries） |
| GET | `/api/backup/download?task=&version=&path=&targetIndex=` | 登录 | 从备份下载文件（Range；`targetIndex` 同上） |
| POST | `/api/backup/restore` | 登录 | 恢复 `{task,version,paths:[],target,overwrite?,targetIndex?}`（后台执行；空路径=整个备份；`targetIndex` 选来源目标） |
| POST | `/api/backup/verify` | 登录 | 启动完整校验 `{name}` → 202；逐个目标只读、按清单 SHA-1 比对，并在有 `.linas-backup-blocks` 时按 4MiB 块定位坏块（多目标结果合并，问题标注「目标 N」），不访问源；版本化任务不支持 |
| GET | `/api/backup/verify?name=` | 登录 | 当前进度/最近结果（含 `problems`、`badBlocks/blockChecked/blockNoDigest/blockSize`、各计数、`running/okAll`）；`problems` 的 `block` 行格式为 `block\t路径\t偏移\t长度` |
| GET | `/api/backup/verify/history?task=&limit=&offset=` | 登录 | 完整校验历史（新→旧，含块级计数与问题清单） |

## 其他接口（同步 / 远程桌面 / 离线下载 / 文件统计 / 云盘授权）

| 方法 | 路径 | 权限 | 说明 |
|---|---|---|---|
| GET/POST | `/api/ab` | 远程桌面客户端 | 地址簿整本 JSON 存取（legacy 模式） |
| ANY | `/api/acl` | 管理员 | 权限（用户/组/ACL）前缀路由 |
| GET | `/api/acl/tree` | 管理员 | 权限树（`scope` 过滤） |
| GET/POST | `/api/version` | 公开 | 服务版本与兼容信息 |
| GET | `/api/login-options` | 公开 | 登录方式（仅账号密码） |
| POST | `/api/heartbeat` | 远程桌面客户端 | 设备心跳上报（补写 owner） |
| POST | `/api/currentUser` | 登录 | 当前用户信息（客户端刷新会话） |
| GET | `/api/peers` | 公开 | 设备列表（Linas 返回空集） |
| GET | `/api/device-group/accessible` | 公开 | 可访问设备组（Linas 返回空集） |
| GET | `/api/downloads` | 登录 | 离线下载任务列表（排序/分页/范围） |
| POST | `/api/downloads` | 登录（可写） | 新建离线下载任务；BT 可带 `direct/createFolder/resume`（直下目标目录、是否创建同名文件夹、是否续传已有部分文件；默认 `false/true/true`） |
| POST | `/api/downloads/batch` | 登录（可写） | 批量暂停/继续/删除/清空任务 |
| GET | `/api/downloads/roots` | 登录 | 可落位根目录与下载能力探测 |
| GET/POST | `/api/downloads/session` | 管理员 | BT session 配置读取/更新 |
| POST | `/api/downloads/session/port-test` | 管理员 | BT 端口连通性检测 |
| GET | `/api/downloads/import/apps` | 管理员 | 探测本机下载工具（qBittorrent / Transmission / Deluge）的备份目录与默认下载目录 |
| POST | `/api/downloads/import/scan` | 管理员 | 通用导入扫描 `{dir}` 或 `{app}`：返回目录内 `.torrent`（有同名 `.fastresume` 时带进度与数据目录）及建议数据目录 `dataDir` |
| POST | `/api/downloads/import` | 管理员 | 通用原地导入 `{dir,dataDir?,hashes?,torrent?,source?}`：所选条目沿用各自数据目录；无备份种子时用云端种子 base64 或磁力地址，数据目录为 `dataDir`（缺省 `dir`），任务标记 `externalDataDir` 原地续传 |
| POST | `/api/downloads/qb/scan` | 管理员 | 扫描 qBittorrent `BT_backup` 目录 |
| POST | `/api/downloads/qb/import` | 管理员 | 导入 qBittorrent 任务 |
| GET/POST | `/api/files/activity` | 登录 | 文件活动记录 |
| POST | `/api/files/move` | 登录（可写） | 移动/重命名文件 |
| GET | `/api/files/stats` | 登录 | 文件统计 |
| ANY | `/api/fs/reindex` | 管理员 | 触发文件索引重建 |
| POST | `/api/media/libs/folder` | 图库可写 | 在外部图库内创建文件夹 |
| GET | `/api/media/preview` | 登录/票据 | 渐进式 JPEG 预览图（长边 ≤2560，异步生成） |
| GET | `/api/media/preview-meta?src=` | 登录/票据 | 预览尺寸元数据 `{w,h}`；GIF/小图探原图，其余优先探预览图，缺失时按 `previewSize` 推算；缓存 1 小时 |
| GET | `/api/shares/defaults` | 登录 | 新建共享的默认根路径 |
| POST | `/api/mounts/aliyun/token` | 登录（可写） | 阿里云盘授权码换 refresh_token |
| POST | `/api/mounts/baidu/token` | 登录（可写） | 百度网盘授权码换 refresh_token |
| POST | `/api/mounts/quark/token` | 登录（可写） | 夸克 Open 授权码换 refresh_token |
| POST | `/api/mounts/quark/agent/start` | 登录（可写） | 夸克公共应用授权：开始会话 |
| GET | `/api/mounts/quark/agent/poll` | 登录（可写） | 夸克公共应用授权：轮询结果 |
| GET | `/api/mounts/search` | 登录 | 本地文件夹递归搜索 |
| ANY | `/api/rdesk/` | 登录 | 远程桌面（RustDesk）API 前缀 |
| GET | `/api/rdesk/peers` | 登录 | 设备列表 |
| GET/POST | `/api/rdesk/addressbook` | 登录 | 当前用户地址簿 |
| POST | `/api/rdesk/addressbook/delete` | 登录 | 地址簿移除设备 |
| POST | `/api/rdesk/peers/delete` | owner/管理员 | 注册表移除设备 |
| POST | `/api/rdesk/alias` | owner/管理员 | 设备别名编辑 |
| POST | `/api/rdesk/owner` | 管理员 | 设备归属绑定 |
| GET/POST | `/api/rdesk/config` | 管理员 | 服务端口配置 |
| POST | `/api/rdesk/regen-key` | 管理员 | 重生成服务器密钥 |
| GET/POST | `/api/rdesk/credentials` | 登录 | 免密凭据读写（用户私有） |
| ANY | `/api/sync/v1` | 设备令牌/登录 | 同步 API 前缀 |
| GET | `/api/sync/v1/ping` | 设备令牌 | 连通性探测 |
| GET/POST | `/api/sync/v1/devices` | 登录 | 设备注册/列表 |
| ANY | `/api/sync/v1/devices/` | 登录 | 设备单项操作（前缀） |
| GET/POST | `/api/sync/v1/folders` | 登录/设备令牌 | 同步文件夹配对列表/新建 |
| ANY | `/api/sync/v1/folders/` | 登录/设备令牌 | 同步文件夹单项操作（前缀） |
| GET | `/api/sync/v1/manifest` | 设备令牌 | 初始清单 |
| GET | `/api/sync/v1/changes` | 设备令牌 | 增量变更 |
| GET | `/api/sync/v1/download` | 设备令牌 | 下载当前/历史版本（支持 Range） |
| GET | `/api/sync/v1/blocks?folder=&path=` | 设备令牌 | 文件块清单 `{path,version,size,blockSize,blocks:[{idx,offset,size,hash}]}`；存量文件无索引时懒回填 |
| GET | `/api/sync/v1/status` | 设备令牌 | 同步状态 |
| GET/POST | `/api/videos/lyrics` | 登录 | 读取音频歌词 |
| POST | `/api/videos/lyrics/scrape` | 登录 | 刮削歌词 |

## 错误约定

| 状态码 | 含义 |
|---|---|
| 400 | 参数错误（响应体 `{"error":"原因"}`） |
| 401 | 未认证/令牌无效 |
| 403 | 已认证但无权限（或路径越权） |
| 404 | 资源不存在 |
| 405 | 方法不允许 |
| 409 | 冲突（同名/已初始化/目标存在） |
| 413 | 请求体过大（缓冲式接口上限 64MB） |
| 416 | Range 不可满足 |
| 429 | 登录限速 |
| 500 | 服务端错误 |
| 507 | 配额不足（硬配额写入拦截） |

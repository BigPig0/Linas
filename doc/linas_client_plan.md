# Linas 客户端规划（跨平台全功能客户端，xamlui UI）

> 版本：2026-11-13（v2：定位升级为 Linas 全功能客户端，rdesk 为其中一个模块）
> 决策：自研 C++ 技术栈；主控端 + 被控端并行；Windows/Linux 同步；其他平台（macOS/Android/iOS）待定
> 关联文档：`../../doc/rustdesk_server_cpp_port.md`（服务端协议规格 §3–§9）、`../../ui/xamlui/`（UI 框架）、
> `cloud_drive_design.md`（云盘内核 + 同步协议；本客户端只在其上补 UI 操作入口，见 §9）
> 代码位置：**本仓 `client/`**（与 `src/`、`apps/` 平级，独立 CMake 工程，随 Linas 一起提交）

---

## 1. 目标与范围

自研 **Linas 全功能客户端**（暂名 **Linas Desktop**）：Linas 服务端（NAS）已提供完整的
REST API（管理页 `www/app.js` 即其参考实现），客户端把这些能力从浏览器搬到原生应用。

**定位原则（2026-11-16 修订）：客户端 = 普通用户视角。** 管理页（web）专属的管理功能
——用户管理、审计日志、系统管理（存储池/RAID/SMART/挂载管理/系统备份/服务日志）、
功能权限配置——**客户端一律不呈现**；管理员登录客户端也与普通用户同权，管理操作
统一回管理页完成。客户端 `role` 仅用于展示，不驱动任何管理界面。

| 模块 | 能力 | 对齐的服务端 API |
|---|---|---|
| 登录/账号 | 统一认证、token 持久化 | `/api/login`、`/api/ticket` |
| 概览 | 欢迎 + 健康状态 + **磁盘健康/容量卡片** + 共享/下载/同步摘要（公共信息） | `/api/system`、`/api/health`、`/api/disks` |
| 文件 | 浏览/上传/下载/搜索/收藏/回收站 | `/api/files/*`、`/api/trash` |
| 共享 | 分享链接清单与管理 | `/api/shares` |
| 媒体 | 相册/照片浏览 | `/api/media/*` |
| 视频/音乐 | 条目浏览与播放（播放器待 xamlui VideoSurface） | `/api/videos` |
| 下载 | 自己的离线下载任务（非 scope=all） | `/api/downloads*` |
| **远程桌面** | 主控端会话 + 被控端 agent | `/api/rdesk/*` + 信令/中继 21116–21119 |
| 通知 | 系统事件/任务进度推送 | 通知通道（WebSocket） |
| 设置 | 账号信息 / 服务器地址 / 关于 | 本地配置 |

原则：
- **服务端零改动**：全部走既有 REST API；客户端不新造服务端接口。
- **模块化**：客户端内每个功能是一个模块（服务层 + UI 页面集），按服务端
  `FeatureAllowed`（media/files/download/shares/backup/music/video）显隐。
- 被控端（`linas-host`）泛化为 **Linas 设备代理**：远控被控是第一个能力，
  后续可挂载设备侧服务（如局域网文件桥）。
- UI 用自研 **xamlui**（C++20，WinUI3 语义，Skia 渲染）。

## 2. 总体架构

```
┌─────────────────── xamlui UI 层 ───────────────────────────┐
│ 应用壳：登录页 / 侧边导航 / 模块页面挂载 / 设置              │
│ 模块页面：文件 / 媒体 / 下载 / 远控 / 通知 / 系统            │
├──────────── linas-client-core（平台无关 C++ 核心库）─────────┤
│ 认证与会话：登录、token 持久化、REST API 客户端、权限        │
│ 通知通道：WebSocket 事件推送（任务进度/系统事件）            │
│ rdesk 会话核心：信令(UDP/TCP/WS) 打洞 中继 加密              │
│               编解码抽象(libvpx→hwcodec) 输入模型 剪贴板      │
│ （后续模块服务层：文件分块上传/媒体串流/下载任务）           │
├──────────── 平台层（被控端 agent 专用）─────────────────────┤
│ 捕获：DXGI Desktop Duplication / X11(XSHM+Damage)            │
│ 注入：SendInput / XTEST（Wayland: libei → 远期）             │
│ 服务化：Windows SCM 服务 / systemd --user                    │
└───────────────────────────────────────────────────────────────┘
服务端：linas-web 单进程（全部 REST API + rdesk 信令/中继 + WS）
```

### 2.1 工程结构（`client/`，位于本仓根目录，与 `src/`、`apps/` 平级）

```
client/
  CMakeLists.txt
  core/                      平台无关核心库（linas-client-core）
    include/rdcore/          公共头（config/log/random/…）
    src/
    proto/                   rendezvous.proto + nanopb 生成物（与服务端同源）
  host/                      被控端 agent（linas-host：M0 为信令客户端，逐步长出
                             被控能力与设备侧服务）
  app/                       xamlui 主应用（linas-client）：应用壳 + 模块挂载
  modules/                   功能模块（每模块 = 服务层 + UI 页面集）
    rdesk/                   远程桌面（会话核心已在 core，这里放设备列表/会话页）
    files/                   文件管理（规划）
    media/ downloads/ …      （规划）
  docs/                      协议与模块规格
产物：
  linas-client               全功能客户端（带 UI）
  linas-host                 设备代理（被控端服务）
```

- xamlui 保持独立仓库（工作区 `ui/xamlui`，本仓不引入），client 通过预构建库 + 头文件引用（M0 方式），
  后续可切换安装前缀模式；对 xamlui 的新能力需求在 xamlui 仓内实现，保持框架通用。
- 构建约定沿用工作区规则：out-of-source 到 `build/client`，不加 `-j`，
  依赖走 `$HOME/install`（nanopb 等）+ 仓库内引用（xamlui）。

## 3. 客户端与服务端的对接方式

- **REST 对齐管理页**：`www/app.js` 是服务端 API 的完整参考实现；客户端 API 层
  逐个对齐（登录换 token → `Authorization: Bearer`；功能权限经 FeatureAllowed 过滤）。
- **远控会话**：客户端间 Message 协议对齐官方 `message.proto`（互通优先，见 §4）。
- **通知**：与管理页同一 WebSocket 通道，客户端长连推送任务/事件。

## 4. 远控模块协议策略

客户端间 Message 协议对齐官方（互通优先）：M-主控直接连现有官方被控端、
M-被控先接受官方主控端——每端独立验收。规格见 `client/docs/client_proto.md`
（MVP 子集 + 状态机 + 抓包核验清单）。

## 5. 远控模块关键技术方案

> 编号说明：§3 是远控模块的协议策略；本节是远控模块内部的技术方案。
> 客户端基座（登录/REST/通知/导航）为通用设施，无协议细节。

### 5.1 信令与连接（core/rdesk）
- UDP 21116：`RegisterPeer`（30s 心跳）/`RegisterPk`/`PunchHole`/`RequestRelay`，
  消息体对齐 §4 清单；`AddrMangle` 按字段实现（§5）。
- 服务端公钥（Ed25519 身份对，§6）在客户端首连时校验（防中间人），与官方行为一致。
- 打洞失败自动回落中继：`RelayResponse{uuid, relay_server, pk}` → 连 21117 发 uuid 配对。
- 加密：secure_tcp（§7.5）为必选路径；WS 变体（21118）作为备用通道（复用网页端经验）。

### 5.2 视频链路
- 被控端：捕获（DXGI Duplication / X11 XSHM+Damage，含脏矩形）→ 增量编码
  （MVP: libvpx VP8 软编，thirdparty 内嵌源码，与 xamlui thirdparty 模式一致）。
- 主控端：libvpx 软解 → YUV → **Skia 直绘**（xamlui 渲染层即是 Skia，
  YUV→RGB 走 Skia YUV 图像/着色器，避免一次 CPU 转换）。
- 目标基线：1080p@25–30 软编软绘单机可用（web 端 VP8 1080p 已验证可接受）；
  硬件编解码（Media Foundation / NVENC / VAAPI）放 M4。

### 5.3 登录 / 免密 / 地址簿（21114）
- 客户端登录：hash(salt+password) 经 `LoginRequest`（21114 的登录接口），拿 token。
- 无人值守：被控端校验 `HashRequest/HashResponse`（salt/challenge）——对齐官方握手；
  登录成功后**上传设备 hash 到 rdesk_cred**（与 web 端免密同一张表）→
  自研客户端与 web 管理页免密双向收益。
- 地址簿：登录后拉取 `/api/ab`（只读 MVP），地址簿编辑仍以管理页/官方客户端为主。
- 归属：被控端登录后心跳带用户 → 服务端自动写 `rdesk_peer.owner`（机制已在）。

### 5.4 客户端侧能力说明（定案）
- **视频帧绘制表面**：直接使用 xamlui 现有渲染能力（Skia 画布上绘制解码帧），
  不新增框架接口；性能优化（纹理直传等）待会话页实现后再细化。
- **系统托盘**：**不作为 xamlui 功能**——托盘图标/菜单由 `linas-host`（agent）
  在平台层自实现（Windows `NOTIFYICONDATA`、Linux StatusNotifier/XEmbed），
  与 UI 框架解耦。
- 登录/免密/地址簿（21114）见 §4.3；通用 REST/通知为基座设施（M1）。

## 6. 里程碑（每步可独立验收 + 及时提交）

| 阶段 | 内容 | 验收标准 |
|---|---|---|
| **M0 底座**（先行）✅ 2026-11-12 | `client/` 骨架、core 接口定义、`client_proto.md` 规格（message.proto 子集：握手/登录/视频帧/键鼠/剪贴板/pong）、信令客户端打通（UDP 注册/心跳/ID 分配回显）、xamlui 集成烟囱工程 | ✅ 信令注册/key 确认通过（`build/client/host/linas-host`，设备 ID 落 `rdesk_peer` 且 `last_seen` 刷新，「发现」在线）；xamlui 烟囱窗口可运行 |
| **M1 客户端基座**（代码完成，待真机登录验收） | 登录页（`/api/login` + token 持久化）、REST API 客户端（鉴权/错误处理）、应用壳（NavigationView 导航 + 模块挂载 + 权限探测隐藏）、退出登录；HTTP 客户端 M1 仅 http（TLS 后续）；通知 WS 通道顺延到首个使用它的模块 | 真实服务端登录成功，壳内可切换（空的）模块页，权限差异可见（403 模块入口隐藏） |
| **M1.5 模块落地**（代码完成，待真机验收）✅ | 普通用户模块在客户端落地：概览（system/health/shares 摘要）、文件（浏览/下载/建目录/删除，上传 API 就绪）、共享清单、媒体图库、视频/音乐清单、下载任务（列表/新建/暂停/恢复/取消/删除）、远控设备列表（会话 UI 属 M2） | ✅ 构建通过；全部 REST 端点对真实服务端验证存在（401 鉴权正常） |
| **M1.6 客户端收敛**（2026-11-16） | 管理端页面（审计/用户/磁盘）从客户端移除；
  管理员登录也按普通用户呈现；回收站并入文件页工具条 | 导航仅剩普通用户模块；
  admin 登录无管理入口 |
| **M2 远控主控 MVP**（原 M1） | 设备列表模块（`/api/rdesk/peers` 免密/在线标记）、发起连接（打洞→中继回落）、与**官方被控端**互通（登录握手/视频帧渲染/键鼠/剪贴板）、会话页（全屏/断开） | 自研主控端控制官方被控端（家里/办公机）可用 |
| **M3 被控 agent MVP**（原 M2） | Windows 服务安装/托盘/无人值守密码、DXGI 捕获 + VP8 编码、输入注入、剪贴板；**官方主控端**可连自研被控端 | 官方客户端控制自研被控端可用 |
| **M4 远控闭环** | 自研主控 ↔ 自研被控全链路、文件传输（对齐官方文件协议）、连接确认模式 | 双自研端日常可用 |
| **M5 文件模块** | 文件浏览/上传/下载/分享链接（对齐 `/api/files/*`），大文件分块与断点；云盘操作入口：详情抽屉、版本历史、冲突弹窗、搜索、回收站（见 §9） | 与管理页/网页端操作等价 |
| **M6 媒体 / 下载 / 通知中心** | 相册与播放（`/api/media/*`）、下载任务（`/api/downloads*`，含“打开所在文件夹”）、通知中心（含同步/冲突事件） | 各模块核心操作可用 |
| **M7 Linux 完善** | X11 被控端（XSHM/Damage + XTEST + systemd unit）、多屏、画质/延迟显示、hwcodec 评估 | Linux 被控端日常可用 |
| **M8 其他平台评估** | Android/iOS：核心库交叉编译 + 平台 UI 选型（届时再定，xamlui 不强加） | 出评估结论 |
| **M9 同步模块**（服务端 P4 就绪后） | `client/core` 新增 REST/WS/uploader/同步引擎；侧边新增「同步」页（配对向导/进度/冲突/限速/暂停）；文件模块补云盘入口（见 §9） | Linux/Windows 双向同步日常可用 |

> 业务模块顺序（M5/M6）可按需求调换；M1 基座先行不动摇——所有模块都挂它上面。
> 两端并行的推进方式：core 库单一主干，主控/被控各自分支特性按节奏合入；
> 互通点（M2 末、M3 末、M4）是硬验收门。

## 7. 风险与对策

### 远控模块
| 风险 | 对策 |
|---|---|
| 官方 message.proto 规格工作量（覆盖面大） | MVP 只实现握手/登录/视频/键鼠/剪贴板/pong 子集；逐条对照官方客户端抓包验证；未覆盖条目（远程打印/隧道/端口转发）明确不支持 |
| 软编 1080p CPU 占用 | 捕获脏矩形 + 帧率自适应（画面静止降帧）；hwcodec 在 M7 前评估 |
| Windows 服务态捕获（UAC 安全桌面/RDP 断开黑屏） | MVP 先做「用户态托盘进程 + 开机自启」，服务态捕获与降权作为专项 |
| Wayland（捕获/注入是深水区） | Linux MVP 明确 X11-only，Wayland 检测到则提示切 X11，libei/PipeWire 放远期 |
| 与官方客户端互通的版本回归 | 锁定对齐的官方版本基线（现网家用/办公机版本），官方端升级时跑互通回归 |

### 全功能客户端
| 风险 | 对策 |
|---|---|
| REST API 对齐遗漏（管理页 API 分散） | 以 `www/app.js` 为唯一参考实现，逐模块对齐 + 用管理页同时操作做对照验收 |
| xamlui 控件完备度（列表/表格/图片/视频表面等） | 每模块开工前做控件清单核对；缺口在 xamlui 仓补，保持框架通用 |
| C++ 客户端工作量 vs 网页端已有能力 | MVP 每模块只做高频操作子集，长尾操作仍引导到管理页 |

## 8. 待定事项

- 客户端/进程命名（linas-client / linas-host 为暂名）
- 是否保留 WS 信令路径（21118）作为必选备用，或仅 UDP/TCP（建议保留——网页端经验可直接复用）
- 安装器形态（MSI / 单 exe 静音安装 / 绿色版）
- macOS：xamlui macos 平台层为桩——列为待定，与 M8 一并评估
- Android：已按独立 Kotlin/Compose 方案启动（见 `android_client_plan.md`），xamlui 不参与
- 业务模块先后顺序（M5 文件 / M6 媒体下载通知）按实际需求可调

## 9. 云盘与同步的 UI 操作入口

> 服务端设计（索引/版本/回收站/同步协议/表结构）见 **`cloud_drive_design.md`**。
> 客户端同步实现规格（协议契约/本地状态库/算法/UI）见 **`sync_client_design.md`**。
> 本节只定义客户端在**现有应用壳与模块**上新增哪些入口，不改架构、不新建壳。

### 9.1 约束

- 复用 M1 应用壳：侧边导航 + 模块页 + 功能权限过滤；新增页面只是挂载点，不动框架。
- 每个入口对齐既有 REST API；同步接口是本期新增（`/api/sync/v1`），其余沿用 `/api/files/*`。
- 服务端已就绪：上传（分块/续传）、版本、检索、收藏/最近/活动/详情、同步设备/配对/增量/清单/下载
  与写入（设备令牌 + `baseVersion` 冲突检测）；客户端按 **`sync_client_design.md`** 实现。
- 覆盖/删除/恢复覆盖必须二次确认；冲突**永不静默覆盖**。
- 客户端只做高频操作子集，长尾引导到管理页。

### 9.2 文件模块（M5 内补入口）

| 入口 | 行为 | 服务端 API |
|---|---|---|
| 侧边「文件」位置列表 | 我的网盘 / 本地文件夹 / 收藏夹 / 回收站 | `/api/files`、`/api/files/favorites`、`/api/trash/all` |
| 顶部搜索框 | 当前目录 / 全局切换（防抖 300ms） | `/api/files/search` |
| 排序 / 分页 | 名称、时间、大小、类型 | `/api/files?sort=&order=&offset=&limit=` |
| 上传 | 选文件 / 选文件夹 / 拖拽；分块 + 断点续传 + 进度 | `/api/files/upload/init`、`PATCH /upload/{id}`、`/complete` |
| 右键：下载 / 打开 | 单文件下载、目录 ZIP | `/api/files/download`、`/api/files/zip` |
| 右键：重命名 / 删除 | 删除进回收站并提示可恢复 | `/api/files/rename`、`DELETE /api/files` |
| 右键：详情 | 大小/时间/所有者/ETag/哈希/版本数/分享状态 | `/api/files/entry` |
| 右键：版本历史 | 列表 / 下载 / 恢复 | `/api/files/versions*` |
| 右键：分享链接 | 生成 / 复制 / 撤销 | `/api/share-links` |
| 冲突弹窗 | 覆盖 / 保留两者 / 跳过（默认保留两者） | `409` + `/api/files/conflict/resolve` |
| 回收站视图 | 跨根列表 / 恢复 / 清空 | `/api/trash*` |

控件：`BreadcrumbBar`、`AutoSuggestBox`、`ContextMenu`、`SplitView`（详情抽屉）、`InfoBar`（冲突/提示）、
`ProgressRing`（上传）；列表用 `ItemsView` + `ItemContainer`（xamlui 无 ListView/GridView，必要时在框架内补通用列表）。

### 9.3 同步页（M9，侧边导航新增「同步」）

| 区域 | 入口 | 行为 |
|---|---|---|
| 顶部 | 连接状态 / 暂停全部 / 限速 | `/api/sync/v1/status` |
| 空态 | 「添加同步文件夹」 | 打开配对向导 |
| 向导① | 选服务器位置 | `GET /ping` 的白名单根（默认只有「我的空间」）+ 目录树 |
| 向导② | 选本地文件夹 | 系统目录选择器；拒绝盘根与路径重叠 |
| 向导③ | 方向 / 忽略规则 | 双向、仅上传、仅下载；`.linasignore` |
| 文件夹卡片 | 状态、当前文件、速度、剩余、最近同步 | `/status` + WS `sync.change` |
| 文件夹卡片 | 暂停 / 立即同步 / 打开本地目录 / 移除 | 移除只删配对不删文件（二次确认） |
| 冲突列表 | 保留本地 / 保留远端 / 两者都留 | 展示双方大小/时间/哈希 |
| 日志 | 最近 200 条事件，可导出 | 本地 `state.db` |

入口结论：**同步只在侧边「同步」页发起**，v1 不在文件页右键加“同步此文件夹”。

### 9.4 其他模块

| 模块 | 入口 | 说明 |
|---|---|---|
| 下载（M6） | 完成项「打开所在文件夹」 | 使用任务 `final_path` |
| 下载（M6） | 新建任务目标位置下拉 | 复用 `[Download] roots`（`@private/@public/share:x`） |
| 通知中心 | 同步失败 / 冲突 / 配额告警 | WS `sync.change` + 通知通道 |
| 设置 | 服务器地址、账号、设备名 | 设备名用于冲突副本命名 |

### 9.5 core 新增服务层

`rest_client`（HTTPS/JSON/Bearer/重试）、`ws_client`（订阅 `/ws`）、`uploader`（分块/续传/限速）、
`sync engine`（扫描/watcher/队列/冲突/续传）。依赖：`uvnetplus`、`crypto`（SHA-256）、`ludb`、`uvlogplus`、`util`，
均从 `$HOME/install` 查找（当前 client 只依赖 nanopb，需补 CMake 查找）。

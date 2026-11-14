# Linas Client（Linas 全功能客户端，跨平台）

Linas 服务端（NAS）的原生客户端：登录/文件/媒体/下载/通知/**远程桌面**等全部能力，
模块化挂载在统一的应用壳上。UI 用自研 xamlui（C++20/Skia），Windows/Linux 同步。

- 规划文档：`../doc/linas_client_plan.md`（云盘/同步：`../doc/cloud_drive_design.md`）
- 协议规格：`docs/client_proto.md`（远控模块，对齐官方 message.proto 子集）
- 原则：服务端零改动（REST API 对齐管理页 `www/app.js` 参考实现）；模块化，按权限显隐

结构：
- `core/`   平台无关核心（当前：rdesk 信令；将长出 认证/REST/通知/各模块服务层）
- `host/`   `linas-host` 设备代理（被控端；M0 为信令客户端）
- `app/`    `linas-client` 主应用（xamlui 壳 + 模块页面）
- `modules/` 功能模块（rdesk / files / media / downloads / …，逐步长出）

## M0 状态 ✅

- [x] 代码并入 Linas 仓（`Linas/client/`）+ rdcore 静态库（rendezvous 信令客户端：注册/心跳/key 确认状态机）
- [x] `linas-host` headless 信令客户端（30s 周期心跳，管理页「发现」可见）
- [x] `linas-client` xamlui 烟囱窗口（显示本机 ID/服务器）
- [x] 协议规格初稿

## M2 状态（Stage A 完成 2026-11-13；Stage B 进行中）

- [x] **Stage A 中继链路**（无头验收通过，对真实服务端 + 在线办公机官方被控端）：
  - `core/ws_client`：极简 WebSocket 客户端（RFC6455 掩码帧/ping-pong）
  - `core/rdesk_link`：WS 信令（21118 `/ws/id`）RequestRelay → RelayResponse
    （uuid/relay_server/version/signedPk）→ TCP 中继挂载（首帧
    `RequestRelay{id:"",uuid,licence_key}`）→ 会话帧泵（BytesCodec 逐帧解析）
  - `tools/relay-smoke`：无头验收工具（登录不需要——Key 直传）
- [ ] **Stage B 会话**：message.proto nanopb 生成、登录 hash 算法（从网页引擎
  `index.js` 提取）、LoginRequest/LoginResponse、视频帧(vp8s)解码渲染、键鼠/剪贴板

## M1 状态（代码完成，待真机登录验收）

- [x] `core/http_client`：极简 HTTP/1.1 客户端（http://，Content-Length/chunked，
      非阻塞连接 + 超时；HTTPS 明确报错，TLS 后续接入）
- [x] `core/linas_api`：登录（含 2FA 提示）/登出/ticket/permissions（cJSON）
- [x] 登录视图（服务器地址/用户名/密码 + 错误提示；token/用户名随配置持久化）
- [x] 应用壳：NavigationView 导航（远程桌面/文件/媒体/下载/共享/退出登录），
      每模块按探测接口 403 隐藏入口，占位页显示 REST 通道状态（Dispatcher 回投）
- [x] HTTP 链路对真实服务端验证通过（401 用户名或密码错误 / 连接失败 / HTTPS 提示）
- [ ] 带正确账号的登录 + 壳切换（待真机验收）
- [x] HTTP 链路对真实服务端验证通过（401 用户名或密码错误 / 连接失败 / HTTPS 提示）
- [ ] 带正确账号的登录 + 壳切换（待真机验收）

## 构建（不加 -j）

```bash
ROOT=/home/user/code
cmake -S $ROOT/Linas/client -B $ROOT/build/client \
      -DCMAKE_INSTALL_PREFIX=$HOME/install -DCMAKE_BUILD_TYPE=Release
cmake --build $ROOT/build/client        # 不加 -j
```

> 客户端是本仓内的**独立 CMake 工程**（不需要每次构建整仓）；
> 若 xamlui 不在默认位置，用 `-DCLIENT_XAMLUI_DIR=<路径>` 指定，或安装到 `$HOME/install`。

依赖：nanopb（$HOME/install 前缀，thirdparty/nanopb 构建安装）；
主控端另需 xamlui 预构建产物（默认 `<工作区>/ui/xamlui/build/lib/Debug/libxamlui.so`）。

## 运行

```bash
# 被控端（信令客户端）：默认配置 ./linas-host.conf，首次启动自动生成身份
./build/client/host/linas-host
# 主控端（xamlui 窗口）
./build/client/app/linas-client
```

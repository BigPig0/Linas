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

## M0 状态

- [x] 代码并入 Linas 仓（`Linas/client/`）+ rdcore 静态库（rendezvous 信令客户端：注册/心跳/key 确认状态机）
- [x] `linas-host` headless 信令客户端（30s 周期心跳，管理页「发现」可见）
- [x] `linas-client` xamlui 烟囱窗口（显示本机 ID/服务器）
- [x] 协议规格初稿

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

# Linas Client（自研远程桌面客户端）

跨平台客户端：主控端 `linas-client`（xamlui UI）+ 被控端 `linas-host`（服务/托盘）。
会话核心 `rdcore` 平台无关（信令/打洞/中继/编解码抽象）。

规划文档：`../doc/linas_client_plan.md`
协议规格：`docs/client_proto.md`（对齐官方 message.proto 子集）

## M0 状态

- [x] 仓库骨架 + rdcore 静态库（rendezvous 信令客户端：注册/心跳/key 确认状态机）
- [x] `linas-host` headless 信令客户端（30s 周期心跳，管理页「发现」可见）
- [x] `linas-client` xamlui 烟囱窗口（显示本机 ID/服务器）
- [x] 协议规格初稿

## 构建（不加 -j）

```bash
ROOT=/home/user/code
cmake -S $ROOT/client -B $ROOT/build/client \
      -DCMAKE_INSTALL_PREFIX=$HOME/install -DCMAKE_BUILD_TYPE=Release
cmake --build $ROOT/build/client
```

依赖：nanopb（$HOME/install 前缀，thirdparty/nanopb 构建安装）；
主控端另需 `ui/xamlui/build/lib/Debug/libxamlui.so`（预构建产物）。

## 运行

```bash
# 被控端（信令客户端）：默认配置 ./linas-host.conf，首次启动自动生成身份
./build/client/host/linas-host
# 主控端（xamlui 窗口）
./build/client/app/linas-client
```

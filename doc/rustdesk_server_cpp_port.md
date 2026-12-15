# RustDesk 服务端 C++ 移植设计（Linas `rdesk` 模块）

> 状态: 设计定稿，实施中（P0/P1/P2/P3/P5 完成，2026-11-05；P4 待开发）
> 目标: 在 Linas 内以 C++ 实现 RustDesk 服务端（信令 hbbs + 中继 hbbr + 精简 API），
> 与官方 RustDesk 客户端二进制级互通；docker 中的 Rust 官方服务端已停用，
> 其数据目录保留为回退快照。

---

## 1. 范围与不做什么

实现（P0-P5 见 §10）：rendezvous 信令（UDP/TCP/WS）、中继（TCP/WS）、NAT 测试、精简 API（登录/地址簿/设备）、
管理页挂 linas-web。

不做（除非后续需要）：Pro 专属能力（web console 完整版、强制登录）、WebRTC/
HttpProxy/IceCandidate 消息、multi-server serial 轮换（单机部署不需要）、软件更新检查、
hbbr 控制台命令（可简化为日志）。新版客户端 TCP 信令的 `secure_tcp`
（KeyExchange + XSalsa20-Poly1305）已实现，见 §7.5。

## 2. 传输与端口矩阵

| 端口 | 协议 | 用途 | 来源 |
|---|---|---|---|
| 21116 | UDP | 心跳 RegisterPeer、注册 RegisterPk、打洞信令下发、PunchHoleSent/LocalAddr 回包 | hbbs |
| 21116 | TCP | secure_tcp 握手、注册、PunchHoleRequest/RequestRelay/RelayResponse/PunchHoleSent 上行；禁用 UDP 的客户端长连接下发；HttpProxyRequest/Response（客户端 API 回退） | hbbs |
| 8443 | TCP(TLS/WSS) | nginx 反代网页客户端 WSS：`/ws/id`→21118、`/ws/relay`→21119 | 部署 |
| 21115 | TCP | NAT 类型测试（port = 端口-1）；本地回环 = 运行时控制台（可简化） | hbbs |
| 21114 | TCP(HTTP) | RustDesk 客户端 API（登录/地址簿/心跳），由 **linas-web** 提供 | 社区惯例 |
| 21118 | TCP(WS) | 网页客户端信令（WS 二进制帧 = RendezvousMessage） | hbbs |
| 21117 | TCP | 中继握手(RequestRelay protobuf 帧) + 配对后原始字节流 | hbbr |
| 21119 | TCP(WS) | 网页客户端中继（与 21117 共用配对表，可异构互配） | hbbr |

信令 UDP 为明文（会话内容加密由客户端 E2E 完成，服务器只见打洞信令）。
21116 TCP 对新版客户端支持 `secure_tcp`（见 §7.5）；21115 NAT 测试不做握手，
老客户端/未调用 secure_tcp 的连接仍按明文兼容。对外暴露复用现有路由器转发
21116(tcp+udp)/21117；网页客户端（21118/21119）需要额外端口转发或经 nginx wss 反代
（WS 信令已解析 nginx 的 X-Real-IP；WS 中继按 uuid 配对，不依赖客户端 IP）。

## 3. TCP 分帧 — BytesCodec（必须逐字节一致）

可变长头部，payload 长度 `len` 左移 2 位，低 2 位承载"头部长度-1"：

| len 范围 | 头部 | 编码 |
|---|---|---|
| ≤ 0x3F | 1 字节 | `len << 2` |
| ≤ 0x3FFF | 2 字节 LE | `(len << 2) \| 1` |
| ≤ 0x3FFFFF | 3 字节 LE | `(len << 2) \| 2` |
| ≤ 0x3FFFFFFF | 4 字节 LE | `(len << 2) \| 3` |

解码：取首字节低 2 位得头长 h，读 h 字节小端整数右移 2 位 = payload 长度。
配对成功进入中继后调用等价的 `set_raw()`：不再有帧头，纯字节透传。
UDP 无帧：一个数据报 = 一个 protobuf 消息。

## 4. 消息清单（rendezvous.proto，oneof 字段号）

| field | 消息 | 方向 | 用途 |
|---|---|---|---|
| 6 | RegisterPeer{id, serial} | 客户端→服 | 心跳/上线（主要走 UDP） |
| 7 | RegisterPeerResponse{request_pk} | 服→客 | request_pk=true 表示要求补发 RegisterPk |
| 8 | PunchHoleRequest{id, nat_type, licence_key, conn_type, udp_port, force_relay, version, switch_code...} | 主控→服(TCP) | 请求连接被控端 |
| 9 | PunchHole{socket_addr*, nat_type, relay_server} | 服→被控 | 通知被控端打洞（地址为混淆编码的主控地址） |
| 10 | PunchHoleSent{socket_addr*, id, relay_server, nat_type, version} | 被控→服 | "我已打洞"，服务器转回主控 |
| 11 | PunchHoleResponse{socket_addr*, pk, failure, relay_server, nat_type/is_local, is_udp} | 服→主控 | pk = 服务器 ed25519 签名的 IdPk{ id, pk }（version 非空时） |
| 12/13 | FetchLocalAddr / LocalAddr | 同内网分支 | 同内网时改走本地地址发现 |
| 14 | ConfigUpdate{serial, rendezvous_servers} | 服→客 | 多机 serial 同步（单机可不实现下行） |
| 15 | RegisterPk{id, uuid, pk, old_id, no_register_device} | 客户端→服(UDP) | 注册公钥 + 周期保活 |
| 16 | RegisterPkResponse{result, keep_alive} | 服→客 | result: OK/UUID_MISMATCH/ID_EXISTS/TOO_FREQUENT/INVALID_ID_FORMAT/NOT_SUPPORT/SERVER_ERROR/NOT_DEPLOYED |
| 18 | RequestRelay{id, uuid, socket_addr*, relay_server, secure, licence_key, conn_type} | 双方→服/服→被控 | 请求中继 |
| 19 | RelayResponse{socket_addr*, uuid, relay_server, pk(签名), refuse_reason} | 服→双方 | 中继入口确认 |
| 20/21 | TestNatRequest{serial} / TestNatResponse{port, cu} | 客户端↔服(21115) | NAT 类型探测 |
| 23/24 | OnlineRequest{id, peers[]} / OnlineResponse{states 位图} | 客户端↔服(21115) | 批量在线状态查询 |
| 17/22/25-29 | SoftwareUpdate / PeerDiscovery / KeyExchange / HealthCheck / HttpProxy / IceCandidate | — | 一期不实现 |

`*socket_addr` 字段不是普通字节串，而是 **AddrMangle 混淆编码**（§5）。
握手实测样例（本机 nc 捕获，84 字节）：`7a 52 | 0a 08 "95430236" | 12 24 <uuid36B> | 1a 20 <pk32B>`
= 外层 field15(RegisterPk)，内层 id/uuid/pk。

## 5. AddrMangle 地址混淆（必须逐位一致）

动机（源码注释）：部分路由器/防火墙扫描包内容，若发现属于自己 NAT 池的 IP 会干扰映射。

**编码（IPv4）**：
```
tm   = (now_micros as u32) as u128        // 微秒时间戳截断为 32 位
ip   = u32::from_le_bytes(ip.octets()) as u128
port = port as u128
v    = ((ip + tm) << 49) | (tm << 17) | (port + (tm & 0xFFFF))
out  = v.to_le_bytes() 并去掉末尾的 0 字节（最少保留 1 字节）
```
**解码**：补零到 16 字节按小端读 u128：
```
tm   = (n >> 17) & 0xFFFFFFFF
ip   = ((n >> 49) - tm) as u32 → 小端 4 字节
port = (n & 0xFFFFFF) - (tm & 0xFFFF)
```
IPv6：16 字节地址 + 2 字节小端端口，共 18 字节，无混淆。
自测向量：`192.168.16.32:21116` encode→decode 必须还原（Rust 版自带此测试）。

## 6. 密钥

- ed25519 密钥对，`id_ed25519`（base64 私钥 64B = seed32+pub32）+ `id_ed25519.pub`（base64 公钥 32B）。
- **公钥即客户端配置的 Key**，同时是 PunchHoleRequest.licence_key / RequestRelay.licence_key 的校验值。
- 生成循环：随机生成后检查公钥 base64 **不含 `/` 与 `:`**，否则重新生成（≤300 次）。
- 用途：`get_pk(version, id)` —— 若客户端 version 字符串非空且服务器有私钥，
  对 `IdPk{id, pk}` 的 protobuf 字节做 ed25519 签名（64B）放入 PunchHoleResponse.pk /
  PunchHoleSent/PunchHoleResponse 转发链与 RelayResponse.pk。
- ed25519 签名：**复用 mbedtls 4.2.0 PSA**（thirdparty/mbedtls = 4.2.0 + tf-psa-crypto），
  uvnetplus ssh 模块已打通完整链路（`mbedtls_pk_parse_key` → `mbedtls_pk_import_into_psa` →
  `PSA_KEY_USAGE_SIGN_MESSAGE` 纯 Ed25519 消息签名），并有 `Ed25519Supported()` 运行时检查；
  按 Linas 约定将该能力提炼为 uvnetplus 通用接口后由 rdesk 调用（openssl 后端亦可用
  `EVP_PKEY_ED25519`）。RustDesk 密钥为 sodium 风格 base64(seed32+pub32)，与标准 RFC 8032
  实现互操作无碍，仅需按 seed 展开密钥对。注意确认 PSA 构建启用 PURE_EDDSA。
- 已知限制：实测该 mbedtls 构建的 PSA **不支持 Ed25519 密钥生成**（psa_generate_key 失败），
  但**解析 + 签名**正常（ssh 模块同路径已验证）。因此部署必须提供官方 `id_ed25519`
  密钥文件（迁移场景默认满足）；纯新部署时可用官方 rustdesk-server 一次性生成密钥后拷入。

## 7. 信令服务器行为规格（hbbs 移植规格）

常量（照抄）：REG_TIMEOUT=30_000ms（超时判离线）；MAX_PEER_ID_LEN=253；
RegisterPk 频控：同一 IP 60s 内 >30 次 → TOO_FREQUENT，一天 >300 个新 id → 拒绝重复；
同一 id 的 RegisterPk 6s 内 >2 次 → TOO_FREQUENT；TCP 每消息读超时 30s。

### 7.1 RegisterPeer（UDP）
1. id 为空或 >253 → 忽略。
2. 更新内存 peer 的 socket_addr/last_reg_time。
3. `request_pk = (pk为空 || IP变更)`；新 id 必然 true。
4. 回 RegisterPeerResponse{request_pk}。
5. 服务器 serial > 消息 serial 时附发 ConfigUpdate（单机可不做）。
6. **心跳落库**：每次 RegisterPeer 都会刷新 `rdesk_peer.last_seen`（30s 节流），
   供 linas-web 管理页判断在线。注意客户端在 key 未确认时心跳发的是 RegisterPk
   而非 RegisterPeer（见 7.2），因此两条路径都要刷新。

### 7.2 RegisterPk（UDP）
1. uuid 或 pk 为空 → 忽略；id 长度不在 [6,253] → UUID_MISMATCH。
2. IP 频控（见上）→ TOO_FREQUENT。
3. 既有 peer 比对：uuid 不一致 → UUID_MISMATCH；ip 变更且 pk 变更 → UUID_MISMATCH。
4. 6s 窗口 >2 次 → TOO_FREQUENT。
5. id/uuid/pk/ip 任一变更 → 内存更新 + DB 写入（insert 无 guid / update 有 guid），
   DB 失败 → SERVER_ERROR。
6. 回 RegisterPkResponse{result=OK}（keep_alive 保持 0，与官方一致；客户端沿用自身默认
   连接超时。早先填 5 会让客户端按 keep_alive*1.5 主动重连 TCP/WS）。
7. **心跳落库**：无论 uuid/pk 是否变化都刷新 `last_seen`（客户端未确认 key 时以
   RegisterPk 作为周期心跳，实测局域网设备约 60s 一次、办公机因 UDP 应答被丢约 3s 重试）。

### 7.3 TCP 信令（21116）
每条连接循环读帧（30s 超时断开）：
- **PunchHoleRequest**（主控 A）：key 校验失败 → LICENSE_MISMATCH；
  peer 不存在 → ID_NOT_EXIST；距 last_reg_time ≥30s → OFFLINE；
  同公网 IP（同内网）→ 回 FetchLocalAddr（B 再回 LocalAddr 转 A）；
  ALWAYS_USE_RELAY 或 A/B 一边在内网一边不在 → nat_type=SYMMETRIC 强制中继；
  正常 → 组 PunchHole{socket_addr=AddrMangle(A), nat_type, relay_server} 发给 B：
  B 有 TCP 长连接（禁用 UDP）时经该连接下发（加密），否则走 UDP 注册地址；
  A 的 TCP sink 暂存（tcp_punch 表，key=A 地址）用于后续回包。
- **PunchHoleSent**（被控 B）：socket_addr 解码出 A 地址 → 组 PunchHoleResponse{
  socket_addr=AddrMangle(B), pk=签名, nat_type, relay_server} → 经暂存的 A 连接回投。
  B 的 PunchHoleSent 可能经 UDP（普通 UDP 打洞）或 TCP（TCP punch）到达，两条路径都处理。
- **LocalAddr**（同内网分支）：转 PunchHoleResponse{socket_addr=B 本地地址, is_local=true}；
  UDP/TCP 到达均可。
- **RequestRelay**（A）：转发给 B；B 有 TCP 长连接时经该连接下发，否则走 UDP 注册地址。
- **RelayResponse**（B）：解码 socket_addr 得 A → 补 pk 签名 → 经暂存 sink 发 A。
- **TestNatRequest** → TestNatResponse{port=客户端源端口}（21115 上同）。
- **HttpProxyRequest**（新版客户端 API 回退）：secure_tcp 连接上收到后，向本机
  linas-web API（RDesk.apiHost/apiPort，默认 127.0.0.1:21114）发起同 method/path/
  headers/body 的 HTTP 请求，把 status/headers/body 封装成 HttpProxyResponse 加密回投。
  这样办公网只放行 21116 时，登录/地址簿/心跳仍可用。
- **RegisterPk 走 TCP** → 校验 ID/uuid/pk、写库、回 RegisterPkResponse；同时把该连接
  记录为 ID 的长连接（`m_peerConns`），供禁用 UDP 的被控端接收 PunchHole/RequestRelay。
- **OnlineRequest** → OnlineResponse 位图（last_reg_time < 30s 为在线）。

### 7.5 secure_tcp（21116 TCP，新版客户端）

新版客户端在 `start_tcp`（禁用 UDP / WS / proxy）与被控端 `secure_tcp_required`
（WebRTC、部分 punch/relay 路径）下会先等服务器发 `KeyExchange`；不实现会一直重连。
服务端在每条 21116 TCP 连接建立后立即发送：

```
KeyExchange {
  keys[0] = Ed25519_sign(server_key, eph_x25519_pk)   // 64B
  version = 0
}
```

客户端验证签名后回：

```
KeyExchange {
  keys[0] = client_eph_x25519_pk                    // 32B
  keys[1] = crypto_box_seal(secretbox_key, zero_nonce) // 48B
  version = 0
}
```

服务端用临时 X25519 私钥 `crypto_box_open_easy` 解出 32B secretbox key；此后该连接
所有帧体用 XSalsa20-Poly1305 加密：`nonce[0..8] = 小端递增计数器`（首帧/首响应均为 1），
剩余 16B 为 0；空帧心跳不参与计数。`version=0` 为双向共用一个 key；不实现 v1 split key。
实现依赖 libsodium（X25519 + XSalsa20-Poly1305 + Ed25519），安装前缀即可；
`CKeyStore::SignWithSeed` 直接用 libsodium 从 32B seed 派生 Ed25519 密钥并签名。

兼容策略：服务端先发 KeyExchange；如果客户端第一帧不是 KeyExchange（老客户端/普通
punch 连接），按明文处理，不强制加密。21115 NAT 测试不做握手；WS 路径本来就不加密。

### 7.4 WS 变体（21118，已实现）
HTTP Upgrade 握手（RFC6455，accept key 用 uvnetplus 现成实现）后，每个 WS **二进制帧**
= 一个 RendezvousMessage protobuf（无 LengthCodec 长度前缀，与 TCP 不同）。
信令处理与 TCP 对齐：RegisterPk（同套校验链、不更新 UDP 打洞地址）、RegisterPeer 心跳、
PunchHoleRequest（同 licence_key/在线/LAN 判定，仅转发打洞、不暂存 WS 回投通道——
网页端无 UDP，等不到打洞结果会自动回落 request_relay）、RequestRelay（转发给被控端 +
向请求方回 RelayResponse{uuid, relay_server}）、TestNatRequest。
客户端地址优先取 nginx 注入的 `X-Real-IP`（其次 `X-Forwarded-For` 首段），
未反代时回退 TCP 对端地址。网页端 PunchHole 强制 `force_relay=true`，RelayResponse
统一给公网 relayServer（浏览器不能 UDP 打洞，也不应拿到 192.168.x.x）。

## 8. 中继服务器行为规格（hbbr 移植规格，已实现）

1. 双方先后连入，首条消息为 LengthCodec 分帧的 RequestRelay{uuid, id, licence_key}；
   `id` 为空 = 主控端（Requester），非空 = 被控端（Peer）。
2. licence_key 校验：**客户端携带非空且 ≠ 服务器公钥串** → 关闭连接（日志 warn）；
   空 key 放行（对齐官方宽松语义）。
3. uuid 配对：先到方挂起（30s 超时，`CRelayHub::Sweep` 周期清理），第二方到达即配对。
   **同侧首帧自动配对**：网页中继登录和部分原生被控端登录都发送 `id` 空的
   RequestRelay，会被分类到同一侧；此时 Hub 把后到端点自动放到对侧并配对
   （返回实际侧别，调用方必须更新 `ctx.side` 再做 Route/Detach）。
   活动会话已存在时拒绝第三个端点并关闭（不顶掉正在远控的连接）。
4. 配对后连接转为裸字节管道（端到端自带分帧，中继不解析）；该连接首帧之后
   同一 TCP 段里的剩余字节立即转发。**WS 中继桥的分帧约定**（`ws/ws_relay.cpp`）：
   WS 侧每条二进制消息 = 一条**裸 protobuf Message（无 LengthCodec 头）**，桥负责与
   TCP 被控端的 BytesCodec 流互转——客户端→被控端补长度头，被控端→客户端剥长度头后
   一帧一条 WS 消息。浏览器端与 rdcore（桌面/Android，2026-12-15 对齐之前误套了两层
   FrameEncode，导致经 WS 桥的会话收发全坏）都必须按此协议。
5. 双向搬运无额外限速（家用场景）；30s 空闲断开与黑名单未实现（开放问题）。
6. 实现位置：`src/rdesk/relay/relay_hub.{h,cpp}`（配对中心，TCP/WS 共用）、
   `relay/relay_server.{h,cpp}`（21117）、`ws/ws_relay.{h,cpp}`（21119 网页端）。
   WS 21119 = 21117+2；异构配对（WS 主控 ↔ TCP 被控）已冒烟验证。

## 9. 数据层

复用现有 `db_v2.sqlite3`（docker 迁移时原样拷贝），peer 表 schema 与官方一致：

```sql
create table rdesk_peer (
  guid blob primary key not null, id varchar(100) not null, uuid blob not null,
  pk blob not null, created_at datetime default(current_timestamp),
  user blob, status tinyint, note varchar(300), info text not null,
  last_seen integer not null default 0   -- v2 迁移：最近心跳（unix 秒），管理页在线判断
) without rowid;

-- 客户端 API 的地址簿（legacy 模式：整本 JSON 原样存，服务端不解析）
create table rdesk_ab (
  username varchar(255) primary key not null,
  data text not null,
  updated_at integer not null default 0
);
```

- 表名由官方 `peer` 改为 `rdesk_peer`（与 linas 既有表同库共存；列与官方一致，便于导入）。
- 语义：`guid` 为生成主键（16B uuid），`info` = JSON `{"ip":"..."}`。
- SQL 清单：`insert_peer(id,uuid,pk,info)->guid`、`update_pk(guid,id,pk,info)`、
  `get_peer(id)->guid,uuid,pk,info`、`touch_last_seen(id)`（30s 节流）。
- 内存层 PeerMap：HashMap<id, Peer>{socket_addr, last_reg_time, guid, uuid, pk, info, reg_pk 频控}。
- schema 版本：`rdesk` v1 = 建 peer 表，v2 = 加 `last_seen`（`CSchema::Migrate` 自动执行）。
- 地址簿表由 linas-web 启动时 `CREATE TABLE IF NOT EXISTS` 建立，与 linas-rdesk 共用同一 sqlite
  （WAL + busy_timeout，多进程各开连接）。

## 10. 客户端 API（P4，已实现）

RustDesk 客户端在设置「API 服务器」后调用固定路径（无法加前缀）。linas-web 自身的
`/api/login` 已被管理页占用，因此 **独立监听 `[RDesk] apiPort`（默认 21114）**，
由 linas-web 提供；鉴权复用 `CAuthManager`（同一套 users/sessions 表，Bearer 令牌）。

客户端实际走 **legacy 地址簿**：`/api/ab/personal` 返回 `null` 时客户端回落到
`GET/POST /api/ab` 整本同步；服务端把 `data` 字段（JSON 字符串）原样存 `rdesk_ab`，
不解析内容 —— 与官方客户端协议兼容，且无需实现多地址簿 guid 体系。

| 端点 | 方法 | 用途 |
|---|---|---|
| /api/login | POST | {username,password,id,uuid,deviceInfo,...} → {access_token,type,user} |
| /api/currentUser | POST | 刷新会话 / 检测 401 → UserPayload |
| /api/logout | POST | 注销当前令牌 |
| /api/login-options | GET | 返回 `[]`（无第三方 OIDC） |
| /api/ab | GET | 地址簿整本（无数据回 `null`） |
| /api/ab | POST | {data:"<JSON 字符串>"} 原样保存 |
| /api/heartbeat | POST | {id,uuid,ver} 刷新 `last_seen`（尽力而为，不强制鉴权） |
| /api/users、/api/peers、/api/device-group/accessible | GET/POST | 空集 `{total:0,data:[]}`（客户端群组页不报错） |
| /api/version | GET | `{version:"linas"}` |

响应统一带 CORS（网页版客户端跨源），OPTIONS 返回 204。UserPayload 字段对齐客户端
`flutter/lib/common/hbbs/hbbs.dart`：name/display_name/avatar/email/note/status/is_admin。
令牌 TTL 复用 `[Web] sessionTtl`；登录失败/锁定语义复用 `CAuthManager::Login`（含来源 IP 限速）。

管理页：linas-web 新增 **「远程桌面」标签**（仅管理员可见），数据来自主端口的
`GET /api/rdesk/peers`：设备 id、来源 IP、最近心跳、在线状态（`last_seen` ≤ 90s），
并展示客户端配置提示（ID 服务器/中继/API 服务器/Key）。设备在线状态来自
`rdesk_peer.last_seen`（linas-rdesk 心跳节流写库）。地址簿标签另有
`GET /api/rdesk/addressbook`：读取当前用户同步到 `rdesk_ab` 的整本地址簿，
抽取 `peers`（id/alias/username/hostname/platform/note）并合并注册表的
在线/会话中状态；非管理员只看 `owner` 为自己的设备。

部署注意：外网使用 API 服务器需放行 21114（或 nginx 反代）；仅 ID+Key 远控可不配 API。

## 11. C++ 代码结构（Linas 约定）

```
src/rdesk/
  proto/        rendezvous.proto + options + nanopb 生成物（gen/ 提交入库）
  crypto/       ed25519 密钥（mbedtls PSA）与 Key 管理
  rendezvous/   UDP 信令 + TCP 信令 + PeerRegistry（sqlite / last_seen / 频控）+ AddrMangle
  relay/        TCP 中继 21117 + CRelayHub（TCP/WS 共用配对中心）
  ws/           WS 信令 21118 + WS 中继 21119 + RFC6455 工具
  tests/        rdesk_golden_test（84B golden）/ rdesk_ws_test（帧/配对语义）
  rdesk_server.{h,cpp}  模块装配（端口自检、Sweep 定时器）
src/webapi/
  api_server_rdesk.cpp  RustDesk 客户端 API（21114）+ /api/rdesk/peers
Linas/apps/rdesk/main.cpp   → linas-rdesk（独立可执行）
```

复用：uvnetplus（TCP/UDP/WS/TLS、HTTP 服务端）、uvlogplus、ludb+ludb_sqlite。
构建：`build/Linas` out-of-source，安装前缀 `$HOME/install`，编译不加 `-j`。

## 12. 序列化选型（已定：nanopb）

需求约束：~12 条固定消息、与官方客户端字节级互通、J1900 构建环境、thirdparty 出源码编译安装的约定。

| 方案 | 构建/依赖 | 正确性保障 | 学习价值 | 结论 |
|---|---|---|---|---|
| **nanopb 0.4.9（选定）** | C，MIT；protoc+python 生成一次入库，运行时零依赖 | 高，嵌入式久经考验 | 中高 | thirdparty/nanopb 已引入，构建安装完成 |
| 手写最小读写器 | 零依赖 ~300 行 | golden test | 最大 | 备选，被 nanopb 替代 |
| protozero（header-only） | 零构建 | 中 | 高 | wire-format 库化等价物 |
| hpp-proto | **重**：C++23 / GCC13+ / Clang19+ / CMake3.25+，CPM 联网拉 glaze+is_utf8；beta | 高，自带 fuzz/CI | 中 | MIT、C++23、benchmark 优秀，但工具链升级成本超出本项目收益；Linas 全线 C++23 现代化时可复评 |
| libprotobuf 官方 | 重（v22+ 拖 abseil） | 最高 | 低 | 不采用 |

**nanopb 集成要点**（踩坑记录）：
- 生成链路：`thirdparty/nanopb/generator/protoc`（shim：优先 grpcio-tools 的 Python protoc）
  + `pip3 install grpcio-tools`；protoc 可执行文件无需单独安装
- **.options 匹配带包名前缀**：字段全名为 `hbb.RegisterPk.id`，options 行必须写
  `hbb.RegisterPk.id max_size:64`（裸 `RegisterPk.id` 不匹配）
- oneof 名 `union` 是 C++ 保留字 → 已改名 `payload`（oneof 名不进线格式，零兼容影响）
- protoc 不会自动创建输出目录：生成前先 `mkdir gen`
- 生成物 `gen/rendezvous.pb.{c,h}` **提交入库**，日常编译零生成依赖；
  再生成脚本：`src/rdesk/proto/gen_rendezvous.sh`
- golden test：办公机客户端真实 84 字节 RegisterPk 抓包（含 id 95430236）做解析+重编码
  字节级断言 —— **已通过**（2026-11-03）

## 13. 里程碑与进度

部署形态：**docker Rust 版已停用**（数据目录保留作回退），C++ 版直接接管 21115-21119；
客户端配置零改动（域名 + 原密钥迁移后不变）。办公机客户端为真实联调 oracle。
linas-rdesk 由 user systemd 服务 `linas-rdesk.service` 托管（模板见 `packaging/systemd/`，
随 install.sh 安装）。

| 阶段 | 内容 | 验收 | 状态 |
|---|---|---|---|
| P0 | nanopb 引入 + proto/options/gen 入库 + 密钥迁移 + 骨架（CLogger/CDatabase/schema/端口自检） | golden test：84B 真实 RegisterPk 抓包解析+重编码字节级断言 | ✅ 2026-11-03 PASS |
| P1 | UDP 信令：RegisterPeer/RegisterPk 全校验链 | 局域网设备经内网直达注册成功 | ✅ 2026-11-05 PASS |
| P2 | TCP 信令 + NAT 测试 + OnlineRequest | 注册/心跳/打洞校验链；局域网设备经域名(NAT回环)全链路验收 | ✅ 2026-11-05 PASS |
| P3 | 中继 21117：RequestRelay 配对 + 裸字节双向搬运 | 冒烟：配对/双向转发/断开联动/会话隔离 全 PASS | ✅ 2026-11-05 PASS |
| P4 | 客户端 API（21114：登录/地址簿/心跳）+ linas-web「远程桌面」管理页 | 登录/currentUser/地址簿读写/空集端点/401/404、在线状态落库 全 PASS | ✅ 2026-11-05 PASS |
| P5 | WS 信令 21118 + WS 中继 21119 | 冒烟：握手/注册/心跳/鉴权失败/配对/双向转发/WS↔TCP 异构 全 PASS | ✅ 2026-11-05 PASS |

P3/P5 验证方式：`/tmp` 冒烟脚本（Python 手工 RFC6455 帧 + LengthCodec 帧），
覆盖 21118 握手/RegisterPk/RegisterPeer/400/打洞鉴权，21119 配对+异构 WS↔TCP 转发，
21117 配对/双向/隔离/断开联动；单测 `rdesk_ws_test`（DecodeRendezvous + RelayHub 语义）。

P4 验证：临时用户经 21114 完成 login/currentUser/ab 写读/heartbeat/logout（注销后 401）；
OPTIONS 返回 204+CORS；群组端点空集；主端口 8090 `GET /api/rdesk/peers`（管理员令牌）
返回设备与配置提示；UDP/TCP/WS 的 RegisterPk/RegisterPeer 均落 `last_seen`（实测局域网设备
60s 级、办公机 3s 级重试），在线窗口 90s。

数据交接：docker data 目录（密钥+db_v2.sqlite3）原样保留为回退快照；密钥已拷贝至
`Linas/data/rdesk/`；peer 注册表不迁移（客户端自动重新注册，ID 不变）。

## 14. 风险与开放问题

1. 客户端版本特性漂移：已在 21116 实现 `secure_tcp` v0（KeyExchange +
   XSalsa20-Poly1305），覆盖禁用 UDP 的 `start_tcp`；WebRTC/HttpProxy/IceCandidate
   仍未实现。若后续客户端强制 v1 split key，需要补版本协商。
2. get_pk 的 ed25519 签名依赖客户端 version 非空才下发——实现时必须带上 version 判断。
3. AddrMangle 依赖当前微秒时间戳，编解码实现必须用同一 time 源语义（微秒→u32 截断）。
4. ludb_sqlite 对 WAL 模式下官方 Rust 版并发写的兼容性需在 P0 验证。
5. docker Rust 版迁移数据时密钥/DB 原样拷贝，客户端零改动——切换窗口期端口冲突需
   停 Rust 版再起 C++ 版。
6. **uvnetplus TCP `Send(std::string_view)` 不拷贝**：内部只存 string_view，异步 flush
   时临时 string 已析构（短串 SSO 时表现为偶发脏字节，实测 WS 101 应答前 16 字节被覆盖）。
   发往 `CTcpSocket` 时一律用拷贝重载 `Send(data, len)`（默认 copy=true）或
   `Send(shared_ptr<string>)`；`CWebSocketImpl::SendBinary` 内部走拷贝重载，安全；
   `CUdpServer::Send` 内部 assign 拷贝，安全。
7. WS 信令（21118）经 nginx 反代时已解析 `X-Real-IP`；WS 中继（21119）按 uuid 配对，
   不依赖客户端 IP。`X-Real-IP` 由 nginx 覆盖，客户端无法伪造；建议 nginx 只监听本机/内网。
8. **客户端 API 端口 21114** 未在路由器放行时，新版客户端会回退到 21116 的
   `HttpProxyRequest` TCP 代理（已实现）；老客户端仍只能远控（ID+Key）。
   管理页已展示该提示。
9. **key 未确认的客户端心跳是 RegisterPk**（客户端 `register_peer` 在 key 未确认时会改发
   `register_pk`）。因此在线状态窗口取 90s；且 last_seen 依赖 linas-rdesk 持续运行。
   若局域网客户端配置的是域名而非内网 IP，NAT 回环可能丢应答，导致 key 一直未确认、
   心跳降级为 60s 级并频繁重试——局域网设备应填内网地址（管理页会显示 localIp）。
10. **2FA 账号无法用 RustDesk 客户端登录**：`CAuthManager::Login` 对启用 2FA 的账号返回
    `2fa:<challenge>` 而非令牌，客户端 API 未实现二次验证交互；此类账号请改用未启用
    2FA 的账号（或后续补 2FA challenge 响应）。

## 15. 运维与网页客户端（P6）

### 15.1 服务与端口

- `linas-web`：客户端 API 21114 + 管理页 8090。
- `linas-rdesk`：21115(NAT) / 21116(TCP+UDP 信令) / 21117(TCP 中继) /
  21118(WS 信令) / 21119(WS 中继)。
- `nginx`：80（管理页反代）、8443（WSS：`/ws/id`→21118、`/ws/relay`→21119）。
- 两个 Linas 服务均为 **user systemd**；已 `enable` 且 `loginctl enable-linger wll`，
  开机不登录也会启动。管理页/远程桌面的 `WorkingDirectory` 是
  `/opt/linas/src/Linas`，配置与 `data/linas.db`、`data/rdesk/id_ed25519` 都在这里。
- 安装前缀：二进制也已 `cmake --install` 到 `$HOME/install/bin`；当前 user unit
  仍指向 `build/Linas/bin`（开发态）。要跑安装版，把 ExecStart 改成
  `$HOME/install/bin/linas-rdesk` 即可。

### 15.2 客户端配置（办公机/家里）

- 公网客户端：ID 服务器 `nas.example.com`，中继 `nas.example.com:21117`，
  Key 用服务端 `data/rdesk/id_ed25519.pub`。
- 家里局域网客户端：ID/中继服务器填 **`192.0.2.10`**（或 `192.0.2.10:21117`），
  不要填公网域名，避免路由器 NAT 回环导致服务端 UDP 打洞包被 connected socket 丢弃。
- 办公机若被封 UDP：RustDesk 勾选“禁用 UDP”；服务端会走 secure_tcp + TCP 长连接，
  每 20s 空帧保活，客户端不会再 90s 断线重连。
- 路由器需放行：21116 TCP+UDP、21117 TCP；网页端再放行 8443（或 443）TCP。

### 15.3 网页客户端（P6）

0. linas-web 在自身 HTTP 端口上直接承载 `api/`（21114）与 `/ws/id`、`/ws/relay`，
   无需反向代理即可使用。如自行前置反向代理（可选，部署侧配置，本仓库不包含），
   需把 `/api/`、`/ws/id`、`/ws/relay` 一并透传并保留 `Upgrade` 头。
1. 浏览器先打开 `https://nas.example.com:8443/`，接受自签证书
   （证书 SAN 仅 `DNS:nas.example.com`）。
2. 官方网页客户端（如 `https://rustdesk.com/web`）的 ID 服务器填
   **`wss://nas.example.com:8443`**（带 `wss://` 才会保留 8443 端口）；
   Key 同上；目标填家里/办公机 ID。
3. 网页端无 UDP，服务端强制中继：`/ws/id` 发 PunchHole/RequestRelay，
   `/ws/relay` 与目标 21117 中继按 uuid 配对。
4. 若浏览器拒绝自签证书导致 WSS 失败，需要给该域名签发受信任证书
   （**推荐直接用一键脚本**，签发 + 替换 8443 站点证书 + 装续期钩子一次完成）：
   ```bash
   # 前提：路由器把外部 80 端口转发到本机 80（HTTP-01 验证用，与业务端口 27080 并存）
   sudo bash scripts/letsencrypt-setup.sh nas.example.com /var/www/html
   ```
   脚本等价于手工执行：
   ```bash
   sudo certbot certonly --webroot -w /var/www/html -d nas.example.com
   ```
   然后把 `/etc/nginx/sites-available/linas-https.conf` 的证书换成
   `/etc/letsencrypt/live/nas.example.com/{fullchain.pem,privkey.pem}`；
   如要支持不带端口的 `wss://域名/ws/id`（443），再加一个同样的 `listen 443 ssl`
   server 块，并在路由器把外部 443 转发到本机 443/8443。
5. 自测：`curl -k https://127.0.0.1:8443/` 应返回 `rustdesk wss endpoint OK`；
   服务端日志应出现 `[rdesk/ws] WS 握手完成: <真实公网 IP>`，
   而不是 127.0.0.1。

### 15.4 网页入口直达设备（做减法）

管理页“远程桌面”的“远程控制”按钮打开：

```text
https://<管理页host>:<端口>/rdesk-web/index.html?id=<设备ID>&server=wss://<host>/ws/id&key=<key>&api=https://<host>
```

- `control.js` 先把同源 `server/key/api/relay` 写进 `localStorage`，其中网页中继固定为
  `wss://<host>/ws/relay`。管理页只传 `wss://<host>` 时，`control.js` 会规范成
  `wss://<host>/ws/id`：引擎的 `Ye()` 对完整 `wss://` 地址**原样使用，不会补 `/ws/id`**。
- 引擎 localStorage 前缀是 **`wc-`**，所以实际键是 `wc-custom-rendezvous-server`、
  `wc-key`、`wc-api-server`、`wc-relay-server`；`control.js` 同时写旧的
  `wc-custom-*` 键，兼容早期配置。
- 网页主控端 `force_relay` 的 PunchHoleRequest **只认 relay_response**（官方引擎
  `Rr.start` 不会回落 request_relay）：服务端生成配对 uuid，以 request_relay 转发给
  被控端（uuid 两端一致），立即回 RelayResponse{uuid, 同源 wss 中继, 被控端 pk,
  version=1.5.1}；version 为空、缺失 pk 都会让网页端拒绝连接。
- 网页主控端的 `PunchHoleRequest` / `RequestRelay` 经 `CWsSignaling` 转发时，
  由 `CTcpSignaling::SendToPeer()` 优先投递到被控端的 **TCP 长连接**
  （`disable-udp=Y` 的办公机），没有 TCP 长连接才回落 UDP。网页端中继响应仍是
  同源 `wss://<host>/ws/relay`。
- `main.dart.js` 的 `bd5()` 已打补丁：读取 URL 的 `?id=`，用主界面自己的
  `BuildContext` 调官方 `A.pW(...)`，**直接打开该设备的远控页，跳过 RustDesk 官方首页**。
  这条路径和官方主界面点击设备完全一致，不依赖 `on_url_scheme_received` 或窗口管理器。
- **单功能会话窗口（2026-11-12，`BUILD=20261112a`）**：`?id=` 直连时
  `bd5` 置 `window.__rdeskNoHome=1`，主页构建（`ajj.B`，Scaffold(标题栏 +
  连接首页)）检测到该标记直接返回空 Scaffold——**引擎首页（连接框 +
  设备四标签）不再渲染**；会话是压在根 Navigator 上的整页路由，密码框 /
  错误框是全局对话框浮层，均不受影响。`js/dist/index.js` 的 `close()`
  同步升级：连接关闭**一律自动关窗**（进过会话 600ms；未进过——密码取消 /
  连接失败——2000ms，给错误弹窗留阅读时间）；`window.close()` 无效
  （地址栏直开的窗口）时，把 `document.body` 换成极简提示页
  「会话已结束，可关闭此标签页」，绝不回落引擎首页；`bd5` 自动连接同步
  抛错（罕见）也直接关窗兜底。
- **入口跳转器（2026-11-12）**：`/rdesk-web/index.html` 由自研控制台壳页
  （console.html/console.js 的「设备列表 + iframe 会话标签」）降级为纯跳转器
  `redirect.html`：`?id=<设备ID>` 直通引擎页（`&mode=` 透传，
  保持旧入口契约），无参数回管理页（部署前缀自适应）；`console.*`
  退出安装清单（patch 脚本安装时清除）。设备列表/会话入口统一收敛到
  管理页「远程桌面」面板。
- **引擎页迁到根（2026-11-12）**：入口 URL 由
  `/linas/rdesk-web/remote.html` 改为 **`/linas/rdesk.html`**
  （物理文件 `www/rdesk.html`；页内 `<base href="/rdesk-web/">` 是站点根
  绝对路径，资产引用不受搬移影响，nginx 兼容通道 `/rdesk-web/*` 继续
  生效）。`app.js` 的 `openRD` 与跳转器改指新地址；
  `control.js` 的部署前缀自适应兼容两种页面路径；旧地址
  `/rdesk-web/remote.html` 不再兼容（patch 脚本安装时直接清除该文件，
  访问返回 404）。`api_server` 静态分支把 `/rdesk.html` 纳入 rdesk-web 通道
  （no-cache + gz 直出）。另修 nginx `sub_filter` 把
  `fonts.gstatic.com/s/` 误改写为 `/linas/s/` 的问题（拆开字面量）。
- **引擎资产精简（2026-11-12，2026-11-15 修正）**：
  **ffmpeg 三件（`ffmpeg.js/ffmpeg-core.js/ffmpeg-core.wasm`，~6.8M）必须
  保留**——前版曾误删导致 Web 端远控瘫痪：被控端画面解码在 WebCodecs
  不可用的浏览器（旧内核/部分国产浏览器，实测 "WebCodecs decoders: none"）
  只能走 wasm ffmpeg 软解，缺文件 ⇒ 引擎初始化失败
  （"no supported video decoder is available"）无法远控。已从官方源
  `https://rustdesk.com/web/` 原样恢复（含 .gz）。懒加载不影响带宽，
  任何精简不得再动这三件。
  其余已删：`assets-6271c693/assets/assets/scam.png`（627K，防诈骗提示图，
  仅移动端引用，Web 运行时零引用）、`auth-*.svg`（12 个第三方登录图标，
  登录 UI 在单功能模式下不可达）、`packages/window_manager/ic_chrome_*.png`
  （无框窗口标题栏按钮，Web 不用）。保留：OS 图标（`win/mac/linux/
  android.svg` 由 `assets/<platform 小写>.svg` 动态拼接）、全部图标字体
  ttf（FontManifest 按族加载）、`wakelock_plus/no_sleep.js`（会话防休眠）、
  `dash_chat_2`（会话聊天占位图）、`chromium/` CanvasKit 变体、全部 `.gz`、
  `flutter_service_worker.js`（注销桩）。若误删需恢复：重跑 `mirror.py`
  下载官方构建后重打补丁即可。
- `js/dist/index.js` 的 `secure()` 已打补丁：老协议桌面端首个会话消息是
  `hash{salt,challenge}`（经典密码登录流），不是 v2 的 `signed_id`；遇到 `hash`
  直接调官方 `handleHash` 走密码登录（本机自建环境同时自动放行非加密确认框，
  `confirmInsecureConnection` 里 `window.__rdeskAuto` 短路）。
- 自托管域名（非 `rustdesk.com`/`localhost`）原本会强制访问 `/api/lic/wc` 做许可证
  检查，未实现时连接会被拦截；`js/dist/index.js` 的 `Yr()` 已改为 `false`，关闭该检查。
- 每个设备用独立标签页打开，互不影响；办公机禁 UDP 时仍由服务端强制中继。

补丁与安装（官方 Web 客户端更新后重跑，脚本幂等，并自动重建 `.gz`）：

```bash
python3 /opt/linas/src/Linas/packaging/rdesk-web/patch-web.py \
    /opt/linas/src/Linas/www/rdesk-web
```

**`cmake --install` 已自动化上述补丁**：install 阶段先对源码树
`Linas/www/rdesk-web` 幂等执行 `patch-web.py`（含 `.gz` 重建），再随 `www/`
一起安装到 `$INSTALL/share/linas/www/rdesk-web`，无需手工同步多份副本。
引擎文件缺失（干净克隆）时仅提示跳过，不阻塞安装。

`index.html` 的资源版本由脚本提升（当前 `20261112a`），用于让浏览器丢弃旧的
`main.dart.js`/`index.js` 缓存；必要时再硬刷新或注销旧 Service Worker。

### 15.5 常用命令

自 2026-11 起 rdesk 模块**内嵌进 linas-web 单进程**（`apps/web/main.cpp` 模块
列表含 `rdesk`），独立形态 `linas-rdesk`（`apps/rdesk/`）保留但默认停用——
信令/中继端口只有一份，二者互斥运行。webapi 经 `CRdeskServer::Db()` 复用
rdesk 的数据库连接（单连接写 sqlite）。

```bash
# 重启/状态/日志（rdesk 模块日志在 linas-web 单元里）
systemctl --user restart linas-web
systemctl --user status linas-web
journalctl --user -u linas-web -f | grep '\[rdesk\]'

# 重编（不加 -j）与测试
ROOT=/home/user/code; INSTALL=$HOME/install
cmake -S $ROOT/Linas -B $ROOT/build/Linas -DCMAKE_INSTALL_PREFIX=$INSTALL -DCMAKE_BUILD_TYPE=Release
cmake --build $ROOT/build/Linas
ctest --test-dir $ROOT/build/Linas -R rdesk --output-on-failure

# nginx 配置检查/重载
sudo nginx -t && sudo systemctl reload nginx
```

## 16. 与 Linas 的融合（2026-11-08）

rdesk 模块不再是"贴着 Linas 跑的独立程序"，已按四步融合：

1. **运行时数据打通**：`CRelayHub` 记录会话元数据（被控端 ID/主控端/开始时间）；
   rdesk 模块每 5s 全量同步 `rdesk_session` 表，会话开始/结束差分写 `audit_log`
   （`rdesk.session` 事件，user=rdesk）。
2. **管理页实时化**：`/api/rdesk/peers` 返回 `sessions` 与 `busy`；管理页设备
   列表显示「会话中」（此时不给控制按钮，避免并发顶掉活动连接），并列出进行
   中的会话（被控设备/主控端/开始时间）。
3. **通知**：`[RDesk] notifySession=1`（默认开）时，会话开始/结束经
   `CNotifier`（`[Notify]` webhook/邮件通道）发通知；未配置通道时自动 no-op。
4. **单进程部署**：rdesk 模块随 `linas-web` 启动（`AddModulesFromConfig` 含
   `rdesk`）；独立 `linas-rdesk` 保留但互斥（端口唯一），本机已 disable 其
   systemd 单元。webapi 复用 `CRdeskServer::Db()` 单连接。
5. **打包自动化**：`cmake --install` 自动执行 `patch-web.py`（幂等 + `.gz`），
   随 `www/` 一起安装，手工三份同步流程废止。
6. **P1 登录即控（目标：私人 NAS 级"登录账号即查看/控制"）**：
   - 设备归属：`rdesk_peer.owner`（Linas 用户名），管理页可绑定（`POST
     /api/rdesk/owner`，仅管理员）；
   - 免密凭据：`rdesk_cred`（用户 × 设备的密码 hash），网页端输对密码登录成功
     后自动回传保存（`/api/rdesk/credentials`，Linas token 鉴权）；
   - 引擎补丁（BUILD `20261108a`）：`handleHash` 优先注入本用户已存 hash →
     不弹密码框；密码错误即清本地缓存防死循环；RustDesk 式 ID+密码作为兼容
     路径保留（无 token / 未存凭据时行为不变）。
   - 后续（P2）：`/rdesk-web/` 无 `?id=` 时展示按用户过滤的设备列表（点开即控）；
     （P3）fork 官方 Flutter 客户端做自有桌面/移动端，登录对准 21114。
7. **P2 自研控制台（`fd18d60`）**：
   - `/rdesk-web/index.html` = **Linas 控制台壳页**（`packaging/rdesk-web/console.html`
     + `console.js`）：设备列表（在线/会话中/离线）+ 会话标签页（一页多设备并存，
     标签可关）；`?id=<ID>` 入口契约不变（自动打开该设备会话标签）；
   - 官方引擎页改名 `remote.html`，由壳页以 iframe 内嵌（`X-Frame-Options:
     SAMEORIGIN` + `frame-ancestors 'self'`，仅 /rdesk-web/ 放行）；
   - 白标：`custom-config` 设 `app-name = Linas`（官方白标机制，引擎自动进入
     custom client 模式）；`<title>`/manifest/favicon/icons 换为 Linas 资源；
     main.dart.js/index.js 中 `About RustDesk`、`[RustDeskTerminal]`、
     rustdesk.com/github 外链全部替换（外链 → `#`，运行时保持闭环）；
     协议内部标识符（`rustdesk_idd`、`rustdesk://`、`/@rustdesk/` 等）不动；
   - 页脚保留一行「引擎基于开源项目 RustDesk（GPL-3.0）本地化改造」——GPL 合规
     要求保留来源声明，这也是"不是抄袭"的正确表达方式。
8. **同一主端口承载网页信令/中继（`a292ea0`）**：`/ws/id`、`/ws/relay` 以
   `AttachHttp` 挂进 linas-web 主 HTTP 端口（uvnetplus `OnWebSocket` 分发），
   `CWsSignaling`/`CWsRelay` 支持库升级形态接入；子路径部署（如 nginx
   `/linas/ → :8090`）由 control.js 依页面路径推导 WS 前缀。21118/21119 独立
   端口保留（原生/旧配置兼容）。http 明文部署时 control.js 自动降为 `ws://`。
   若部署在前置反向代理的子路径下（可选），只需透传该子路径（保留
   `Upgrade`/`Connection: upgrade` 头），不再需要为 /ws/id、/ws/relay
   单独配置转发。
9. **管理页 rdesk UI（2026-11-11，`9f1bc5a` / 本次）**：
   - 标签结构对齐官方 rdesk-web 的 5 个标签，**去掉收藏**：
     `历史 / 发现 / 地址簿 / 可访问的设备`（默认「历史」，记忆在
     `localStorage['rdeskUiPrefs'].tab`）；
     - **历史** = 官方 Web 客户端本地历史（IndexedDB `wc-database` /
       `wc-store` / `wc-peers`），与信令注册表合并（已注册设备补在线/会话中），
       顶部展示进行中的远控会话；
     - **发现** = 注册表中 `online || busy` 的设备（官方 Discovered 的近似，
       网页端无 UDP 广播可用）；
     - **地址簿** = 官方客户端登录后同步到服务端的地址簿（`rdesk_ab`，
       新接口 `GET /api/rdesk/addressbook` 抽取 peers 并合并在线状态）；
     - **可访问的设备** = `rdesk_peer` 注册表全量（服务端已按 `owner`
       过滤：非管理员只看自己的）；
   - 四个标签共用同一套列表/卡片视图、搜索与排序；卡片逐像素复刻官方
     Flutter `PeerCard`（220×140、`str2color(id+platform,0x7f)`、
     官方 OS 图标、⋮ 菜单）；标签条与官方一致：**纯图标 + 悬浮提示**
     （46px 高、56px 宽、24px 图标、2px `#0071ff` 指示条，提示框在页签
     上方并压在列表/卡片之上），图标字体直接
     复用 rdesk-web 引擎资源（`MaterialIcons` 0xE03B/0xE248、
     `AddressBook` 0xE602、`DeviceGroup` 0xE748），见 `.rdtabs/.rdtab`；
   - 标签栏右侧工具按钮同样**图标 + 弹出菜单**，逐标签对齐 rdesk-web
     （来源 `main.dart.js` 的 `brc.$0` / `aXL`）：
     历史 = 搜索 + 选择 + 切换视图；发现 = 搜索 + 刷新 + 切换视图 + 排序；
     地址簿 = 搜索 + 刷新 + 切换视图 + 排序 + 切换标签；
     可访问的设备 = 搜索 + 刷新 + 切换视图 + 排序。图标沿用引擎码位：
     搜索 0xF013D、刷新 0xE514、排序 0xF01A8、切换标签 0xF0216、
     大图标 0xF7C4、小图标 0xF0281、列表 0xF028A；「选择」用引擎资源
     `assets/checkbox-outline.svg`（MaterialIcons 子集无 check_box 码位）。
   - 搜索按钮与官方一致：未展开只显示图标，点击后在原位置展开 140px
     搜索框（带搜索图标与 ✕ 关闭，Esc 亦可关闭并清空关键字）；
   - 选择（仅历史）：进入后卡片/小图标/列表行的 ⋮ 换成复选框，支持
     连接 / 传输文件（仅单选可用）/ 删除（写回 IndexedDB `wc-peers`）/
     全选 / 取消；切到其它标签自动退出；
   - 切换标签（仅地址簿）：控制标签筛选条显隐，并在服务端
     `GET /api/rdesk/addressbook` 透传 peer 的 `tags` 数组基础上提供
     全部 / 各标签 / 未标记筛选（`localStorage` 记忆当前筛选）；
   - 刷新按钮重新拉取四类数据并整页重绘；
   - **卡片 ⋮ 菜单补「删除」**（对齐官方 `_removeAction`：红色项 +
     分隔线 + 确认框），按设备所在标签走各自删除路径：
     历史 → 移除本地 IndexedDB `wc-peers` 条目；地址簿 → 新接口
     `POST /api/rdesk/addressbook/delete`（编辑当前用户的 legacy 地址簿
     JSON，仅从 peers 数组剔除，tags/tag_colors 原样保留）；发现 /
     可访问的设备 → 新接口 `POST /api/rdesk/peers/delete`
     （删 `rdesk_peer` 注册行并清理该设备的 `rdesk_cred` 免密凭据，
     owner 本人或管理员可操作，设备重新上线会自动重新注册——与官方
     discovered 删除语义一致）；删除后整页重新拉取。
   - **rdesk-web 做减法（2026-11-12，`94471e0` 之后）**：管理页四标签已覆盖
     旧控制台壳页的列表功能，故 `/rdesk-web/index.html` 降级为纯跳转器
     （`?id=` 直通 `remote.html`，无参回管理页，`console.*` 退役）；引擎
     `?id=` 直连模式置 `__rdeskNoHome`，主页构建返回空 Scaffold——弹窗只
     承载单一功能（远控/文件传输/终端/摄像头），不渲染引擎首页；连接关闭
     一律自动关窗（未进过会话 2000ms），`window.close()` 无效时以极简提示页
     兜底，详见 §15.4。
   - 视图三档对齐官方 `peer-card-ui-type`（默认 `grid`）：大图标 220×140、
     小图标 220×42（左侧 42px 颜色块 + 30px OS 图标，右侧上排
     「在线点 + 别名/ID」、下排 `username@hostname` 11px 灰）、列表 =
     高 45px 通栏行（`peers_view.dart` 里 `Container(height:45)` 包住小图标，
     右边距 12、行距 6，结构与小图标一致）；空态对齐官方（
     `sentiment_very_dissatisfied` 图标 + 提示文字居中）；
     排序四档对齐官方 `peer-sorting`（默认「远程 ID」）：远程 ID /
     远程主机 / 用户名 / 状态；官方「最近（历史）」不参与排序菜单，
     固定按最近活动（心跳时间与 `wc-peers.tm` 取较新者）倒序；
   - 连接框逐项复刻官方 Web 客户端 V2 连接组件（`main.dart.js` 的
     `aFN`，来源对照桌面版 `connection_page.dart`）：`Align(topCenter)`
     居中 + `maxWidth 600`；标题行 padding 12/15/0/10（「控制远程桌面」
     19px 黑87 + 帮助图标 `Icons` 0xF0F7 16px 50%，Tooltip 300ms 在下方，
     文案为官方 `web_id_input_tip` 中文）；输入条总高 84（内边距 2/8/2/8），
     灰底 `#EFEFF2` 圆角 13、文字区左右 16、22px 字号；右侧 ✕ 清除
     （0xE168 灰 `#949494`，有输入才出现）+ 60×60 箭头连接
     （0xE09B 45px 灰），回车同连接；
   - 历史独有设备的别名写回 `wc-peers`；地址簿设备的别名需在客户端修改；
     非管理员只看 `owner` 为自己的设备（归属由客户端心跳自动写入，无手工
     绑定 UI）；深链 `#rdesk?id=<ID>` 自动切到包含该设备的标签页。

## 18. 畅通版部署架构（2026-11-09 收尾）

**部署形态与四条入口**（全部验证可用）：

```
浏览器 ── 外网 27080（路由器DDNS→本机8000）──┐
浏览器 ── 外网 http/https 同端口              │
浏览器 ── 内网 8000/8443（TLS） ──────────────┤
浏览器 ── 内网 8001（明文 myconfig 门户）─────┘
        ↓ 均由 nginx 承接（以下各组都在 sites-enabled）
      8000: 90-rustdesk-stream（流量嗅探：明文→8001 / TLS→8443）
      8001: myconfig（明文门户）+ snippets/linas.conf
      8443: linas-https.conf（= Linas packagings/nginx/rustdesk-wss.conf 拷贝，
            server_name 域名 + 8443 ssl，证书 /etc/nginx/ssl/rustdesk/）
      ↓ /linas/ 前缀全部透传到 linas-web :8090（单进程承载管理页+API+WS+静态）
linas-web: 管理页 + /api/* + 静态 www/ + /ws/id /ws/relay（Web端信令/中继同端口挂载）
           + 21115/21116/21117/21118/21119（原生客户端协议，独立监听不变）
```

订阅要点（overlay）：

| 主题 | 说明 |
|---|---|
| **引擎资产免 sub_filter 改写** | nginx `snippets/linas-rdesk-assets.conf`：/linas/rdesk-web/* 单独转发（无 sub_filter），否则 vendor.js 内嵌 wasm 被文本替换破坏→引擎卡加载 |
| **WS 禁 permessage-deflate** | 同 snippet 里 /linas/ws/* 转发时置空 Sec-WebSocket-Extensions——linas-web 协商压缩会影响浏览器帧解析 |
| **控制台壳页 / 引擎页** | /rdesk-web/index.html = Linas 控制台（设备列表/会话标签）；旧引擎页改名为 remote.html（iframe 内嵌） |
| **网址兼容** | /rdesk-web/*（无 /linas 前缀）自动 rewrite 到 /linas/rdesk-web/*，带查询参数透传 |
| **sub_filter 双刃剑** | admin 页的 /api/ 等 URL 改写仍有用；但已通过 apiPrefix 自拼撤离对全静态区域依赖 |
| **key 同步链** | console.js 取 /api 前先同步 sessionStorage['rdeskKey']→openSession 等 ~1.5s→control.js 同步读 key→auto server key set（覆盖旧值）→ set('override:codec-preference', ?codec 或默认 vp8)（防 wasm ffmpeg 软解 H265 OOM） |
| **CSP data: 放行** | 引擎页探测 WebCodecs 需加载 data:video/* 样本——media-src 必须 data:，否则永远回 wasm ffmpeg 软解（http 弱机 OOM 根因） |
| **控制台远程视觉** | Linas 壳页自绘 logo/favicon/icons 以去品牌化（GPL-3.0 来源声明保留于页脚） |
| **2008鉴权错误排查口诀** | 服务端 journal `[rdesk/ws]`：挂载接入→收请求→发送应答 字节数。0字节应答≈浏览器帧异常/10xx close |

**版本历程**：20261108a→k（在此期间衬出了 web 信令/中继同端口挂载、key/codec 同步、CSP 数据放行、sub_filter 防改写通道、favicon.ico 映射等修正）。

## 19. 参考资料

- rendezvous.proto: github.com/rustdesk/hbb_common master protos/
- rendezvous_server.rs / relay_server.rs / peer.rs / common.rs: github.com/rustdesk/rustdesk-server master src/
- bytes_codec.rs / lib.rs(AddrMangle): github.com/rustdesk/hbb_common master src/
- 本机实测: 84B RegisterPk UDP 抓包（含 95430236 注册样例）

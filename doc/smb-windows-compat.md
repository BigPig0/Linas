# SMB 与 Windows 兼容性（排障手册）

本文记录用 `linas-share` 的 SMB2 服务端**完全替代系统 Samba**、并让 Windows
资源管理器/播放器正常工作的完整过程：踩过的坑、根因、修复提交，以及可复用的
调试手段。实现位于 `uvnetplus/smb/`（服务端），Linas 侧只做配置与共享授权。

---

## 一、最终形态

| 项目 | 结果 |
|---|---|
| 服务 | `linas-share`（系统级 unit，`User=wll` + `AmbientCapabilities=CAP_NET_BIND_SERVICE`）占用 445 / 21 / 137 |
| Samba | `smbd` / `nmbd` 停用但保留，可随时回滚 |
| 认证 | Linas 用户表 + ntHash；`[Smb] guest=true` 等价 Samba `map to guest = bad user` |
| 共享 | `videos`、`files`、`dicm`，与原 Samba 的 `smb.conf` 一一对应（`guest ok = Yes`、可写） |
| 方言 | `smbMaxDialect=2.1`、`smbSigning=true`、`smbSigningRequired=false` |

对齐参考（原 Samba 配置）：

```ini
[videos] path = /path/to/videos   guest ok = Yes  valid users = <smb用户>
[files]  path = /path/to/files    guest ok = Yes  valid users = <smb用户>
[dicm]   path = /path/to/disk     guest ok = Yes  valid users = <smb用户>
```

对应 Linas 配置（`conf/linas.local.conf`）：

```ini
[Smb]
smbPort=445
smbSigning=true
smbSigningRequired=false
smbMaxDialect=2.1
guest=true

[Share]
shares=public,private,inbox,videos,files,dicm

[Share.videos]
path=/path/to/videos
protocol=smb
readGroups=admin,user
writeGroups=admin,user
guestOk=true
guestWrite=true

; files 同上；dicm → /path/to/disk
```

---

## 二、问题清单：症状 → 根因 → 修复

### 1. 认证后立刻断开（Windows 报 `0x80090006`）

- 现象：`SESSION_SETUP` 成功，紧接着客户端主动断开。
- 根因：SMB 3.1.1 的 GMAC 签名 IV 使用了主机字节序；Windows 按**线上小端**校验。
- 修复：`uvnetplus 3a91603`。

### 2. 未知用户降级 guest 失败

- 现象：Windows 本机账号（如 `BigPig`）不在 Linas 用户表时被直接拒绝。
- 根因：guest 会话的 SPNEGO 末包为空被客户端判为非法；会话号在认证中被替换。
- 修复：`39286b6`（回 `NegTokenResp(accept_completed)`）、`c4554ec`（沿用已分配 SessionId）。

### 3. 启用 NTLM KEY_EXCH 的客户端认证失败

- 根因：把 `SessionBaseKey` 当成最终会话密钥，未处理
  `NTLMSSP_NEGOTIATE_KEY_EXCH` + `EncryptedRandomSessionKey`。
- 修复：`0c3dfb9`（RC4 解出 ExportedSessionKey，并记录 NTLM flags）。

### 4. `\\主机\videos` 可用，但 `\\主机` 根路径「没有权限」

- 根因：`FSCTL_VALIDATE_NEGOTIATE_INFO` 校验时拿**服务端应答的能力位**与客户端请求比较，
  必然不一致 → 断开连接。
- 修复：与客户端**原始 NEGOTIATE 请求**（Capabilities / SecurityMode / ClientGuid）比较（`0c3dfb9`）。

### 5. 一个共享能用，另一个突然也打不开（连接被“卡死”）

- 现象：先访问 `\\主机\videos` 正常，再访问 `\\主机` 后，**所有**共享一起报错。
- 根因：服务端是「一个 TCP 连接 = 一个会话」；而 Windows 会在**同一条连接**上并行建立
  多个会话（IPC$ 一个、共享一个、不同凭据各一个）。旧代码收到第二个 `SESSION_SETUP`
  就把第一个会话的密钥、树连接、句柄全部销毁。
- 修复：`0c3dfb9` **单连接多会话**——
  - 按 `SessionId` 分派，会话状态（密钥/签名/树/句柄/加密）各自独立；
  - 重认证沿用客户端请求头里的 SessionId；新会话独立注册，互不影响；
  - `CHANGE_NOTIFY` / `LOCK` 等异步完成按会话号投递。

### 6. 命名管道被反复打开/查询/关闭，永远不发 RPC

- 现象：日志里 `打开命名管道 …srvsvc` → `PIPE_QUERY class=0x22 ×N` → `Close` 循环。
- 根因（两个）：
  1. 管道 `QUERY_INFO` 只支持少数信息类，`FileNetworkOpenInformation(0x22)` 回
     `NOT_SUPPORTED`；管道属性回了 `INBOUND` / `CLIENT_END`（应为 `DUPLEX` / `SERVER_END`）。
  2. CREATE 应答不回创建上下文；Windows 拿不到 `MxAc`（最大访问）就按「授予 0 访问」处理。
- 修复：补齐 `0x22/0x23/0x09/0x12/0x10`、按 `outLen` 回 `STATUS_BUFFER_OVERFLOW`；
  管道属性改为 `DUPLEX/SERVER_END`；CREATE 应答回显 `MxAc`/`QFid`/`AlSi`/`Twrp`（`0c3dfb9`）。

### 7. **IPC$ 的 `TREE_CONNECT` 共享类型错误（最关键的一处）**

- 现象：管道能创建、能查询，但 Windows 就是不发 RPC bind。
- 根因：`TREE_CONNECT` 应答对 IPC$ 回了 `SMB2_SHARE_TYPE_DISK (0x01)`，应为
  `SMB2_SHARE_TYPE_PIPE (0x02)`。远程重定向器据此把该树上的打开当作**普通文件**，
  `GetFileType()` 返回 `FILE_TYPE_DISK`，rpcrt4 判定「不是管道」直接放弃。
- 修复：`1f376b3`。**这一字节改完，RPC 立刻打通**（`SMB RPC: PDU type=11`）。
- 教训：Linux 客户端（impacket 等）不检查该字段，本地测试全过也会漏。

### 8. bind 成功但立刻重开管道重绑，到不了 `NetrShareEnum`

- 根因：bind_ack 对「接口匹配但传输语法不认识」的上下文也回 `acceptance`，却在结果里
  填 NDR32 语法 id —— 与该上下文实际提议的语法不符，bind_ack 非法。
  Windows 的 bind 通常带三个上下文：`NDR32`、`NDR64`、以及绑定时间特性协商。
- 修复：`b40d3c7`：仅当上下文提供 **NDR32** 时才 accept；其余回
  `provider_rejection (reason = transfer syntaxes not supported)`，并打印各上下文的传输语法 UUID。

### 9. 根路径偶发不可用

- 根因：未知 IOCTL（含 `FSCTL_DFS_GET_REFERRALS`）统一回 `NOT_SUPPORTED`。
- 修复：`8abdef4`：改回 `STATUS_FS_DRIVER_REQUIRED`（非 DFS 服务器的标准答复，客户端会
  继续普通共享枚举），并打印 `IOCTL code=0x...` 便于排障。

### 10. 复制文件报 `0x80070018`，播放器打不开影片

- 现象：浏览目录完全正常，但**复制**或**播放**失败：
  「一个意外错误使你无法复制该文件 … 错误 0x80070018」。
- 根因：`QueryInfo(FileNetworkOpenInformation)`（类 `0x22`）只返回 **52 字节**，
  规范要求 **56 字节**（漏了末尾 `Reserved` 4 字节）。Windows 判定长度不符，
  把 `STATUS_INFO_LENGTH_MISMATCH` 映射成 Win32 `ERROR_BAD_LENGTH`。
- 修复：`f4044fc`：补 `Reserved`；同时补齐 `FilePositionInformation(8)`、
  `FileModeInformation(4)`、`FileAlignmentInformation(4)`。
- 教训：这类“差 4 字节”错误的表现极具误导性——目录能进、文件不能复制/播放。

### 11. 根路径显示 `wll`，而原 Samba 是 `dicm`

- 根因：共享迁移时共享名为 `wll`（路径其实已是 `/path/to/disk`）。
- 修复：改名 `[Share.dicm]`、`guestOk/guestWrite=true`，与原 Samba 一致（配置，未入库）。

### 12. 其它顺带修复

- SMB1 探测路径空指针（多会话改造后会话指针未初始化）；
- LLMNR / NBSTAT 名称应答、WSD Hello 的组播地址与报文格式（`c4554ec`）；
- `SetSigningEnabled` 暴露到接口，排障时可临时关闭签名。

---

## 三、错误码对照（Windows ⇄ NTSTATUS ⇄ 含义）

| Win32 | NTSTATUS | 常见成因 |
|---|---|---|
| `0x80090006` | `STATUS_INVALID_SIGNATURE` | SMB 报文签名算法/字节序/密钥不对 |
| `0x80070005` | `STATUS_ACCESS_DENIED` | 共享/路径授权、guest 未启用 |
| `0x80070018` | `STATUS_INFO_LENGTH_MISMATCH` | `QUERY_INFO` 返回长度与信息类不符（本次 52 vs 56） |
| `0x80070035` | `STATUS_BAD_NETWORK_NAME` | 共享名不存在 / TREE_CONNECT 被拒 |
| 系统错误 53 | `STATUS_BAD_NETWORK_NAME` | 路径或浏览（Browser）问题 |
| 系统错误 64 | `STATUS_NETWORK_NAME_DELETED` | 树/会话已失效 |

---

## 四、调试手段

### 1. 服务端日志开关

```bash
# 生产（systemd）
sudo journalctl -u linas-share -f

# 常用过滤
sudo journalctl -u linas-share --since "3 min ago" --no-pager \
  | grep -E "SESSION_SETUP|session=0x|树连接|PIPE_|SMB RPC|Netr|CREATE |READ |QUERY_INFO|IOCTL code|status=0x"
```

关键日志行含义：

| 日志 | 含义 |
|---|---|
| `SMB2 SESSION_SETUP mid=… reqSession=… status=…` | 认证握手（`0xc0000016` = 继续，需要 CHALLENGE 应答） |
| `SMB2 cmd=0x… mid=… tree=… status=0x…` | 文件树上每条命令的结果（READ/WRITE 只记失败） |
| `打开命名管道 … ctx=… 请求上下文=[…]` | 管道 CREATE 及其创建上下文 |
| `SMB RPC: PDU type=11` / `PDU type=0` | DCE/RPC bind / 请求 |
| `SMB srvsvc: NetrShareEnum level=1 → N 个共享` | 根路径共享枚举成功 |
| `IOCTL code=0x…` | 客户端发的控制码（`0x0011c017` 管道收发、`0x00060194` DFS 引用、`0x00140200` 校验协商） |

### 2. 本地无 Windows 验证（impacket）

安装 `impacket` 后可写脚本模拟 Windows 的关键流程，**不依赖 Windows 机器**：

```python
from impacket.smbconnection import SMBConnection
from impacket.smb3structs import SMB2_DIALECT_21
from impacket.dcerpc.v5 import transport, srvs as srvsvc

conn = SMBConnection("127.0.0.1", "127.0.0.1", sess_port=445,
                     preferredDialect=SMB2_DIALECT_21)
conn.login("wll", "", nthash="<users.ntHash>", domain="")   # 直接用 NT 哈希登录
print(conn.listPath("videos", "*"))                          # 目录
tid = conn.connectTree("IPC$")                               # 管道树
rt = transport.SMBTransport("127.0.0.1", 445, r"\srvsvc", "wll", "",
                            smb_connection=conn)
dce = rt.get_dce_rpc(); dce.connect(); dce.bind(srvsvc.MSRPC_UUID_SRVS)
# NetrShareEnum(level=1) …
```

验证强项：

- 打开签名强制模式（`smbSigningRequired=true`）跑一遍——impacket 会签名并验签；
- 大文件 **sha256 全量比对** + 随机 seek 比对（能同时覆盖 READ 偏移与 EOF 语义）；
- 逐个 `QUERY_INFO` 信息类核对长度（见下表）。

### 3. 信息类长度对照（MS-FSCC）

| 类 | 名称 | 长度 |
|---|---|---|
| `0x04` | FileBasicInformation | 40 |
| `0x05` | FileStandardInformation | 24 |
| `0x06` | FileInternalInformation | 8 |
| `0x07` | FileEaInformation | 4 |
| `0x08` | FileAccessInformation | 4 |
| `0x0E` | FilePositionInformation | 8 |
| `0x10` | FileModeInformation | 4 |
| `0x11` | FileAlignmentInformation | 4 |
| `0x12` | FileAllInformation | 96 + 名称 |
| `0x22` | FileNetworkOpenInformation | **56** |
| `0x23` | FileAttributeTagInformation | 8 |

### 4. 构建与回归

```bash
ROOT=/home/user/code; INSTALL=$HOME/install
cmake -S $ROOT/uvnetplus -B $ROOT/build/uvnetplus \
      -DCMAKE_INSTALL_PREFIX=$INSTALL -DCMAKE_BUILD_TYPE=Release -DUSE_TLS=ON
cmake --build $ROOT/build/uvnetplus            # 不加 -j
cmake --install $ROOT/build/uvnetplus
cmake --build $ROOT/build/Linas --target linas-share

./build/uvnetplus/test_runner SMB              # SMB 用例（106 项）
```

---

## 五、已知取舍与后续

- 生产固定 `smbMaxDialect=2.1`：签名用 HMAC-SHA256，兼容性最好；3.1.1 的本地
  自测仍有 `STATUS_NOT_SUPPORTED`，需要时再单独收敛，然后把 `smbMaxDialect` 改回 `auto`。
- 未实现：NetBIOS 浏览（Computer Browser / `NetServerEnum`）、DFS 命名空间。
  根路径通过 srvsvc `NetrShareEnum` 枚举，已满足资源管理器需求。
- Oplock / 租约默认关闭（`oplock: 关闭，租约: 关闭`），不影响浏览、复制与播放；
  仅影响缓存性能，后续可按需开启。

---

## 附：相关提交

| 提交 | 内容 |
|---|---|
| `3a91603` | GMAC 签名 IV 使用线上小端字节 |
| `39286b6` | guest 降级时回 SPNEGO accept-completed |
| `c4554ec` | LLMNR/NBSTAT 应答；guest 会话沿用 SessionId |
| `0c3dfb9` | 单连接多会话；CREATE 上下文应答；管道 QueryInfo 补全；NTLM KEY_EXCH；VALIDATE 校验修正 |
| `1f376b3` | **IPC$ 树连接返回 `ShareType=PIPE`** |
| `b40d3c7` | RPC bind 只接受 NDR32 传输语法 |
| `8abdef4` | 记录 IOCTL 控制码；未知 IOCTL 回 `FS_DRIVER_REQUIRED` |
| `df471b4` | READ / QUERY_INFO 排障日志 |
| `f4044fc` | **FileNetworkOpenInformation 56 字节**（修复复制/播放 `0x80070018`） |

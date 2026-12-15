# Linas 客户端间 Message 协议规格（MVP 子集）

> 版本：2026-12-15（补显示器/剪贴板/音频/WS 桥分帧）
> 基线：官方 `libs/base/protos/message.proto`（master 提取，字段号即协议约定）；
> **最终以现网官方被控端实机抓包核验为准**（家里 `1855444069` / 办公机 `203951888`）。
> 服务端侧规格（信令/中继/加密）见 `../../doc/rustdesk_server_cpp_port.md` §3–§9，客户端必须
> 镜像实现，本文不重复，只写差异与客户端侧要点。

## 1. 传输与分帧

| 通道 | 承载 | 分帧 |
|---|---|---|
| UDP 21116 | rendezvous 信令（RegisterPeer/RegisterPk/…） | 裸 protobuf 数据报，**无帧头** |
| TCP 打洞直连 / 中继 21117 | peer 会话（Message） | BytesCodec 变长头（`proto_wire.h` 已实现，§3） |
| WS `/ws/id`、`/ws/relay`（主 HTTP 端口） | 信令 / 中继桥（Linas 令牌鉴权） | 每条 WS 二进制消息 = 一条裸 protobuf（**无 LengthCodec 头**）。`/ws/relay` 桥负责与 TCP 被控端的 BytesCodec 流互转：客户端→被控端补长度头，被控端→客户端剥长度头后一帧一条 WS 消息 |

会话内 Message 编码：protobuf `Message{ oneof union { … } }`（字段号见 §2），外层套
BytesCodec 帧。加密：双方互发 `PublicKey`（X25519 32B + 对称 32B，kx_version=0 原始方案）
后派生对称密钥，后续帧按官方 secure 语义加密（对齐 §7.5 的客户端视角）。

## 2. MVP 消息子集（字段号来自官方 proto）

### 2.1 握手与登录
| 消息 | 字段 | 方向 | 说明 |
|---|---|---|---|
| `PublicKey` | 1 asymmetric_value (X25519 pk) / 2 symmetric_value / 3 kx_version | 双向 | 连接建立后各自先发；交换对称密钥 |
| `Hash` | 1 salt / 2 challenge | 被控→主控 | 无人值守密码校验质询（主控无密码模式则跳过直接 LoginRequest） |
| `LoginRequest` | 1 username / 2 password(hash) / 4 my_id / 5 my_name / 9 video_ack_required / 10 session_id / 11 version / 13 my_platform | 主控→被控 | password：无人值守为 `hash(password+salt)`；已登录模式可带 token |
| `LoginResponse` | 1 oneof(error / PeerInfo peer_info) | 被控→主控 | error 非空 = 失败（如 hash 不匹配再走 Hash 质询） |
| `PeerInfo` | 1 username / 2 hostname / 3 platform / 4 repeated DisplayInfo / 5 current_display / 7 version / 10 SupportedEncoding | 被控→主控 | displays 决定会话页初始视图与显示器列表 |
| `DisplayInfo` | 1 x(sint32) / 2 y(sint32) / 3 width / 4 height / 5 name / 6 online / 7 cursor_embedded / 8 original_resolution(Resolution{1 width,2 height}) / 9 scale(double) | 被控→主控 | 在 PeerInfo.displays 里；nanopb 回调字段，rdcore 手工线格式解析 |

### 2.2 视频
| 消息 | 字段 | 方向 |
|---|---|---|
| `VideoFrame` | oneof: 12 vp8s / 6 vp9s / 8 yuv / …；14 display | 被控→主控 |
| `EncodedVideoFrame` | 1 data / 2 key(关键帧) / 3 pts | — |
| `EncodedVideoFrames` | repeated frames | — |

MVP：VP8（`vp8s`）；`YUV`（1 compress / 2 stride，I420 裸帧）作为无编码直传备用。
关键帧请求走 `Misc.refresh_video`。

### 2.3 输入（主控→被控）
| 消息 | 字段 |
|---|---|
| `MouseEvent` | 1 mask(位：按下/左右中键) / 2 x(sint32) / 3 y(sint32) / 4 modifiers |
| `KeyEvent` | 1 down / 2 press / oneof{3 ControlKey / 4 chr(scancode|keycode) / 5 unicode / 6 seq / 7 win2win_hotkey} / 8 modifiers / 9 KeyboardMode |

坐标为被控端逻辑分辨率像素；`ControlKey` 枚举与官方 proto 一致（Alt/Control/Shift/…）。

### 2.4 剪贴板
| 消息 | 字段 | 说明 |
|---|---|---|
| `Message.clipboard` (16) | `Clipboard{1 compress, 2 content(bytes), 3 width, 4 height, 5 format(enum), 6 special_name}` | 双向文本同步（format=Text=0）。`compress=true` 时 content 是 **zstd** 帧（`hbb_common::compress`）；主控→被控用 compress=false 即可，被控端两种都接受 |
| `Message.multi_clipboards` (28) | `MultiClipboards{repeated Clipboard clipboards=1}` | 被控端→主控（1.3.0+ 且平台非 iOS 时优先发这个）：一次带齐 Text/Rtf/Html/图片等格式，取第一条 `format=Text` |
| `Misc.option.disable_clipboard` (8, BoolOption) | NotSet/No=1/Yes=2 | 主控→被控：关闭整条剪贴板同步（被控端退订 clipboard 服务） |

被控端默认开启剪贴板（本地设置允许时登录后即订阅）：它的剪贴板变化会推 `multi_clipboards`；
主控发 `Message.clipboard` 会被写入被控端系统剪贴板。主控收到远端剪贴板后写本地时要注意
去重（别把自己写入的又发回去）。

### 2.5 显示器与音频
| 消息 | 字段 | 说明 |
|---|---|---|
| `Misc.switch_display` (5) | `SwitchDisplay{1 display, 2 x, 3 y, 4 width, 5 height, 6 cursor_embedded, 7 resolutions, 8 original_resolution}` | 双向：主控→被控切屏只填 `display`（width/height 留 0，不触发改分辨率）；被控→主控用于通知切换完成/显示器变化（填当前分辨率） |
| `Misc.option.disable_audio` (7, BoolOption) | No=1 / Yes=2 | 主控→被控开关音频推流（被控端默认开；Yes 退订 audio 服务，No 重新订阅并重发 audio_format） |
| `Misc.audio_format` (8) | `AudioFormat{1 sample_rate, 2 channels}` | 被控端→主控：订阅音频服务时/音频流重建时下发（采样率 8k/12k/16k/24k/48k，声道 1 或 2） |
| `Message.audio_frame` (11) | `AudioFrame{1 data(bytes)}` | 被控端→主控：一个 **Opus** 包（10ms 帧，LowDelay 应用；data 是回调字段，rdcore 手工线格式提取） |

主控端解码：Opus 解码器（Android 用 MediaCodec `audio/opus`，`csd-0` 放 19 字节 OpusHead）。
被控端默认开启音频（本地音频回环支持时；Linux 需 pulse 回环，headless/无声卡机器不会来帧）。

### 2.6 其他杂项
| 消息 | 字段 | 说明 |
|---|---|---|
| `TestDelay` | 1 time / 2 from_client / 3 last_delay / 4 target_bitrate | 每秒 ping/pong（延迟显示 + 帧率控制） |
| `Misc` 其余 | 6 PermissionInfo / 9 close_reason / 10 refresh_video / 15 uac / 30 CaptureDisplays | 会话控制杂项 |

### 2.7 明确不在 MVP 内
端口转发、远程打印、截图、终端（`TerminalAction`）、语音通话、2FA、信任设备 v2、
插件——消息号已在基线 proto 中登记，后续按需补规格。

## 3. 客户端状态机（与官方行为对齐）

### 3.1 rendezvous 信令（已实现：`core/rdcore::SignalingClient`）
```
启动 ──► RegisterPeer(id) ──► 应答：
    request_pk=true  ──► RegisterPk(id,uuid,pk) ──► OK ⇒ key 已确认
    （UUID_MISMATCH ⇒ 停止并报错；TOO_FREQUENT ⇒ 放宽重试）
    request_pk=false ⇒ key 已确认
确认后：30s 周期 RegisterPeer（刷新 rdesk_peer.last_seen ⇒ 管理页「发现」在线）
未确认：10s 周期 RegisterPk（服务端频控 6s 窗口 >2 次，勿小于 7s）
```
服务端语义对齐 `Linas/src/rdesk/rendezvous/rendezvous_udp.cpp`（§7.1/7.2）。

### 3.2 主控端连接流程（M1）
```
选设备 ──► PunchHoleRequest(TCP 21116) ─┬─ PunchHoleResponse{socket_addr,pk} ──► UDP 打洞
                                        └─ RelayResponse{uuid,relay_server,pk} ──► 连 21117 发 uuid
连接建立 ──► PublicKey 交换 ──► [Hash 质询 ──► LoginRequest] ──► LoginResponse(PeerInfo)
          ──► 会话：VideoFrame / MouseEvent / KeyEvent / Clipboard / TestDelay(1s)
断开 ──► Misc.close_reason 或 TCP 断开
```

### 3.3 被控端要点（M2）
- 无主控连接时：信令心跳保持注册（本文 §3.1）。
- 主控连入：PublicKey 应答 → （无人值守开启时）发 `Hash` 质询校验密码 hash →
  `LoginResponse(PeerInfo)` → 捕获/编码循环 + 输入注入。
- 权限开关（键鼠/剪贴板）经 `PermissionInfo` 告知主控。

## 4. 核验清单（M1 抓包时逐条勾选）
- [x] **被控端在 key 已确认后走中继时，连接建立即发 `Message{hash{salt,challenge}}`（明文，
      2026-11-13 relay-smoke 实测办公机 203951888：salt 32 字符 + challenge 6 字符）；
      随后每秒 `Message{test_delay}`（字段 5 varint）** —— 即 M2 登录为明文
      Hash→LoginRequest 路径，无需先做 PublicKey 加密交换
- [ ] LoginRequest.password 的确切 hash 拼接（算法从网页引擎 index.js 提取）
- [x] RelayResponse.pk = 64B Ed25519 签名 ‖ protobuf(IdPk{id,pk})，109 字节（实测）
- [ ] VideoFrame.vp8s 的分片策略（一帧多 EncodedVideoFrame 的场景）
- [ ] TestDelay 回应方向与 `from_client` 赋值
- [x] 中继首帧 = BytesCodec 帧 + `RendezvousMessage{request_relay{id:"",uuid,licence_key}}`
      （id 空 = 请求方侧），之后裸字节透传（2026-11-13 实测）

## 5. 编解码选择策略（桌面客户端，区别于 web 强制 VP8）

网页端因浏览器解码能力参差（WebCodecs 不可用时 wasm 软解 H265@1080p OOM）而强制 VP8；
**桌面客户端解码器自主可控，不受此约束**，应按能力协商选优：

```
候选 = 被控端 PeerInfo.encoding（能编） ∩ 本端解码能力（能解）
选择 = H265硬 > H264硬 > H265软 > H264软 > VP9 > VP8
宣布 = OptionMessage{supported_decoding{prefer: 选中项, ability_*: 仅选中项=1}}
```

- 被控端编码能力来自 `PeerInfo.encoding`（登录响应下发）；
- 主控端解码能力由实现层声明（ffmpeg hwaccel: d3d11va/cuda/qsv；libvpx 兜底）；
- 带宽收益（1080p 同画质公网中继）：H265 ≈ 0.5×H264 ≈ 0.35×VP8；
- 兜底：任何协商失败回退 VP8 软编软解（libvpx）。

> 现状（2026-11-24 已实现）：rdcore `RdeskSession::ChooseCodec()` 按本节协商选优，
> `SendCodecPreference()` 发送 OptionMessage{supported_decoding}（仅选中项 ability=1）。
> 注意：本仓 proto 的 `PeerInfo.encoding` 只有 h264/h265/vp8/av1 布尔位（无 vp9、
> 不分硬/软），故选优收敛为 **H265 > H264 > VP8**；硬/软细分与 hwaccel 探测待
> Windows 解码器落地。本端能力经 `SetDecoderCaps()` 注入（默认仅 VP8 兜底）。
> 验证：`tools/codec-nego-test`（6 用例 assert）。
> 修正记录：占位版 `SendCodecPreference` 未设 `misc.which_payload`（nanopb oneof
> 未选中 → OptionMessage 从未真正发出，被控端一直按自身默认编码工作）——已修复。

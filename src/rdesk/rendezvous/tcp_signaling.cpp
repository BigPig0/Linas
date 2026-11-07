#include "tcp_signaling.h"

#include <cstring>
#include <algorithm>
#include <any>
#include <cctype>
#include <ctime>
#include <utility>
#include <vector>

#include <pb_decode.h>
#include <pb_encode.h>
#include <sodium.h>
#include <uvnetplus/i_http.h>

#include "log.h"
#include "rendezvous.pb.h"
#include "rendezvous/addr_mangle.h"
#include "rendezvous/encode.h"
#include "rendezvous/ip_util.h"

namespace linas::rdesk {

namespace {

constexpr std::time_t kRegTimeout = 30;      // REG_TIMEOUT：≥30s 未心跳判离线
constexpr size_t kMaxPeerIdLen = 253;
constexpr std::time_t kRegPkWindow = 6;      // RegisterPk 频控窗口（秒）
constexpr uint32_t kRegPkWindowMax = 2;      // 窗口内允许次数

using Result = hbb_RegisterPkResponse_Result;

std::string AddrKey(const std::string& ip, uint16_t port) {
    return ip + ":" + std::to_string(port);
}

/** nanopb 的 *_init_default 只初始化 union 第一个成员；这里整结构清零，避免
 *  PunchHoleResponse.failure / PunchHole.force_relay 等未赋值字段带出栈垃圾。 */
hbb_RendezvousMessage NewMsg() {
    hbb_RendezvousMessage m;
    std::memset(&m, 0, sizeof(m));
    return m;
}

/** hbb_common FramedStream::get_nonce：24B nonce 前 8B = 小端序号，其余为 0。 */
std::array<uint8_t, 24> SeqNonce(uint64_t seq) {
    std::array<uint8_t, 24> nonce{};
    for (int i = 0; i < 8; ++i) {
        nonce[i] = static_cast<uint8_t>((seq >> (8 * i)) & 0xFF);
    }
    return nonce;
}

uvNetPlus::Http::METHOD ParseHttpMethod(const std::string& method) {
    using uvNetPlus::Http::METHOD;
    if (method == "POST") return METHOD::POST;
    if (method == "PUT") return METHOD::PUT;
    if (method == "DELETE") return METHOD::DEL;
    if (method == "PATCH") return METHOD::PATCH;
    if (method == "HEAD") return METHOD::HEAD;
    if (method == "OPTIONS") return METHOD::OPTIONS;
    return METHOD::GET;
}

std::string VecToStr(const std::vector<uint8_t>& v) {
    return std::string(v.begin(), v.end());
}

std::string EncodeIdPk(const std::string& id, const std::vector<uint8_t>& pk) {
    hbb_IdPk m = hbb_IdPk_init_default;
    std::snprintf(m.id, sizeof(m.id), "%s", id.c_str());
    m.pk.size = static_cast<pb_size_t>(pk.size());
    std::memcpy(m.pk.bytes, pk.data(), pk.size());
    uint8_t buf[512];
    pb_ostream_t out = pb_ostream_from_buffer(buf, sizeof(buf));
    if (!pb_encode(&out, hbb_IdPk_fields, &m)) return {};
    return std::string(reinterpret_cast<const char*>(buf), out.bytes_written);
}

/** 打洞响应/中继确认里的 pk：客户端 version 非空时 = sign(IdPk) = 64B 签名 ‖ IdPk。 */
void FillSignedPk(hbb_RendezvousMessage& msg, const std::string& clientVersion,
                  const std::string& peerId, const CTcpSignaling::Deps& deps) {
    if (clientVersion.empty()) return;
    Peer* p = deps.peers->Get(peerId);
    if (!p) return;
    const std::string idPk = EncodeIdPk(peerId, p->pk);
    std::vector<uint8_t> sig;
    std::string err;
    if (!deps.signIdPk(idPk, sig, err)) {
        LINAS_WARN("[rdesk] IdPk 签名失败: %s", err.c_str());
        return;
    }
    // 官方 sign::sign 返回 64B 签名 ‖ 原始消息（客户端 sign::verify 需要完整 signed message）。
    const std::string signedPk = VecToStr(sig) + idPk;
    if (msg.which_payload == hbb_RendezvousMessage_punch_hole_response_tag) {
        auto& pk = msg.payload.punch_hole_response.pk;
        if (signedPk.size() > sizeof(pk.bytes)) {
            LINAS_WARN("[rdesk] signed IdPk 超出 PunchHoleResponse.pk 上限: %zu",
                       signedPk.size());
            return;
        }
        pk.size = static_cast<pb_size_t>(signedPk.size());
        std::memcpy(pk.bytes, signedPk.data(), signedPk.size());
    } else if (msg.which_payload == hbb_RendezvousMessage_relay_response_tag) {
        auto& pk = msg.payload.relay_response.payload.pk;
        if (signedPk.size() > sizeof(pk.bytes)) {
            LINAS_WARN("[rdesk] signed IdPk 超出 RelayResponse.pk 上限: %zu", signedPk.size());
            return;
        }
        msg.payload.relay_response.which_payload = hbb_RelayResponse_pk_tag;
        pk.size = static_cast<pb_size_t>(signedPk.size());
        std::memcpy(pk.bytes, signedPk.data(), signedPk.size());
    }
}

} // namespace

bool CTcpSignaling::Start(linas::CApplication& app, uint16_t signalingPort, uint16_t natPort) {
    m_app = &app;

    // RustDesk secure_tcp：X25519 + XSalsa20-Poly1305 由 libsodium 提供。
    if (sodium_init() < 0) {
        LINAS_ERROR("[rdesk] libsodium 初始化失败，无法启用 TCP 加密握手");
        return false;
    }

    m_sigServer = app.Net()->CreateTcpServer(
        [this](uvNetPlus::CTcpServer& srv, std::string_view addr, uvNetPlus::CTcpSocket& conn) {
            OnConn(srv, addr, conn, false);
        });
    m_natServer = app.Net()->CreateTcpServer(
        [this](uvNetPlus::CTcpServer& srv, std::string_view addr, uvNetPlus::CTcpSocket& conn) {
            OnConn(srv, addr, conn, true);
        });
    if (!m_sigServer || !m_natServer) {
        LINAS_ERROR("[rdesk] 创建 TCP 信令服务失败");
        return false;
    }
    if (!m_sigServer->Listen("0.0.0.0", signalingPort)) {
        LINAS_ERROR("[rdesk] TCP %u 监听失败", signalingPort);
        return false;
    }
    if (!m_natServer->Listen("0.0.0.0", natPort)) {
        LINAS_ERROR("[rdesk] TCP %u(NAT) 监听失败", natPort);
        return false;
    }
    LINAS_INFO("[rdesk] TCP 信令监听中: %u(主) / %u(NAT测试+在线查询)", signalingPort, natPort);

    // 客户端 start_tcp 默认 keepalive=60s、90s 无消息即断线。对已注册的 TCP 长连接
    // 每 20s 发一个空帧；客户端收到空帧会原样回一个空帧（不参与加密计数）。
    // 同时刷新被控端在线状态（内存 lastRegTime + 库 last_seen）：
    // disable-udp 的客户端没有 UDP 心跳，在线判定完全依赖本长连接。
    if (m_app) {
        m_keepAliveTask = m_app->Scheduler().Every(20000, [this] {
            const std::string hb = FrameEncode(std::string());
            const std::time_t now = std::time(nullptr);
            for (auto& [conn, ctx] : m_conns) {
                if (ctx.natListener || ctx.registeredId.empty()) continue;
                conn->Send(hb.data(), static_cast<uint32_t>(hb.size()));
                if (Peer* p = m_deps.peers->GetInMemory(ctx.registeredId)) {
                    p->lastRegTime = now;
                    m_deps.peers->TouchOnline(ctx.registeredId, *p);
                }
            }
        });
    }
    return true;
}

void CTcpSignaling::Stop() {
    if (m_app && m_keepAliveTask) {
        m_app->Scheduler().Cancel(m_keepAliveTask);
        m_keepAliveTask = 0;
    }
    if (m_sigServer) m_sigServer->Close();
    if (m_natServer) m_natServer->Close();
    m_conns.clear();
    m_punchSinks.clear();
    m_peerConns.clear();
}

void CTcpSignaling::OnConn(uvNetPlus::CTcpServer&, std::string_view addr,
                           uvNetPlus::CTcpSocket& conn, bool natListener) {
    auto res = m_conns.emplace(&conn, ConnCtx{});
    ConnCtx& ctx = res.first->second;
    ctx.natListener = natListener;
    {
        std::string rip;
        uint32_t rport = 0;
        conn.GetRemote(rip, rport);
        ctx.remoteIp = rip;
        ctx.remotePort = rport;
    }
    LINAS_DEBUG("[rdesk] TCP 连接接入: %s:%u (%s)", ctx.remoteIp.c_str(), ctx.remotePort,
                natListener ? "NAT" : "SIG");

    conn.OnRecv = [this, &conn, &ctx](uvNetPlus::CTcpSocket&, std::string_view data) {
        {
            std::string hex;
            static const char* hx = "0123456789abcdef";
            const size_t n = std::min<size_t>(data.size(), 16);
            for (size_t i = 0; i < n; ++i) {
                hex += hx[(static_cast<uint8_t>(data[i]) >> 4) & 0xF];
                hex += hx[static_cast<uint8_t>(data[i]) & 0xF];
                hex += ' ';
            }
            LINAS_DEBUG("[rdesk] TCP 原始数据 %zu 字节 [%s] from %s:%u", data.size(),
                        hex.c_str(), ctx.remoteIp.c_str(), ctx.remotePort);
        }
        auto it = m_conns.find(&conn);
        if (it == m_conns.end()) return;
        it->second.parser.Append(data.data(), data.size());
        std::string payload;
        for (;;) {
            // HandleFrame/DecryptPayload 可能同步关闭连接并 erase ctx，重新查表。
            it = m_conns.find(&conn);
            if (it == m_conns.end()) return;
            if (!it->second.parser.Next(payload)) break;
            if (it->second.secure) {
                if (payload.empty()) continue;   // 空帧心跳不参与加密计数
                if (!DecryptPayload(it->second, payload)) {
                    LINAS_WARN("[rdesk] TCP 解密失败，关闭连接 %s:%u",
                               it->second.remoteIp.c_str(), it->second.remotePort);
                    conn.Close();
                    return;
                }
            }
            HandleFrame(it->second, conn, payload);
        }
    };
    conn.OnClose = [this, &conn](uvNetPlus::CTcpSocket&) { OnClosed(conn); };

    // RustDesk 新版客户端（start_tcp / secure_tcp_required）会先等服务器发 KeyExchange。
    // 21115 NAT 测试不走握手；21116 每个连接主动发一次。老客户端会忽略该消息，
    // 其后第一帧不是 KeyExchange 时按明文兼容处理。
    if (!natListener) {
        uint8_t epk[crypto_box_PUBLICKEYBYTES];
        uint8_t esk[crypto_box_SECRETKEYBYTES];
        if (crypto_box_keypair(epk, esk) != 0) {
            LINAS_WARN("[rdesk] 生成 X25519 临时密钥失败: %s:%u", ctx.remoteIp.c_str(),
                       ctx.remotePort);
        } else {
            std::memcpy(ctx.ephSk.data(), esk, sizeof(esk));
            sodium_memzero(esk, sizeof(esk));
            std::vector<uint8_t> sig;
            std::string err;
            const std::string ephPk(reinterpret_cast<const char*>(epk), sizeof(epk));
            hbb_RendezvousMessage msg = NewMsg();
            auto& kx = msg.payload.key_exchange;
            // 官方 keys[0] = sign::sign(eph_pk, sk) = 64B 签名 ‖ 32B 公钥（96B）
            if (m_deps.signIdPk && m_deps.signIdPk(ephPk, sig, err) &&
                sig.size() == crypto_sign_BYTES &&
                sig.size() + ephPk.size() <= sizeof(kx.keys[0].bytes)) {
                msg.which_payload = hbb_RendezvousMessage_key_exchange_tag;
                kx.keys_count = 1;
                kx.keys[0].size = static_cast<pb_size_t>(sig.size() + ephPk.size());
                std::memcpy(kx.keys[0].bytes, sig.data(), sig.size());
                std::memcpy(kx.keys[0].bytes + sig.size(), ephPk.data(), ephPk.size());
                kx.version = 0;   // v0：双向共用同一 secretbox key
                SendToConn(&conn, msg);
                ctx.handshakeSent = true;
                LINAS_DEBUG("[rdesk] 已发送 KeyExchange(v0) → %s:%u", ctx.remoteIp.c_str(),
                            ctx.remotePort);
            } else {
                LINAS_WARN("[rdesk] KeyExchange 签名失败: %s:%u (%s)", ctx.remoteIp.c_str(),
                           ctx.remotePort, err.c_str());
                sodium_memzero(ctx.ephSk.data(), ctx.ephSk.size());
            }
        }
    }
}

void CTcpSignaling::OnClosed(uvNetPlus::CTcpSocket& conn) {
    auto it = m_conns.find(&conn);
    const bool nat = it != m_conns.end() && it->second.natListener;
    if (it != m_conns.end()) {
        sodium_memzero(it->second.ephSk.data(), it->second.ephSk.size());
        sodium_memzero(it->second.secretKey.data(), it->second.secretKey.size());
        if (!it->second.registeredId.empty()) {
            auto pit = m_peerConns.find(it->second.registeredId);
            if (pit != m_peerConns.end() && pit->second == &conn) m_peerConns.erase(pit);
        }
    }
    m_conns.erase(&conn);
    // 清理该连接的打洞应答暂存
    for (auto pit = m_punchSinks.begin(); pit != m_punchSinks.end();) {
        if (pit->second == &conn) pit = m_punchSinks.erase(pit);
        else ++pit;
    }
    LINAS_DEBUG("[rdesk] TCP 连接关闭 (%s)", nat ? "NAT" : "?");
}

void CTcpSignaling::HandleFrame(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn,
                                const std::string& payload) {
    hbb_RendezvousMessage msg = NewMsg();
    pb_istream_t in = pb_istream_from_buffer(
        reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
    if (!pb_decode(&in, hbb_RendezvousMessage_fields, &msg)) {
        LINAS_DEBUG("[rdesk] TCP 帧解析失败（%zu 字节）——忽略: %s:%u", payload.size(),
                    ctx.remoteIp.c_str(), ctx.remotePort);
        return;
    }
    LINAS_DEBUG("[rdesk] TCP 帧: which_payload=%u len=%zu from %s:%u", msg.which_payload,
                payload.size(), ctx.remoteIp.c_str(), ctx.remotePort);

    if (msg.which_payload == hbb_RendezvousMessage_key_exchange_tag) {
        if (!ctx.natListener) HandleKeyExchange(ctx, conn, msg.payload.key_exchange);
        return;
    }

    if (ctx.natListener) {
        // 21115：仅 NAT 测试与在线查询
        switch (msg.which_payload) {
        case hbb_RendezvousMessage_test_nat_request_tag: HandleTestNat(ctx, conn); break;
        case hbb_RendezvousMessage_online_request_tag:   HandleOnlineRequest(ctx, conn, msg); break;
        default: break;
        }
        return;
    }

    switch (msg.which_payload) {
    case hbb_RendezvousMessage_punch_hole_request_tag:
        HandlePunchHoleRequest(ctx, conn, msg);
        break;
    case hbb_RendezvousMessage_request_relay_tag:
        HandleRequestRelay(ctx, conn, msg);
        break;
    case hbb_RendezvousMessage_punch_hole_sent_tag:
        HandlePunchHoleSent(ctx, conn, msg.payload.punch_hole_sent);
        break;
    case hbb_RendezvousMessage_local_addr_tag:
        HandleLocalAddr(ctx, conn, msg.payload.local_addr);
        break;
    case hbb_RendezvousMessage_relay_response_tag:
        HandleRelayResponse(ctx, conn, msg.payload.relay_response);
        break;
    case hbb_RendezvousMessage_test_nat_request_tag:
        HandleTestNat(ctx, conn);
        break;
    case hbb_RendezvousMessage_register_pk_tag:
        // 扩展：TCP 上完整处理注册（服务"禁用UDP"客户端；官方 Rust 版此处回 NOT_SUPPORT）
        HandleRegisterPkTcp(ctx, conn, msg.payload.register_pk);
        break;
    case hbb_RendezvousMessage_register_peer_tag:
        // 扩展：TCP 心跳（同上）
        HandleRegisterPeerTcp(ctx, conn, msg.payload.register_peer);
        break;
    case hbb_RendezvousMessage_http_proxy_request_tag:
        HandleHttpProxyRequest(ctx, conn, msg.payload.http_proxy_request);
        break;
    default:
        break;
    }
}

void CTcpSignaling::SendToConn(uvNetPlus::CTcpSocket* conn, const hbb_RendezvousMessage& msg) {
    if (!conn) return;
    auto it = m_conns.find(conn);
    if (it == m_conns.end()) return;   // 已关闭/未知连接，避免异步回调踩悬空指针
    std::string payload = EncodeMsg(msg);
    if (it->second.secure) {
        payload = EncryptPayload(it->second, payload);
        if (payload.empty()) {
            LINAS_WARN("[rdesk] TCP 加密失败，关闭连接 %s:%u", it->second.remoteIp.c_str(),
                       it->second.remotePort);
            conn->Close();
            return;
        }
    }
    const std::string frame = FrameEncode(payload);
    // 空消息（proto3 全默认值）编码为单字节空帧，同样送达——客户端据此获知响应到达
    // 注意：TCP Send(string_view) 不拷贝、异步 flush——必须用拷贝重载
    conn->Send(frame.data(), static_cast<uint32_t>(frame.size()));
}

void CTcpSignaling::SendToPeer(const std::string& id, const std::string& ip, uint16_t port,
                               const hbb_RendezvousMessage& msg) {
    auto tc = m_peerConns.find(id);
    if (tc != m_peerConns.end() && tc->second) {
        LINAS_DEBUG("[rdesk] 经 TCP 长连接下发信令(WS) → %s", id.c_str());
        SendToConn(tc->second, msg);
        return;
    }
    m_deps.sendUdpFrame(ip, port, EncodeMsg(msg));
}

void CTcpSignaling::HandleKeyExchange(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn,
                                      const hbb_KeyExchange& kx) {
    if (ctx.secure) {
        LINAS_WARN("[rdesk] 重复的 KeyExchange，忽略: %s:%u", ctx.remoteIp.c_str(),
                   ctx.remotePort);
        return;
    }
    // 客户端回包：keys[0]=临时 X25519 公钥，keys[1]=box(secretbox key)，version=0。
    if (kx.version != 0 || kx.keys_count != 2 ||
        kx.keys[0].size != crypto_box_PUBLICKEYBYTES ||
        kx.keys[1].size != crypto_secretbox_KEYBYTES + crypto_box_MACBYTES) {
        LINAS_WARN("[rdesk] KeyExchange 格式不支持（v=%u keys=%u）: %s:%u",
                   static_cast<unsigned>(kx.version), static_cast<unsigned>(kx.keys_count),
                   ctx.remoteIp.c_str(), ctx.remotePort);
        conn.Close();
        return;
    }

    const std::array<uint8_t, 24> nonce{};
    uint8_t key[crypto_secretbox_KEYBYTES];
    if (crypto_box_open_easy(key, kx.keys[1].bytes, kx.keys[1].size, nonce.data(),
                             kx.keys[0].bytes, ctx.ephSk.data()) != 0) {
        LINAS_WARN("[rdesk] KeyExchange 解密失败（Key 不匹配或临时密钥失效）: %s:%u",
                   ctx.remoteIp.c_str(), ctx.remotePort);
        sodium_memzero(ctx.ephSk.data(), ctx.ephSk.size());
        conn.Close();
        return;
    }

    std::memcpy(ctx.secretKey.data(), key, sizeof(key));
    sodium_memzero(key, sizeof(key));
    sodium_memzero(ctx.ephSk.data(), ctx.ephSk.size());
    ctx.secure = true;
    LINAS_INFO("[rdesk] TCP 加密握手完成: %s:%u", ctx.remoteIp.c_str(), ctx.remotePort);
}

bool CTcpSignaling::DecryptPayload(ConnCtx& ctx, std::string& payload) {
    if (payload.size() < crypto_secretbox_MACBYTES) return false;
    const std::array<uint8_t, 24> nonce = SeqNonce(++ctx.recvSeq);
    std::string plain(payload.size() - crypto_secretbox_MACBYTES, '\0');
    if (crypto_secretbox_open_easy(reinterpret_cast<unsigned char*>(plain.data()),
                                   reinterpret_cast<const unsigned char*>(payload.data()),
                                   payload.size(), nonce.data(), ctx.secretKey.data()) != 0) {
        return false;
    }
    payload.swap(plain);
    return true;
}

std::string CTcpSignaling::EncryptPayload(ConnCtx& ctx, const std::string& payload) {
    const std::array<uint8_t, 24> nonce = SeqNonce(++ctx.sendSeq);
    std::string sealed(payload.size() + crypto_secretbox_MACBYTES, '\0');
    if (crypto_secretbox_easy(reinterpret_cast<unsigned char*>(sealed.data()),
                              reinterpret_cast<const unsigned char*>(payload.data()),
                              payload.size(), nonce.data(), ctx.secretKey.data()) != 0) {
        return {};
    }
    return sealed;
}

void CTcpSignaling::SendFailure(uvNetPlus::CTcpSocket& conn,
                                hbb_PunchHoleResponse_Failure failure) {
    hbb_RendezvousMessage msg = NewMsg();
    msg.which_payload = hbb_RendezvousMessage_punch_hole_response_tag;
    msg.payload.punch_hole_response.failure = failure;
    SendToConn(&conn, msg);
}

void CTcpSignaling::HandleRegisterPkTcp(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn,
                                        const hbb_RegisterPk& rk) {
    using Result = hbb_RegisterPkResponse_Result;
    const std::string id = rk.id;
    LINAS_DEBUG("[rdesk] TCP register_pk: id=%s uuid_len=%zu pk_len=%zu from %s:%u", id.c_str(),
                rk.uuid.size, rk.pk.size, ctx.remoteIp.c_str(), ctx.remotePort);
    const std::vector<uint8_t> uuid(rk.uuid.bytes, rk.uuid.bytes + rk.uuid.size);
    const std::vector<uint8_t> pk(rk.pk.bytes, rk.pk.bytes + rk.pk.size);

    auto replyResult = [&](Result result) {
        LINAS_DEBUG("[rdesk] TCP register_pk 应答: result=%d → %s:%u",
                    static_cast<int>(result), ctx.remoteIp.c_str(), ctx.remotePort);
        SendToConn(&conn, [&] {
            hbb_RendezvousMessage m = NewMsg();
            m.which_payload = hbb_RendezvousMessage_register_pk_response_tag;
            m.payload.register_pk_response.result = result;
            return m;
        }());
    };

    if (id.size() < 6 || id.size() > kMaxPeerIdLen) {
        replyResult(hbb_RegisterPkResponse_Result_UUID_MISMATCH);
        return;
    }
    if (!m_deps.peers->CheckIpBlock(ctx.remoteIp, id)) {
        replyResult(hbb_RegisterPkResponse_Result_TOO_FREQUENT);
        return;
    }

    Peer& peer = m_deps.peers->GetOrCreate(id);
    if (!peer.uuid.empty()) {
        if (peer.uuid == uuid) {
            if (peer.infoIp != ctx.remoteIp && peer.pk != pk) {
                LINAS_WARN("[rdesk] Peer %s ip/pk 不匹配(TCP): %s vs %s", id.c_str(),
                           ctx.remoteIp.c_str(), peer.infoIp.c_str());
                replyResult(hbb_RegisterPkResponse_Result_UUID_MISMATCH);
                return;
            }
        } else {
            LINAS_WARN("[rdesk] Peer %s uuid 不匹配(TCP)", id.c_str());
            replyResult(hbb_RegisterPkResponse_Result_UUID_MISMATCH);
            return;
        }
    }

    // 心跳落库（同 UDP）：register_pk 周期上报同样代表在线
    m_deps.peers->TouchOnline(id, peer);

    const std::time_t now = std::time(nullptr);
    if (now - peer.regPkTime > kRegPkWindow) {
        peer.regPkCount = 0;
    } else if (peer.regPkCount > kRegPkWindowMax) {
        replyResult(hbb_RegisterPkResponse_Result_TOO_FREQUENT);
        return;
    }
    peer.regPkCount += 1;
    peer.regPkTime = now;

    const bool changed = (peer.uuid != uuid) || (peer.pk != pk) || (peer.infoIp != ctx.remoteIp);
    if (changed) {
        // TCP 注册不更新 UDP 打洞地址（该客户端 UDP 不可用，会话走中继）
        if (!m_deps.peers->UpdatePk(id, peer, ctx.remoteIp, ctx.remotePort, uuid, pk, false)) {
            replyResult(hbb_RegisterPkResponse_Result_SERVER_ERROR);
            return;
        }
    }

    // 记录该 ID 的长连接：后续 PunchHole/RequestRelay 若发现目标只有 TCP 信令，
    // 直接通过该连接下发（服务"禁用 UDP"的被控端）。
    if (ctx.registeredId != id) {
        if (!ctx.registeredId.empty()) {
            auto old = m_peerConns.find(ctx.registeredId);
            if (old != m_peerConns.end() && old->second == &conn) m_peerConns.erase(old);
        }
        ctx.registeredId = id;
        m_peerConns[id] = &conn;
    }

    replyResult(hbb_RegisterPkResponse_Result_OK);
}

void CTcpSignaling::HandleRegisterPeerTcp(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn,
                                          const hbb_RegisterPeer& rp) {
    const std::string id = rp.id;
    if (id.empty() || id.size() > kMaxPeerIdLen) return;

    if (ctx.registeredId != id) {
        if (!ctx.registeredId.empty()) {
            auto old = m_peerConns.find(ctx.registeredId);
            if (old != m_peerConns.end() && old->second == &conn) m_peerConns.erase(old);
        }
        ctx.registeredId = id;
        m_peerConns[id] = &conn;
    }

    Peer& peer = m_deps.peers->GetOrCreate(id);
    peer.lastRegTime = std::time(nullptr);
    m_deps.peers->TouchOnline(id, peer);
    // TCP 注册：pk 应已通过 register_pk 建立；未建立则要求客户端补发
    const bool requestPk = peer.pk.empty();

    SendToConn(&conn, [&] {
        hbb_RendezvousMessage m = NewMsg();
        m.which_payload = hbb_RendezvousMessage_register_peer_response_tag;
        m.payload.register_peer_response.request_pk = requestPk;
        return m;
    }());
}

void CTcpSignaling::HandlePunchHoleRequest(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn,
                                           const hbb_RendezvousMessage& msg) {
    hbb_PunchHoleRequest ph = msg.payload.punch_hole_request;
    const std::string id = ph.id;
    LINAS_INFO("[rdesk] PunchHoleRequest: %s:%u → %s version=%s udp_port=%d nat_type=%d "
               "force_relay=%d socket_v6=%zu",
               ctx.remoteIp.c_str(), ctx.remotePort, id.c_str(), ph.version, ph.udp_port,
               static_cast<int>(ph.nat_type), static_cast<int>(ph.force_relay),
               static_cast<size_t>(ph.socket_addr_v6.size));

    // ---- licence_key 校验（= 服务器公钥串） ----
    if (!m_deps.key.empty() && ph.licence_key != m_deps.key) {
        LINAS_WARN("[rdesk] 打洞请求认证失败（来自 %s:%u，目标 %s）——Key 不符",
                   ctx.remoteIp.c_str(), ctx.remotePort, id.c_str());
        SendFailure(conn, hbb_PunchHoleResponse_Failure_LICENSE_MISMATCH);
        return;
    }

    // ---- 被控端在线检查（REG_TIMEOUT=30s） ----
    Peer* peer = m_deps.peers->Get(id);
    if (!peer) {
        LINAS_INFO("[rdesk] 打洞目标不存在: %s", id.c_str());
        SendFailure(conn, hbb_PunchHoleResponse_Failure_ID_NOT_EXIST);
        return;
    }
    const std::time_t now = std::time(nullptr);
    if (now - peer->lastRegTime >= kRegTimeout) {
        LINAS_INFO("[rdesk] 打洞目标离线: %s", id.c_str());
        SendFailure(conn, hbb_PunchHoleResponse_Failure_OFFLINE);
        return;
    }

    const bool peerIsLan = IsLanIp(peer->addrIp);
    const bool isLan = IsLanIp(ctx.remoteIp);
    std::string relay = m_deps.relayServer;
    if (peerIsLan && !m_deps.localIp.empty()) relay = m_deps.localIp;

    // 跨内网：置 SYMMETRIC 促使客户端走中继（官方逻辑）
    if (peerIsLan != isLan) ph.nat_type = hbb_NatType_SYMMETRIC;

    const bool sameIntranet = (peerIsLan && isLan) || (peer->addrIp == ctx.remoteIp);

    // 目标若通过 TCP 长连接注册（禁用 UDP），PunchHole/FetchLocalAddr 直接走 TCP；
    // 否则走 UDP 注册地址。
    auto sendToTarget = [&](const hbb_RendezvousMessage& out) {
        auto tc = m_peerConns.find(id);
        if (tc != m_peerConns.end() && tc->second) {
            LINAS_DEBUG("[rdesk] 经 TCP 长连接下发信令 → %s", id.c_str());
            SendToConn(tc->second, out);
        } else {
            // UDP 信令是裸 protobuf（无 TCP LengthCodec 帧头），客户端直接 parse_from_bytes。
            m_deps.sendUdpFrame(peer->addrIp, peer->addrPort, EncodeMsg(out));
        }
    };

    // ---- 暂存 A 的连接（打洞应答经此回投） ----
    const std::string sinkKey = AddrKey(ctx.remoteIp, ctx.remotePort);
    m_punchSinks[sinkKey] = &conn;
    ctx.punchSinkKey = sinkKey;

    const std::string mangled = [&] {
        const std::vector<uint8_t> v = AddrMangleEncode(ctx.remoteIp, ctx.remotePort);
        return std::string(v.begin(), v.end());
    }();

    if (sameIntranet) {
        // 同内网：打洞会被路由器丢弃，改为互相交换本地地址
        LINAS_DEBUG("[rdesk] 同内网会话: %s → %s（本地地址发现）", ctx.remoteIp.c_str(),
                    id.c_str());
        hbb_RendezvousMessage out = NewMsg();
        out.which_payload = hbb_RendezvousMessage_fetch_local_addr_tag;
        auto& fl = out.payload.fetch_local_addr;
        fl.socket_addr.size = static_cast<pb_size_t>(mangled.size());
        std::memcpy(fl.socket_addr.bytes, mangled.data(), mangled.size());
        std::snprintf(fl.relay_server, sizeof(fl.relay_server), "%s", relay.c_str());
        sendToTarget(out);
        return;
    }

    LINAS_INFO("[rdesk] 打洞: %s:%u → 目标 %s（%s）", ctx.remoteIp.c_str(), ctx.remotePort,
               id.c_str(), peer->addrIp.c_str());
    hbb_RendezvousMessage out = NewMsg();
    out.which_payload = hbb_RendezvousMessage_punch_hole_tag;
    auto& p = out.payload.punch_hole;
    p.socket_addr.size = static_cast<pb_size_t>(mangled.size());
    std::memcpy(p.socket_addr.bytes, mangled.data(), mangled.size());
    p.nat_type = ph.nat_type;
    std::snprintf(p.relay_server, sizeof(p.relay_server), "%s", relay.c_str());
    sendToTarget(out);
}

void CTcpSignaling::HandleRequestRelay(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn,
                                       const hbb_RendezvousMessage& msg) {
    hbb_RequestRelay rf = msg.payload.request_relay;
    const std::string id = rf.id;

    if (!m_deps.key.empty() && rf.licence_key != m_deps.key) {
        LINAS_WARN("[rdesk] 中继请求认证失败（来自 %s:%u，目标 %s）", ctx.remoteIp.c_str(),
                   ctx.remotePort, id.c_str());
        return;
    }

    // 官方语义：仅转发给内存中的被控端
    Peer* peer = m_deps.peers->GetInMemory(id);
    if (!peer) {
        LINAS_WARN("[rdesk] 中继请求目标不在线(内存): %s", id.c_str());
        return;
    }

    hbb_RendezvousMessage out = NewMsg();
    out.which_payload = hbb_RendezvousMessage_request_relay_tag;
    out.payload.request_relay = rf;
    const std::string mangled = [&] {
        const std::vector<uint8_t> v = AddrMangleEncode(ctx.remoteIp, ctx.remotePort);
        return std::string(v.begin(), v.end());
    }();
    out.payload.request_relay.socket_addr.size = static_cast<pb_size_t>(mangled.size());
    std::memcpy(out.payload.request_relay.socket_addr.bytes, mangled.data(), mangled.size());

    auto tc = m_peerConns.find(id);
    if (tc != m_peerConns.end() && tc->second) {
        LINAS_DEBUG("[rdesk] 中继请求经 TCP 长连接下发 → %s", id.c_str());
        SendToConn(tc->second, out);
    } else {
        m_deps.sendUdpFrame(peer->addrIp, peer->addrPort, EncodeMsg(out));
    }
    LINAS_INFO("[rdesk] 中继请求已转发: %s → %s", ctx.remoteIp.c_str(), id.c_str());

    // 官方语义：回 RelayResponse 给主控端（uuid 配对凭证；中继地址按请求方视角给）
    const bool reqIsLan = IsLanIp(ctx.remoteIp);
    std::string relayForReq = m_deps.relayServer;
    if (reqIsLan && !m_deps.localIp.empty()) relayForReq = m_deps.localIp;
    SendToConn(&conn, [&] {
        hbb_RendezvousMessage m = NewMsg();
        m.which_payload = hbb_RendezvousMessage_relay_response_tag;
        std::snprintf(m.payload.relay_response.uuid, sizeof(m.payload.relay_response.uuid),
                      "%s", rf.uuid);
        std::snprintf(m.payload.relay_response.relay_server,
                      sizeof(m.payload.relay_response.relay_server), "%s", relayForReq.c_str());
        return m;
    }());
}

void CTcpSignaling::HandlePunchHoleSent(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn,
                                        const hbb_PunchHoleSent& phs) {
    (void)conn;
    HandlePunchHoleSentImpl(phs, ctx.remoteIp, ctx.remotePort);
}

void CTcpSignaling::HandlePunchHoleSentFromUdp(const hbb_PunchHoleSent& phs,
                                               const std::string& srcIp, uint16_t srcPort) {
    if (phs.id[0] == '\0') return;
    Peer* p = m_deps.peers->GetInMemory(phs.id);
    if (!p) return;
    if (!p->addrIp.empty() && p->addrIp != "0.0.0.0" && p->addrIp != srcIp) {
        LINAS_WARN("[rdesk] 丢弃可疑 UDP PunchHoleSent: id=%s src=%s 注册地址=%s", phs.id,
                   srcIp.c_str(), p->addrIp.c_str());
        return;
    }
    HandlePunchHoleSentImpl(phs, srcIp, srcPort);
}

void CTcpSignaling::HandlePunchHoleSentImpl(const hbb_PunchHoleSent& phs,
                                            const std::string& srcIp, uint16_t srcPort) {
    std::string addrA;
    uint16_t portA = 0;
    if (!AddrMangleDecode(phs.socket_addr.bytes, phs.socket_addr.size, addrA, portA)) return;

    hbb_RendezvousMessage out = NewMsg();
    out.which_payload = hbb_RendezvousMessage_punch_hole_response_tag;
    auto& r = out.payload.punch_hole_response;
    const std::string mangledSelf = [&] {
        const std::vector<uint8_t> v = AddrMangleEncode(srcIp, srcPort);
        return std::string(v.begin(), v.end());
    }();
    r.socket_addr.size = static_cast<pb_size_t>(mangledSelf.size());
    std::memcpy(r.socket_addr.bytes, mangledSelf.data(), mangledSelf.size());
    FillSignedPk(out, phs.version, phs.id, m_deps);
    std::snprintf(r.relay_server, sizeof(r.relay_server), "%s", phs.relay_server);
    if (phs.nat_type != hbb_NatType_UNKNOWN_NAT) {
        r.which_payload = hbb_PunchHoleResponse_nat_type_tag;
        r.payload.nat_type = phs.nat_type;
    }

    const std::string sinkKey = AddrKey(addrA, portA);
    auto it = m_punchSinks.find(sinkKey);
    if (it != m_punchSinks.end()) {
        SendToConn(it->second, out);
        m_punchSinks.erase(it);
        LINAS_INFO("[rdesk] 打洞应答已回投: %s → %s (源 %s:%u)", phs.id, sinkKey.c_str(),
                   srcIp.c_str(), srcPort);
    } else {
        LINAS_WARN("[rdesk] 打洞应答无暂存连接: %s (目标源 %s:%u)", sinkKey.c_str(),
                   srcIp.c_str(), srcPort);
    }
}

void CTcpSignaling::HandleLocalAddr(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn,
                                    const hbb_LocalAddr& la) {
    (void)conn;
    HandleLocalAddrImpl(la, ctx.remoteIp, ctx.remotePort);
}

void CTcpSignaling::HandleLocalAddrFromUdp(const hbb_LocalAddr& la, const std::string& srcIp,
                                           uint16_t srcPort) {
    if (la.id[0] == '\0') return;
    Peer* p = m_deps.peers->GetInMemory(la.id);
    if (!p) return;
    if (!p->addrIp.empty() && p->addrIp != "0.0.0.0" && p->addrIp != srcIp) {
        LINAS_WARN("[rdesk] 丢弃可疑 UDP LocalAddr: id=%s src=%s 注册地址=%s", la.id,
                   srcIp.c_str(), p->addrIp.c_str());
        return;
    }
    HandleLocalAddrImpl(la, srcIp, srcPort);
}

void CTcpSignaling::HandleLocalAddrImpl(const hbb_LocalAddr& la, const std::string& srcIp,
                                        uint16_t srcPort) {
    (void)srcIp;
    (void)srcPort;
    std::string addrA;
    uint16_t portA = 0;
    if (!AddrMangleDecode(la.socket_addr.bytes, la.socket_addr.size, addrA, portA)) return;

    hbb_RendezvousMessage out = NewMsg();
    out.which_payload = hbb_RendezvousMessage_punch_hole_response_tag;
    auto& r = out.payload.punch_hole_response;
    r.socket_addr.size = static_cast<pb_size_t>(la.local_addr.size);
    std::memcpy(r.socket_addr.bytes, la.local_addr.bytes, la.local_addr.size);
    r.which_payload = hbb_PunchHoleResponse_is_local_tag;
    r.payload.is_local = true;
    FillSignedPk(out, la.version, la.id, m_deps);
    std::snprintf(r.relay_server, sizeof(r.relay_server), "%s", la.relay_server);

    const std::string sinkKey = AddrKey(addrA, portA);
    auto it = m_punchSinks.find(sinkKey);
    if (it != m_punchSinks.end()) {
        SendToConn(it->second, out);
        m_punchSinks.erase(it);
    }
}

void CTcpSignaling::HandleRelayResponse(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn,
                                        const hbb_RelayResponse& rr) {
    std::string addrA;
    uint16_t portA = 0;
    if (!AddrMangleDecode(rr.socket_addr.bytes, rr.socket_addr.size, addrA, portA)) return;

    hbb_RendezvousMessage out = NewMsg();
    out.which_payload = hbb_RendezvousMessage_relay_response_tag;
    out.payload.relay_response = rr;
    out.payload.relay_response.socket_addr.size = 0;

    // oneof: 被控端置 id → 服务器替换为签名的 pk
    if (out.payload.relay_response.which_payload ==
            hbb_RelayResponse_id_tag &&
        std::strlen(out.payload.relay_response.payload.id) > 0) {
        const std::string peerId = out.payload.relay_response.payload.id;
        FillSignedPk(out, rr.version, peerId, m_deps);
    }
    // 中继地址按主控端 A 的网络视角给：A 在内网给 local_ip，A 在外网给公网地址。
    // 这样反向控制（家里内网 → 办公机外网）时，家里客户端不会拿到公网地址导致 NAT 回环。
    {
        const bool ctrlIsLan = IsLanIp(addrA);
        const std::string relayForA =
            (ctrlIsLan && !m_deps.localIp.empty()) ? m_deps.localIp : m_deps.relayServer;
        std::snprintf(out.payload.relay_response.relay_server,
                      sizeof(out.payload.relay_response.relay_server), "%s",
                      relayForA.c_str());
    }

    const std::string sinkKey = AddrKey(addrA, portA);
    auto it = m_punchSinks.find(sinkKey);
    if (it != m_punchSinks.end()) {
        SendToConn(it->second, out);
        m_punchSinks.erase(it);
    }
}

void CTcpSignaling::SendHttpProxyError(uvNetPlus::CTcpSocket* conn,
                                       const std::string& error) {
    if (!conn || m_conns.find(conn) == m_conns.end()) return;
    hbb_RendezvousMessage out = NewMsg();
    out.which_payload = hbb_RendezvousMessage_http_proxy_response_tag;
    auto& r = out.payload.http_proxy_response;
    r.status = 502;
    std::snprintf(r.error, sizeof(r.error), "%s", error.c_str());
    SendToConn(conn, out);
}

void CTcpSignaling::SendHttpProxyResponse(uvNetPlus::CTcpSocket* conn,
                                          const uvNetPlus::Http::CHttpMsg& res) {
    if (!conn || m_conns.find(conn) == m_conns.end()) return;
    hbb_RendezvousMessage out = NewMsg();
    out.which_payload = hbb_RendezvousMessage_http_proxy_response_tag;
    auto& r = out.payload.http_proxy_response;
    r.status = res.statusCode;

    if (res.content.size() > sizeof(r.body.bytes)) {
        r.status = 502;
        std::snprintf(r.error, sizeof(r.error), "API response body too large (%zu bytes)",
                      res.content.size());
        SendToConn(conn, out);
        return;
    }
    r.body.size = static_cast<pb_size_t>(res.content.size());
    if (!res.content.empty()) {
        std::memcpy(r.body.bytes, res.content.data(), res.content.size());
    }

    constexpr pb_size_t kMaxHeaders = 32;
    for (const auto& kv : res.headers) {
        if (r.headers_count >= kMaxHeaders) break;
        const std::string& name = kv.first;
        const std::string& value = kv.second;
        std::string lower;
        lower.reserve(name.size());
        for (char ch : name) {
            lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
        }
        // 逐跳头不转发；body 已单独放在 bytes 字段中
        if (lower == "transfer-encoding" || lower == "connection" ||
            lower == "content-length") {
            continue;
        }
        auto& h = r.headers[r.headers_count];
        std::snprintf(h.name, sizeof(h.name), "%s", name.c_str());
        std::snprintf(h.value, sizeof(h.value), "%s", value.c_str());
        ++r.headers_count;
    }
    SendToConn(conn, out);
}

void CTcpSignaling::HandleHttpProxyRequest(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn,
                                           const hbb_HttpProxyRequest& req) {
    const std::string method(req.method);
    const std::string path(req.path);
    LINAS_INFO("[rdesk] HttpProxyRequest %s %s (%u headers, %u body) ← %s:%u",
               method.c_str(), path.c_str(), static_cast<unsigned>(req.headers_count),
               static_cast<unsigned>(req.body.size), ctx.remoteIp.c_str(), ctx.remotePort);

    if (path.empty() || path[0] != '/') {
        SendHttpProxyError(&conn, "invalid proxy path");
        return;
    }
    if (!m_app) {
        SendHttpProxyError(&conn, "api proxy unavailable");
        return;
    }
    auto client = m_app->Net()->CreateHttpClient(1, 1, 20, 1);
    if (!client) {
        SendHttpProxyError(&conn, "create HTTP client failed");
        return;
    }
    client->SetTimeout(20000);
    client->SetFollowRedirects(false);

    std::vector<std::pair<std::string, std::string>> headers;
    headers.reserve(req.headers_count);
    for (pb_size_t i = 0; i < req.headers_count; ++i) {
        headers.emplace_back(req.headers[i].name, req.headers[i].value);
    }
    const std::string body(reinterpret_cast<const char*>(req.body.bytes), req.body.size);
    const std::string url = "http://" + m_deps.apiHost + ":" +
                            std::to_string(m_deps.apiPort) + path;
    uvNetPlus::CTcpSocket* c = &conn;

    const bool started = client->Request(
        url, std::any{},
        [this, client, c, method, headers, body](uvNetPlus::Http::CHttpRequest& hreq,
                                                 const std::any&, std::string_view err) {
            if (!err.empty()) {
                SendHttpProxyError(c, std::string(err));
                return;
            }
            hreq.method = ParseHttpMethod(method);
            for (const auto& [name, value] : headers) {
                std::string lower;
                lower.reserve(name.size());
                for (char ch : name) {
                    lower.push_back(
                        static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
                }
                if (name.empty() || lower == "host" || lower == "content-length" ||
                    lower == "connection" || lower == "accept-encoding") {
                    continue;
                }
                hreq.SetHeader(name, value);
            }
            hreq.OnError = [this, c](uvNetPlus::Http::CHttpRequest&, uvNetPlus::ErrorCode,
                                     std::string_view e) {
                SendHttpProxyError(c, std::string(e));
            };
            hreq.OnResponse = [this, c](uvNetPlus::Http::CHttpRequest&,
                                        uvNetPlus::Http::CHttpMsg& res) {
                SendHttpProxyResponse(c, res);
            };
            if (body.empty() || method == "GET" || method == "HEAD") {
                hreq.End();
            } else {
                hreq.End(body);
            }
        });
    if (!started) {
        SendHttpProxyError(&conn, "failed to start API request");
    }
}

void CTcpSignaling::HandleTestNat(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn) {
    hbb_RendezvousMessage out = NewMsg();
    out.which_payload = hbb_RendezvousMessage_test_nat_response_tag;
    out.payload.test_nat_response.port = static_cast<int32_t>(ctx.remotePort);
    SendToConn(&conn, out);
}

void CTcpSignaling::HandleOnlineRequest(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn,
                                        const hbb_RendezvousMessage& msg) {
    const hbb_OnlineRequest& req = msg.payload.online_request;
    hbb_RendezvousMessage out = NewMsg();
    out.which_payload = hbb_RendezvousMessage_online_response_tag;
    auto& resp = out.payload.online_response;

    const std::time_t now = std::time(nullptr);
    resp.states.size = static_cast<pb_size_t>((req.peers_count + 7) / 8);
    for (pb_size_t i = 0; i < req.peers_count; ++i) {
        const Peer* p = m_deps.peers->GetInMemory(req.peers[i]);
        if (!p) continue;
        if (now - p->lastRegTime < kRegTimeout) {
            const size_t idx = i / 8;
            const int bit = 7 - static_cast<int>(i % 8);
            if (idx < resp.states.size) resp.states.bytes[idx] |= static_cast<uint8_t>(0x01 << bit);
        }
    }
    SendToConn(&conn, out);
}

std::vector<uint8_t> CTcpSignaling::SignedPk(const std::string& clientVersion,
                                             const std::string& peerId) {
    if (clientVersion.empty()) return {};
    Peer* p = m_deps.peers->Get(peerId);
    if (!p) return {};
    const std::string idPk = EncodeIdPk(peerId, p->pk);
    std::vector<uint8_t> sig;
    std::string err;
    if (!m_deps.signIdPk(idPk, sig, err)) {
        LINAS_WARN("[rdesk] IdPk 签名失败: %s", err.c_str());
        return {};
    }
    return sig;
}

} // namespace linas::rdesk

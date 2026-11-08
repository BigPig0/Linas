#include "ws_signaling.h"

#include <cctype>
#include <cstring>
#include <ctime>

#include <pb_decode.h>
#include <pb_encode.h>

#include <uvnetplus/websocket/websocket.h>

#include "log.h"
#include "random.h"
#include "rendezvous/addr_mangle.h"
#include "rendezvous/encode.h"
#include "rendezvous/ip_util.h"
#include "ws_util.h"

namespace linas::rdesk {

namespace {

constexpr size_t      kMaxPeerIdLen  = 253;
constexpr std::time_t kRegTimeout     = 30;   // 在线判定窗口（秒）
constexpr std::time_t kRegPkWindow    = 6;    // RegisterPk 频控窗口（秒）
constexpr uint32_t    kRegPkWindowMax = 60;   // 窗口内次数上限（放宽版：官方 30 次/60s）

/** relay_response.version 必须非空，网页引擎空版本会拒绝（"Remote version is low"）。 */
constexpr const char* kWebRelayVersion = "1.5.1";

/** RFC 4122 v4 随机 uuid（CSPRNG）；网页 force_relay 由服务端生成并与被控端对齐。 */
std::string MakeUuid() {
    const std::string raw = linas::CryptoRandomBytes(16);
    if (raw.size() != 16) return {};
    static const char* kHex = "0123456789abcdef";
    std::string s;
    s.reserve(36);
    for (int i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) s.push_back('-');
        unsigned char c = static_cast<unsigned char>(raw[i]);
        if (i == 6)  c = static_cast<unsigned char>((c & 0x0F) | 0x40);   // version 4
        if (i == 8)  c = static_cast<unsigned char>((c & 0x3F) | 0x80);   // variant
        s.push_back(kHex[(c >> 4) & 0xF]);
        s.push_back(kHex[c & 0xF]);
    }
    return s;
}

std::string VecToStr(const std::vector<uint8_t>& v) {
    return std::string(v.begin(), v.end());
}

/** 从 nginx 反代的 HTTP Upgrade 请求头取客户端真实 IP。 */
std::string HeaderValue(const std::string& raw, const std::string& name) {
    const std::string lowerName = [&] {
        std::string s;
        s.reserve(name.size());
        for (char ch : name) s.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
        return s;
    }();
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t eol = raw.find("\r\n", pos);
        if (eol == std::string::npos) eol = raw.find('\n', pos);
        if (eol == std::string::npos) eol = raw.size();
        std::string line = raw.substr(pos, eol - pos);
        const size_t colon = line.find(':');
        if (colon != std::string::npos) {
            std::string k = line.substr(0, colon);
            for (char& ch : k) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            if (k == lowerName) {
                size_t b = colon + 1;
                while (b < line.size() && (line[b] == ' ' || line[b] == '\t')) ++b;
                size_t e = line.size();
                while (e > b && (line[e - 1] == ' ' || line[e - 1] == '\t' || line[e - 1] == '\r')) --e;
                return line.substr(b, e - b);
            }
        }
        pos = eol + (eol < raw.size() && raw[eol] == '\r' ? 2 : 1);
    }
    return {};
}

/** nanopb *_init_default 只初始化 union 首个成员；整结构清零避免未赋值字段带出栈垃圾。 */
hbb_RendezvousMessage NewMsg() {
    hbb_RendezvousMessage m;
    std::memset(&m, 0, sizeof(m));
    return m;
}

/** relay_response.pk 首段：protobuf(IdPk{id,pk})，与 native TCP 信令 EncodeIdPk 相同。 */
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

} // namespace

/** relay_response.pk = 服务端签名：64B detached 签名 ‖ IdPk 串（官方 sign::sign 语义，
 *  网页引擎 crypto_sign_open(服务器公钥) 校验后取 IdPk.pk 作为会话公钥）。
 *  签名失败或 peer 无 pk 时返回空——引擎会走"无 key"不加密回退并提示。 */
std::string CWsSignaling::BuildSignedIdPk(const std::string& id) const {
    const Peer* peer = m_deps.peers ? m_deps.peers->GetInMemory(id) : nullptr;
    const std::vector<uint8_t>& pk = peer ? peer->pk : std::vector<uint8_t>{};
    if (pk.empty() || !m_deps.signIdPk) return {};
    const std::string idPk = EncodeIdPk(id, pk);
    std::vector<uint8_t> sig;
    std::string err;
    constexpr size_t kSignLen = 64;   // libsodium crypto_sign_BYTES
    if (!m_deps.signIdPk(idPk, sig, err) || sig.size() != kSignLen) {
        LINAS_WARN("[rdesk/ws] IdPk 签名失败: %s", err.c_str());
        return {};
    }
    return std::string(sig.begin(), sig.end()) + idPk;
}

/** 填 RelayResponse.pk（签名失败则保持空，引擎回退非加密连接）。 */
void CWsSignaling::FillRelayResponsePk(hbb_RendezvousMessage& m, const std::string& id) const {
    const std::string signedPk = BuildSignedIdPk(id);
    if (signedPk.empty()) return;
    auto& pk = m.payload.relay_response.payload.pk;
    if (signedPk.size() > sizeof(pk.bytes)) {
        LINAS_WARN("[rdesk/ws] signed IdPk 超出 RelayResponse.pk 上限: %zu", signedPk.size());
        return;
    }
    m.payload.relay_response.which_payload = hbb_RelayResponse_pk_tag;
    pk.size = static_cast<pb_size_t>(signedPk.size());
    std::memcpy(pk.bytes, signedPk.data(), signedPk.size());
}

bool CWsSignaling::Start(linas::CApplication& app, uint16_t port) {
    m_app = &app;
    m_server = app.Net()->CreateTcpServer(
        [this](uvNetPlus::CTcpServer& srv, std::string_view addr, uvNetPlus::CTcpSocket& conn) {
            OnConn(srv, addr, conn);
        });
    if (!m_server) {
        LINAS_ERROR("[rdesk/ws] 创建 WS 信令服务失败");
        return false;
    }
    if (!m_server->Listen("0.0.0.0", port)) {
        LINAS_ERROR("[rdesk/ws] WS %u 监听失败", port);
        m_server.reset();
        return false;
    }
    LINAS_INFO("[rdesk] WS 信令监听中: %u（网页客户端）", port);
    return true;
}

void CWsSignaling::Stop() {
    if (m_server) {
        m_server->Close();
        m_server.reset();
    }
    m_conns.clear();
    m_httpConns.clear();
}

void CWsSignaling::AttachHttp(uvNetPlus::WebSocket::CWebSocket& ws,
                              const uvNetPlus::WebSocket::CWebSocketMsg& msg) {
    WsConn& ctx = m_httpConns[&ws];
    // 反代还原客户端 IP（与 TCP 形态的 HandleUpgrade 一致；直连时落到请求头）
    for (const auto* key : {"X-Real-IP", "X-Forwarded-For"}) {
        const auto range = msg.headers.equal_range(key);
        if (range.first != range.second) {
            std::string ip = range.first->second;
            const size_t comma = ip.find(',');
            if (comma != std::string::npos) ip.resize(comma);
            if (!ip.empty()) { ctx.remoteIp = ip; break; }
        }
    }
    if (ctx.remoteIp.empty())
        ctx.remoteIp = "direct";
    // 浏览器同源中继：与 HandleUpgrade 相同，Origin http(s):// → ws(s)://host + 前缀 + /ws/relay。
    // 子路径部署（nginx /linas/ → 8090）会带 X-Forwarded-Prefix，据此还原完整路径。
    const auto origin = msg.headers.equal_range("Origin");
    if (origin.first != origin.second) {
        std::string base = origin.first->second;
        if (base.rfind("https://", 0) == 0)
            base = "wss://" + base.substr(8);
        else if (base.rfind("http://", 0) == 0)
            base = "ws://" + base.substr(7);
        while (!base.empty() && base.back() == '/') base.pop_back();
        if (base.rfind("ws://", 0) == 0 || base.rfind("wss://", 0) == 0) {
            std::string prefix;
            const auto fwp = msg.headers.equal_range("X-Forwarded-Prefix");
            if (fwp.first != fwp.second) {
                prefix = fwp.first->second;
                while (!prefix.empty() && prefix.front() == '/') prefix.erase(prefix.begin());
                while (!prefix.empty() && prefix.back() == '/') prefix.pop_back();
                if (!prefix.empty()) prefix = "/" + prefix;
            }
            ctx.webRelayUrl = base + prefix + "/ws/relay";
        }
    }
    ctx.upgraded = true;
    LINAS_INFO("[rdesk/ws] HTTP 挂载接入: %s:%u", ctx.remoteIp.c_str(), ctx.remotePort);
    if (!ctx.webRelayUrl.empty())
        LINAS_INFO("[rdesk/ws] 网页同源中继: %s", ctx.webRelayUrl.c_str());

    ws.OnMessage = [this, &ctx](uvNetPlus::WebSocket::CWebSocket&,
                                std::string_view data,
                                uvNetPlus::WebSocket::WS_OPCODE opcode) {
        if (opcode == uvNetPlus::WebSocket::WS_OPCODE::BINARY)
            HandleWsMsg(ctx, data);
    };
    ws.OnClose = [this, &ws](uvNetPlus::WebSocket::CWebSocket&) {
        LINAS_DEBUG("[rdesk/ws] HTTP 挂载通道关闭");
        m_httpConns.erase(&ws);
    };
    ctx.httpWs = &ws;
}

void CWsSignaling::OnConn(uvNetPlus::CTcpServer&, std::string_view,
                          uvNetPlus::CTcpSocket& conn) {
    WsConn& ctx = m_conns[&conn];
    conn.GetRemote(ctx.remoteIp, ctx.remotePort);
    LINAS_DEBUG("[rdesk/ws] 连接接入: %s:%u", ctx.remoteIp.c_str(), ctx.remotePort);

    conn.OnRecv = [this, &conn, &ctx](uvNetPlus::CTcpSocket&, std::string_view data) {
        if (!ctx.upgraded) {
            ctx.upgradeBuf.append(data);
            std::string leftover;
            const int rc = WsServerHandshake(ctx.upgradeBuf, conn, leftover);
            if (rc == 0) return;                       // 头部未收全
            if (rc < 0) { conn.Close(); return; }      // 非升级请求
            HandleUpgrade(ctx, conn);
            // 同一段 TCP 数据里握手后紧跟的帧必须交给帧层
            if (!leftover.empty() && ctx.ws) ctx.ws->OnTcpRecv(&conn, leftover);
            return;
        }
        if (ctx.ws) ctx.ws->OnTcpRecv(&conn, data);
    };
    conn.OnClose = [this, &conn](uvNetPlus::CTcpSocket&) {
        LINAS_DEBUG("[rdesk/ws] 连接断开");
        m_conns.erase(&conn);
    };
}

void CWsSignaling::HandleUpgrade(WsConn& ctx, uvNetPlus::CTcpSocket& conn) {
    // 经 nginx 反代时 TCP 对端是 127.0.0.1，用 X-Real-IP/X-Forwarded-For 还原客户端 IP。
    std::string realIp = HeaderValue(ctx.upgradeBuf, "X-Real-IP");
    if (realIp.empty()) {
        std::string xff = HeaderValue(ctx.upgradeBuf, "X-Forwarded-For");
        const size_t comma = xff.find(',');
        if (comma != std::string::npos) xff.resize(comma);
        realIp = xff;
    }
    if (!realIp.empty()) {
        LINAS_DEBUG("[rdesk/ws] 反代客户端 IP: %s:%u -> %s", ctx.remoteIp.c_str(),
                    ctx.remotePort, realIp.c_str());
        ctx.remoteIp = realIp;
    }
    // 浏览器经 nginx 的 https://host:port 访问；Origin 里带对外端口。
    // 中继必须同源 WSS（/ws/relay），不能把 native 的 host:21117 交给浏览器，
    // 否则网页引擎会自行换算成 wss://host:21119，绕过 nginx。
    std::string origin = HeaderValue(ctx.upgradeBuf, "Origin");
    if (!origin.empty()) {
        std::string base = origin;
        if (base.rfind("https://", 0) == 0)
            base = "wss://" + base.substr(8);
        else if (base.rfind("http://", 0) == 0)
            base = "ws://" + base.substr(7);
        while (!base.empty() && base.back() == '/') base.pop_back();
        if (base.rfind("ws://", 0) == 0 || base.rfind("wss://", 0) == 0)
            ctx.webRelayUrl = base + "/ws/relay";
    }
    if (!ctx.webRelayUrl.empty())
        LINAS_INFO("[rdesk/ws] 网页同源中继: %s", ctx.webRelayUrl.c_str());
    ctx.upgraded = true;
    LINAS_INFO("[rdesk/ws] WS 握手完成: %s:%u", ctx.remoteIp.c_str(), ctx.remotePort);

    auto ws = std::make_shared<uvNetPlus::WebSocket::CWebSocketImpl>(&conn);
    ws->m_bIsServer = true;
    ws->OnMessage = [this, &ctx](uvNetPlus::WebSocket::CWebSocket&,
                                 std::string_view data,
                                 uvNetPlus::WebSocket::WS_OPCODE opcode) {
        if (opcode == uvNetPlus::WebSocket::WS_OPCODE::BINARY)
            HandleWsMsg(ctx, data);
    };
    ws->OnClose = [](uvNetPlus::WebSocket::CWebSocket&) {
        LINAS_DEBUG("[rdesk/ws] WS 通道关闭");
    };
    ctx.ws = ws;
}

void CWsSignaling::HandleWsMsg(WsConn& ctx, std::string_view payload) {
    hbb_RendezvousMessage msg = NewMsg();
    if (!DecodeRendezvous(payload.data(), payload.size(), msg)) {
        LINAS_DEBUG("[rdesk/ws] WS 帧 protobuf 解析失败（%zu 字节）← %s:%u",
                    payload.size(), ctx.remoteIp.c_str(), ctx.remotePort);
        return;
    }

    switch (msg.which_payload) {
    case hbb_RendezvousMessage_register_pk_tag:
        HandleRegisterPk(ctx, msg.payload.register_pk);
        break;
    case hbb_RendezvousMessage_register_peer_tag:
        HandleRegisterPeer(ctx, msg.payload.register_peer);
        break;
    case hbb_RendezvousMessage_punch_hole_request_tag:
        HandlePunchHoleRequest(ctx, msg.payload.punch_hole_request);
        break;
    case hbb_RendezvousMessage_request_relay_tag:
        HandleRequestRelay(ctx, msg.payload.request_relay);
        break;
    case hbb_RendezvousMessage_test_nat_request_tag:
        HandleTestNat(ctx);
        break;
    default:
        break;
    }
}

void CWsSignaling::SendToWs(WsConn& ctx, const hbb_RendezvousMessage& msg) {
    const auto& enc = EncodeMsg(msg);
    if (ctx.ws) {
        ctx.ws->SendBinary(enc);
        LINAS_DEBUG("[rdesk/ws] 发送应答 %zu 字节（TCP形态）", enc.size());
    } else if (ctx.httpWs) {
        ctx.httpWs->SendBinary(enc);
        LINAS_DEBUG("[rdesk/ws] 发送应答 %zu 字节（HTTP挂载）", enc.size());
    }
}

void CWsSignaling::SendFailure(WsConn& ctx, hbb_PunchHoleResponse_Failure failure) {
    hbb_RendezvousMessage msg = NewMsg();
    msg.which_payload = hbb_RendezvousMessage_punch_hole_response_tag;
    msg.payload.punch_hole_response.failure = failure;
    SendToWs(ctx, msg);
}

// ---- 注册校验链：与 TCP 信令 HandleRegisterPkTcp 逐行对齐 ----

void CWsSignaling::HandleRegisterPk(WsConn& ctx, const hbb_RegisterPk& rk) {
    using Result = hbb_RegisterPkResponse_Result;
    const std::string id = rk.id;
    LINAS_DEBUG("[rdesk/ws] register_pk: id=%s uuid_len=%u pk_len=%u from %s:%u", id.c_str(),
                static_cast<unsigned>(rk.uuid.size), static_cast<unsigned>(rk.pk.size),
                ctx.remoteIp.c_str(), ctx.remotePort);
    const std::vector<uint8_t> uuid(rk.uuid.bytes, rk.uuid.bytes + rk.uuid.size);
    const std::vector<uint8_t> pk(rk.pk.bytes, rk.pk.bytes + rk.pk.size);

    auto replyResult = [&](Result result) {
        LINAS_DEBUG("[rdesk/ws] register_pk 应答: result=%d → %s:%u",
                    static_cast<int>(result), ctx.remoteIp.c_str(), ctx.remotePort);
        SendToWs(ctx, [&] {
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
                LINAS_WARN("[rdesk/ws] Peer %s ip/pk 不匹配: %s vs %s", id.c_str(),
                           ctx.remoteIp.c_str(), peer.infoIp.c_str());
                replyResult(hbb_RegisterPkResponse_Result_UUID_MISMATCH);
                return;
            }
        } else {
            LINAS_WARN("[rdesk/ws] Peer %s uuid 不匹配", id.c_str());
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
        // WS 通道不更新 UDP 打洞地址（网页客户端无 UDP，会话走中继）
        if (!m_deps.peers->UpdatePk(id, peer, ctx.remoteIp,
                                    static_cast<uint16_t>(ctx.remotePort), uuid, pk, false)) {
            replyResult(hbb_RegisterPkResponse_Result_SERVER_ERROR);
            return;
        }
    }
    replyResult(hbb_RegisterPkResponse_Result_OK);
}

void CWsSignaling::HandleRegisterPeer(WsConn& ctx, const hbb_RegisterPeer& rp) {
    const std::string id = rp.id;
    if (id.empty() || id.size() > kMaxPeerIdLen) return;

    Peer& peer = m_deps.peers->GetOrCreate(id);
    peer.lastRegTime = std::time(nullptr);
    m_deps.peers->TouchOnline(id, peer);
    LINAS_DEBUG("[rdesk/ws] register_peer 心跳: id=%s", id.c_str());
    const bool requestPk = peer.pk.empty();

    SendToWs(ctx, [&] {
        hbb_RendezvousMessage m = NewMsg();
        m.which_payload = hbb_RendezvousMessage_register_peer_response_tag;
        m.payload.register_peer_response.request_pk = requestPk;
        return m;
    }());
}

void CWsSignaling::HandlePunchHoleRequest(WsConn& ctx, const hbb_PunchHoleRequest& ph) {
    const std::string id = ph.id;

    // ---- licence_key 校验（= 服务器公钥串） ----
    if (!m_deps.key.empty() && ph.licence_key != m_deps.key) {
        LINAS_WARN("[rdesk/ws] 打洞请求认证失败（来自 %s:%u，目标 %s）——Key 不符",
                   ctx.remoteIp.c_str(), ctx.remotePort, id.c_str());
        SendFailure(ctx, hbb_PunchHoleResponse_Failure_LICENSE_MISMATCH);
        return;
    }

    // ---- 被控端在线检查 ----
    Peer* peer = m_deps.peers->Get(id);
    if (!peer) {
        LINAS_INFO("[rdesk/ws] 打洞目标不存在: %s", id.c_str());
        SendFailure(ctx, hbb_PunchHoleResponse_Failure_ID_NOT_EXIST);
        return;
    }
    const std::time_t now = std::time(nullptr);
    if (now - peer->lastRegTime >= kRegTimeout) {
        LINAS_INFO("[rdesk/ws] 打洞目标离线: %s", id.c_str());
        SendFailure(ctx, hbb_PunchHoleResponse_Failure_OFFLINE);
        return;
    }

    const std::string relay = [&] {
        if (IsLanIp(peer->addrIp) && !m_deps.localIp.empty())
            return m_deps.localIp;    // 被控端在内网 → 给内网口 IP 的中继地址
        return m_deps.relayServer;
    }();

    const std::string mangled = [&] {
        const std::vector<uint8_t> v = AddrMangleEncode(ctx.remoteIp,
                                                        static_cast<uint16_t>(ctx.remotePort));
        return std::string(v.begin(), v.end());
    }();

    // 浏览器无法 UDP 打洞：引擎在 punch 后只认 relay_response，不会回落 request_relay。
    // 服务端生成 uuid → 以 request_relay 转发给被控端（uuid 两端一致）→ 立即回
    // RelayResponse{uuid, 同源 wss 中继, 被控端 pk, version}。
    const std::string uuid = MakeUuid();

    hbb_RendezvousMessage out = NewMsg();
    out.which_payload = hbb_RendezvousMessage_request_relay_tag;
    auto& rrf = out.payload.request_relay;
    std::snprintf(rrf.id, sizeof(rrf.id), "%s", id.c_str());
    std::snprintf(rrf.uuid, sizeof(rrf.uuid), "%s", uuid.c_str());
    std::snprintf(rrf.licence_key, sizeof(rrf.licence_key), "%s", ph.licence_key);
    std::snprintf(rrf.relay_server, sizeof(rrf.relay_server), "%s", relay.c_str());
    rrf.socket_addr.size = static_cast<pb_size_t>(mangled.size());
    std::memcpy(rrf.socket_addr.bytes, mangled.data(), mangled.size());

    LINAS_INFO("[rdesk/ws] 网页端中继连接: %s:%u → 目标 %s uuid=%s relay=%s",
               ctx.remoteIp.c_str(), ctx.remotePort, id.c_str(), uuid.c_str(), relay.c_str());
    if (m_deps.sendPeerFrame) {
        m_deps.sendPeerFrame(id, peer->addrIp, peer->addrPort, out);
    } else {
        m_deps.sendUdpFrame(peer->addrIp, peer->addrPort, EncodeMsg(out));
    }

    // 引擎要求同源 /ws/relay（Ye() 不改写完整 wss URL）、非空 version、被控端 pk。
    const std::string relayForReq = ctx.webRelayUrl.empty() ? m_deps.relayServer : ctx.webRelayUrl;
    SendToWs(ctx, [&] {
        hbb_RendezvousMessage m = NewMsg();
        m.which_payload = hbb_RendezvousMessage_relay_response_tag;
        auto& rr = m.payload.relay_response;
        std::snprintf(rr.uuid, sizeof(rr.uuid), "%s", uuid.c_str());
        std::snprintf(rr.relay_server, sizeof(rr.relay_server), "%s", relayForReq.c_str());
        std::snprintf(rr.version, sizeof(rr.version), "%s", kWebRelayVersion);
        FillRelayResponsePk(m, id);
        return m;
    }());
}

void CWsSignaling::HandleRequestRelay(WsConn& ctx, const hbb_RequestRelay& rf) {
    const std::string id = rf.id;

    if (!m_deps.key.empty() && rf.licence_key != m_deps.key) {
        LINAS_WARN("[rdesk/ws] 中继请求认证失败（来自 %s:%u，目标 %s）",
                   ctx.remoteIp.c_str(), ctx.remotePort, id.c_str());
        return;
    }

    Peer* peer = m_deps.peers->GetInMemory(id);
    if (!peer) {
        LINAS_WARN("[rdesk/ws] 中继请求目标不在线(内存): %s", id.c_str());
        SendFailure(ctx, hbb_PunchHoleResponse_Failure_ID_NOT_EXIST);
        return;
    }

    // 转发给被控端（中继地址按被控端网络视角给）
    const bool peerIsLan = IsLanIp(peer->addrIp);
    std::string relayForPeer = m_deps.relayServer;
    if (peerIsLan && !m_deps.localIp.empty()) relayForPeer = m_deps.localIp;

    hbb_RendezvousMessage out = NewMsg();
    out.which_payload = hbb_RendezvousMessage_request_relay_tag;
    out.payload.request_relay = rf;
    std::snprintf(out.payload.request_relay.relay_server,
                  sizeof(out.payload.request_relay.relay_server), "%s", relayForPeer.c_str());
    const std::string mangled = [&] {
        const std::vector<uint8_t> v = AddrMangleEncode(ctx.remoteIp,
                                                        static_cast<uint16_t>(ctx.remotePort));
        return std::string(v.begin(), v.end());
    }();
    out.payload.request_relay.socket_addr.size = static_cast<pb_size_t>(mangled.size());
    std::memcpy(out.payload.request_relay.socket_addr.bytes, mangled.data(), mangled.size());
    if (m_deps.sendPeerFrame) {
        m_deps.sendPeerFrame(id, peer->addrIp, peer->addrPort, out);
    } else {
        m_deps.sendUdpFrame(peer->addrIp, peer->addrPort, EncodeMsg(out));
    }
    LINAS_INFO("[rdesk/ws] 中继请求已转发: %s → %s（relay=%s）",
               ctx.remoteIp.c_str(), id.c_str(), relayForPeer.c_str());

    // 回 RelayResponse 给网页客户端（uuid 配对凭证）。网页客户端经 nginx/WSS 接入，
    // 必须走同源 /ws/relay；给 native 的 host:21117 会让浏览器改用 host:21119。
    const std::string relayForReq = ctx.webRelayUrl.empty() ? m_deps.relayServer : ctx.webRelayUrl;

    SendToWs(ctx, [&] {
        hbb_RendezvousMessage m = NewMsg();
        m.which_payload = hbb_RendezvousMessage_relay_response_tag;
        auto& rr = m.payload.relay_response;
        std::snprintf(rr.uuid, sizeof(rr.uuid), "%s", rf.uuid);
        std::snprintf(rr.relay_server, sizeof(rr.relay_server), "%s", relayForReq.c_str());
        std::snprintf(rr.version, sizeof(rr.version), "%s", kWebRelayVersion);
        FillRelayResponsePk(m, id);
        return m;
    }());
}

void CWsSignaling::HandleTestNat(WsConn& ctx) {
    SendToWs(ctx, [&] {
        hbb_RendezvousMessage m = NewMsg();
        m.which_payload = hbb_RendezvousMessage_test_nat_response_tag;
        m.payload.test_nat_response.port = static_cast<int32_t>(ctx.remotePort);
        return m;
    }());
}

} // namespace linas::rdesk

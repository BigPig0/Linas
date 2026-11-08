#include "relay_server.h"

#include <cstring>

#include <pb_decode.h>

#include <uvnetplus/i_tcp.h>

#include "log.h"
#include "rendezvous.pb.h"
#include "ws/ws_util.h"

namespace linas::rdesk {

namespace {

/**
 * 从握手缓冲中取出一条 LengthCodec 帧（只用于首帧 RequestRelay）。
 * 与 FrameParser 不同：剩余字节原样留在 buf 中（配对后即裸会话字节）。
 */
bool TakeFirstFrame(std::string& buf, std::string& payloadOut) {
    if (buf.empty()) return false;
    const uint8_t b0 = static_cast<uint8_t>(buf[0]);
    const size_t headLen = (b0 & 0x3) + 1;
    if (buf.size() < headLen) return false;
    size_t n = 0;
    for (size_t i = 0; i < headLen; ++i)
        n |= static_cast<size_t>(static_cast<uint8_t>(buf[i])) << (8 * i);
    n >>= 2;
    if (buf.size() < headLen + n) return false;
    payloadOut.assign(buf, headLen, n);
    buf.erase(0, headLen + n);
    return true;
}

} // namespace

bool CRelayTcp::Start(linas::CApplication& app, uint16_t port) {
    m_app = &app;
    m_server = app.Net()->CreateTcpServer(
        [this](uvNetPlus::CTcpServer& srv, std::string_view addr, uvNetPlus::CTcpSocket& conn) {
            OnConn(srv, addr, conn);
        });
    if (!m_server) {
        LINAS_ERROR("[rdesk/relay] 创建 TCP 中继服务失败");
        return false;
    }
    if (!m_server->Listen("0.0.0.0", port)) {
        LINAS_ERROR("[rdesk/relay] TCP %u 监听失败", port);
        m_server.reset();
        return false;
    }
    LINAS_INFO("[rdesk] TCP 中继监听中: %u（桌面被控端/主控端）", port);
    return true;
}

void CRelayTcp::Stop() {
    if (m_server) {
        m_server->Close();
        m_server.reset();
    }
    m_conns.clear();
}

void CRelayTcp::OnConn(uvNetPlus::CTcpServer&, std::string_view,
                       uvNetPlus::CTcpSocket& conn) {
    ConnCtx& ctx = m_conns[&conn];
    conn.GetRemote(ctx.remoteIp, ctx.remotePort);
    LINAS_DEBUG("[rdesk/relay] 连接接入: %s:%u", ctx.remoteIp.c_str(), ctx.remotePort);

    conn.OnRecv = [this, &conn](uvNetPlus::CTcpSocket&, std::string_view data) {
        OnRecv(conn, data);
    };
    conn.OnClose = [this, &conn](uvNetPlus::CTcpSocket&) {
        auto it = m_conns.find(&conn);
        if (it == m_conns.end()) return;
        LINAS_DEBUG("[rdesk/relay] 连接断开: %s:%u", it->second.remoteIp.c_str(),
                    it->second.remotePort);
        Detach(it->second);
        m_conns.erase(it);
    };
}

void CRelayTcp::OnRecv(uvNetPlus::CTcpSocket& conn, std::string_view data) {
    auto it = m_conns.find(&conn);
    if (it == m_conns.end()) return;
    ConnCtx& ctx = it->second;

    if (ctx.paired) {
        // 配对后：裸字节透明转发
        m_deps.hub->Route(ctx.uuid, ctx.side, data);
        return;
    }

    ctx.buf.append(data);
    TryHandshake(ctx, conn);
}

bool CRelayTcp::TryHandshake(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn) {
    std::string payload;
    if (!TakeFirstFrame(ctx.buf, payload)) return false;   // 首帧未收全

    hbb_RendezvousMessage msg = hbb_RendezvousMessage_init_default;
    if (!DecodeRendezvous(payload.data(), payload.size(), msg) ||
        msg.which_payload != hbb_RendezvousMessage_request_relay_tag) {
        LINAS_WARN("[rdesk/relay] 首帧不是 RequestRelay（%zu 字节）← %s:%u", payload.size(),
                   ctx.remoteIp.c_str(), ctx.remotePort);
        conn.Close();
        return false;
    }

    const hbb_RequestRelay& rf = msg.payload.request_relay;
    if (!m_deps.key.empty() && rf.licence_key[0] != '\0' &&
        rf.licence_key != m_deps.key) {
        LINAS_WARN("[rdesk/relay] 中继认证失败（Key 不符）← %s:%u", ctx.remoteIp.c_str(),
                   ctx.remotePort);
        conn.Close();
        return false;
    }
    if (rf.uuid[0] == '\0') {
        LINAS_WARN("[rdesk/relay] RequestRelay 缺 uuid ← %s:%u", ctx.remoteIp.c_str(),
                   ctx.remotePort);
        conn.Close();
        return false;
    }

    ctx.uuid = rf.uuid;
    ctx.side = (rf.id[0] == '\0') ? CRelayHub::Side::Requester : CRelayHub::Side::Peer;
    ctx.paired = false;

    CRelayHub::Endpoint ep;
    uvNetPlus::CTcpSocket* c = &conn;
    ep.send = [c](std::string_view d) {
        // 注意：TCP Send(string_view) 不拷贝、异步 flush——必须用拷贝重载
        c->Send(d.data(), static_cast<uint32_t>(d.size()));
    };
    ep.close = [c]() { c->Close(); };
    ep.desc = ctx.remoteIp + ":" + std::to_string(ctx.remotePort);
    if (ctx.side == CRelayHub::Side::Peer)
        ep.id = rf.id;   // 被控端 ID（管理页会话展示）
    const auto ar = m_deps.hub->Attach(ctx.uuid, ctx.side, std::move(ep));
    if (!ar.accepted) {
        return false;
    }
    ctx.side = ar.side;
    ctx.paired = true;
    LINAS_INFO("[rdesk/relay] RequestRelay: uuid=%s side=%s from %s:%u（%s）",
               ctx.uuid.c_str(),
               ctx.side == CRelayHub::Side::Requester ? "主控端" : "被控端",
               ctx.remoteIp.c_str(), ctx.remotePort, ar.paired ? "已配对" : "挂起等待对端");

    // 首帧之后同一段 TCP 数据里的字节 = 会话数据，立即转发
    if (!ctx.buf.empty()) {
        m_deps.hub->Route(ctx.uuid, ctx.side, ctx.buf);
        ctx.buf.clear();
    }
    return true;
}

void CRelayTcp::Detach(ConnCtx& ctx) {
    if (ctx.paired && m_deps.hub) {
        m_deps.hub->Detach(ctx.uuid, ctx.side);
        ctx.paired = false;
    }
}

} // namespace linas::rdesk

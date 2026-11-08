#include "ws_relay.h"

#include <cstring>

#include <pb_decode.h>
#include <pb_encode.h>

#include <uvnetplus/websocket/websocket.h>

#include "log.h"
#include "rendezvous/encode.h"
#include "ws_util.h"

namespace linas::rdesk {

bool CWsRelay::Start(linas::CApplication& app, uint16_t port) {
    m_app = &app;
    m_server = app.Net()->CreateTcpServer(
        [this](uvNetPlus::CTcpServer& srv, std::string_view addr, uvNetPlus::CTcpSocket& conn) {
            OnConn(srv, addr, conn);
        });
    if (!m_server) {
        LINAS_ERROR("[rdesk/wsrelay] 创建 WS 中继服务失败");
        return false;
    }
    if (!m_server->Listen("0.0.0.0", port)) {
        LINAS_ERROR("[rdesk/wsrelay] WS %u 监听失败", port);
        m_server.reset();
        return false;
    }
    LINAS_INFO("[rdesk] WS 中继监听中: %u（网页客户端中继入口）", port);
    return true;
}

void CWsRelay::Stop() {
    if (m_server) {
        m_server->Close();
        m_server.reset();
    }
    m_conns.clear();
}

void CWsRelay::OnConn(uvNetPlus::CTcpServer&, std::string_view,
                      uvNetPlus::CTcpSocket& conn) {
    WsConn& ctx = m_conns[&conn];
    conn.GetRemote(ctx.remoteIp, ctx.remotePort);
    LINAS_DEBUG("[rdesk/wsrelay] 连接接入: %s:%u", ctx.remoteIp.c_str(), ctx.remotePort);

    conn.OnRecv = [this, &conn, &ctx](uvNetPlus::CTcpSocket&, std::string_view data) {
        if (!ctx.upgraded) {
            ctx.upgradeBuf.append(data);
            std::string leftover;
            const int rc = WsServerHandshake(ctx.upgradeBuf, conn, leftover);
            if (rc == 0) return;
            if (rc < 0) { conn.Close(); return; }
            HandleUpgrade(ctx, conn);
            if (!leftover.empty() && ctx.ws) ctx.ws->OnTcpRecv(&conn, leftover);
            return;
        }
        if (ctx.ws) ctx.ws->OnTcpRecv(&conn, data);
    };
    conn.OnClose = [this, &conn](uvNetPlus::CTcpSocket&) {
        auto it = m_conns.find(&conn);
        if (it == m_conns.end()) return;
        LINAS_DEBUG("[rdesk/wsrelay] 连接断开: %s:%u", it->second.remoteIp.c_str(),
                    it->second.remotePort);
        DetachConn(it->second);
        m_conns.erase(it);
    };
}

void CWsRelay::HandleUpgrade(WsConn& ctx, uvNetPlus::CTcpSocket& conn) {
    ctx.upgraded = true;
    LINAS_INFO("[rdesk/wsrelay] WS 握手完成: %s:%u", ctx.remoteIp.c_str(), ctx.remotePort);

    auto ws = std::make_shared<uvNetPlus::WebSocket::CWebSocketImpl>(&conn);
    ws->m_bIsServer = true;
    ws->OnMessage = [this, &ctx](uvNetPlus::WebSocket::CWebSocket&,
                                 std::string_view data,
                                 uvNetPlus::WebSocket::WS_OPCODE opcode) {
        if (opcode == uvNetPlus::WebSocket::WS_OPCODE::BINARY)
            HandleWsMsg(ctx, data);
    };
    ws->OnClose = [](uvNetPlus::WebSocket::CWebSocket&) {
        LINAS_DEBUG("[rdesk/wsrelay] WS 通道关闭");
    };
    ctx.ws = ws;
}

void CWsRelay::HandleWsMsg(WsConn& ctx, std::string_view payload) {
    hbb_RendezvousMessage msg = hbb_RendezvousMessage_init_default;

    if (!ctx.paired) {
        // 首条消息：RequestRelay 配对握手（id 空 = 主控端，非空 = 被控端）
        if (!DecodeRendezvous(payload.data(), payload.size(), msg) ||
            msg.which_payload != hbb_RendezvousMessage_request_relay_tag) {
            LINAS_WARN("[rdesk/wsrelay] 首帧不是 RequestRelay（%zu 字节）← %s:%u",
                       payload.size(), ctx.remoteIp.c_str(), ctx.remotePort);
            return;
        }
        const hbb_RequestRelay& rf = msg.payload.request_relay;
        ctx.uuid = rf.uuid;
        ctx.side = (rf.id[0] == '\0') ? CRelayHub::Side::Requester : CRelayHub::Side::Peer;
        ctx.paired = false;

        CRelayHub::Endpoint ep;
        std::shared_ptr<uvNetPlus::WebSocket::CWebSocketImpl> ws = ctx.ws;
        ep.send = [ws, fp = &ctx.outFrames](std::string_view data) {
            fp->Append(data.data(), data.size());
            std::string payload;
            while (fp->Next(payload)) {
                ws->SendBinary(payload);
            }
        };
        ep.close = [ws]() { ws->Close(); };
        ep.desc = ctx.remoteIp + ":" + std::to_string(ctx.remotePort);
        if (ctx.side == CRelayHub::Side::Peer)
            ep.id = rf.id;   // 被控端 ID（管理页会话展示）
        const auto ar = m_deps.hub->Attach(ctx.uuid, ctx.side, std::move(ep));
        if (!ar.accepted) {
            return;
        }
        ctx.side = ar.side;
        ctx.paired = true;
        LINAS_INFO("[rdesk/wsrelay] RequestRelay: uuid=%s side=%s from %s:%u（%s）",
                   ctx.uuid.c_str(),
                   ctx.side == CRelayHub::Side::Requester ? "主控端" : "被控端",
                   ctx.remoteIp.c_str(), ctx.remotePort,
                   ar.paired ? "已配对" : "挂起等待对端");
        return;
    }

    // 会话字节：网页引擎一帧一条裸 protobuf；桌面端按 LengthCodec 分帧，
    // 补上长度头再转发。
    m_deps.hub->Route(ctx.uuid, ctx.side,
                      FrameEncode(std::string(payload.begin(), payload.end())));
}

void CWsRelay::DetachConn(WsConn& ctx) {
    if (ctx.paired && m_deps.hub) {
        m_deps.hub->Detach(ctx.uuid, ctx.side);
        ctx.paired = false;
    }
}

} // namespace linas::rdesk

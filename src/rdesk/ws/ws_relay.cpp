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
        if (ctx.ws) {
            std::shared_ptr<uvNetPlus::WebSocket::CWebSocketImpl> ws = ctx.ws;
            ep.send = [ws, fp = &ctx.outFrames, &ctx](std::string_view data) {
                fp->Append(data.data(), data.size());
                std::string payload;
                while (fp->Next(payload)) {
                    ws->SendBinary(payload);
                    ctx.outBytes += payload.size();
                    if (ctx.outBytes - ctx.outMark >= 512u * 1024) {
                        LINAS_INFO("[rdesk/wsrelay] 方向统计 %s:%u 被控机→浏览器 累计 %zuB",
                                   ctx.remoteIp.c_str(), ctx.remotePort, ctx.outBytes);
                        ctx.outMark = ctx.outBytes;
                    }
                }
            };
            ep.close = [ws]() { ws->Close(); };
        } else if (ctx.httpWs) {
            uvNetPlus::WebSocket::CWebSocket* w = ctx.httpWs;
            ep.send = [w, fp = &ctx.outFrames, &ctx](std::string_view data) {
                ctx.outBytes += data.size();
                fp->Append(data.data(), data.size());
                std::string payload;
                while (fp->Next(payload)) {
                    w->SendBinary(payload);
                }
            };
            ep.close = [w]() { w->Close(); };
        } else {
            return;
        }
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
    ctx.inBytes += payload.size();
    if (ctx.inBytes - ctx.inMark >= 2048) {
        LINAS_INFO("[rdesk/wsrelay] 方向统计 %s:%u 浏览器→被控机 累计 %zuB（本段 +%zuB）",
                   ctx.remoteIp.c_str(), ctx.remotePort, ctx.inBytes,
                   ctx.inBytes - ctx.inMark);
        ctx.inMark = ctx.inBytes;
    }
    m_deps.hub->Route(ctx.uuid, ctx.side,
                      FrameEncode(std::string(payload.begin(), payload.end())));
}

void CWsRelay::DetachConn(WsConn& ctx) {
    if (ctx.paired && m_deps.hub) {
        m_deps.hub->Detach(ctx.uuid, ctx.side);
        ctx.paired = false;
    }
}

void CWsRelay::AttachHttp(uvNetPlus::WebSocket::CWebSocket& ws,
                          const uvNetPlus::WebSocket::CWebSocketMsg& msg) {
    WsConn& ctx = m_httpConns[&ws];
    // 反代还原客户端 IP（与本组件 TCP 形态的 HandleUpgrade 一致；直连时落到请求头）
    for (const auto& key : {"X-Real-IP", "X-Forwarded-For"}) {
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

    ws.OnMessage = [this, &ctx](uvNetPlus::WebSocket::CWebSocket&,
                                std::string_view data,
                                uvNetPlus::WebSocket::WS_OPCODE opcode) {
        if (opcode == uvNetPlus::WebSocket::WS_OPCODE::BINARY)
            HandleWsMsg(ctx, data);
    };
    ws.OnClose = [this, &ws](uvNetPlus::WebSocket::CWebSocket&) {
        LINAS_DEBUG("[rdesk/wsrelay] HTTP 挂载通道关闭");
        auto it = m_httpConns.find(&ws);
        if (it != m_httpConns.end()) {
            DetachConn(it->second);
            m_httpConns.erase(it);
        }
    };
    ctx.httpWs = &ws;
    ctx.upgraded = true;
    LINAS_INFO("[rdesk/wsrelay] HTTP 挂载接入: %s:%u", ctx.remoteIp.c_str(), ctx.remotePort);
}

} // namespace linas::rdesk

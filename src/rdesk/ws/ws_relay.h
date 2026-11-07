#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>

#include "application.h"
#include "relay/relay_hub.h"
#include "rendezvous/proto_wire.h"

namespace uvNetPlus {
class CTcpServer;
class CTcpSocket;
namespace WebSocket { class CWebSocketImpl; }
}

namespace linas::rdesk {

/**
 * WS 中继入口（21119 = relayPort+2；官方 hbbr WebSocket 中继移植）。
 *
 * 网页客户端的中继接入端：与 TCP 中继（21117，P3）共用 CRelayHub 配对。
 * 握手后首条 WS 二进制帧 = RequestRelay protobuf（id 空 = 主控端，非空 = 被控端），
 * 按 uuid 配对；配对成功后每个二进制帧即会话字节，由 Hub 透明转发。
 */
class CWsRelay {
public:
    struct Deps {
        CRelayHub* hub = nullptr;
    };

    explicit CWsRelay(Deps deps) : m_deps(deps) {}

    bool Start(linas::CApplication& app, uint16_t port);
    void Stop();

private:
    struct WsConn {
        bool        upgraded = false;
        std::string upgradeBuf;
        std::string remoteIp;
        uint32_t    remotePort = 0;
        std::string uuid;                       // 配对后非空
        CRelayHub::Side side = CRelayHub::Side::Requester;
        bool        paired = false;
        FrameParser outFrames;                 // 出站剥 LengthCodec 头的解析器
        std::shared_ptr<uvNetPlus::WebSocket::CWebSocketImpl> ws;
    };

    void OnConn(uvNetPlus::CTcpServer&, std::string_view, uvNetPlus::CTcpSocket& conn);
    void HandleUpgrade(WsConn& ctx, uvNetPlus::CTcpSocket& conn);
    void HandleWsMsg(WsConn& ctx, std::string_view payload);
    void DetachConn(WsConn& ctx);

    Deps m_deps;
    linas::CApplication* m_app = nullptr;
    std::shared_ptr<uvNetPlus::CTcpServer> m_server;
    std::unordered_map<uvNetPlus::CTcpSocket*, WsConn> m_conns;
};

} // namespace linas::rdesk

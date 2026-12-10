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
namespace WebSocket { class CWebSocketImpl; struct CWebSocketMsg; class CWebSocket; }
}

namespace linas::rdesk {

/**
 * WS 中继入口（21119 = relayPort+2；官方 hbbr WebSocket 中继移植）。
 *
 * 网页客户端的中继接入端：与 TCP 中继（21117，P3）共用 CRelayHub 配对。
 * 握手后首条 WS 二进制帧 = RequestRelay protobuf（id 空 = 主控端，非空 = 被控端），
 * 按 uuid 配对；配对成功后每个二进制帧即会话字节，由 Hub 透明转发。
 *
 * AttachHttp：把 /ws/relay 挂到外部 HTTP 服务器（同端口子路径部署形态），
 * 升级/ping-pong 由 uvnetplus HTTP 层完成，本类只负责会话逻辑。
 */
class CWsRelay {
public:
    struct Deps {
        CRelayHub* hub = nullptr;
    };

    explicit CWsRelay(Deps deps) : m_deps(deps) {}

    bool Start(linas::CApplication& app, uint16_t port);
    void Stop();

    /** 外部 HTTP 服务器（主端口 /ws/relay）升级完成后的 WebSocket 接入。 */
    void AttachHttp(uvNetPlus::WebSocket::CWebSocket& ws,
                    const uvNetPlus::WebSocket::CWebSocketMsg& msg);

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
        size_t inBytes = 0, inMark = 0;        // 浏览器→被控机 字节计数（输入诊断）
        size_t outBytes = 0, outMark = 0;      // 被控机→浏览器 字节计数
        std::shared_ptr<uvNetPlus::WebSocket::CWebSocketImpl> ws;
        uvNetPlus::WebSocket::CWebSocket* httpWs = nullptr;  // HTTP 挂载形态
    };

    void OnConn(uvNetPlus::CTcpServer&, std::string_view, uvNetPlus::CTcpSocket& conn);
    void HandleUpgrade(WsConn& ctx, uvNetPlus::CTcpSocket& conn);
    void HandleWsMsg(WsConn& ctx, std::string_view payload);
    void DetachConn(WsConn& ctx);

    Deps m_deps;
    linas::CApplication* m_app = nullptr;
    std::shared_ptr<uvNetPlus::CTcpServer> m_server;
    std::unordered_map<uvNetPlus::CTcpSocket*, WsConn> m_conns;
    std::unordered_map<uvNetPlus::WebSocket::CWebSocket*, WsConn> m_httpConns;
};

} // namespace linas::rdesk

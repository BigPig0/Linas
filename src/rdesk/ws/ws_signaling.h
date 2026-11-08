#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>

#include "application.h"
#include "rendezvous.pb.h"
#include "rendezvous/peer_registry.h"
#include "rendezvous/proto_wire.h"

namespace uvNetPlus {
class CTcpServer;
class CTcpSocket;
namespace WebSocket { struct CWebSocketMsg; class CWebSocket; }
namespace WebSocket { class CWebSocketImpl; }
}

namespace linas::rdesk {

/**
 * WS 信令服务器（21118 = port+2；官方 hbbs WebSocket 信令入口移植）。
 *
 * 协议：HTTP Upgrade 握手后，每个 WS 二进制帧 = 一个 RendezvousMessage
 * protobuf（与 TCP 的 LengthCodec 分帧不同，WS 无长度前缀）。
 * 面向网页客户端：RegisterPk / RegisterPeer 心跳 / PunchHoleRequest 转发 /
 * RequestRelay 转发（回 RelayResponse）/ TestNat。
 *
 * 打洞说明：网页客户端无法建立 UDP 打洞（浏览器无 UDP），打洞请求仅按协议
 * 转发给被控端、不暂存应答回投通道；客户端超时后自动回落到中继流程。
 */
class CWsSignaling {
public:
    struct Deps {
        PeerRegistry* peers = nullptr;
        std::string   key;           // 服务器公钥串（licence_key 校验）
        std::string   relayServer;   // 对外中继地址（如 domain:21117）
        std::string   localIp;       // 内网口 IP（被控端在内网时给它的中继地址）
        /** 向被控端注册地址发送 UDP 信令帧（帧已编码） */
        std::function<void(const std::string& ip, uint16_t port, const std::string& frame)> sendUdpFrame;
        /**
         * 向指定被控端下发信令。由 rdesk_server 接到 CTcpSignaling::SendToPeer，
         * 使 disable-udp 的被控端也能收到网页主控端的 PunchHole/RequestRelay。
         */
        std::function<void(const std::string& id, const std::string& ip, uint16_t port,
                           const hbb_RendezvousMessage&)> sendPeerFrame;
        /** 服务端 ed25519 签名（对 IdPk 串做 detached 签名，64B），同 CTcpSignaling::Deps。 */
        std::function<bool(const std::string& idPkBytes, std::vector<uint8_t>& sig, std::string& err)>
            signIdPk;
    };

    explicit CWsSignaling(Deps deps) : m_deps(std::move(deps)) {}

    bool Start(linas::CApplication& app, uint16_t port);
    void Stop();

    /** 外部 HTTP 服务器（主端口 /ws/id）升级完成后的 WebSocket 接入。 */
    void AttachHttp(uvNetPlus::WebSocket::CWebSocket& ws,
                    const uvNetPlus::WebSocket::CWebSocketMsg& msg);

private:
    struct WsConn {
        bool        upgraded = false;
        std::string upgradeBuf;
        std::string remoteIp;
        uint32_t    remotePort = 0;
        std::string webRelayUrl;   // 浏览器同源中继：wss://<页面host>/ws/relay
        std::shared_ptr<uvNetPlus::WebSocket::CWebSocketImpl> ws;
        uvNetPlus::WebSocket::CWebSocket* httpWs = nullptr;  // HTTP 挂载形态
    };

    void OnConn(uvNetPlus::CTcpServer&, std::string_view, uvNetPlus::CTcpSocket& conn);
    void HandleUpgrade(WsConn& ctx, uvNetPlus::CTcpSocket& conn);
    void HandleWsMsg(WsConn& ctx, std::string_view payload);
    void SendToWs(WsConn& ctx, const hbb_RendezvousMessage& msg);
    void SendFailure(WsConn& ctx, hbb_PunchHoleResponse_Failure failure);

    void HandleRegisterPk(WsConn& ctx, const hbb_RegisterPk& rk);
    void HandleRegisterPeer(WsConn& ctx, const hbb_RegisterPeer& rp);
    void HandlePunchHoleRequest(WsConn& ctx, const hbb_PunchHoleRequest& ph);
    void HandleRequestRelay(WsConn& ctx, const hbb_RequestRelay& rf);
    void HandleTestNat(WsConn& ctx);

    std::string BuildSignedIdPk(const std::string& id) const;
    void FillRelayResponsePk(hbb_RendezvousMessage& m, const std::string& id) const;

    Deps m_deps;
    linas::CApplication* m_app = nullptr;
    std::shared_ptr<uvNetPlus::CTcpServer> m_server;
    std::unordered_map<uvNetPlus::CTcpSocket*, WsConn> m_conns;
    std::unordered_map<uvNetPlus::WebSocket::CWebSocket*, WsConn> m_httpConns;
};

} // namespace linas::rdesk

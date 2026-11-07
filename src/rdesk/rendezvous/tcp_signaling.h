#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>

#include "application.h"
#include "crypto/key_store.h"
#include "rendezvous.pb.h"
#include "rendezvous/peer_registry.h"
#include "rendezvous/proto_wire.h"

namespace uvNetPlus {
class CTcpServer;
class CTcpSocket;
namespace Http { class CHttpMsg; }
}

namespace linas::rdesk {

/**
 * TCP 信令服务器（rustdesk rendezvous_server.rs handle_tcp/listener2 移植）。
 *
 * 21116：secure_tcp 握手、PunchHoleRequest（打洞协调）、PunchHoleSent/LocalAddr/RelayResponse
 *        转发、RegisterPk/RegisterPeer（禁用 UDP 的长连接）、TestNatRequest。
 *        已注册长连接每 20s 发空帧心跳，匹配客户端 60s keepalive / 90s 超时。
 * 21115：NAT 类型测试 + Online 批量在线查询。
 *
 * 打洞应答投递：主控端 A 的 TCP 连接在 PunchHoleRequest 时暂存（punch sink），
 * 被控端 B 的 PunchHoleSent/RelayResponse 到达后按解码地址回投给 A。
 */
class CTcpSignaling {
public:
    struct Deps {
        PeerRegistry* peers = nullptr;
        CKeyStore*    keyStore = nullptr;
        std::string   key;           // 服务器公钥串（licence_key 校验）
        std::string   relayServer;   // 对外中继地址（如 domain:21117）
        std::string   localIp;       // 内网口 IP（被控端在内网时给它的中继地址）
        std::string   apiHost = "127.0.0.1"; // HttpProxyRequest 转发的 API 主机
        uint16_t      apiPort = 21114;       // linas-web 客户端 API 端口
        /** 向被控端注册地址发送 UDP 信令帧（打洞下发，帧已编码） */
        std::function<void(const std::string& ip, uint16_t port, const std::string& frame)> sendUdpFrame;
        /** IdPk ed25519 签名（version 非空时打洞响应/中继确认携带） */
        std::function<bool(const std::string& idPkBytes, std::vector<uint8_t>& sigOut,
                           std::string& error)> signIdPk;
    };

    explicit CTcpSignaling(Deps deps) : m_deps(std::move(deps)) {}

    bool Start(linas::CApplication& app, uint16_t signalingPort, uint16_t natPort);
    void Stop();

    /** 被控端通过 UDP 发来的 PunchHoleSent：回投给主控端的 TCP sink。 */
    void HandlePunchHoleSentFromUdp(const hbb_PunchHoleSent& phs, const std::string& srcIp,
                                    uint16_t srcPort);
    /** 同内网时被控端通过 UDP 发来的 LocalAddr。 */
    void HandleLocalAddrFromUdp(const hbb_LocalAddr& la, const std::string& srcIp,
                                uint16_t srcPort);

    /**
     * 向指定被控端下发信令：若该 ID 有禁用 UDP 的 TCP 长连接，优先走 TCP；
     * 否则回落到 UDP 注册地址。供 WS 信令（网页主控端）复用。
     */
    void SendToPeer(const std::string& id, const std::string& ip, uint16_t port,
                    const hbb_RendezvousMessage& msg);

private:
    struct ConnCtx {
        FrameParser parser;
        std::string remoteIp;
        uint32_t    remotePort = 0;
        bool        natListener = false;   // true = 21115（仅 NAT 测试/在线查询）
        std::string punchSinkKey;          // 该连接作为主控端暂存的打洞应答 key（空=无）
        std::string registeredId;          // 该连接作为被控端注册的长连接 ID（空=无）

        // RustDesk secure_tcp 握手（v0：双向同一 secretbox key，nonce=递增计数）
        bool        secure = false;
        bool        handshakeSent = false;
        std::array<uint8_t, 32> ephSk{};   // 本端 X25519 临时私钥（握手完成后清零）
        std::array<uint8_t, 32> secretKey{}; // 协商出的 XSalsa20-Poly1305 key
        uint64_t    sendSeq = 0;
        uint64_t    recvSeq = 0;
    };

    void OnConn(uvNetPlus::CTcpServer& srv, std::string_view addr,
                uvNetPlus::CTcpSocket& conn, bool natListener);
    void OnRecv(uvNetPlus::CTcpSocket& conn, std::string_view data);
    void OnClosed(uvNetPlus::CTcpSocket& conn);
    void HandleFrame(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn, const std::string& payload);
    void SendToConn(uvNetPlus::CTcpSocket* conn, const hbb_RendezvousMessage& msg);
    void SendFailure(uvNetPlus::CTcpSocket& conn, hbb_PunchHoleResponse_Failure failure);
    std::vector<uint8_t> SignedPk(const std::string& clientVersion, const std::string& peerId);

    /** secure_tcp：服务端先发 KeyExchange，客户端回 sealed secretbox key。 */
    void HandleKeyExchange(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn,
                           const hbb_KeyExchange& kx);
    /** 返回 false 表示解密失败（调用方应关闭连接）。 */
    bool DecryptPayload(ConnCtx& ctx, std::string& payload);
    std::string EncryptPayload(ConnCtx& ctx, const std::string& payload);

    /** 扩展：TCP 上的注册与心跳（服务"禁用UDP"的客户端；官方 Rust 版回 NOT_SUPPORT） */
    void HandleRegisterPkTcp(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn,
                             const hbb_RegisterPk& rk);
    void HandleRegisterPeerTcp(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn,
                               const hbb_RegisterPeer& rp);

    void HandlePunchHoleRequest(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn,
                                const hbb_RendezvousMessage& msg);
    void HandleRequestRelay(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn,
                            const hbb_RendezvousMessage& msg);
    void HandlePunchHoleSent(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn,
                             const hbb_PunchHoleSent& phs);
    void HandleLocalAddr(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn, const hbb_LocalAddr& la);
    void HandlePunchHoleSentImpl(const hbb_PunchHoleSent& phs, const std::string& srcIp,
                                 uint16_t srcPort);
    void HandleLocalAddrImpl(const hbb_LocalAddr& la, const std::string& srcIp,
                             uint16_t srcPort);
    void HandleRelayResponse(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn,
                             const hbb_RelayResponse& rr);
    /** 客户端 API 的 TCP 代理：转发到本机 linas-web apiPort。 */
    void HandleHttpProxyRequest(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn,
                                const hbb_HttpProxyRequest& req);
    void SendHttpProxyError(uvNetPlus::CTcpSocket* conn, const std::string& error);
    void SendHttpProxyResponse(uvNetPlus::CTcpSocket* conn,
                               const uvNetPlus::Http::CHttpMsg& res);
    void HandleTestNat(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn);
    void HandleOnlineRequest(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn,
                             const hbb_RendezvousMessage& msg);

    Deps m_deps;
    linas::CApplication* m_app = nullptr;
    std::shared_ptr<uvNetPlus::CTcpServer> m_sigServer;   // 21116
    std::shared_ptr<uvNetPlus::CTcpServer> m_natServer;   // 21115
    std::unordered_map<uvNetPlus::CTcpSocket*, ConnCtx> m_conns;
    std::unordered_map<std::string, uvNetPlus::CTcpSocket*> m_punchSinks;  // "ip:port" → 主控端连接
    std::unordered_map<std::string, uvNetPlus::CTcpSocket*> m_peerConns;   // 被控端 ID → 长连接（禁用 UDP）
    uint64_t m_keepAliveTask = 0;   // 长连接空帧心跳（客户端 60s keepalive，90s 超时）
};

} // namespace linas::rdesk

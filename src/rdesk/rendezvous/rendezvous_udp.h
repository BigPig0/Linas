#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "rendezvous/peer_registry.h"

namespace linas::rdesk {

/**
 * UDP 信令处理器（rustdesk-server rendezvous_server.rs handle_udp 的移植）。
 *
 * 一期支持的 UDP 消息：RegisterPeer（心跳/上线）、RegisterPk（注册+保活）。
 * 按官方语义，以下消息在 UDP 上被有意忽略（防反射放大，仅 TCP/WS 支持）：
 *   PunchHoleRequest / PunchHoleSent / LocalAddr。
 */
class CRendezvousUdp {
public:
    /** 回包回调：(数据, 长度, 目标IP, 目标端口)。 */
    using ReplyFn = std::function<void(const uint8_t*, size_t, const std::string&, uint16_t)>;

    explicit CRendezvousUdp(PeerRegistry& peers) : m_peers(peers) {}

    /** 服务器公钥串（= 客户端配置的 Key；licence_key 校验用）。 */
    void SetKey(const std::string& key) { m_key = key; }

    /** 处理一条 UDP 数据报。reply 为空视为丢弃（仅测试用）。 */
    void HandlePacket(const uint8_t* data, size_t len, const std::string& ip, uint16_t port,
                      const ReplyFn& reply);

private:
    void HandleRegisterPeer(const std::string& id, const std::string& ip, uint16_t port,
                            const ReplyFn& reply);
    void HandleRegisterPk(const std::string& id, const std::vector<uint8_t>& uuid,
                          const std::vector<uint8_t>& pk, const std::string& ip, uint16_t port,
                          const ReplyFn& reply);
    /** 官方 update_addr：返回 request_pk。 */
    bool UpdateAddr(Peer& peer, const std::string& ip, uint16_t port);

    PeerRegistry& m_peers;
    std::string   m_key;
};

} // namespace linas::rdesk

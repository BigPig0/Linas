#include "rendezvous_udp.h"

#include <cstring>
#include <ctime>

#include <pb_decode.h>
#include <pb_encode.h>

#include "log.h"
#include "rendezvous.pb.h"
#include "rendezvous/addr_mangle.h"
#include "rendezvous/encode.h"
#include "rendezvous/ip_util.h"

namespace linas::rdesk {

namespace {

constexpr size_t kMaxPeerIdLen = 253;
constexpr std::time_t kRegPkWindow = 6;      // RegisterPk 频控窗口（秒）
constexpr uint32_t kRegPkWindowMax = 2;      // 窗口内允许次数

void SendReply(const std::function<void(const uint8_t*, size_t, const std::string&, uint16_t)>& reply,
               std::string data, const std::string& ip, uint16_t port) {
    // proto3 默认值消息编码为 0 字节——官方 Rust 版同样发送空 UDP 包，
    // libuv 支持发送 0 长度数据报，客户端据空包判定 result=OK。
    LINAS_DEBUG("[rdesk] 应答 %zu 字节 → %s:%u", data.size(), ip.c_str(), port);
    reply(reinterpret_cast<const uint8_t*>(data.data()), data.size(), ip, port);
}

} // namespace

void CRendezvousUdp::HandlePacket(const uint8_t* data, size_t len, const std::string& ip,
                                  uint16_t port, const ReplyFn& reply) {
    hbb_RendezvousMessage msg = hbb_RendezvousMessage_init_default;
    pb_istream_t in = pb_istream_from_buffer(data, len);
    if (!pb_decode(&in, hbb_RendezvousMessage_fields, &msg)) {
        LINAS_DEBUG("[rdesk] 无法解析的 UDP 数据报（%zu 字节，来自 %s:%u）——忽略", len,
                    ip.c_str(), port);
        return;
    }

    switch (msg.which_payload) {
    case hbb_RendezvousMessage_register_peer_tag:
        HandleRegisterPeer(msg.payload.register_peer.id, ip, port, reply);
        break;
    case hbb_RendezvousMessage_register_pk_tag:
        HandleRegisterPk(
            msg.payload.register_pk.id,
            {msg.payload.register_pk.uuid.bytes,
             msg.payload.register_pk.uuid.bytes + msg.payload.register_pk.uuid.size},
            {msg.payload.register_pk.pk.bytes,
             msg.payload.register_pk.pk.bytes + msg.payload.register_pk.pk.size},
            ip, port, reply);
        break;
    case hbb_RendezvousMessage_punch_hole_sent_tag:
        // 普通 UDP 打洞流程：被控端收到 PunchHole 后经 UDP 回 PunchHoleSent，
        // 需要由 TCP 信令把 PunchHoleResponse 回投给主控端。
        if (m_onPunchHoleSent) m_onPunchHoleSent(msg.payload.punch_hole_sent, ip, port);
        break;
    case hbb_RendezvousMessage_local_addr_tag:
        if (m_onLocalAddr) m_onLocalAddr(msg.payload.local_addr, ip, port);
        break;
    // PunchHoleRequest 在 UDP 上仍忽略（主控端走 TCP/WS，防反射放大）。
    default:
        break;
    }
}

bool CRendezvousUdp::UpdateAddr(Peer& peer, const std::string& ip, uint16_t port) {
    bool ipChange;
    if (peer.addrPort != 0) {
        ipChange = (ip != peer.addrIp);
    } else {
        ipChange = (ip != peer.infoIp);
    }
    ipChange = ipChange && !IsLoopbackIp(ip);

    const bool requestPk = peer.pk.empty() || ipChange;

    std::string oldAddrForLog;
    const bool logIpChange = ipChange && peer.regPkCount <= kRegPkWindowMax;
    if (logIpChange) {
        oldAddrForLog = peer.addrPort == 0
                            ? peer.infoIp
                            : peer.addrIp + ":" + std::to_string(peer.addrPort);
    }

    if (!requestPk) {
        peer.addrIp = ip;
        peer.addrPort = port;
        peer.lastRegTime = std::time(nullptr);
    }

    if (logIpChange) {
        LINAS_INFO("[rdesk] peer IP 变更: %s -> %s:%u", oldAddrForLog.c_str(), ip.c_str(), port);
    }
    return requestPk;
}

void CRendezvousUdp::HandleRegisterPeer(const std::string& id, const std::string& ip,
                                        uint16_t port, const ReplyFn& reply) {
    if (id.empty() || id.size() > kMaxPeerIdLen) return;

    bool requestPk = true;
    if (Peer* old = m_peers.GetInMemory(id)) {
        requestPk = UpdateAddr(*old, ip, port);
        m_peers.TouchOnline(id, *old);
    }
    // 内存缺失 → request_pk=true（官方 update_addr 的 else 分支）；
    // 客户端随后补发 RegisterPk，届时经 get_or 从 DB 加载既有 uuid/pk。

    const std::string data = EncodeRegisterPeerResponse(requestPk);
    LINAS_DEBUG("[rdesk] peer registered: id=%s %s:%u request_pk=%d", id.c_str(), ip.c_str(),
                port, static_cast<int>(requestPk));
    SendReply(reply, data, ip, port);
}

void CRendezvousUdp::HandleRegisterPk(const std::string& id, const std::vector<uint8_t>& uuid,
                                      const std::vector<uint8_t>& pk, const std::string& ip,
                                      uint16_t port, const ReplyFn& reply) {
    if (id.size() < 6 || id.size() > kMaxPeerIdLen) {
        SendReply(reply, EncodeRegisterPkResult(hbb_RegisterPkResponse_Result_UUID_MISMATCH),
                  ip, port);
        return;
    }
    if (!m_peers.CheckIpBlock(ip, id)) {
        SendReply(reply, EncodeRegisterPkResult(hbb_RegisterPkResponse_Result_TOO_FREQUENT),
                  ip, port);
        return;
    }

    Peer& peer = m_peers.GetOrCreate(id);
    // uuid/pk 一致性校验（官方逻辑）
    if (!peer.uuid.empty()) {
        if (peer.uuid == uuid) {
            if (peer.infoIp != ip && peer.pk != pk) {
                LINAS_WARN("[rdesk] Peer %s ip/pk 不匹配: %s vs %s", id.c_str(), ip.c_str(),
                           peer.infoIp.c_str());
                SendReply(reply,
                          EncodeRegisterPkResult(hbb_RegisterPkResponse_Result_UUID_MISMATCH),
                          ip, port);
                return;
            }
        } else {
            LINAS_WARN("[rdesk] Peer %s uuid 不匹配", id.c_str());
            SendReply(reply,
                      EncodeRegisterPkResult(hbb_RegisterPkResponse_Result_UUID_MISMATCH),
                      ip, port);
            return;
        }
    }

    // 心跳落库：客户端在 key 未确认时心跳发的是 register_pk（不是 register_peer），
    // 无论 uuid/pk 是否变化都说明它在线——管理页的 last_seen 依赖这里。
    m_peers.TouchOnline(id, peer);

    // 频控：6s 窗口内 >2 次 → TOO_FREQUENT
    const std::time_t now = std::time(nullptr);
    if (now - peer.regPkTime > kRegPkWindow) {
        peer.regPkCount = 0;
    } else if (peer.regPkCount > kRegPkWindowMax) {
        SendReply(reply, EncodeRegisterPkResult(hbb_RegisterPkResponse_Result_TOO_FREQUENT),
                  ip, port);
        return;
    }
    peer.regPkCount += 1;
    peer.regPkTime = now;

    const bool changed = (peer.uuid != uuid) || (peer.pk != pk) || (peer.infoIp != ip);
    if (changed) {
        if (!m_peers.UpdatePk(id, peer, ip, port, uuid, pk)) {
            SendReply(reply, EncodeRegisterPkResult(hbb_RegisterPkResponse_Result_SERVER_ERROR),
                      ip, port);
            return;
        }
    }
    // 与官方一致：keep_alive 用 0（客户端沿用自身默认值；填小值会让 TCP/WS 连接
    // 因 keep_alive*1.5 超时被客户端主动重连）。OK 应答本身仍有 3 字节，非空。
    SendReply(reply, EncodeRegisterPkResult(hbb_RegisterPkResponse_Result_OK), ip, port);
}

} // namespace linas::rdesk

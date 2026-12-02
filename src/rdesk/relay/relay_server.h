#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>

#include "application.h"
#include "relay/relay_hub.h"

namespace uvNetPlus {
class CTcpServer;
class CTcpSocket;
}

namespace linas::rdesk {

/**
 * TCP 中继服务器（21117 = relayPort；官方 hbbr relay_server.rs 移植）。
 *
 * 协议：连接建立后，双方各自先发一条 LengthCodec 分帧的 RequestRelay
 * protobuf 作为握手（id 空 = 主控端，非空 = 被控端，按 uuid 配对）；
 * 配对后连接转为裸字节管道——会话数据自带端到端分帧，中继不解析、只搬运。
 *
 * 与 WS 中继（21119，网页客户端）共用 CRelayHub，支持异构配对。
 */
class CRelayTcp {
public:
    struct Deps {
        CRelayHub* hub = nullptr;
        std::string key;   // 服务器公钥串（licence_key 校验；空 = 不校验）
    };

    explicit CRelayTcp(Deps deps) : m_deps(std::move(deps)) {}

    bool Start(linas::CApplication& app, uint16_t port);
    void Stop();

private:
    struct ConnCtx {
        std::string buf;                 // 握手前：分帧缓冲；配对后不再使用
        std::string tail;                // 配对后：最近 512 字节滚动缓冲（断开时解码诊断）
        std::string remoteIp;
        uint32_t    remotePort = 0;
        std::string uuid;
        CRelayHub::Side side = CRelayHub::Side::Requester;
        bool        paired = false;
    };

    void OnConn(uvNetPlus::CTcpServer&, std::string_view, uvNetPlus::CTcpSocket& conn);
    void OnRecv(uvNetPlus::CTcpSocket& conn, std::string_view data);
    bool TryHandshake(ConnCtx& ctx, uvNetPlus::CTcpSocket& conn);
    void LogTailFrames(ConnCtx& ctx);
    void Detach(ConnCtx& ctx);

    Deps m_deps;
    linas::CApplication* m_app = nullptr;
    std::shared_ptr<uvNetPlus::CTcpServer> m_server;
    std::unordered_map<uvNetPlus::CTcpSocket*, ConnCtx> m_conns;
};

} // namespace linas::rdesk

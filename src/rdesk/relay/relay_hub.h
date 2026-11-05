#pragma once

#include <ctime>
#include <functional>
#include <string>
#include <unordered_map>

namespace linas::rdesk {

/**
 * 中继会话配对中心（hbbr relay_server.rs 会话登记表移植）。
 *
 * rustdesk 中继协议：主控端 A 与被控端 B 各自连到中继，首条消息 RequestRelay
 * 携带同一 uuid；中继按 uuid 配对后，在两端之间透明搬运字节。
 * 两侧身份由首条消息区分：id 为空 = 主控端（Requester），非空 = 被控端（Peer）。
 *
 * TCP 中继（21117，P3）与 WS 中继（21119，P5）共用本表，支持异构配对：
 *   - 桌面互连：A(TCP 21117) ↔ B(TCP 21117)
 *   - 网页客户端：A(WS 21119) ↔ B(TCP 21117)
 * 各接入方自行完成帧收发，Hub 只负责配对与字节转发路由。
 * 线程约定：全部调用发生在事件循环线程（单线程，无需加锁）。
 */
class CRelayHub {
public:
    enum class Side { Requester = 0, Peer = 1 };

    /** 中继端点抽象（WS 或 TCP 连接的适配器）。 */
    struct Endpoint {
        std::function<void(std::string_view)> send;   // 发送原始字节
        std::function<void()>                 close;  // 关闭该连接
        std::string                           desc;   // 日志标识 "ip:port"
    };

    /**
     * 端点接入。对端已挂起 → 立即配对并返回 true（此后数据经 Route 转发）；
     * 否则挂起等待对端，返回 false。同侧重复接入顶掉旧端点（旧连接被关闭）。
     */
    bool Attach(const std::string& uuid, Side side, Endpoint ep);

    /** 已配对端点的数据到达：转发给对端。未配对时忽略。 */
    void Route(const std::string& uuid, Side side, std::string_view data);

    /** 端点断开：清理挂起项；已配对则关闭对端并移除会话。 */
    void Detach(const std::string& uuid, Side side);

    /** 清理超时挂起端点（30s 未配对即关闭）。每次 Attach 时顺带执行。 */
    void Sweep();

private:
    struct Pending { Endpoint ep; std::time_t ts = 0; };
    struct Session { Endpoint req, peer; };

    std::unordered_map<std::string, Pending> m_pending[2];  // [Requester][Peer]
    std::unordered_map<std::string, Session> m_sessions;
};

} // namespace linas::rdesk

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
        std::string                           id;     // 被控端 ID（Peer 侧填写，管理页展示用）
    };

    struct AttachResult {
        bool accepted = false;   // false = 会话已存在，端点被拒绝并关闭
        bool paired = false;     // true = 本次接入已配对
        Side side = Side::Requester;  // Hub 实际分配给该端点的侧别

        // 兼容旧测试写法：CHECK(hub.Attach(...)) 只关心是否已配对。
        operator bool() const { return paired; }
    };

    /**
     * 端点接入。对端已挂起 → 立即配对；同侧已挂起（例如网页端和某些原生
     * 客户端都发送 id 空的 RequestRelay）→ 自动把新端点放到对侧并配对。
     * 返回 Hub 实际分配的侧别，调用方必须用它更新 ctx.side（Route/Detach）。
     * 活动会话存在时拒绝第三个端点，避免顶掉正在远控的连接。
     */
    AttachResult Attach(const std::string& uuid, Side side, Endpoint ep);

    /** 已配对端点的数据到达：转发给对端。未配对时忽略。 */
    void Route(const std::string& uuid, Side side, std::string_view data);

    /** 端点断开：清理挂起项；已配对则关闭对端并移除会话。 */
    void Detach(const std::string& uuid, Side side);

    /** 清理超时挂起端点（30s 未配对即关闭）。每次 Attach 时顺带执行。 */
    void Sweep();

private:
    struct Pending { Endpoint ep; std::time_t ts = 0; std::string backlog; };
    struct Session {
        Endpoint req, peer;
        std::string peerId;              // 被控端 ID（对端 id 非空者）
        std::time_t started = 0;         // 配对完成时间
    };

    std::unordered_map<std::string, Pending> m_pending[2];  // [Requester][Peer]
    std::unordered_map<std::string, Session> m_sessions;

public:
    /** 活动会话只读快照（供状态同步/管理页展示；仅事件循环线程访问）。 */
    const std::unordered_map<std::string, Session>& Sessions() const { return m_sessions; }
};

} // namespace linas::rdesk

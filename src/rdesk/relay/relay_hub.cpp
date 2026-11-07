#include "relay_hub.h"

#include "log.h"

namespace linas::rdesk {

namespace {
constexpr std::time_t kPendingTimeout = 30;   // 挂起端点超时（秒）
}

CRelayHub::AttachResult CRelayHub::Attach(const std::string& uuid, Side side, Endpoint ep) {
    Sweep();

    if (!m_sessions.empty() && m_sessions.find(uuid) != m_sessions.end()) {
        LINAS_WARN("[rdesk/relay] 会话已存在，拒绝重复接入: %s side=%d（%s）",
                   uuid.c_str(), static_cast<int>(side), ep.desc.c_str());
        if (ep.close) ep.close();
        return {false, false, side};
    }

    auto& mine = m_pending[static_cast<int>(side)];
    auto& other = m_pending[1 - static_cast<int>(side)];

    // 对侧已挂起：正常配对。
    if (auto it = other.find(uuid); it != other.end()) {
        Endpoint otherEp = std::move(it->second.ep);
        other.erase(it);

        Session s;
        if (side == Side::Requester) {
            s.req = std::move(ep);
            s.peer = std::move(otherEp);
        } else {
            s.peer = std::move(ep);
            s.req = std::move(otherEp);
        }
        m_sessions.emplace(uuid, std::move(s));
        LINAS_INFO("[rdesk/relay] 会话配对: %s（%s ↔ %s）", uuid.c_str(),
                   m_sessions[uuid].req.desc.c_str(), m_sessions[uuid].peer.desc.c_str());
        return {true, true, side};
    }

    // 同侧已挂起：网页端和部分原生被控端都会发送 id 空的 RequestRelay，
    // 被同侧分类。把新端点自动放到对侧并配对，避免把先到的一端顶掉。
    if (auto it = mine.find(uuid); it != mine.end()) {
        Endpoint firstEp = std::move(it->second.ep);
        mine.erase(it);

        const Side actual = (side == Side::Requester) ? Side::Peer : Side::Requester;
        Session s;
        if (side == Side::Requester) {
            s.req = std::move(firstEp);
            s.peer = std::move(ep);
        } else {
            s.peer = std::move(firstEp);
            s.req = std::move(ep);
        }
        m_sessions.emplace(uuid, std::move(s));
        LINAS_WARN("[rdesk/relay] 同侧接入自动配对: %s（%s ↔ %s，新端点 side=%d）",
                   uuid.c_str(), m_sessions[uuid].req.desc.c_str(),
                   m_sessions[uuid].peer.desc.c_str(), static_cast<int>(actual));
        return {true, true, actual};
    }

    mine.emplace(uuid, Pending{std::move(ep), std::time(nullptr)});
    LINAS_DEBUG("[rdesk/relay] 端点挂起等待对端: %s side=%d（%s）", uuid.c_str(),
                static_cast<int>(side), mine[uuid].ep.desc.c_str());
    return {true, false, side};
}

void CRelayHub::Route(const std::string& uuid, Side side, std::string_view data) {
    if (auto it = m_sessions.find(uuid); it != m_sessions.end()) {
        const Endpoint& to = (side == Side::Requester) ? it->second.peer : it->second.req;
        if (to.send) to.send(data);
    }
}

void CRelayHub::Detach(const std::string& uuid, Side side) {
    if (auto it = m_sessions.find(uuid); it != m_sessions.end()) {
        Endpoint& other = (side == Side::Requester) ? it->second.peer : it->second.req;
        LINAS_INFO("[rdesk/relay] 会话断开: %s side=%d（关闭对端 %s）", uuid.c_str(),
                   static_cast<int>(side), other.desc.c_str());
        if (other.close) other.close();
        m_sessions.erase(it);
        return;
    }
    auto& mine = m_pending[static_cast<int>(side)];
    if (auto it = mine.find(uuid); it != mine.end()) {
        LINAS_DEBUG("[rdesk/relay] 挂起端点取消: %s side=%d", uuid.c_str(),
                    static_cast<int>(side));
        mine.erase(it);
    }
}

void CRelayHub::Sweep() {
    const std::time_t now = std::time(nullptr);
    for (auto& pend : m_pending) {
        for (auto it = pend.begin(); it != pend.end();) {
            if (now - it->second.ts >= kPendingTimeout) {
                LINAS_DEBUG("[rdesk/relay] 挂起端点超时关闭: %s（%s）", it->first.c_str(),
                            it->second.ep.desc.c_str());
                if (it->second.ep.close) it->second.ep.close();
                it = pend.erase(it);
            } else {
                ++it;
            }
        }
    }
}

} // namespace linas::rdesk

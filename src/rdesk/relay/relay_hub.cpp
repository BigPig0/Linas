#include "relay_hub.h"

#include "log.h"

namespace linas::rdesk {

namespace {
constexpr std::time_t kPendingTimeout = 30;   // 挂起端点超时（秒）
}

bool CRelayHub::Attach(const std::string& uuid, Side side, Endpoint ep) {
    Sweep();
    auto& mine = m_pending[static_cast<int>(side)];

    // 同侧重复接入：顶掉旧端点
    if (auto it = mine.find(uuid); it != mine.end()) {
        LINAS_WARN("[rdesk/relay] 同侧重复接入 %s（%s 顶掉 %s）", uuid.c_str(),
                   ep.desc.c_str(), it->second.ep.desc.c_str());
        if (it->second.ep.close) it->second.ep.close();
        mine.erase(it);
    }

    auto& other = m_pending[1 - static_cast<int>(side)];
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
        return true;
    }

    mine.emplace(uuid, Pending{std::move(ep), std::time(nullptr)});
    LINAS_DEBUG("[rdesk/relay] 端点挂起等待对端: %s side=%d（%s）", uuid.c_str(),
                static_cast<int>(side), mine[uuid].ep.desc.c_str());
    return false;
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

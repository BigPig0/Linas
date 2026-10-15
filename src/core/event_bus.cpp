#include "event_bus.h"

namespace linas {

CEventBus& CEventBus::Instance() {
    static CEventBus bus;
    return bus;
}

void CEventBus::Subscribe(Handler handler) {
    if(handler)
        m_handlers.push_back(std::move(handler));
}

void CEventBus::Publish(const std::string& topic, const std::string& payload) {
    // 拷贝一份，避免回调中修改订阅列表导致迭代器失效
    std::vector<Handler> handlers = m_handlers;
    for(auto& handler : handlers)
        handler(topic, payload);
}

} // namespace linas

#pragma once

#include <functional>
#include <string>
#include <vector>

namespace linas {

/**
 * 进程内事件总线：功能模块发布事件（如媒体扫描进度），
 * 其它模块（如 webapi 的 WebSocket）订阅并转发。
 *
 * 载荷为 JSON 字符串；回调在发布者所在线程（通常为事件循环线程）执行。
 */
class CEventBus {
public:
    using Handler = std::function<void(const std::string& topic, const std::string& payload)>;

    static CEventBus& Instance();

    void Subscribe(Handler handler);
    void Publish(const std::string& topic, const std::string& payload);

private:
    std::vector<Handler> m_handlers;
};

} // namespace linas

#pragma once

#include <cstdint>
#include <functional>
#include <unordered_map>

#include "uv.h"

namespace linas {

/**
 * 基于 libuv timer 的周期任务调度器。
 *
 * 所有任务都在事件循环线程中执行；调度器由 CApplication 持有，
 * 生命周期与事件循环一致。
 */
class CScheduler {
public:
    explicit CScheduler(uv_loop_t* loop);
    ~CScheduler();

    CScheduler(const CScheduler&) = delete;
    CScheduler& operator=(const CScheduler&) = delete;

    /**
     * 注册一个周期任务。
     * @param intervalMs 周期（毫秒），必须大于 0
     * @param task       任务回调
     * @param delayMs    首次执行延迟（毫秒）
     * @return 任务 id，可用于 Cancel
     */
    uint64_t Every(uint64_t intervalMs, std::function<void()> task, uint64_t delayMs = 0);

    /** 取消任务。 */
    void Cancel(uint64_t id);

    /** 取消全部任务。 */
    void Clear();

private:
    struct Task {
        uv_timer_t handle;
        std::function<void()> fn;
    };

    static void OnTimer(uv_timer_t* handle);

    uv_loop_t* m_loop = nullptr;
    std::unordered_map<uint64_t, Task*> m_tasks;
    uint64_t m_nextId = 1;
};

} // namespace linas

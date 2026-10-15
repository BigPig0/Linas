#include "scheduler.h"

namespace linas {

CScheduler::CScheduler(uv_loop_t* loop) : m_loop(loop) {}

CScheduler::~CScheduler() {
    Clear();
}

void CScheduler::OnTimer(uv_timer_t* handle) {
    Task* task = static_cast<Task*>(handle->data);
    if(task && task->fn)
        task->fn();
}

uint64_t CScheduler::Every(uint64_t intervalMs, std::function<void()> task, uint64_t delayMs) {
    Task* t = new Task();
    t->fn = std::move(task);
    uv_timer_init(m_loop, &t->handle);
    t->handle.data = t;

    uint64_t id = m_nextId++;
    m_tasks[id] = t;
    uv_timer_start(&t->handle, OnTimer, delayMs, intervalMs);
    return id;
}

void CScheduler::Cancel(uint64_t id) {
    auto it = m_tasks.find(id);
    if(it == m_tasks.end())
        return;

    Task* t = it->second;
    m_tasks.erase(it);
    uv_timer_stop(&t->handle);
    uv_close(reinterpret_cast<uv_handle_t*>(&t->handle), [](uv_handle_t* handle) {
        delete static_cast<Task*>(handle->data);
    });
}

void CScheduler::Clear() {
    for(auto& [id, task] : m_tasks) {
        uv_timer_stop(&task->handle);
        delete task;
    }
    m_tasks.clear();
}

} // namespace linas

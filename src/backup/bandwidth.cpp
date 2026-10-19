#include "bandwidth.h"

#include <algorithm>
#include <chrono>
#include <thread>

namespace linas {

namespace {
constexpr int64_t kWindowMs = 100;          // 结算窗口
}

int64_t CBandwidthLimiter::NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

void CBandwidthLimiter::Configure(int64_t bytesPerSec) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_limit = bytesPerSec > 0 ? bytesPerSec : 0;
    m_windowStartMs = NowMs();
    m_windowBytes = 0;
}

void CBandwidthLimiter::Account(uint64_t bytes) {
    int64_t sleepMs = 0;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if(m_limit <= 0)
            return;
        const int64_t now = NowMs();
        if(now - m_windowStartMs >= kWindowMs) {
            m_windowStartMs = now;
            m_windowBytes = 0;
        }
        // 当前窗口累计字节转换成的应耗时间
        m_windowBytes += bytes;
        const int64_t allowedMs = static_cast<int64_t>(
            m_windowBytes * 1000 / static_cast<uint64_t>(m_limit));
        const int64_t elapsedMs = now - m_windowStartMs;
        if(allowedMs > elapsedMs) {
            sleepMs = allowedMs - elapsedMs;
            // 跨窗口：把窗口起点前移，保证长时间大文件也按速率推进
            m_windowStartMs = now - (elapsedMs + sleepMs - allowedMs);
        }
    }
    if(sleepMs > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
}

} // namespace linas

#pragma once

#include <cstdint>
#include <functional>
#include <mutex>

namespace linas {

/**
 * 全局带宽限制（跨任务共享，令牌桶按 100ms 窗口结算）。
 *
 * 与每任务的 maxBytesPerSec 叠加使用：任务的单任务限速决定自身速率，
 * 全局限速保证「所有备份任务加起来」不超过配置值。
 * 只应在备份工作线程中调用（Account 会睡眠）。
 */
class CBandwidthLimiter {
public:
    /** 设置速率（字节/秒；0 = 不限） */
    void Configure(int64_t bytesPerSec);

    /**
     * 记账 bytes 字节；超出速率时睡眠到窗口允许为止。
     * cancelled 非空时按 100ms 分片检查，返回 false 表示等待期间被取消。
     */
    bool Account(uint64_t bytes, const std::function<bool()>* cancelled = nullptr);

    int64_t Limit() const { return m_limit; }

private:
    mutable std::mutex m_mutex;
    int64_t  m_limit = 0;
    int64_t  m_windowStartMs = 0;
    uint64_t m_windowBytes = 0;

    static int64_t NowMs();
};

} // namespace linas

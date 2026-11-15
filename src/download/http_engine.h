#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>

namespace uvNetPlus {
class CNet;
namespace Http {
class CHttpClient;
class CHttpRequest;
}
} // namespace uvNetPlus

namespace linas {

/**
 * HTTP(S) 直链下载引擎（doc/download_design.md §3）。
 *
 * 运行在 libuv 事件循环线程（与 API/调度器同一线程），因此内部状态无需加锁：
 *   - 响应体以 bodySink 流式写盘，不整文件驻留内存（4GB 以内由 uvnetplus 的
 *     32 位 Content-Length 限制；超过 4GB 的直链 v1 不支持）；
 *   - `.part` 已存在时发 `Range: bytes=<size>-` 续传，服务器忽略 Range 时
 *     自动截断重下；
 *   - 暂停/取消调用 Stop()（Abort 当前请求，关闭文件保留 .part）。
 */
class CHttpEngine {
public:
    struct Callbacks {
        /** 传输进度（每个数据块后回调；manager 只在内存里更新快照） */
        std::function<void(int64_t id, uint64_t downloaded, uint64_t total)> progress;
        /** 传输结束；error 为空表示已收完整。用户主动停止不会触发。 */
        std::function<void(int64_t id, const std::string& error)> finished;
    };

    CHttpEngine() = default;
    ~CHttpEngine();

    CHttpEngine(const CHttpEngine&) = delete;
    CHttpEngine& operator=(const CHttpEngine&) = delete;

    void SetCallbacks(Callbacks callbacks);

    /** 创建 HTTP 客户端（需在事件循环就绪后调用）。 */
    bool Init(uvNetPlus::CNet& net);

    /** 中止全部传输并释放客户端（模块 Stop 时调用）。 */
    void Shutdown();

    /**
     * 开始/续传一个直链任务。
     * @param partPath  .part 文件路径（存在则续传）
     * @param error     立即失败的原因（连接前就能判定的错误）
     */
    bool Start(int64_t id, const std::string& url, const std::string& partPath,
               uint64_t bytesPerSec, const std::string& userAgent,
               const std::string& referer, std::string& error);

    /** 运行中调整下载限速（0 = 不限）。 */
    void SetLimit(int64_t id, uint64_t bytesPerSec);

    /** 用户暂停/取消：中止请求并保留 .part（不触发 finished）。 */
    void Stop(int64_t id);

    bool Active(int64_t id) const;
    int ActiveCount() const { return static_cast<int>(m_transfers.size()); }

    uint64_t Downloaded(int64_t id) const;
    uint64_t Total(int64_t id) const;

private:
    struct Transfer;
    void Finish(const std::shared_ptr<Transfer>& transfer, const std::string& error);

    std::shared_ptr<uvNetPlus::Http::CHttpClient> m_client;
    Callbacks                                    m_callbacks;
    std::unordered_map<int64_t, std::shared_ptr<Transfer>> m_transfers;
};

} // namespace linas

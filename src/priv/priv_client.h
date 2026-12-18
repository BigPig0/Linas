#pragma once

#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "module.h"
#include "uv.h"

namespace uvNetPlus { class CUnixSocket; }

namespace linas {

class CApplication;

/**
 * 特权助手（linas-privd）的客户端。
 *
 * 模块名 "priv"：`linas-web` 加载它，通过 unix socket 调用需要 root 的存储操作。
 * 助手未启动或未配置时 `Available()` 为 false，调用方据此返回
 * 「权限服务离线」，而不是把裸 EPERM 抛给用户。
 *
 * 配置（linas.conf）：
 *   [Priv] enabled = true                 # 关闭后不尝试连接
 *   [Priv] socket  = /run/linas/priv.sock
 */
class CPrivClient : public IModule {
public:
    using Callback = std::function<void(bool ok, const std::string& error,
                                        const std::string& dataJson)>;

    const char* Name() const override { return "priv"; }

    bool Init(CApplication& app) override;
    void Start() override;
    void Stop() override;

    /** 连接已建立（助手可用）。 */
    bool Available() const { return m_connected; }
    /** 是否配置了助手（enabled=true 且 socket 非空）。 */
    bool Enabled() const { return m_enabled; }
    const std::string& SocketPath() const { return m_socketPath; }

    /** 通用调用：params 为字符串键值对（自动做 JSON 转义）。 */
    bool Call(const std::string& op,
              const std::vector<std::pair<std::string, std::string>>& params,
              Callback cb);
    /** 通用调用：paramsJson 为 JSON 对象体（不含外层花括号，可为空）。 */
    bool CallJson(const std::string& op, const std::string& paramsJson, Callback cb);

    void Mount(const std::string& device, const std::string& target,
               const std::string& fstype, const std::string& options, Callback cb);
    void Umount(const std::string& target, Callback cb);
    void Service(const std::string& service, const std::string& action, Callback cb);
    void Smart(const std::string& device, Callback cb);
    void Sleep(const std::string& device, Callback cb);

    /** 主动重连（助手重启后由下一次调用触发，也可手动调用）。 */
    void Reconnect();

private:
    struct Pending {
        std::string id;
        Callback    cb;
    };

    void EnsureConnect();
    void OnConnected(std::string_view error);
    void FlushQueue();
    void HandleLine(const std::string& line);
    void FailAll(const std::string& error);
    void ScheduleRetry();
    void StopRetry();
    void StartTimeout();
    void StopTimeout();
    std::string NextId();

    static void OnRetryTimer(uv_timer_t* timer);
    static void OnTimeoutTimer(uv_timer_t* timer);

    CApplication*                       m_app = nullptr;
    std::string                         m_socketPath;
    bool                                m_enabled = false;
    bool                                m_connected = false;
    bool                                m_connecting = false;
    bool                                m_stopped = true;

    uint64_t                            m_nextId = 1;
    std::shared_ptr<uvNetPlus::CUnixSocket> m_sock;
    std::list<Pending>                  m_pending;      // 已发送、等待应答
    std::vector<std::string>            m_outbox;       // 未连接时暂存
    std::string                         m_recvBuf;

    uv_timer_t                          m_retryTimer{};
    uv_timer_t                          m_timeoutTimer{};
    bool                                m_retryInit = false;
    bool                                m_timeoutInit = false;
};

} // namespace linas

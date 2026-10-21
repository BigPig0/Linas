#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <map>
#include <string>
#include <vector>
#include <thread>

#include "database.h"

namespace linas {

class CApplication;

/**
 * 通知（备份失败、存储降级等）。
 *
 * 配置（linas.conf）：
 *   [Notify] webhook = http://host:port/path     # JSON POST：{title,body,level,time}
 *   [Notify] smtpHost / smtpPort / smtpUser / smtpPass / mailFrom / mailTo
 *   [Notify] smtpTls = false                     # true = 隐式 TLS（如 465），不支持 STARTTLS
 *
 * 实现要点：
 * - 调用方（任意线程）只入队，不等网络；
 * - 后台线程取出后通过 CNet::Post 投递到事件循环，由 uvnetplus 的 HTTP 客户端 / TCP 客户端
 *   发送（遵守“网络一律走 uvnetplus”的项目约定，不在库外使用裸 socket）；
 * - 发送失败仅记录日志，不影响主流程；队列上限 256，超出丢弃最旧的。
 */
class CNotifier {
public:
    static CNotifier& Instance();

    /** 从 CConfig 读取配置；未配置任何通道时保持禁用 */
    void Configure(CApplication& app);
    bool Enabled() const { return m_enabled; }
    /** 停止后台线程（应用退出时调用） */
    void Shutdown();
    /** 热加载规则参数（静默期/历史保留期；阈值由调用方直接读 CConfig） */
    void ReloadRules();

    /**
     * 异步通知（level: info / warn / error）。
     * 同一标题在静默期（[Notify] silenceSec，默认 3600 秒）内只发一次，
     * 避免同一原因反复刷屏；返回是否真正入队。
     */
    bool Notify(const std::string& title, const std::string& body,
                const std::string& level = "info");

    /** 通知历史（长期存储：便于事后追查告警） */
    struct HistoryEntry {
        int64_t     id = 0;
        int64_t     ts = 0;
        std::string level;
        std::string title;
        std::string body;
        bool        ok = false;
        std::string error;
    };
    /** 通知历史（倒序；limit ≤ 500） */
    std::vector<HistoryEntry> History(int limit, int offset);
    /** 清理超过保留期的历史（[Notify] historyRetentionDays，默认 30 天；0=永久） */
    int  PruneHistory(int days);

private:
    CNotifier() = default;
    ~CNotifier();
    CNotifier(const CNotifier&) = delete;
    CNotifier& operator=(const CNotifier&) = delete;

    struct Job {
        std::string title;
        std::string body;
        std::string level;
        int64_t     ts = 0;
        int64_t     historyId = 0;   // notify_log 行号（0 = 未记录）
    };

    void WorkerLoop();
    void Dispatch(const Job& job);            // 在事件循环线程执行
    void SendWebhook(const Job& job);
    void SendMail(const Job& job);
    /** 打开历史库（notify_log）；失败时降级为不记录 */
    void InitHistoryDb();
    /** 记录一次通知（入队时 ok=0，发送后回填结果） */
    int64_t RecordQueued(const Job& job);
    void RecordResult(int64_t id, bool ok, const std::string& error);

    CApplication*                m_app = nullptr;
    std::atomic<bool>            m_enabled{false};
    std::string                  m_webhook;
    std::string                  m_smtpHost;
    int                          m_smtpPort = 0;
    std::string                  m_smtpUser;
    std::string                  m_smtpPass;
    std::string                  m_mailFrom;
    std::string                  m_mailTo;
    int                          m_silenceSec = 3600;   // 同一标题的静默期（秒）
    CDatabase                    m_db;                  // 通知历史库
    bool                         m_dbReady = false;
    int                          m_historyRetentionDays = 30;
    std::map<std::string, int64_t> m_lastSent;          // 标题 -> 上次发送时间
    bool                         m_smtpTls = false;
    bool                         m_smtpTlsVerify = true;   // SMTP 隐式 TLS 是否校验证书

    std::thread                  m_thread;
    std::mutex                   m_mutex;
    std::condition_variable      m_cv;
    std::deque<Job>              m_queue;
    std::atomic<bool>            m_stop{false};
};

} // namespace linas

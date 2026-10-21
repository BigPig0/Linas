#include "notify.h"

#include <chrono>
#include <ctime>
#include <memory>

#include "application.h"
#include "config.h"
#include "log.h"
#include "sql.h"

#include "i_http.h"
#include "i_tcp.h"
#include "uvnetplus.h"

namespace linas {

namespace {

constexpr size_t kMaxQueue = 256;

std::string JsonEscape(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 8);
    for(char c : in) {
        switch(c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if(static_cast<unsigned char>(c) < 0x20) {
                char buf[8];
                snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(c));
                out += buf;
            } else {
                out.push_back(c);
            }
        }
    }
    return out;
}

/** 极简 JSON 取值（仅用于解析 SMTP 响应？不需要；保留给后续扩展） */

} // namespace

CNotifier& CNotifier::Instance() {
    static CNotifier instance;
    return instance;
}

CNotifier::~CNotifier() {
    Shutdown();
}

void CNotifier::Configure(CApplication& app) {
    m_app = &app;
    m_webhook = CConfig::Get("Notify", "webhook", "");
    m_smtpHost = CConfig::Get("Notify", "smtpHost", "");
    m_smtpPort = CConfig::GetInt("Notify", "smtpPort", 0);
    m_smtpUser = CConfig::Get("Notify", "smtpUser", "");
    m_smtpPass = CConfig::Get("Notify", "smtpPass", "");
    m_mailFrom = CConfig::Get("Notify", "mailFrom", "");
    m_mailTo = CConfig::Get("Notify", "mailTo", "");
    m_smtpTls = CConfig::GetBool("Notify", "smtpTls", false);
    m_silenceSec = CConfig::GetInt("Notify", "silenceSec", 3600);
    InitHistoryDb();
    m_smtpTlsVerify = CConfig::GetBool("Notify", "smtpTlsVerify", true);

    const bool mailReady = !m_smtpHost.empty() && m_smtpPort > 0 && !m_mailFrom.empty()
                           && !m_mailTo.empty();
    m_enabled = !m_webhook.empty() || mailReady;
    if(!m_enabled)
        return;

    if(m_thread.joinable())
        return;                                  // 已启动
    m_stop = false;
    m_thread = std::thread([this]() { WorkerLoop(); });
    LINAS_INFO("通知已启用：webhook=%s smtp=%s", m_webhook.empty() ? "-" : m_webhook.c_str(),
               mailReady ? (m_smtpHost + ":" + std::to_string(m_smtpPort)).c_str() : "-");
}

void CNotifier::ReloadRules() {
    m_silenceSec = CConfig::GetInt("Notify", "silenceSec", 3600);
    m_historyRetentionDays = CConfig::GetInt("Notify", "historyRetentionDays", 30);
}

void CNotifier::Shutdown() {
    if(!m_thread.joinable())
        return;
    m_stop = true;
    m_cv.notify_all();
    m_thread.join();
}

/*====================== 通知历史（长期存储） ======================*/

namespace {

/** SQL 字符串转义（单引号加倍） */
std::string SqlEscape(const std::string& value) {
    std::string out;
    out.reserve(value.size() + 8);
    for(char c : value) {
        if(c == '\'')
            out.push_back('\'');
        out.push_back(c);
    }
    return out;
}

} // namespace

void CNotifier::InitHistoryDb() {
    m_dbReady = false;
    const DbConfig cfg = CApplication::DatabaseConfig();
    if(!m_db.Open(cfg)) {
        LINAS_WARN("通知历史库打开失败：不记录通知历史");
        return;
    }
    if(!m_db.Execute(
           "CREATE TABLE IF NOT EXISTS notify_log ("
           "  id    " + std::string(SqlDialect(m_db.Backend()).AutoIncrementPk()) + ","
           "  ts    BIGINT,"
           "  level VARCHAR(16),"
           "  title VARCHAR(255),"
           "  body  VARCHAR(2048),"
           "  ok    INTEGER,"
           "  error VARCHAR(512)"
           ");")) {
        LINAS_WARN("通知历史表创建失败");
        m_db.Close();
        return;
    }
    m_db.Execute("CREATE INDEX IF NOT EXISTS idx_notify_log_ts ON notify_log(ts);");
    m_dbReady = true;
    m_historyRetentionDays = CConfig::GetInt("Notify", "historyRetentionDays", 30);
}

int64_t CNotifier::RecordQueued(const Job& job) {
    if(!m_dbReady)
        return 0;
    if(!m_db.Execute(
           SqlDialect(m_db.Backend()).ReplacePrefix("notify_log",
                                                    "ts,level,title,body,ok,error")
           + " VALUES(" + std::to_string(job.ts) + ",'" + SqlEscape(job.level) + "','"
           + SqlEscape(job.title) + "','" + SqlEscape(job.body) + "',0,'');"))
        return 0;
    auto r = m_db.Query("SELECT MAX(id) FROM notify_log;");
    if(r == nullptr || !r->Next())
        return 0;
    return r->GetInt64(1);
}

void CNotifier::RecordResult(int64_t id, bool ok, const std::string& error) {
    if(!m_dbReady || id <= 0)
        return;
    m_db.Execute("UPDATE notify_log SET ok=" + std::to_string(ok ? 1 : 0) + ",error='"
                 + SqlEscape(error) + "' WHERE id=" + std::to_string(id) + ";");
}

std::vector<CNotifier::HistoryEntry> CNotifier::History(int limit, int offset) {
    std::vector<HistoryEntry> out;
    // 顺带按保留期清理（每天最多清一次）
    if(m_dbReady && m_historyRetentionDays > 0) {
        static int64_t lastPrune = 0;
        const int64_t now = static_cast<int64_t>(std::time(nullptr));
        if(now - lastPrune > 86400) {
            lastPrune = now;
            PruneHistory(m_historyRetentionDays);
        }
    }
    if(limit <= 0 || limit > 500)
        limit = 100;
    if(offset < 0)
        offset = 0;
    if(!m_dbReady)
        return out;
    auto r = m_db.Query("SELECT id,ts,level,title,body,ok,error FROM notify_log "
                        "ORDER BY id DESC LIMIT " + std::to_string(limit) + " OFFSET "
                        + std::to_string(offset) + ";");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        HistoryEntry e;
        e.id = r->GetInt64(1);
        e.ts = r->GetInt64(2);
        e.level = r->GetString(3);
        e.title = r->GetString(4);
        e.body = r->GetString(5);
        e.ok = r->GetInt(6) != 0;
        e.error = r->GetString(7);
        out.push_back(std::move(e));
    }
    return out;
}

int CNotifier::PruneHistory(int days) {
    if(days <= 0 || !m_dbReady)
        return 0;
    const int64_t cutoff = static_cast<int64_t>(std::time(nullptr))
                         - static_cast<int64_t>(days) * 86400;
    auto r = m_db.Query("SELECT COUNT(*) FROM notify_log WHERE ts<" + std::to_string(cutoff)
                        + ";");
    const int64_t count = (r != nullptr && r->Next()) ? r->GetInt64(1) : 0;
    if(count > 0)
        m_db.Execute("DELETE FROM notify_log WHERE ts<" + std::to_string(cutoff) + ";");
    return static_cast<int>(count);
}

bool CNotifier::Notify(const std::string& title, const std::string& body,
                        const std::string& level) {
    if(!m_enabled)
        return false;
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        // 静默期：同一标题在窗口内不重复告警（避免同一原因反复刷屏）
        auto it = m_lastSent.find(title);
        if(m_silenceSec > 0 && it != m_lastSent.end() && now - it->second < m_silenceSec) {
            LINAS_DEBUG("通知静默中（%s，%lld 秒前已发）", title.c_str(),
                        static_cast<long long>(now - it->second));
            return false;
        }
        m_lastSent[title] = now;
    }
    Job job;
    job.title = title;
    job.body = body;
    job.level = level;
    job.ts = static_cast<int64_t>(std::time(nullptr));
    job.historyId = RecordQueued(job);       // 通知历史（长期存储）
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if(m_queue.size() >= kMaxQueue)
            m_queue.pop_front();
        m_queue.push_back(std::move(job));
    }
    m_cv.notify_one();
    return true;
}

void CNotifier::WorkerLoop() {
    while(!m_stop) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_cv.wait_for(lock, std::chrono::milliseconds(500),
                          [this] { return m_stop.load() || !m_queue.empty(); });
            if(m_stop)
                break;
            if(m_queue.empty())
                continue;
            job = m_queue.front();
            m_queue.pop_front();
        }
        if(m_app == nullptr || m_app->Net() == nullptr)
            continue;
        // 投递到事件循环：uvnetplus 的客户端 API 需在 loop 线程调用
        auto* net = m_app->Net();
        net->Post([this, job]() { Dispatch(job); });
    }
}

void CNotifier::Dispatch(const Job& job) {
    if(!m_webhook.empty())
        SendWebhook(job);
    if(!m_smtpHost.empty() && m_smtpPort > 0 && !m_mailFrom.empty() && !m_mailTo.empty())
        SendMail(job);
}

void CNotifier::SendWebhook(const Job& job) {
    const std::string body = "{\"title\":\"" + JsonEscape(job.title) + "\",\"body\":\""
                             + JsonEscape(job.body) + "\",\"level\":\"" + JsonEscape(job.level)
                             + "\",\"time\":" + std::to_string(job.ts) + "}";
    // 解析 http://host[:port]/path
    std::string url = m_webhook;
    const std::string scheme = "http://";
    if(url.rfind(scheme, 0) != 0) {
        LINAS_WARN("通知：仅支持 http:// webhook（当前 %s）", url.c_str());
        return;
    }
    url = url.substr(scheme.size());
    const size_t slash = url.find('/');
    std::string hostPort = slash == std::string::npos ? url : url.substr(0, slash);
    std::string path = slash == std::string::npos ? "/" : url.substr(slash);
    std::string host = hostPort;
    int port = 80;
    const size_t colon = hostPort.rfind(':');
    if(colon != std::string::npos) {
        host = hostPort.substr(0, colon);
        port = std::atoi(hostPort.c_str() + colon + 1);
    }

    auto client = m_app->Net()->CreateHttpClient(2, 1, 10, 1);
    if(!client) {
        LINAS_WARN("通知：创建 HTTP 客户端失败");
        return;
    }
    const std::string title = job.title;
    const int64_t historyId = job.historyId;
    client->Request(host, static_cast<uint32_t>(port), {},
                    [client, body, path, title, historyId](uvNetPlus::Http::CHttpRequest& req,
                                                const std::any&, std::string_view err) {
        if(!err.empty()) {
            LINAS_WARN("通知(webhook) 连接失败: %.*s", static_cast<int>(err.size()),
                       err.data());
            return;
        }
        req.method = uvNetPlus::Http::METHOD::POST;
        req.path = path;
        req.SetHeader("Content-Type", "application/json");
        req.OnResponse = [title, historyId](uvNetPlus::Http::CHttpRequest&,
                                           uvNetPlus::Http::CHttpMsg& res) {
            if(res.statusCode >= 200 && res.statusCode < 300) {
                LINAS_INFO("通知(webhook) 已发送: %s", title.c_str());
                CNotifier::Instance().RecordResult(historyId, true, "");
            } else {
                LINAS_WARN("通知(webhook) 返回 %d: %s", res.statusCode, title.c_str());
                CNotifier::Instance().RecordResult(historyId, false,
                                                   "HTTP " + std::to_string(res.statusCode));
            }
        };
        req.OnError = [title, historyId](uvNetPlus::Http::CHttpRequest&,
                                         uvNetPlus::ErrorCode, std::string_view err) {
            LINAS_WARN("通知(webhook) 发送失败 %s: %.*s", title.c_str(),
                       static_cast<int>(err.size()), err.data());
            CNotifier::Instance().RecordResult(historyId, false, std::string(err));
        };
        req.End(body);
    });
}

/*====================== SMTP（最小客户端）======================*/

namespace {

/** SMTP 发送状态机（在事件循环线程内驱动，使用 uvnetplus 的 TCP 客户端） */
class SmtpSession : public std::enable_shared_from_this<SmtpSession> {
public:
    SmtpSession(uvNetPlus::CNet* net, std::string host, int port, bool tls, bool tlsVerify,
                std::string user, std::string pass, std::string from, std::string to,
                std::string data)
        : m_net(net), m_host(std::move(host)), m_port(port), m_tls(tls),
          m_tlsVerify(tlsVerify), m_user(std::move(user)), m_pass(std::move(pass)),
          m_from(std::move(from)), m_to(std::move(to)), m_data(std::move(data)) {}

    void Start() {
        auto self = shared_from_this();
        m_socket = m_net->CreateTcpSocket();
        if(!m_socket)
            return;
        m_socket->OnConnect = [self](uvNetPlus::CTcpSocket&, std::string_view err) {
            if(!err.empty()) {
                LINAS_WARN("通知(SMTP) 连接失败: %.*s", static_cast<int>(err.size()),
                           err.data());
                self->Close();
                return;
            }
            self->m_connected = true;
        };
        m_socket->OnRecv = [self](uvNetPlus::CTcpSocket&, std::string_view data) {
            self->m_buffer.append(data.data(), data.size());
            self->Pump();
        };
        m_socket->OnClose = [self](uvNetPlus::CTcpSocket&) { self->m_closed = true; };
        m_socket->OnError = [self](uvNetPlus::CTcpSocket&, uvNetPlus::ErrorCode,
                                   std::string_view err) {
            LINAS_WARN("通知(SMTP) 错误: %.*s", static_cast<int>(err.size()), err.data());
            self->Close();
        };
        if(m_tls) {
            // 隐式 TLS：默认校验证书（此前关闭校验 → 中间人可截获 SMTP 会话与口令）
            // 自签证书场景可用 [Notify] smtpTlsVerify=false 关闭
            m_socket->UseTls(m_host, m_tlsVerify);
        }
        m_socket->Connect(m_host, static_cast<uint32_t>(m_port));
    }

private:
    enum class State { Greeting, Ehlo, Auth, MailFrom, RcptTo, Data, Body, Quit, Done };

    void Send(const std::string& line) {
        if(m_socket)
            m_socket->Send(line.data(), static_cast<uint32_t>(line.size()));
    }

    /** 取一行响应（含多行 250- 形式：等到 "250 " 结束） */
    bool TakeResponse(int& code, std::string& text) {
        for(;;) {
            const size_t pos = m_buffer.find("\r\n");
            if(pos == std::string::npos)
                return false;
            const std::string line = m_buffer.substr(0, pos);
            m_buffer.erase(0, pos + 2);
            if(line.size() < 3)
                continue;
            code = std::atoi(line.substr(0, 3).c_str());
            text = line;
            if(line.size() > 3 && line[3] == '-')
                continue;                        // 多行响应：继续读
            return true;
        }
    }

    void Pump() {
        if(m_state == State::Done)
            return;
        int code = 0;
        std::string text;
        while(TakeResponse(code, text)) {
            switch(m_state) {
            case State::Greeting:
                if(code != 220) {
                    Fail("问候失败", code);
                    return;
                }
                Send("EHLO linas\r\n");
                m_state = State::Ehlo;
                break;
            case State::Ehlo:
                if(code != 250) {
                    Fail("EHLO 失败", code);
                    return;
                }
                if(!m_user.empty())
                    Send("AUTH LOGIN\r\n");
                else
                    Send("MAIL FROM:<" + m_from + ">\r\n");
                m_state = m_user.empty() ? State::MailFrom : State::Auth;
                break;
            case State::Auth:
                if(!m_authUserSent) {
                    if(code != 334) {
                        Fail("AUTH LOGIN 失败", code);
                        return;
                    }
                    Send(Base64(m_user) + "\r\n");
                    m_authUserSent = true;
                } else if(!m_authPassSent) {
                    if(code != 334) {
                        Fail("AUTH 用户名被拒", code);
                        return;
                    }
                    Send(Base64(m_pass) + "\r\n");
                    m_authPassSent = true;
                } else {
                    if(code != 235) {
                        Fail("AUTH 口令被拒", code);
                        return;
                    }
                    Send("MAIL FROM:<" + m_from + ">\r\n");
                    m_state = State::MailFrom;
                }
                break;
            case State::MailFrom:
                if(code != 250) {
                    Fail("MAIL FROM 失败", code);
                    return;
                }
                Send("RCPT TO:<" + m_to + ">\r\n");
                m_state = State::RcptTo;
                break;
            case State::RcptTo:
                if(code != 250 && code != 251) {
                    Fail("RCPT TO 失败", code);
                    return;
                }
                Send("DATA\r\n");
                m_state = State::Data;
                break;
            case State::Data:
                if(code != 354) {
                    Fail("DATA 被拒", code);
                    return;
                }
                Send(m_data + "\r\n.\r\n");
                m_state = State::Body;
                break;
            case State::Body:
                if(code != 250) {
                    Fail("正文被拒", code);
                    return;
                }
                LINAS_INFO("通知(SMTP) 已发送: %s", m_subject.c_str());
                Send("QUIT\r\n");
                m_state = State::Quit;
                break;
            case State::Quit:
                m_state = State::Done;
                Close();
                return;
            default:
                return;
            }
        }
    }

    void Fail(const char* what, int code) {
        LINAS_WARN("通知(SMTP) %s（响应 %d）", what, code);
        Close();
    }

    void Close() {
        m_state = State::Done;
        if(m_socket) {
            m_socket->OnRecv = nullptr;
            m_socket->OnClose = nullptr;
            m_socket->Close();
            m_socket.reset();
        }
    }

    static std::string Base64(const std::string& in) {
        static const char* kTable =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        size_t i = 0;
        while(i + 2 < in.size()) {
            const uint32_t n = (static_cast<uint8_t>(in[i]) << 16)
                               | (static_cast<uint8_t>(in[i + 1]) << 8)
                               | static_cast<uint8_t>(in[i + 2]);
            out.push_back(kTable[(n >> 18) & 0x3F]);
            out.push_back(kTable[(n >> 12) & 0x3F]);
            out.push_back(kTable[(n >> 6) & 0x3F]);
            out.push_back(kTable[n & 0x3F]);
            i += 3;
        }
        if(i < in.size()) {
            uint32_t n = static_cast<uint8_t>(in[i]) << 16;
            if(i + 1 < in.size())
                n |= static_cast<uint8_t>(in[i + 1]) << 8;
            out.push_back(kTable[(n >> 18) & 0x3F]);
            out.push_back(kTable[(n >> 12) & 0x3F]);
            out.push_back(i + 1 < in.size() ? kTable[(n >> 6) & 0x3F] : '=');
            out.push_back('=');
        }
        return out;
    }

public:
    /** 邮件正文（含头）；由 SendMail 构造后设置主题 */
    std::string m_subject;

private:
    uvNetPlus::CNet*                 m_net = nullptr;
    std::shared_ptr<uvNetPlus::CTcpSocket> m_socket;
    std::string                      m_host;
    int                              m_port = 0;
    bool                             m_tls = false;
    bool                             m_tlsVerify = true;
    std::string                      m_user, m_pass, m_from, m_to, m_data;
    std::string                      m_buffer;
    State                            m_state = State::Greeting;
    bool                             m_connected = false;
    bool                             m_closed = false;
    bool                             m_authUserSent = false;
    bool                             m_authPassSent = false;
};

} // namespace

void CNotifier::SendMail(const Job& job) {
    // 构造 RFC822 报文（纯文本 UTF-8 主题与正文）
    const std::string subject = job.title;
    std::string data = "From: " + m_mailFrom + "\r\n";
    data += "To: " + m_mailTo + "\r\n";
    data += "Subject: " + subject + "\r\n";
    {
        char dateBuf[64] = {0};
        const std::time_t now = std::time(nullptr);
        std::tm tm{};
        gmtime_r(&now, &tm);
        std::strftime(dateBuf, sizeof(dateBuf), "%a, %d %b %Y %H:%M:%S +0000", &tm);
        data += "Date: " + std::string(dateBuf) + "\r\n";
    }
    data += "MIME-Version: 1.0\r\n";
    data += "Content-Type: text/plain; charset=UTF-8\r\n\r\n";
    data += job.body + "\r\n";

    auto session = std::make_shared<SmtpSession>(m_app->Net(), m_smtpHost, m_smtpPort,
                                                 m_smtpTls, m_smtpTlsVerify, m_smtpUser,
                                                 m_smtpPass, m_mailFrom, m_mailTo, data);
    session->m_subject = subject;
    session->Start();
}

} // namespace linas

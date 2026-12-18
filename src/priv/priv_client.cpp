#include "priv_client.h"

#include <algorithm>

#include "application.h"
#include "config.h"
#include "log.h"
#include "module_registry.h"
#include "priv_path.h"

#include "cJSON.h"
#include "uvnetplus.h"

namespace linas {

namespace {

constexpr uint32_t kRetryIntervalMs = 5000;
constexpr uint32_t kRequestTimeoutMs = 30000;
constexpr size_t   kMaxOutbox = 64;
constexpr size_t   kMaxLine = 64 * 1024;

/** 把 cJSON 值序列化为紧凑字符串（用于应答 data 透传）。 */
std::string PrintJson(cJSON* value) {
    if(value == nullptr)
        return "{}";
    char* text = cJSON_PrintUnformatted(value);
    std::string out = text != nullptr ? text : "{}";
    if(text != nullptr)
        cJSON_free(text);
    return out;
}

} // namespace

bool CPrivClient::Init(CApplication& app) {
    m_app = &app;
    m_socketPath = NormalizePrivSocketPath(CConfig::Get("Priv", "socket", "/run/linas/priv.sock"));
    m_enabled = CConfig::GetBool("Priv", "enabled", true) && !m_socketPath.empty();

    uv_timer_init(m_app->Loop(), &m_retryTimer);
    m_retryTimer.data = this;
    m_retryInit = true;
    uv_timer_init(m_app->Loop(), &m_timeoutTimer);
    m_timeoutTimer.data = this;
    m_timeoutInit = true;

    if(!m_enabled) {
        LINAS_INFO("特权助手未启用（[Priv] enabled=false 或 socket 为空）");
        return true;
    }
    LINAS_INFO("特权助手: socket=%s", m_socketPath.c_str());
    return true;
}

void CPrivClient::Start() {
    m_stopped = false;
    if(m_enabled)
        EnsureConnect();
}

void CPrivClient::Stop() {
    m_stopped = true;
    StopRetry();
    StopTimeout();
    if(m_sock) {
        // 先摘掉回调，避免关闭事件在模块销毁后才执行时访问 this
        m_sock->OnConnect = nullptr;
        m_sock->OnRecv = nullptr;
        m_sock->OnClose = nullptr;
        m_sock->OnError = nullptr;
        m_sock->Close();
        m_sock.reset();
    }
    m_connected = false;
    m_connecting = false;
    FailAll("服务停止");
}

void CPrivClient::Reconnect() {
    if(!m_enabled)
        return;
    if(m_sock) {
        m_sock->Close();
        m_sock.reset();
    }
    m_connected = false;
    m_connecting = false;
    EnsureConnect();
}

std::string CPrivClient::NextId() {
    return std::to_string(m_nextId++);
}

void CPrivClient::EnsureConnect() {
    if(m_stopped || !m_enabled || m_connected || m_connecting || m_app == nullptr)
        return;
    m_connecting = true;

    if(!m_sock) {
        m_sock = m_app->Net()->CreateUnixSocket();
        if(!m_sock) {
            m_connecting = false;
            FailAll("权限服务离线（创建连接失败）");
            ScheduleRetry();
            return;
        }
        m_sock->OnConnect = [this](uvNetPlus::CUnixSocket&, std::string_view error) {
            OnConnected(error);
        };
        m_sock->OnRecv = [this](uvNetPlus::CUnixSocket&, std::string_view data) {
            m_recvBuf.append(data.data(), data.size());
            size_t pos = 0;
            while(true) {
                const size_t nl = m_recvBuf.find('\n', pos);
                if(nl == std::string::npos)
                    break;
                std::string line = m_recvBuf.substr(pos, nl - pos);
                pos = nl + 1;
                if(!line.empty())
                    HandleLine(line);
            }
            if(pos > 0)
                m_recvBuf.erase(0, pos);
            if(m_recvBuf.size() > kMaxLine)
                m_recvBuf.clear();          // 异常超长：丢弃，避免内存膨胀
        };
        m_sock->OnClose = [this](uvNetPlus::CUnixSocket&) {
            m_connected = false;
            m_connecting = false;
            ScheduleRetry();
        };
        m_sock->OnError = [this](uvNetPlus::CUnixSocket&, uvNetPlus::ErrorCode,
                                 std::string_view error) {
            LINAS_WARN("特权助手连接错误: %s", std::string(error).c_str());
        };
    }

    if(!m_sock->Connect(m_socketPath)) {
        m_connecting = false;
        FailAll("权限服务离线（无法连接 " + m_socketPath + "）");
        ScheduleRetry();
    }
}

void CPrivClient::OnConnected(std::string_view error) {
    m_connecting = false;
    if(!error.empty()) {
        m_connected = false;
        FailAll("权限服务离线（" + std::string(error) + "）");
        ScheduleRetry();
        return;
    }
    m_connected = true;
    StopRetry();
    LINAS_INFO("特权助手已连接: %s", m_socketPath.c_str());
    FlushQueue();
}

void CPrivClient::FlushQueue() {
    if(!m_connected || !m_sock)
        return;
    for(auto& line : m_outbox)
        m_sock->Send(line + "\n");
    m_outbox.clear();
    if(!m_pending.empty())
        StartTimeout();
}

bool CPrivClient::CallJson(const std::string& op, const std::string& paramsJson,
                           Callback cb) {
    if(!m_enabled) {
        if(cb)
            cb(false, "权限服务离线（未启用）", "{}");
        return false;
    }

    const std::string id = NextId();
    std::string line = "{\"id\":\"" + id + "\",\"op\":";
    cJSON* opJson = cJSON_CreateString(op.c_str());
    line += PrintJson(opJson);
    cJSON_Delete(opJson);
    if(!paramsJson.empty()) {
        line += ",";
        line += paramsJson;
    }
    line += "}";

    m_pending.push_back({id, std::move(cb)});
    if(m_connected && m_sock) {
        m_sock->Send(line + "\n");
        StartTimeout();
    } else {
        if(m_outbox.size() >= kMaxOutbox) {
            // 队列满：把本次请求直接判失败，避免无限堆积
            auto pending = m_pending.back();
            m_pending.pop_back();
            if(pending.cb)
                pending.cb(false, "权限服务离线（请求队列已满）", "{}");
            return false;
        }
        m_outbox.push_back(std::move(line));
        EnsureConnect();
    }
    return true;
}

bool CPrivClient::Call(const std::string& op,
                       const std::vector<std::pair<std::string, std::string>>& params,
                       Callback cb) {
    cJSON* root = cJSON_CreateObject();
    if(root == nullptr) {
        if(cb)
            cb(false, "内存不足", "{}");
        return false;
    }
    for(const auto& kv : params)
        cJSON_AddStringToObject(root, kv.first.c_str(), kv.second.c_str());
    std::string body = PrintJson(root);
    cJSON_Delete(root);
    if(body.size() >= 2 && body.front() == '{' && body.back() == '}')
        body = body.substr(1, body.size() - 2);
    return CallJson(op, body, std::move(cb));
}

void CPrivClient::Mount(const std::string& device, const std::string& target,
                        const std::string& fstype, const std::string& options,
                        Callback cb) {
    Call("mount", {{"device", device}, {"target", target},
                   {"fstype", fstype}, {"options", options}}, std::move(cb));
}

void CPrivClient::Umount(const std::string& target, Callback cb) {
    Call("umount", {{"target", target}}, std::move(cb));
}

void CPrivClient::Service(const std::string& service, const std::string& action,
                          Callback cb) {
    Call("service", {{"service", service}, {"action", action}}, std::move(cb));
}

void CPrivClient::Smart(const std::string& device, Callback cb) {
    Call("smart", {{"device", device}}, std::move(cb));
}

void CPrivClient::Sleep(const std::string& device, Callback cb) {
    Call("sleep", {{"device", device}}, std::move(cb));
}

void CPrivClient::HandleLine(const std::string& line) {
    cJSON* root = cJSON_Parse(line.c_str());
    if(root == nullptr)
        return;

    cJSON* idJson = cJSON_GetObjectItemCaseSensitive(root, "id");
    std::string id;
    if(cJSON_IsString(idJson))
        id = idJson->valuestring;
    else if(cJSON_IsNumber(idJson))
        id = std::to_string(static_cast<long long>(idJson->valuedouble));

    auto it = std::find_if(m_pending.begin(), m_pending.end(),
                           [&id](const Pending& p) { return p.id == id; });
    if(it == m_pending.end()) {
        cJSON_Delete(root);
        return;
    }
    Callback cb = std::move(it->cb);
    m_pending.erase(it);

    const bool ok = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "ok"));
    std::string error;
    cJSON* errJson = cJSON_GetObjectItemCaseSensitive(root, "error");
    if(cJSON_IsString(errJson))
        error = errJson->valuestring;
    std::string data = PrintJson(cJSON_GetObjectItemCaseSensitive(root, "data"));
    cJSON_Delete(root);

    if(m_pending.empty())
        StopTimeout();
    if(cb)
        cb(ok, error, data);
}

void CPrivClient::FailAll(const std::string& error) {
    StopTimeout();
    auto pending = std::move(m_pending);
    m_pending.clear();
    m_outbox.clear();
    for(auto& p : pending) {
        if(p.cb)
            p.cb(false, error, "{}");
    }
}

void CPrivClient::ScheduleRetry() {
    if(m_stopped || !m_enabled || !m_retryInit)
        return;
    uv_timer_start(&m_retryTimer, OnRetryTimer, kRetryIntervalMs, 0);
}

void CPrivClient::StopRetry() {
    if(m_retryInit)
        uv_timer_stop(&m_retryTimer);
}

void CPrivClient::StartTimeout() {
    if(m_timeoutInit)
        uv_timer_start(&m_timeoutTimer, OnTimeoutTimer, kRequestTimeoutMs, 0);
}

void CPrivClient::StopTimeout() {
    if(m_timeoutInit)
        uv_timer_stop(&m_timeoutTimer);
}

void CPrivClient::OnRetryTimer(uv_timer_t* timer) {
    auto* self = static_cast<CPrivClient*>(timer->data);
    if(self != nullptr)
        self->EnsureConnect();
}

void CPrivClient::OnTimeoutTimer(uv_timer_t* timer) {
    auto* self = static_cast<CPrivClient*>(timer->data);
    if(self == nullptr)
        return;
    self->FailAll("权限服务离线（请求超时）");
    if(self->m_sock) {
        self->m_sock->Close();
        self->m_sock.reset();
    }
    self->m_connected = false;
    self->ScheduleRetry();
}

LINAS_REGISTER_MODULE("priv", CPrivClient);

} // namespace linas

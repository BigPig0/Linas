#include "api_server.h"
#include "module_registry.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <algorithm>
#include <chrono>

#include "application.h"
#include "auth_manager.h"
#include "config.h"
#include "config_writer.h"
#include "schema.h"
#include "share_access.h"
#include "trash.h"
#include "share_config.h"
#include "cJSON.h"
#include "event_bus.h"
#include "sha1.h"
#include "log.h"
#include "notify.h"
#include "random.h"
#include "media_library.h"
#include "transcoder.h"
#include "video_library.h"
#include "remux.h"
#include "storage_manager.h"

namespace linas {

namespace fs = std::filesystem;

namespace {

/** 规范化路径（弱规范：存在则解析符号链接，不存在则按 cwd 归一化） */
std::string CanonicalPath(const std::string& path) {
    if(path.empty())
        return path;
    std::error_code ec;
    const fs::path canonical = fs::weakly_canonical(fs::path(path), ec);
    return ec ? fs::absolute(fs::path(path)).lexically_normal().string() : canonical.string();
}


/** 来源地址：优先 X-Forwarded-For（反代场景），否则用对端地址（uvnetplus 透出） */
/**
 * 取来源地址。
 * 默认**不信任** X-Forwarded-For：若直接采信，任何人都能伪造该头绕过按来源的
 * 登录限速。只有在明确配置 `[Auth] trustForwardedFor=true`（确有反代）时才采信，
 * 且只取最左侧的一个地址并校验其格式。
 */
std::string ClientIpOf(const uvNetPlus::Http::CHttpMsg& msg) {
    if(!CConfig::GetBool("Auth", "trustForwardedFor", false))
        return msg.remoteAddr;
    for(const auto& kv : msg.headers) {
        std::string key = kv.first;
        for(char& c : key)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if(key != "x-forwarded-for")
            continue;
        std::string value = kv.second;
        const size_t comma = value.find(',');
        if(comma != std::string::npos)
            value = value.substr(0, comma);
        // 只接受纯 IP 字面量（否则视为伪造）
        bool ok = !value.empty();
        for(char c : value) {
            if(!std::isdigit(static_cast<unsigned char>(c)) && c != '.' && c != ':')
                ok = false;
        }
        if(ok)
            return value;
        break;
    }
    return msg.remoteAddr;
}


int QueryInt(const std::string& query, const std::string& key, int defaultValue) {
    std::string token = key + "=";
    size_t pos = query.find(token);
    if(pos == std::string::npos)
        return defaultValue;
    pos += token.size();
    size_t end = query.find('&', pos);
    return std::atoi(query.substr(pos, end == std::string::npos ? end : end - pos).c_str());
}

std::string QueryValue(const std::string& query, const std::string& key) {
    std::string token = key + "=";
    size_t pos = query.find(token);
    if(pos == std::string::npos)
        return "";
    pos += token.size();
    size_t end = query.find('&', pos);
    return query.substr(pos, end == std::string::npos ? end : end - pos);
}

/** 大小写不敏感地取请求头。 */
std::string GetHeader(const uvNetPlus::Http::CHttpMsg& msg, const std::string& name) {
    std::string lower;
    for(char c : name)
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    for(const auto& kv : msg.headers) {
        std::string key = kv.first;
        for(char& c : key)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if(key == lower)
            return kv.second;
    }
    return "";
}

/** 从 Authorization/X-Auth-Token/查询串中提取令牌。 */
std::string ExtractToken(const uvNetPlus::Http::CHttpMsg& msg, const std::string& query) {
    std::string auth = GetHeader(msg, "Authorization");
    const std::string prefix = "Bearer ";
    if(auth.rfind(prefix, 0) == 0)
        return auth.substr(prefix.size());
    if(!auth.empty())
        return auth;

    std::string headerToken = GetHeader(msg, "X-Auth-Token");
    if(!headerToken.empty())
        return headerToken;

    return QueryValue(query, "token");
}

void SendJson(uvNetPlus::Http::CHttpResponse& response, cJSON* root, int status = 200,
              const std::string& extraHeaders = "") {
    char* text = cJSON_PrintUnformatted(root);
    std::string body = text != nullptr ? text : "";
    if(text != nullptr)
        cJSON_free(text);

    std::string head = "Content-Type: application/json\r\nContent-Length: "
        + std::to_string(body.size()) + "\r\n" + extraHeaders;
    response.statusCode = status;              // 供请求计数/日志观测（WriteHead 不改该字段）
    response.WriteHead(status, "", head);
    response.End(body);
}

void SendError(uvNetPlus::Http::CHttpResponse& response, int status, const char* message) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "error", message);
    SendJson(response, root, status);
    cJSON_Delete(root);
}

void SendOk(uvNetPlus::Http::CHttpResponse& response, int status, const char* result) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "result", result);
    SendJson(response, root, status);
    cJSON_Delete(root);
}

void SendBinary(uvNetPlus::Http::CHttpResponse& response, int status,
                const std::string& contentType, const std::string& body,
                const std::string& extraHeaders = "") {
    std::string head = "Content-Type: " + contentType + "\r\n"
        + "Content-Length: " + std::to_string(body.size()) + "\r\n" + extraHeaders;
    response.statusCode = status;
    response.WriteHead(status, "", head);
    response.End(body);
}

std::string UrlDecode(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for(size_t i = 0; i < in.size(); ++i) {
        if(in[i] == '%' && i + 2 < in.size()) {
            auto hex = [](char c) -> int {
                if(c >= '0' && c <= '9') return c - '0';
                if(c >= 'a' && c <= 'f') return c - 'a' + 10;
                if(c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            int hi = hex(in[i + 1]);
            int lo = hex(in[i + 2]);
            if(hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(in[i]);
    }
    return out;
}

bool JsonBool(const std::string& content, const char* key) {
    cJSON* root = cJSON_Parse(content.c_str());
    if(root == nullptr)
        return false;
    cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
    const bool value = cJSON_IsTrue(item) || (cJSON_IsNumber(item) && item->valuedouble != 0);
    cJSON_Delete(root);
    return value;
}

uint64_t JsonUint(const std::string& content, const char* key) {
    cJSON* body = cJSON_Parse(content.c_str());
    if(body == nullptr)
        return 0;
    cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
    uint64_t value = 0;
    if(cJSON_IsNumber(item))
        value = static_cast<uint64_t>(item->valuedouble);
    else if(cJSON_IsString(item))
        value = strtoull(item->valuestring, nullptr, 10);
    cJSON_Delete(body);
    return value;
}

std::string JsonString(const std::string& content, const char* key) {
    cJSON* body = cJSON_Parse(content.c_str());
    if(body == nullptr)
        return "";
    cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
    std::string value = cJSON_IsString(item) ? item->valuestring : "";
    cJSON_Delete(body);
    return value;
}

std::string MimeType(const std::string& path) {
    size_t dot = path.find_last_of('.');
    std::string ext = dot == std::string::npos ? "" : path.substr(dot + 1);
    for(char& c : ext)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if(ext == "html" || ext == "htm") return "text/html; charset=utf-8";
    if(ext == "js") return "application/javascript; charset=utf-8";
    if(ext == "css") return "text/css; charset=utf-8";
    if(ext == "json") return "application/json";
    if(ext == "png") return "image/png";
    if(ext == "jpg" || ext == "jpeg") return "image/jpeg";
    if(ext == "gif") return "image/gif";
    if(ext == "svg") return "image/svg+xml";
    if(ext == "ico") return "image/x-icon";
    return "application/octet-stream";
}

bool ReadFile(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if(!in)
        return false;
    std::ostringstream buffer;
    buffer << in.rdbuf();
    out = buffer.str();
    return true;
}

/** 判断 path 是否位于 dir 目录之内（防止目录穿越）。 */
bool IsUnderDir(const std::string& dir, const std::string& path) {
    std::error_code ec;
    fs::path base = fs::weakly_canonical(fs::path(dir), ec);
    fs::path target = fs::weakly_canonical(fs::path(path), ec);
    if(ec)
        return false;

    auto baseStr = base.string();
    auto targetStr = target.string();
    if(targetStr.size() < baseStr.size())
        return false;
    if(targetStr.compare(0, baseStr.size(), baseStr) != 0)
        return false;
    return targetStr.size() == baseStr.size() || targetStr[baseStr.size()] == '/';
}

} // namespace

/** 上传状态（每个请求一份；以 CHttpMsg 地址为键，完成时取回） */
struct CApiServer::UploadState {
    std::shared_ptr<std::ofstream> out;
    std::string tmpPath;
    std::string fsPath;
    std::string share;
    std::string relPath;
    uint64_t    written = 0;
    bool        failed = false;
};

bool CApiServer::Init(CApplication& app) {
    m_app = &app;
    m_host = CConfig::Get("Web", "host", "0.0.0.0");
    m_port = CConfig::GetInt("Web", "port", 8080);
    m_authRequired = CConfig::GetBool("Web", "authRequired", true);
    m_sessionTtl = CConfig::GetInt("Web", "sessionTtl", 86400);
    m_metricsToken = CConfig::Get("Web", "metricsToken", "");
    m_staticDir = CConfig::Get("Web", "staticDir", "./www");
    m_thumbDir = CConfig::Get("Media", "thumbDir", "./data/thumbs");
    m_metricInterval = static_cast<unsigned>(CConfig::GetInt("Web", "metricSampleInterval", 300));
    // 离线反向地理编码（地点表由 [Media] geoDbPath 提供）
    m_geoRadiusKm = CConfig::GetInt("Media", "geoRadiusKm", 50);
    const std::string geoDb = CConfig::Get("Media", "geoDbPath", "");
    if(!geoDb.empty()) {
        std::string geoError;
        if(m_geo.Load(geoDb, geoError))
            LINAS_INFO("反向地理编码：已加载 %zu 个地点（半径 %.0f km）", m_geo.Size(),
                       m_geoRadiusKm);
        else
            LINAS_WARN("反向地理编码未启用：%s", geoError.c_str());
    }
    m_metricRetentionDays = CConfig::GetInt("Web", "metricRetentionDays", 7);

    const DbConfig dbConfig = CApplication::DatabaseConfig();   // L2：后端可切换
    m_store.Open(dbConfig);
    if(!m_links.Open(dbConfig))
        LINAS_WARN("分享链接数据库初始化失败（该功能不可用）");
    return true;
}

void CApiServer::StartWebServer() {
    m_server = m_app->Net()->CreateHttpServer();
    m_server->OnRequest = [this](uvNetPlus::Http::CHttpServer&,
                                 uvNetPlus::Http::CHttpMsg& msg,
                                 uvNetPlus::Http::CHttpResponse& response) {
        Handle(msg, response);
        // 请求计数（Prometheus /metrics）：状态码由各处理器写入 response
        static const char* kMethods[] = {"OPTIONS", "HEAD", "GET", "POST", "PUT", "DELETE",
                                        "TRACE", "CONNECT", "PROPFIND", "PROPPATCH",
                                        "MKCOL", "COPY", "MOVE", "LOCK", "UNLOCK"};
        const int mi = static_cast<int>(msg.method);
        const std::string method = (mi >= 0 && mi < static_cast<int>(sizeof(kMethods) / sizeof(kMethods[0])))
                                       ? kMethods[mi] : "OTHER";
        CountRequest(method, NormalizePath(msg.path), response.statusCode ? response.statusCode : 200);
    };
    // 文件上传：在请求头阶段接管请求体（流式写盘，不在内存里攒整个文件）
    m_server->OnRequestHeaders = [this](uvNetPlus::Http::CHttpServer&,
                                        uvNetPlus::Http::CHttpMsg& msg,
                                        uvNetPlus::Http::CHttpResponse& response) -> bool {
        return HandleUploadHeaders(msg, response);
    };

    // 连接空闲回收（秒；0 = 不回收）：大文件上传/长请求期间连接可能被视为空闲，
    // 默认不回收，避免长传输被切断（可按需在 [Web] keepAliveSec 配置）
    m_server->SetKeepAlive(static_cast<uint32_t>(CConfig::GetInt("Web", "keepAliveSec", 0)));
    m_server->OnWebSocket = [this](uvNetPlus::Http::CHttpServer&,
                                   uvNetPlus::WebSocket::CWebSocket& ws,
                                   uvNetPlus::WebSocket::CWebSocketMsg& msg) {
        OnWebSocket(ws, msg);
    };

    m_server->OnListen = [](uvNetPlus::Http::CHttpServer&, std::string_view err) {
        if(err.empty())
            LINAS_INFO("HTTP API 服务已启动");
        else
            LINAS_ERROR("HTTP 监听失败: %.*s", static_cast<int>(err.size()), err.data());
    };

    if(m_server->Listen(m_host, static_cast<uint32_t>(m_port)))
        LINAS_INFO("HTTP API 监听 %s:%d (鉴权: %s)", m_host.c_str(), m_port,
                   m_authRequired ? "开" : "关");

}

void CApiServer::RestartWebServer() {
    CConfig::Reload();                     // 端口等变更以磁盘配置为准
    m_host = CConfig::Get("Web", "host", m_host);
    m_port = CConfig::GetInt("Web", "port", m_port);
    for(auto* ws : m_wsClients) {
        if(ws != nullptr)
            ws->Close();
    }
    m_wsClients.clear();
    if(m_restartTimer != 0) {
        m_app->Scheduler().Cancel(m_restartTimer);
        m_restartTimer = 0;
    }
    if(m_server) {
        m_server->Close();
        m_server.reset();
    }
    StartWebServer();

    // 旧监听可能尚未完全释放（同端口快速重建）：延迟校验 Listening()，
    // 未就绪则重建（最多 10 次，每次 300ms）
    m_restartRetry = 0;
    m_restartTimer = m_app->Scheduler().Every(300, [this]() {
        if(m_server && m_server->Listening()) {
            m_app->Scheduler().Cancel(m_restartTimer);
            m_restartTimer = 0;
            LINAS_INFO("Web 监听已重启：%s:%d", m_host.c_str(), m_port);
            return;
        }
        if(++m_restartRetry > 10) {
            m_app->Scheduler().Cancel(m_restartTimer);
            m_restartTimer = 0;
            LINAS_ERROR("Web 监听重建失败：%s:%d", m_host.c_str(), m_port);
            return;
        }
        if(m_server) {
            m_server->Close();
            m_server.reset();
        }
        StartWebServer();
    });
}

void CApiServer::Start() {
    m_started = std::chrono::steady_clock::now();

    StartWebServer();

    // 订阅事件总线，把进度事件转发给 WebSocket 客户端
    CEventBus::Instance().Subscribe([this](const std::string& topic, const std::string& payload) {
        Broadcast(topic, payload);
    });
    // 容量/索引趋势采样（趋势图数据源）
    if(m_metricInterval > 0) {
        SampleMetrics();
        m_metricTimer = m_app->Scheduler().Every(
            static_cast<uint64_t>(m_metricInterval) * 1000, [this]() { SampleMetrics(); });
        LINAS_INFO("趋势采样已启动：每 %u 秒，保留 %d 天", m_metricInterval, m_metricRetentionDays);
    }
}

void CApiServer::Stop() {
    for(auto* ws : m_wsClients) {
        if(ws != nullptr)
            ws->Close();
    }
    m_wsClients.clear();

    if(m_server) {
        m_server->Close();
        m_server.reset();
    }
    m_store.Close();
    m_links.Close();
}

void CApiServer::OnWebSocket(uvNetPlus::WebSocket::CWebSocket& ws,
                             uvNetPlus::WebSocket::CWebSocketMsg& msg) {
    if(m_authRequired) {
        std::string token;
        std::string ticket;
        size_t q = msg.path.find('?');
        if(q != std::string::npos) {
            const std::string queryPart = msg.path.substr(q + 1);
            token = QueryValue(queryPart, "token");
            ticket = QueryValue(queryPart, "ticket");
        }
        if(token.empty()) {
            for(const auto& kv : msg.headers) {
                std::string key = kv.first;
                for(char& c : key)
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if(key == "authorization" && kv.second.rfind("Bearer ", 0) == 0)
                    token = kv.second.substr(7);
            }
        }

        auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
        User user;
        bool ok = false;
        if(auth != nullptr && !token.empty())
            ok = auth->Validate(token, user);
        if(!ok && !ticket.empty())
            ok = AuthorizeTicket(ticket, user);
        if(!ok) {
            LINAS_WARN("WebSocket 鉴权失败");
            ws.Close(1008, "unauthorized");
            return;
        }
    }

    m_wsClients.push_back(&ws);
    ws.OnClose = [this](uvNetPlus::WebSocket::CWebSocket& self) { RemoveWsClient(&self); };
    ws.OnMessage = [this](uvNetPlus::WebSocket::CWebSocket&, std::string_view data,
                          uvNetPlus::WebSocket::WS_OPCODE) {
        LINAS_DEBUG("WebSocket 收到消息: %.*s", static_cast<int>(data.size()), data.data());
        // 支持客户端触发一次媒体扫描：{"action":"scan"}
        if(data.find("\"scan\"") != std::string_view::npos) {
            auto* media = dynamic_cast<CMediaLibrary*>(m_app->FindModule("media"));
            if(media != nullptr)
                media->ScanNow();
        }
    };
    ws.SendText("{\"topic\":\"hello\",\"data\":{\"app\":\"" + m_app->Name() + "\"}}");
    LINAS_INFO("WebSocket 客户端已连接 (%zu)", m_wsClients.size());
}

void CApiServer::RemoveWsClient(uvNetPlus::WebSocket::CWebSocket* ws) {
    m_wsClients.erase(std::remove(m_wsClients.begin(), m_wsClients.end(), ws),
                      m_wsClients.end());
}

void CApiServer::Broadcast(const std::string& topic, const std::string& payload) {
    LINAS_DEBUG("广播事件 %s -> %zu 客户端", topic.c_str(), m_wsClients.size());
    if(m_wsClients.empty())
        return;
    std::string message = "{\"topic\":\"" + topic + "\",\"data\":"
        + (payload.empty() ? "{}" : payload) + "}";

    std::vector<uvNetPlus::WebSocket::CWebSocket*> clients = m_wsClients;
    for(auto* ws : clients) {
        if(ws != nullptr && ws->isConnected)
            ws->SendText(message);
    }
}

bool CApiServer::Authorize(uvNetPlus::Http::CHttpMsg& msg, const std::string& query, User& out) {
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        // 未注册认证模块时不做限制（便于单独运行 webapi），视为管理员
        out.role = "admin";
        return true;
    }

    std::string token = ExtractToken(msg, query);
    m_currentToken = token;
    if(!token.empty() && auth->Validate(token, out))
        return true;
    // 媒体票据：短时凭据，仅允许 GET（用于缩略图/播放/下载等 URL 场景，
    // 避免把长期令牌放进 URL —— URL 会进访问日志、Referer 与浏览器历史）
    const std::string ticket = QueryValue(query, "ticket");
    if(!ticket.empty() && msg.method == uvNetPlus::Http::METHOD::GET
       && AuthorizeTicket(ticket, out))
        return true;
    return false;
}

bool CApiServer::AuthorizeTicket(const std::string& ticket, User& out) {
    auto it = m_tickets.find(ticket);
    if(it == m_tickets.end())
        return false;
    if(it->second.expiresAt <= static_cast<int64_t>(std::time(nullptr))) {
        m_tickets.erase(it);                 // 过期即清理
        return false;
    }
    out.name = it->second.user;
    out.role = it->second.role;
    out.scope = "ticket";                   // 票据：仅 GET（HasAccess 按方法拦截写操作）
    return true;
}

bool CApiServer::HasAccess(const User& user, const std::string& path,
                           uvNetPlus::Http::METHOD method) {
    const bool admin = (user.role == "admin");
    // AI 专用 Token：只能读媒体（取图/取清单）与读写 AI 结果，别的一律拒绝
    if(user.scope == "ai") {
        if(path.rfind("/api/ai/", 0) == 0)
            return true;
        return method == uvNetPlus::Http::METHOD::GET
               && path.rfind("/api/media", 0) == 0;
    }
    // 只读 API Token：除登录/自助查询外一律只允许 GET
    if(user.scope == "read" && method != uvNetPlus::Http::METHOD::GET)
        return false;
    // 媒体票据：只允许 GET
    if(user.scope == "ticket" && method != uvNetPlus::Http::METHOD::GET)
        return false;

    // 用户管理：仅管理员
    if(path.rfind("/api/users", 0) == 0)
        return admin;

    // 存储：查询任意登录用户；增删仅管理员
    if(path.rfind("/api/storage/", 0) == 0)
        return method == uvNetPlus::Http::METHOD::GET || admin;

    // 去重扫描/删除会作用于磁盘文件：仅管理员
    if(path.rfind("/api/media/dedup", 0) == 0)
        return admin;

    // 只读资源：任意登录用户
    if(path == "/api/disks" || path.rfind("/api/media", 0) == 0)
        return true;
    if(path.rfind("/api/media/libs", 0) == 0)
        return true;
    // 影视库：任意登录用户（进度按用户隔离）
    if(path.rfind("/api/videos", 0) == 0)
        return true;

    // 分享链接与回收站：任意登录用户（逐共享判定）
    if(path.rfind("/api/share-links", 0) == 0)
        return true;
    if(path == "/api/trash/prune")
        return admin;                        // 全量清理仅管理员
    if(path.rfind("/api/trash", 0) == 0)
        return true;

    // 个人资料与自助改密 / 会话 / API Token / 2FA：任意登录用户
    if(path == "/api/profile" || path == "/api/password" || path == "/api/sessions"
       || path == "/api/api-tokens" || path.rfind("/api/2fa/", 0) == 0)
        return true;

    // 文件管理器：任意登录用户（按共享的 roles/users/writable 逐请求判定）
    if(path.rfind("/api/files", 0) == 0)
        return true;

    // 默认仅管理员
    return admin;
}

void CApiServer::HandleLogin(uvNetPlus::Http::CHttpMsg& msg,
                             uvNetPlus::Http::CHttpResponse& response) {
    if(msg.method != uvNetPlus::Http::METHOD::POST) {
        SendError(response, 405, "method not allowed");
        return;
    }

    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }

    cJSON* body = cJSON_Parse(msg.content.c_str());
    if(body == nullptr) {
        SendError(response, 400, "invalid json");
        return;
    }
    cJSON* userItem = cJSON_GetObjectItemCaseSensitive(body, "username");
    cJSON* pwdItem = cJSON_GetObjectItemCaseSensitive(body, "password");
    std::string username = cJSON_IsString(userItem) ? userItem->valuestring : "";
    std::string password = cJSON_IsString(pwdItem) ? pwdItem->valuestring : "";
    cJSON_Delete(body);

    std::string reason;
    std::string token = auth->Login(username, password, m_sessionTtl, &reason,
                                   ClientIpOf(msg));
    if(token.empty() && reason.rfind("2fa:", 0) == 0) {
        // 已启用 2FA：返回 challenge，客户端再提交一次验证码
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "need2fa", true);
        cJSON_AddStringToObject(root, "challenge", reason.substr(4).c_str());
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    if(token.empty()) {
        // 限速触发时用 429（附带剩余等待秒数说明）
        const int status = reason.find("频繁") != std::string::npos
                               || reason.find("锁定") != std::string::npos ? 429 : 401;
        SendError(response, status, reason.empty() ? "invalid credentials" : reason.c_str());
        return;
    }
    User user;
    auth->GetUser(username, user);

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "token", token.c_str());
    cJSON_AddNumberToObject(root, "expiresIn", m_sessionTtl);
    cJSON_AddStringToObject(root, "username", username.c_str());
    cJSON_AddStringToObject(root, "role", user.role.c_str());
    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::HandleLogout(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                              uvNetPlus::Http::CHttpResponse& response) {
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth != nullptr)
        auth->Logout(ExtractToken(msg, query));

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::HandleRefresh(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                               uvNetPlus::Http::CHttpResponse& response) {
    if(msg.method != uvNetPlus::Http::METHOD::POST) {
        SendError(response, 405, "method not allowed");
        return;
    }

    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }

    int64_t expireAt = auth->Refresh(ExtractToken(msg, query), m_sessionTtl);
    if(expireAt == 0) {
        SendError(response, 401, "invalid token");
        return;
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "expiresIn", m_sessionTtl);
    cJSON_AddNumberToObject(root, "expireAt", static_cast<double>(expireAt));
    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::Handle(uvNetPlus::Http::CHttpMsg& msg,
                        uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;

    std::string path = msg.path;
    std::string query;
    size_t qpos = path.find('?');
    if(qpos != std::string::npos) {
        query = path.substr(qpos + 1);
        path = path.substr(0, qpos);
    }

    // ---- 公开接口 ----
    if(path == "/api/health") {
        auto uptime = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - m_started).count();
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "app", m_app->Name().c_str());
        cJSON_AddStringToObject(root, "version", Version());
        cJSON_AddNumberToObject(root, "uptime", static_cast<double>(uptime));

        cJSON* modules = cJSON_CreateArray();
        for(const auto& name : m_app->ModuleNames())
            cJSON_AddItemToArray(modules, cJSON_CreateString(name.c_str()));
        cJSON_AddItemToObject(root, "modules", modules);
        cJSON_AddNumberToObject(root, "media", static_cast<double>(m_store.CountMedia()));

        HealthSummary(root);                 // status + 组件摘要（磁盘/备份/SMART）

        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    // ---- 首次启动引导（公开；仅在没有任何用户时可用）----
    if(path == "/api/login/2fa") {
        HandleLogin2FA(msg, response);
        return;
    }
    if(path == "/api/bootstrap") {
        HandleBootstrap(msg, response);
        return;
    }
    if(path == "/api/login") {
        m_clientIp = ClientIpOf(msg);
        HandleLogin(msg, response);
        return;
    }
    if(path == "/api/logout") {
        HandleLogout(msg, query, response);
        return;
    }
    if(path == "/api/refresh") {
        HandleRefresh(msg, query, response);
        return;
    }

    // ---- Prometheus 指标（/metrics；凭据 = 会话令牌或 [Web] metricsToken）----
    if(path == "/metrics") {
        const std::string token = ExtractToken(msg, query);
        bool allowed = false;
        if(!m_metricsToken.empty() && token == m_metricsToken) {
            allowed = true;
        } else if(m_app != nullptr) {
            if(auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"))) {
                User user;
                allowed = auth->Validate(token, user) && user.role == "admin";
            }
        }
        if(!allowed && m_authRequired) {
            SendError(response, 401, "unauthorized");
            return;
        }
        HandleMetrics(response);
        return;
    }

    // ---- 公开分享链接（无需登录）：/s/<token>[/download] ----
    if(path.rfind("/s/", 0) == 0) {
        HandlePublicLink(msg, response);
        return;
    }

    // ---- 静态前端资源（公开；页面本身再调用受保护的 API）----
    if(path.compare(0, 4, "/api") != 0) {
        ServeStatic(path, response);
        return;
    }

    // ---- 鉴权 + 授权中间件 ----
    User user;
    if(m_authRequired) {
        if(!Authorize(msg, query, user)) {
            SendError(response, 401, "unauthorized");
            return;
        }
        if(!HasAccess(user, path, msg.method)) {
            AuditAdmin("access", path, false, "权限不足（" + user.name + "）");
            SendError(response, 403, "forbidden");
            return;
        }
    }
    m_currentUser = user.name.empty() ? "guest" : user.name;
    m_clientIp = ClientIpOf(msg);
    m_currentLibs = m_store.LibsForUser(m_currentUser, user.role == "admin");

    // ---- 存储运维：SMART 自检 / 磁盘休眠 / RAID 状态 ----
    if(path.rfind("/api/storage/smart/selftest", 0) == 0
       || path.rfind("/api/storage/disk/", 0) == 0
       || path == "/api/storage/raid") {
        auto* storage = dynamic_cast<CStorageManager*>(m_app->FindModule("storage"));
        if(storage == nullptr) {
            SendError(response, 503, "storage module not available");
            return;
        }
        if(path == "/api/storage/smart/selftest" && msg.method == METHOD::GET) {
            std::string error;
            const std::string device = UrlDecode(QueryValue(query, "device"));
            const auto history = storage->SelfTestHistory(device, error);
            cJSON* root = cJSON_CreateObject();
            cJSON_AddStringToObject(root, "device", device.c_str());
            if(!error.empty())
                cJSON_AddStringToObject(root, "error", error.c_str());
            cJSON* list = cJSON_CreateArray();
            for(const auto& item : history) {
                cJSON* node = cJSON_CreateObject();
                cJSON_AddNumberToObject(node, "index", item.index);
                cJSON_AddStringToObject(node, "type", item.type.c_str());
                cJSON_AddStringToObject(node, "status", item.status.c_str());
                cJSON_AddNumberToObject(node, "remaining", item.remainingPercent);
                if(item.lifeHours >= 0)
                    cJSON_AddNumberToObject(node, "lifeHours",
                                            static_cast<double>(item.lifeHours));
                cJSON_AddItemToArray(list, node);
            }
            cJSON_AddItemToObject(root, "history", list);
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        if(path == "/api/storage/smart/selftest" && msg.method == METHOD::POST) {
            const std::string device = JsonString(msg.content, "device");
            std::string type = JsonString(msg.content, "type");
            if(type.empty())
                type = "short";
            std::string error;
            if(!storage->StartSelfTest(device, type, error)) {
                AuditAdmin("storage.selftest", device, false, error);
                SendError(response, 400, error.c_str());
                return;
            }
            AuditAdmin("storage.selftest", device, true, type);
            SendOk(response, 202, "started");
            return;
        }
        if(path == "/api/storage/disk/sleep" && msg.method == METHOD::POST) {
            const std::string device = JsonString(msg.content, "device");
            std::string error;
            if(!storage->SleepDisk(device, error)) {
                AuditAdmin("storage.sleep", device, false, error);
                SendError(response, 400, error.c_str());
                return;
            }
            AuditAdmin("storage.sleep", device, true);
            SendOk(response, 200, "sleeping");
            return;
        }
        if(path == "/api/storage/disk/wake" && msg.method == METHOD::POST) {
            const std::string device = JsonString(msg.content, "device");
            std::string error;
            if(!storage->WakeDisk(device, error)) {
                AuditAdmin("storage.wake", device, false, error);
                SendError(response, 400, error.c_str());
                return;
            }
            AuditAdmin("storage.wake", device, true);
            SendOk(response, 200, "awake");
            return;
        }
        if(path == "/api/storage/raid" && msg.method == METHOD::GET) {
            std::string error;
            const auto arrays = storage->ListRaid(error);
            cJSON* root = cJSON_CreateObject();
            cJSON_AddNumberToObject(root, "count", static_cast<double>(arrays.size()));
            if(!error.empty())
                cJSON_AddStringToObject(root, "note", error.c_str());
            cJSON* list = cJSON_CreateArray();
            for(const auto& array : arrays) {
                cJSON* node = cJSON_CreateObject();
                cJSON_AddStringToObject(node, "name", array.name.c_str());
                cJSON_AddStringToObject(node, "level", array.level.c_str());
                cJSON_AddStringToObject(node, "status", array.status.c_str());
                cJSON_AddNumberToObject(node, "totalDevices", array.totalDevices);
                cJSON_AddNumberToObject(node, "activeDevices", array.activeDevices);
                if(!array.detail.empty())
                    cJSON_AddStringToObject(node, "detail", array.detail.c_str());
                cJSON_AddItemToArray(list, node);
            }
            cJSON_AddItemToObject(root, "arrays", list);
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        SendError(response, 405, "method not allowed");
        return;
    }

    // ---- 存储池/卷（支持 GET/POST/DELETE）----
    if(path.rfind("/api/storage/", 0) == 0) {
        HandleStorage(msg, path, query, response);
        return;
    }

    // ---- 用户管理（仅管理员）----
    if(path.rfind("/api/users", 0) == 0) {
        HandleUsers(msg, path, query, response);
        return;
    }

    // ---- 文件上传完成（请求体已流式写入临时文件）----
    if(path == "/api/files/upload" && msg.bodyStreamed) {
        auto it = m_uploads.find(&msg);
        if(it == m_uploads.end()) {
            SendError(response, 500, "upload state lost");
            return;
        }
        auto state = it->second;
        m_uploads.erase(it);
        state->out->close();
        std::error_code ec;
        if(state->failed || !state->out->good()) {
            fs::remove(state->tmpPath, ec);
            AuditAdmin("files.upload", state->share + ":" + state->relPath, false, "写入失败");
            SendError(response, 500, "write failed");
            return;
        }
        fs::rename(state->tmpPath, state->fsPath, ec);
        if(ec) {
            fs::remove(state->tmpPath, ec);
            AuditAdmin("files.upload", state->share + ":" + state->relPath, false,
                       "落位失败");
            SendError(response, 500, "rename failed");
            return;
        }
        AuditAdmin("files.upload", state->share + ":" + state->relPath, true,
                   std::to_string(state->written) + " 字节");
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddNumberToObject(root, "size", static_cast<double>(state->written));
        SendJson(response, root, 201);
        cJSON_Delete(root);
        return;
    }

    // ---- 媒体库：手动触发扫描（前端走 WebSocket；脚本/e2e 用这里）----
    if(path == "/api/media/scan") {
        if(msg.method != METHOD::POST) {
            SendError(response, 405, "method not allowed");
            return;
        }
        auto* media = dynamic_cast<CMediaLibrary*>(m_app->FindModule("media"));
        if(media == nullptr) {
            SendError(response, 503, "media module not available");
            return;
        }
        media->ScanNow();
        SendOk(response, 202, "started");
        return;
    }

    // ---- 外部图库（列表/新建/删除/授权）----
    if(path.rfind("/api/media/libs", 0) == 0) {
        HandleMediaLibs(msg, path, query, response);
        return;
    }

    // ---- 影视库（电影/剧集/进度）----
    if(path.rfind("/api/videos", 0) == 0) {
        HandleVideos(msg, path, query, response);
        return;
    }

    // ---- AI 识别结果（外部 AI 通过 API 回写）----
    if(path.rfind("/api/ai/", 0) == 0) {
        HandleAi(msg, path, query, response);
        return;
    }
    // ---- 人物（改名/合并）----
    if(path.rfind("/api/media/people", 0) == 0) {
        HandlePeople(msg, path, query, response);
        return;
    }

    // ---- 媒体转封装（POST）----
    if(path == "/api/media/remux") {
        HandleRemux(msg, query, response);
        return;
    }

    // ---- 重复文件检测（GET 状态 / POST 扫描与删除）----
    if(path.rfind("/api/media/dedup", 0) == 0) {
        HandleDedup(msg, path, query, response);
        return;
    }

    // ---- 媒体收藏/标签（POST，登录用户）----
    if(path.rfind("/api/media/favorite", 0) == 0 || path.rfind("/api/media/tags", 0) == 0) {
        HandleMediaMeta(msg, path, query, response);
        return;
    }

    // ---- 分享链接（GET/POST/DELETE，登录用户）----
    if(path.rfind("/api/share-links", 0) == 0) {
        HandleShareLinks(msg, query, response);
        return;
    }

    // ---- 认证增强：会话 / API Token / 2FA ----
    if(path == "/api/sessions") {
        HandleSessions(msg, query, response);
        return;
    }
    if(path == "/api/ticket") {
        // 签发短时票据：前端用于媒体 URL（缩略图/播放/下载），避免长期令牌进 URL
        using uvNetPlus::Http::METHOD;
        User user;
        if(m_authRequired && !Authorize(msg, query, user)) {
            SendError(response, 401, "unauthorized");
            return;
        }
        if(msg.method != METHOD::POST) {
            SendError(response, 405, "method not allowed");
            return;
        }
        const int ttl = std::max(60, std::min(3600, QueryInt(query, "ttl", 1800)));
        const int64_t expiresAt = static_cast<int64_t>(std::time(nullptr)) + ttl;
        // 清理过期票据
        const int64_t now = static_cast<int64_t>(std::time(nullptr));
        for(auto it = m_tickets.begin(); it != m_tickets.end();) {
            if(it->second.expiresAt <= now)
                it = m_tickets.erase(it);
            else
                ++it;
        }
        const std::string ticket = CryptoRandomHex(16);
        m_tickets[ticket] = MediaTicket{user.name, user.role, expiresAt};
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "ticket", ticket.c_str());
        cJSON_AddNumberToObject(root, "expiresAt", static_cast<double>(expiresAt));
        cJSON_AddNumberToObject(root, "ttl", ttl);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/api-tokens") {
        HandleApiTokens(msg, query, response);
        return;
    }
    if(path.rfind("/api/2fa/", 0) == 0) {
        HandleTwoFactor(msg, path, response);
        return;
    }

    // ---- 备份浏览/下载/恢复 ----
    if(path == "/api/backup/browse") {
        HandleBackupBrowse(query, response);
        return;
    }
    if(path == "/api/backup/download") {
        HandleBackupDownload(msg, query, response);
        return;
    }
    if(path == "/api/backup/restore") {
        HandleBackupRestore(msg, query, response);
        return;
    }

    // ---- 回收站（GET/POST，按共享权限）----
    if(path.rfind("/api/trash", 0) == 0) {
        HandleTrash(msg, path, query, response);
        return;
    }

    // ---- 个人资料 / 自助改密（任意登录用户）----
    if(path == "/api/profile" || path == "/api/password") {
        auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
        if(auth == nullptr) {
            SendError(response, 503, "auth module not available");
            return;
        }
        if(path == "/api/profile" && msg.method == METHOD::GET) {
            cJSON* root = cJSON_CreateObject();
            cJSON_AddStringToObject(root, "username", m_currentUser.c_str());
            cJSON_AddStringToObject(root, "role", user.role.c_str());
            cJSON_AddNumberToObject(root, "sessionTtl", m_sessionTtl);
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        if(path == "/api/password" && msg.method == METHOD::POST) {
            const std::string oldPassword = JsonString(msg.content, "oldPassword");
            const std::string newPassword = JsonString(msg.content, "newPassword");
            if(newPassword.empty()) {
                SendError(response, 400, "缺少新口令");
                return;
            }
            if(!auth->Verify(m_currentUser, oldPassword)) {
                AuditAdmin("user.password", m_currentUser, false, "原口令错误");
                SendError(response, 400, "原口令错误");
                return;
            }
            std::string error;
            if(!auth->SetPassword(m_currentUser, newPassword, error)) {
                AuditAdmin("user.password", m_currentUser, false,
                           error.empty() ? "修改失败" : error);
                SendError(response, 400, error.empty() ? "修改失败" : error.c_str());
                return;
            }
            // 改密后吊销该用户的其它会话（当前会话保留）
            const int revoked = auth->RevokeUserSessions(m_currentUser, m_currentToken);
            AuditAdmin("user.password", m_currentUser, true,
                       "自助修改（吊销其它会话 " + std::to_string(revoked) + " 个）");
            SendOk(response, 200, "password changed");
            return;
        }
        SendError(response, 405, "method not allowed");
        return;
    }

    // ---- 文件管理器（GET/DELETE/POST，按共享权限）----
    if(path.rfind("/api/files", 0) == 0) {
        if(path == "/api/files/download") {
            HandleFileDownload(msg, query, response);
            return;
        }
        if(path == "/api/files/roots") {
            cJSON* root = cJSON_CreateArray();
            const std::string usersRoot = CConfig::Get("Files", "usersRoot", "./users");
            if(!usersRoot.empty() && !user.name.empty()) {
                cJSON* item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "key", "@private");
                cJSON_AddStringToObject(item, "label", "私人空间");
                cJSON_AddStringToObject(item, "kind", "private");
                cJSON_AddBoolToObject(item, "writable",
                                      CConfig::GetBool("Files", "writable", true));
                cJSON_AddItemToArray(root, item);
            }
            {
                cJSON* item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "key", "");
                cJSON_AddStringToObject(item, "label", "公共空间");
                cJSON_AddStringToObject(item, "kind", "netdisk");
                cJSON_AddBoolToObject(item, "writable",
                                      CConfig::GetBool("Files", "writable", true));
                if(user.role == "admin")
                    cJSON_AddStringToObject(item, "path",
                                            CConfig::Get("Files", "root", "./files").c_str());
                cJSON_AddItemToArray(root, item);
            }
            for(const auto& share : ParseSharesFromConfig()) {
                // 只列出该用户可见的共享（此前会把全部共享名与服务器路径暴露给所有用户）
                if(!ShareAllows(user, share, ""))
                    continue;
                cJSON* item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "key", share.name.c_str());
                cJSON_AddStringToObject(item, "label", share.name.c_str());
                cJSON_AddStringToObject(item, "kind", "share");
                cJSON_AddBoolToObject(item, "writable",
                                      ShareAllowsWrite(user, share, ""));
                if(user.role == "admin")
                    cJSON_AddStringToObject(item, "path", share.path.c_str());
                cJSON_AddItemToArray(root, item);
            }
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        if(path == "/api/files/zip") {
            HandleFilesZip(msg, query, response);
            return;
        }
        HandleFiles(msg, path, query, response);
        return;
    }

    // ---- 运行时设置（GET/POST，仅管理员）----
    if(path == "/api/settings") {
        HandleSettings(msg, query, response);
        return;
    }

    // ---- 需重启项的优雅重启（POST，仅管理员）----
    if(path == "/api/settings/restart" && msg.method == METHOD::POST) {
        HandleRestart(msg, response);
        return;
    }

    // ---- 审计导出/清理（GET/POST，仅管理员；须在 405 守卫之前）----
    if(path == "/api/audit/export" && msg.method == METHOD::GET) {
        HandleAuditExport(query, response);
        return;
    }
    if(path == "/api/audit/prune" && msg.method == METHOD::POST) {
        HandleAuditPrune(response);
        return;
    }

    // ---- 备份任务（支持 GET/POST/DELETE，仅管理员）----
    if(path.rfind("/api/backup", 0) == 0) {
        HandleBackup(msg, path, query, response);
        return;
    }

    // ---- 共享（GET 列表 + 增删改：写回 linas.conf 并热重载，仅管理员）----
    if(path.rfind("/api/shares", 0) == 0) {
        if(msg.method == METHOD::GET) {
            HandleShares(response);
            return;
        }
        // 增删改：解析配置 → 校验 → 写回 linas.conf → 本进程若加载了 share 模块则立即
        // 重载；其它服务进程靠配置变更轮询（CShareManager::StartConfigWatch，≤5 秒）热重载。
        auto applyChange = [this](const std::vector<ShareDef>& next, std::string& error) {
            if(!WriteSharesToConfig(CConfig::File(), next, error))
                return false;
            if(auto* share = dynamic_cast<CShareManager*>(m_app->FindModule("share")))
                share->Reload();
            return true;
        };
        auto jsonString = [&msg](const char* key) -> std::string {
            cJSON* body = cJSON_Parse(msg.content.c_str());
            if(body == nullptr)
                return "";
            cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
            std::string value = cJSON_IsString(item) ? item->valuestring : "";
            cJSON_Delete(body);
            return value;
        };
        auto jsonBoolField = [&msg](const char* key, bool fallback) -> bool {
            cJSON* body = cJSON_Parse(msg.content.c_str());
            if(body == nullptr)
                return fallback;
            cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
            bool value = cJSON_IsBool(item) ? cJSON_IsTrue(item) : fallback;
            cJSON_Delete(body);
            return value;
        };
        auto jsonListField = [&msg](const char* key) {
            std::vector<std::string> out;
            cJSON* body = cJSON_Parse(msg.content.c_str());
            if(body == nullptr)
                return out;
            cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
            if(cJSON_IsArray(item)) {
                cJSON* e = nullptr;
                cJSON_ArrayForEach(e, item) {
                    if(cJSON_IsString(e) && e->valuestring[0])
                        out.push_back(e->valuestring);
                }
            } else if(cJSON_IsString(item)) {
                std::string cur;
                for(const char* p = item->valuestring; *p; ++p) {
                    if(*p == ',') {
                        if(!cur.empty()) out.push_back(cur);
                        cur.clear();
                    } else if(!std::isspace(static_cast<unsigned char>(*p))) {
                        cur.push_back(*p);
                    }
                }
                if(!cur.empty()) out.push_back(cur);
            }
            cJSON_Delete(body);
            return out;
        };
        CConfig::Reload();             // 以磁盘上的最新配置为准（本进程可能未监听变更）
        auto sameName = [](const std::string& a, const std::string& b) {
            if(a.size() != b.size())
                return false;
            for(size_t i = 0; i < a.size(); ++i) {
                if(std::tolower(static_cast<unsigned char>(a[i]))
                   != std::tolower(static_cast<unsigned char>(b[i])))
                    return false;
            }
            return true;
        };

        ShareDef def;
        def.name = jsonString("name");
        def.path = jsonString("path");
        def.writable = jsonBoolField("writable", true);
        def.roles = jsonListField("roles");
        def.users = jsonListField("users");
        def.services = jsonListField("services");
        def.smbEncrypt = jsonBoolField("smbEncrypt", false);
        const bool createDir = jsonBoolField("createDir", false);
        std::string error;

        // POST /api/shares：新增
        if(path == "/api/shares" && msg.method == METHOD::POST) {
            const std::vector<ShareDef> current = ParseSharesFromConfig();
            if(!ValidateShareChange(current, def, true, error)) {
                SendError(response, 400, error.c_str());
                return;
            }
            if(createDir) {
                std::error_code ec;
                fs::create_directories(def.path, ec);
                if(ec) {
                    SendError(response, 400, ("创建共享目录失败: " + ec.message()).c_str());
                    return;
                }
            }
            std::vector<ShareDef> next = current;
            next.push_back(def);
            if(!applyChange(next, error)) {
                SendError(response, 500, error.c_str());
                return;
            }
            AuditAdmin("share.create", def.name, true, def.path);
            SendOk(response, 201, "created");
            return;
        }

        // POST /api/shares/update：修改
        if(path == "/api/shares/update" && msg.method == METHOD::POST) {
            const std::vector<ShareDef> current = ParseSharesFromConfig();
            if(!ValidateShareChange(current, def, false, error)) {
                SendError(response, 400, error.c_str());
                return;
            }
            if(createDir) {
                std::error_code ec;
                fs::create_directories(def.path, ec);
                if(ec) {
                    SendError(response, 400, ("创建共享目录失败: " + ec.message()).c_str());
                    return;
                }
            }
            std::vector<ShareDef> next;
            for(const auto& other : current)
                next.push_back(sameName(other.name, def.name) ? def : other);
            if(!applyChange(next, error)) {
                AuditAdmin("share.update", def.name, false, error);
                SendError(response, 500, error.c_str());
                return;
            }
            AuditAdmin("share.update", def.name, true, def.path);
            SendOk(response, 200, "updated");
            return;
        }

        // DELETE /api/shares?name=：删除定义
        if(path == "/api/shares" && msg.method == METHOD::DEL) {
            const std::string name = UrlDecode(QueryValue(query, "name"));
            const std::vector<ShareDef> current = ParseSharesFromConfig();
            std::vector<ShareDef> next;
            bool found = false;
            for(const auto& other : current) {
                if(sameName(other.name, name))
                    found = true;
                else
                    next.push_back(other);
            }
            if(!found) {
                SendError(response, 404, "共享不存在");
                return;
            }
            if(next.empty()) {
                SendError(response, 400, "至少保留一个共享");
                return;
            }
            if(!applyChange(next, error)) {
                AuditAdmin("share.remove", name, false, error);
                SendError(response, 500, error.c_str());
                return;
            }
            AuditAdmin("share.remove", name, true, "仅移除定义，目录保留");
            SendOk(response, 200, "removed");
            return;
        }

        SendError(response, 404, "not found");
        return;
    }

    if(msg.method != METHOD::GET) {
        SendError(response, 405, "method not allowed");
        return;
    }

    // ---- 受保护接口 ----
    if(path == "/api/media/file") {
        ServeMediaFile(msg, query, response);
        return;
    }
    if(path == "/api/media/thumb") {
        ServeThumb(query, response);
        return;
    }

    if(path == "/api/disks") {
        cJSON* root = cJSON_CreateArray();
        auto* disks = dynamic_cast<CStorageManager*>(m_app->FindModule("storage"));
        if(disks != nullptr) {
            for(const auto& disk : disks->Disks()) {
                cJSON* item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "name", disk.name.c_str());
                cJSON_AddStringToObject(item, "mountPoint", disk.mountPoint.c_str());
                cJSON_AddStringToObject(item, "fsType", disk.fsType.c_str());
                cJSON_AddNumberToObject(item, "total", static_cast<double>(disk.totalBytes));
                cJSON_AddNumberToObject(item, "free", static_cast<double>(disk.freeBytes));
                cJSON_AddBoolToObject(item, "removable", disk.removable);
                cJSON_AddItemToArray(root, item);
            }
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/audit") {
        HandleAudit(query, response);
        return;
    }

    if(path == "/api/metrics/history") {
        HandleMetricHistory(query, response);
        return;
    }

    if(path == "/api/system") {
        HandleSystem(response);
        return;
    }

    if(path == "/api/logs") {
        HandleLogs(query, response);
        return;
    }

    if(path == "/api/media/config") {
        const std::string scanDir = CConfig::Get("Media", "scanDir", "./photos");
        const std::string inboxDir = CConfig::Get("Media", "inboxDir", "./inbox");
        std::string inboxShare;
        if(!inboxDir.empty()) {
            std::error_code ec;
            const std::string inboxAbs = fs::weakly_canonical(fs::path(inboxDir), ec).string();
            for(const auto& share : ParseSharesFromConfig()) {
                const std::string shareAbs = fs::weakly_canonical(fs::path(share.path), ec)
                                                 .string();
                if(!ec && shareAbs == inboxAbs) {
                    inboxShare = share.name;
                    break;
                }
            }
        }
        cJSON* root = cJSON_CreateObject();
        // 服务器绝对路径只对管理员可见（普通用户只需知道收件箱共享名）
        if(user.role == "admin") {
            cJSON_AddStringToObject(root, "scanDir", scanDir.c_str());
            cJSON_AddStringToObject(root, "inboxDir", inboxDir.c_str());
        }
        cJSON_AddStringToObject(root, "inboxShare", inboxShare.c_str());
        cJSON_AddBoolToObject(root, "autoOrganize", !inboxDir.empty());
        if(user.role == "admin")
            cJSON_AddStringToObject(root, "filesRoot",
                                    CConfig::Get("Files", "root", "./files").c_str());
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/media/albums") {
        // 相册分组：by=date|day|place|type|format|person|object|scene|label
        std::string by = QueryValue(query, "by");
        if(by.empty())
            by = "date";
        const int limit = QueryInt(query, "limit", 200);
        const int minItems = QueryInt(query, "minItems", 1);

        // AI 相册：数据来自外部 AI 回写的标注/人物
        if(by == "person" || by == "object" || by == "scene" || by == "label") {
            const std::string kind = (by == "label") ? "object" : by;
            cJSON* root = cJSON_CreateArray();
            int emitted = 0;
            for(const auto& album : m_store.ListAiAlbums(kind)) {
                if(album.count < minItems || emitted >= limit)
                    continue;
                cJSON* item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "key", album.key.c_str());
                cJSON_AddStringToObject(item, "label", album.label.c_str());
                cJSON_AddNumberToObject(item, "count", static_cast<double>(album.count));
                cJSON_AddNumberToObject(item, "from", 0);
                cJSON_AddNumberToObject(item, "to", 0);
                if(!album.cover.empty())
                    cJSON_AddStringToObject(item, "cover", album.cover.c_str());
                if(!album.coverThumb.empty())
                    cJSON_AddStringToObject(item, "coverThumb", album.coverThumb.c_str());
                cJSON_AddItemToArray(root, item);
                emitted++;
            }
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }

        cJSON* root = cJSON_CreateArray();
        for(const auto& album : m_store.ListAlbums(by, limit, minItems, m_currentLibs)) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "key", album.key.c_str());
            std::string label = album.label;
            if(by == "place" && m_geo.Loaded()) {
                // key 形如 "39.90,116.40"（~1km 网格中心）→ 最近地点名
                const size_t comma = album.key.find(',');
                if(comma != std::string::npos) {
                    const double lat = std::strtod(album.key.c_str(), nullptr);
                    const double lon = std::strtod(album.key.c_str() + comma + 1, nullptr);
                    const std::string place = m_geo.Nearest(lat, lon, m_geoRadiusKm);
                    if(!place.empty())
                        label = place + "（" + album.key + "）";
                }
            }
            cJSON_AddStringToObject(item, "label", label.c_str());
            cJSON_AddNumberToObject(item, "count", static_cast<double>(album.count));
            cJSON_AddNumberToObject(item, "from", static_cast<double>(album.from));
            cJSON_AddNumberToObject(item, "to", static_cast<double>(album.to));
            if(!album.cover.empty())
                cJSON_AddStringToObject(item, "cover", album.cover.c_str());
            if(!album.coverThumb.empty())
                cJSON_AddStringToObject(item, "coverThumb", album.coverThumb.c_str());
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/media") {
        int limit = QueryInt(query, "limit", 100);
        if(limit <= 0 || limit > 500)
            limit = 100;
        int offset = QueryInt(query, "offset", 0);
        if(offset < 0)
            offset = 0;

        // 过滤查询（相册点开后按同一组键过滤）
        CMetadataStore::Query filter;
        filter.nameLike = QueryValue(query, "q");
        filter.format = QueryValue(query, "format");
        // 图库过滤：默认 = 我可访问的全部；?lib=<id> = 只看该库（需有权限）
        filter.libs = m_currentLibs;
        filter.user = m_currentUser;              // 收藏/标签按用户隔离
        const std::string onlyLib = QueryValue(query, "lib");
        if(!onlyLib.empty()) {
            const int64_t libId = std::strtoll(onlyLib.c_str(), nullptr, 10);
            if(!CanAccessLib(libId)) {
                SendError(response, 403, "forbidden");
                return;
            }
            filter.libs.assign(1, libId);
        }
        const std::string kind = QueryValue(query, "kind");
        if(kind == "image")      filter.kind = MediaKindToInt(MediaKind::Image);
        else if(kind == "video") filter.kind = MediaKindToInt(MediaKind::Video);
        else if(kind == "audio") filter.kind = MediaKindToInt(MediaKind::Audio);
        filter.timeFrom = QueryInt(query, "from", 0);
        filter.timeTo   = QueryInt(query, "to", 0);
        const std::string geo = QueryValue(query, "geo");
        if(geo == "1")      filter.hasGeo = 1;
        else if(geo == "0") filter.hasGeo = 0;
        const std::string order = QueryValue(query, "order");
        if(!order.empty())
            filter.orderBy = order;
        const std::string fav = QueryValue(query, "fav");
        if(fav == "1")      filter.favorite = 1;
        else if(fav == "0") filter.favorite = 0;
        filter.tag = UrlDecode(QueryValue(query, "tag"));
        // 人物相册：?person=<id>；AI 标注：?ai=<kind>[:<label>]（label 可省略）
        filter.personId = QueryInt(query, "person", 0);
        const std::string ai = UrlDecode(QueryValue(query, "ai"));
        if(!ai.empty()) {
            const size_t colon = ai.find(':');
            filter.aiKind = colon == std::string::npos ? ai : ai.substr(0, colon);
            if(colon != std::string::npos)
                filter.aiLabel = ai.substr(colon + 1);
        }

        // album=2026-10（月）/ 2026-10-18（日）→ 时间区间
        const std::string album = QueryValue(query, "album");
        if(album.size() == 7) {          // YYYY-MM
            std::tm tm{};
            tm.tm_year = std::atoi(album.substr(0, 4).c_str()) - 1900;
            tm.tm_mon = std::atoi(album.substr(5, 2).c_str()) - 1;
            tm.tm_mday = 1;
            tm.tm_isdst = -1;
            const int64_t from = static_cast<int64_t>(std::mktime(&tm));
            tm.tm_mon += 1;              // 下月 1 日（mktime 归一化）
            filter.timeFrom = from;
            filter.timeTo = static_cast<int64_t>(std::mktime(&tm)) - 1;
        } else if(album.size() == 10) {  // YYYY-MM-DD
            std::tm tm{};
            tm.tm_year = std::atoi(album.substr(0, 4).c_str()) - 1900;
            tm.tm_mon = std::atoi(album.substr(5, 2).c_str()) - 1;
            tm.tm_mday = std::atoi(album.substr(8, 2).c_str());
            tm.tm_isdst = -1;
            filter.timeFrom = static_cast<int64_t>(std::mktime(&tm));
            filter.timeTo = filter.timeFrom + 24 * 3600 - 1;
        }

        // place=31.23,121.47 → ~1km 网格（与 ListAlbums 口径一致）
        const std::string place = QueryValue(query, "place");
        if(!place.empty()) {
            const size_t comma = place.find(',');
            if(comma != std::string::npos) {
                const double lat = std::atof(place.substr(0, comma).c_str());
                const double lon = std::atof(place.substr(comma + 1).c_str());
                filter.hasBox = true;
                filter.latMin = lat - 0.005; filter.latMax = lat + 0.005;
                filter.lonMin = lon - 0.005; filter.lonMax = lon + 0.005;
            }
        }

        const long long total = m_store.CountMedia(filter);
        const auto records = m_store.QueryMedia(filter, limit, offset);
        const auto favorites = m_store.FavoritePaths(m_currentUser);
        std::vector<std::string> paths;
        paths.reserve(records.size());
        for(const auto& record : records)
            paths.push_back(record.path);
        const auto tags = m_store.TagsFor(paths, m_currentUser);
        const auto aiLabels = m_store.AiLabelsFor(paths);

        cJSON* root = cJSON_CreateArray();
        for(const auto& record : records) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "path", record.path.c_str());
            cJSON_AddStringToObject(item, "name", record.name.c_str());
            cJSON_AddStringToObject(item, "format", record.format.c_str());
            cJSON_AddStringToObject(item, "kind", MediaKindName(record.kind));
            cJSON_AddNumberToObject(item, "size", static_cast<double>(record.size));
            cJSON_AddNumberToObject(item, "mtime", static_cast<double>(record.mtime));
            cJSON_AddNumberToObject(item, "taken", static_cast<double>(record.taken));
            if(record.durationMs > 0)
                cJSON_AddNumberToObject(item, "duration", static_cast<double>(record.durationMs));
            if(record.latitude != 0 || record.longitude != 0) {
                cJSON_AddNumberToObject(item, "latitude", record.latitude);
                cJSON_AddNumberToObject(item, "longitude", record.longitude);
            }
            if(!record.thumb.empty())
                cJSON_AddStringToObject(item, "thumb", record.thumb.c_str());
            cJSON_AddBoolToObject(item, "favorite", favorites.count(record.path) != 0);
            auto tagIt = tags.find(record.path);
            if(tagIt != tags.end()) {
                cJSON* arr = cJSON_CreateArray();
                for(const auto& tag : tagIt->second)
                    cJSON_AddItemToArray(arr, cJSON_CreateString(tag.c_str()));
                cJSON_AddItemToObject(item, "tags", arr);
            }
            auto aiIt = aiLabels.find(record.path);
            if(aiIt != aiLabels.end()) {
                cJSON* arr = cJSON_CreateArray();
                for(const auto& label : aiIt->second)
                    cJSON_AddItemToArray(arr, cJSON_CreateString(label.c_str()));
                cJSON_AddItemToObject(item, "ai", arr);
            }
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root, 200,
                 "X-Total-Count: " + std::to_string(total) + "\r\n");
        cJSON_Delete(root);
        return;
    }

    SendError(response, 404, "not found");
}

void CApiServer::HandleBackup(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                              const std::string& query,
                              uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;

    auto* backup = dynamic_cast<CBackupManager*>(m_app->FindModule("backup"));
    if(backup == nullptr) {
        SendError(response, 503, "backup module not available");
        return;
    }

    auto jsonField = [&msg](const char* key) -> std::string {
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr)
            return "";
        cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
        std::string value = cJSON_IsString(item) ? item->valuestring : "";
        cJSON_Delete(body);
        return value;
    };
    auto jsonInt = [&msg](const char* key, int64_t fallback) -> int64_t {
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr)
            return fallback;
        cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
        int64_t value = cJSON_IsNumber(item) ? static_cast<int64_t>(item->valuedouble) : fallback;
        cJSON_Delete(body);
        return value;
    };
    auto jsonBool = [&msg](const char* key, bool fallback) -> bool {
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr)
            return fallback;
        cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
        bool value = cJSON_IsBool(item) ? cJSON_IsTrue(item) : fallback;
        cJSON_Delete(body);
        return value;
    };

    if(path == "/api/backup/tasks" && msg.method == METHOD::GET) {
        cJSON* root = cJSON_CreateArray();
        for(const auto& t : backup->ListTasks()) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddNumberToObject(item, "id", t.id);
            cJSON_AddStringToObject(item, "name", t.name.c_str());
            cJSON_AddStringToObject(item, "source", t.source.c_str());
            cJSON_AddStringToObject(item, "target", t.target.c_str());
            cJSON_AddNumberToObject(item, "interval", t.interval);
            cJSON_AddBoolToObject(item, "mirror", t.mirror);
            cJSON_AddBoolToObject(item, "snapshot", t.snapshot);
            cJSON_AddNumberToObject(item, "keepCount", t.keepCount);
            cJSON_AddNumberToObject(item, "retryCount", t.retryCount);
            cJSON_AddNumberToObject(item, "retryDelaySec", t.retryDelaySec);
            cJSON_AddNumberToObject(item, "maxBytesPerSec", static_cast<double>(t.maxBytesPerSec));
            if(t.lastRetries)
                cJSON_AddNumberToObject(item, "retries", t.lastRetries);
            cJSON_AddBoolToObject(item, "enabled", t.enabled);
            cJSON_AddBoolToObject(item, "running", t.running);
            cJSON_AddNumberToObject(item, "lastRun", static_cast<double>(t.lastRun));
            cJSON_AddNumberToObject(item, "lastDurationMs",
                                    static_cast<double>(t.lastDurationMs));
            cJSON_AddNumberToObject(item, "copied", static_cast<double>(t.lastCopied));
            cJSON_AddNumberToObject(item, "deleted", static_cast<double>(t.lastDeleted));
            cJSON_AddNumberToObject(item, "skipped", static_cast<double>(t.lastSkipped));
            cJSON_AddNumberToObject(item, "bytes", static_cast<double>(t.lastBytes));
            cJSON_AddNumberToObject(item, "verified", static_cast<double>(t.lastVerified));
            cJSON_AddBoolToObject(item, "verify", t.verify);
            if(!t.lastError.empty())
                cJSON_AddStringToObject(item, "error", t.lastError.c_str());
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/backup/tasks" && msg.method == METHOD::POST) {
        BackupTask task;
        task.name = jsonField("name");
        task.source = jsonField("source");
        task.target = jsonField("target");
        task.interval = static_cast<unsigned>(jsonInt("interval", 3600));
        task.mirror = jsonBool("mirror", false);
        task.snapshot = jsonBool("snapshot", false);
        task.keepCount = static_cast<int>(jsonInt("keepCount", 0));
        task.retryCount = static_cast<int>(jsonInt("retryCount", 0));
        task.retryDelaySec = static_cast<int>(jsonInt("retryDelaySec", 60));
        task.maxBytesPerSec = jsonInt("maxBytesPerSec", 0);
        task.verify = jsonBool("verify", false);
        task.enabled = jsonBool("enabled", true);
        std::string error;
        if(backup->AddTask(task, error)) {
            AuditAdmin("backup.create", task.name, true, task.source + " → " + task.target);
            SendOk(response, 201, "created");
        }
        else
            SendError(response, 400, error.c_str());
        return;
    }

    if(path == "/api/backup/tasks/update" && msg.method == METHOD::POST) {
        BackupTask task;
        task.name = jsonField("name");
        task.source = jsonField("source");
        task.target = jsonField("target");
        task.interval = static_cast<unsigned>(jsonInt("interval", 3600));
        task.mirror = jsonBool("mirror", false);
        task.snapshot = jsonBool("snapshot", false);
        task.keepCount = static_cast<int>(jsonInt("keepCount", 0));
        task.retryCount = static_cast<int>(jsonInt("retryCount", 0));
        task.retryDelaySec = static_cast<int>(jsonInt("retryDelaySec", 60));
        task.maxBytesPerSec = jsonInt("maxBytesPerSec", 0);
        task.verify = jsonBool("verify", false);
        task.enabled = jsonBool("enabled", true);
        std::string error;
        if(backup->UpdateTask(task, error)) {
            AuditAdmin("backup.update", task.name, true, task.source + " → " + task.target);
            SendOk(response, 200, "updated");
        }
        else
            SendError(response, 400, error.c_str());
        return;
    }

    if(path == "/api/backup/tasks" && msg.method == METHOD::DEL) {
        std::string error;
        const std::string taskName = UrlDecode(QueryValue(query, "name"));
        if(backup->RemoveTask(taskName, error)) {
            AuditAdmin("backup.remove", taskName, true);
            SendOk(response, 200, "removed");
        }
        else
            SendError(response, 400, error.c_str());
        return;
    }

    // ---- 执行历史（最近 N 次；可按任务过滤）----
    if(path == "/api/backup/history" && msg.method == METHOD::GET) {
        const std::string task = UrlDecode(QueryValue(query, "task"));
        const int limit = QueryInt(query, "limit", 100);
        const int offset = QueryInt(query, "offset", 0);
        cJSON* root = cJSON_CreateArray();
        for(const auto& h : backup->ListHistory(task, limit, offset)) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddNumberToObject(item, "id", static_cast<double>(h.id));
            cJSON_AddStringToObject(item, "task", h.task.c_str());
            cJSON_AddNumberToObject(item, "started", static_cast<double>(h.started));
            cJSON_AddNumberToObject(item, "finished", static_cast<double>(h.finished));
            cJSON_AddBoolToObject(item, "ok", h.ok);
            cJSON_AddNumberToObject(item, "copied", static_cast<double>(h.copied));
            cJSON_AddNumberToObject(item, "skipped", static_cast<double>(h.skipped));
            cJSON_AddNumberToObject(item, "deleted", static_cast<double>(h.deleted));
            cJSON_AddNumberToObject(item, "verified", static_cast<double>(h.verified));
            cJSON_AddNumberToObject(item, "bytes", static_cast<double>(h.bytes));
            cJSON_AddStringToObject(item, "error", h.error.c_str());
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/backup/run" && msg.method == METHOD::POST) {
        std::string error;
        if(backup->RunTask(jsonField("name"), error)) {
            AuditAdmin("backup.run", jsonField("name"), true);
            SendOk(response, 202, "started");
        }
        else
            SendError(response, 400, error.c_str());
        return;
    }

    SendError(response, 404, "not found");
}

void CApiServer::HealthSummary(cJSON* root) {
    // 状态判定：任一条件成立即 degraded —— 磁盘可用 <10%、SMART FAILED、启用的备份任务上次失败
    bool degraded = false;
    std::vector<std::string> reasons;

    if(auto* storage = dynamic_cast<CStorageManager*>(m_app->FindModule("storage"))) {
        for(const auto& disk : storage->Disks()) {
            if(disk.totalBytes > 0 && disk.freeBytes * 10 < disk.totalBytes) {
                degraded = true;
                reasons.push_back("磁盘空间不足: " + disk.mountPoint);
            }
            const SmartInfo smart = storage->CachedSmart(disk.name);
            if(smart.available && smart.health == "FAILED") {
                degraded = true;
                reasons.push_back("磁盘 SMART 失败: " + disk.name);
            } else if(smart.available && smart.health == "WARN") {
                degraded = true;                       // 触发阈值（温度/重映射/待映射）
                reasons.push_back("磁盘 SMART 告警: " + disk.name + "（" + smart.detail + "）");
            }
        }
    }
    if(auto* backup = dynamic_cast<CBackupManager*>(m_app->FindModule("backup"))) {
        for(const auto& t : backup->ListTasks()) {
            if(t.enabled && !t.lastError.empty()) {
                degraded = true;
                reasons.push_back("备份任务失败: " + t.name);
            }
        }
    }

    cJSON_AddStringToObject(root, "status", degraded ? "degraded" : "ok");
    cJSON* issues = cJSON_CreateArray();
    for(const auto& r : reasons)
        cJSON_AddItemToArray(issues, cJSON_CreateString(r.c_str()));
    cJSON_AddItemToObject(root, "issues", issues);
}

std::string CApiServer::NormalizePath(const std::string& rawPath) {
    std::string path = rawPath;
    const size_t q = path.find_first_of("?#");
    if(q != std::string::npos)
        path = path.substr(0, q);
    // 已知端点保持原样；其余归并到前缀，避免指标基数爆炸
    static const char* kKnown[] = {
        "/api/health", "/api/login", "/api/logout", "/api/refresh", "/api/system",
        "/api/logs", "/api/audit", "/api/audit/export", "/api/audit/prune", "/api/disks",
        "/api/metrics/history", "/api/media", "/api/media/file", "/api/media/albums",
        "/api/media/thumb", "/api/shares", "/api/shares/update", "/api/users",
        "/api/backup/tasks", "/api/backup/tasks/update", "/api/backup/run",
        "/api/backup/history", "/api/backup/browse", "/api/backup/download",
        "/api/backup/restore", "/api/files", "/api/files/download", "/api/files/upload",
        "/api/files/mkdir", "/api/files/rename", "/api/share-links", "/s",
        "/api/videos", "/api/videos/status", "/api/videos/rescan", "/api/videos/item",
        "/api/videos/scrape", "/api/videos/scrape/status", "/api/videos/transcode",
        "/api/videos/albums", "/api/videos/played",
        "/api/videos/series", "/api/videos/recent", "/api/videos/continue",
        "/api/videos/poster", "/api/videos/stream", "/api/videos/subtitle",
        "/api/videos/progress",
        "/api/ai/models", "/api/ai/media", "/api/ai/results", "/api/ai/stats",
        "/api/media/people", "/api/media/libs", "/api/media/scan",
        "/api/sessions", "/api/api-tokens", "/api/2fa/status", "/api/2fa/setup",
        "/api/2fa/enable", "/api/2fa/disable", "/api/login/2fa",
        "/api/storage/pools", "/api/storage/volumes", "/api/storage/volumes/quota",
        "/api/storage/volumes/rename", "/api/storage/volumes/move",
        "/api/storage/mount", "/api/storage/unmount", "/api/storage/smart",
        "/api/storage/health", "/metrics",
    };
    for(const char* known : kKnown) {
        if(path == known)
            return path;
    }
    if(path.rfind("/api/", 0) == 0)
        return "/api/other";
    return "/static";
}

void CApiServer::CountRequest(const std::string& method, const std::string& path, int status) {
    if(path == "/metrics")
        return;                              // 抓取本身不计入
    const std::string key = method + "|" + path + "|" + std::to_string(status);
    m_reqCounts[key]++;
}

void CApiServer::HandleRestart(const uvNetPlus::Http::CHttpMsg& msg,
                               uvNetPlus::Http::CHttpResponse& response) {
    std::string want = "share";
    {
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body != nullptr) {
            cJSON* item = cJSON_GetObjectItemCaseSensitive(body, "target");
            if(cJSON_IsString(item) && item->valuestring[0] != '\0')
                want = item->valuestring;
            cJSON_Delete(body);
        }
    }
    if(want != "share" && want != "web" && want != "all") {
        SendError(response, 400, "target 需为 share/web/all");
        return;
    }

    bool ok = true;
    std::string detail;
    cJSON* root = cJSON_CreateObject();
    cJSON* live = cJSON_CreateObject();

    if(want == "share" || want == "all") {
        // 跨进程协作：写重启标记，由加载 share 模块的进程（linas-share）的配置轮询执行；
        // 若本进程也加载了 share 模块（单进程部署）则立即执行并删除标记。
        auto* share = dynamic_cast<CShareManager*>(m_app->FindModule("share"));
        const std::string marker = CShareManager::RestartMarkerPath(CConfig::File());
        if(share != nullptr) {
            std::string error;
            if(share->RestartServices(error)) {
                for(const auto& kv : share->LivePorts())
                    cJSON_AddNumberToObject(live, kv.first.c_str(), kv.second);
                detail += "共享服务已在本进程重启；";
            } else {
                ok = false;
                detail += "共享服务重启失败：" + error + "；";
            }
        } else {
            std::ofstream out(marker, std::ios::trunc);
            if(out.is_open()) {
                out << "restart\n";
                detail += "已请求重启共享服务（linas-share 将在 ≤5 秒内重建监听）；";
            } else {
                ok = false;
                detail += "无法写入重启标记：" + marker + "；";
            }
        }
    }
    if(want == "web" || want == "all") {
        // 应答写完后延迟重启（当前连接会断开，客户端需重连）；
        // 一次性定时器：回调内取消自身（id 存成员，避免捕获未赋值变量）
        m_restartTimer = m_app->Scheduler().Every(400, [this]() {
            m_app->Scheduler().Cancel(m_restartTimer);
            m_restartTimer = 0;
            RestartWebServer();
        });
        detail += "Web 监听将在 0.4 秒后重启（需重连）；";
    }

    cJSON_AddBoolToObject(root, "ok", ok);
    cJSON_AddStringToObject(root, "target", want.c_str());
    cJSON_AddStringToObject(root, "detail", detail.c_str());
    cJSON_AddItemToObject(root, "ports", live);
    AuditAdmin("settings.restart", want, ok, detail);
    SendJson(response, root, ok ? 200 : 500);
    cJSON_Delete(root);
}

void CApiServer::HandleMetrics(uvNetPlus::Http::CHttpResponse& response) {
    const auto uptime = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - m_started).count();
    std::ostringstream out;
    out << "# HELP linas_info 应用信息（值恒为 1）\n# TYPE linas_info gauge\n";
    out << "linas_info{app=\"" << m_app->Name() << "\",version=\"" << Version()
        << "\"} 1\n";
    out << "# HELP linas_uptime_seconds 进程运行时长\n# TYPE linas_uptime_seconds gauge\n";
    out << "linas_uptime_seconds " << uptime << "\n";

    out << "# HELP linas_module_up 模块加载状态\n# TYPE linas_module_up gauge\n";
    for(const auto& name : m_app->ModuleNames())
        out << "linas_module_up{name=\"" << name << "\"} 1\n";

    // 健康状态（0=ok / 1=degraded）
    {
        cJSON* health = cJSON_CreateObject();
        HealthSummary(health);
        cJSON* status = cJSON_GetObjectItemCaseSensitive(health, "status");
        const bool degraded = cJSON_IsString(status) && std::string(status->valuestring) == "degraded";
        out << "# HELP linas_degraded 是否存在降级项（磁盘满/SMART 失败/备份失败）\n"
               "# TYPE linas_degraded gauge\n";
        out << "linas_degraded " << (degraded ? 1 : 0) << "\n";
        cJSON_Delete(health);
    }

    // 媒体库
    const long long mediaCount = m_store.CountMedia();
    const long long mediaBytes = m_store.TotalMediaBytes();
    out << "# HELP linas_media_files 媒体条目数\n# TYPE linas_media_files gauge\n";
    out << "linas_media_files " << mediaCount << "\n";
    out << "# HELP linas_media_bytes 媒体文件总字节数\n# TYPE linas_media_bytes gauge\n";
    out << "linas_media_bytes " << mediaBytes << "\n";

    // 存储
    if(auto* storage = dynamic_cast<CStorageManager*>(m_app->FindModule("storage"))) {
        out << "# HELP linas_storage_pools 存储池数量\n# TYPE linas_storage_pools gauge\n";
        out << "linas_storage_pools " << storage->ListPools().size() << "\n";
        out << "# HELP linas_storage_volumes 存储卷数量\n# TYPE linas_storage_volumes gauge\n";
        out << "linas_storage_volumes " << storage->ListVolumes().size() << "\n";
        out << "# HELP linas_disk_total_bytes 挂载点总容量\n# TYPE linas_disk_total_bytes gauge\n";
        out << "# HELP linas_disk_free_bytes 挂载点可用容量\n# TYPE linas_disk_free_bytes gauge\n";
        for(const auto& disk : storage->Disks()) {
            out << "linas_disk_total_bytes{mount=\"" << disk.mountPoint << "\"} "
                << disk.totalBytes << "\n";
            out << "linas_disk_free_bytes{mount=\"" << disk.mountPoint << "\"} "
                << disk.freeBytes << "\n";
            const SmartInfo smart = storage->CachedSmart(disk.name);
            if(smart.available && smart.temperatureC >= 0)
                out << "linas_disk_temperature_celsius{device=\"" << disk.name << "\"} "
                    << smart.temperatureC << "\n";
            if(smart.available && smart.reallocatedSectors >= 0)
                out << "linas_disk_reallocated_sectors{device=\"" << disk.name << "\"} "
                    << smart.reallocatedSectors << "\n";
        }
    }

    // 备份任务
    if(auto* backup = dynamic_cast<CBackupManager*>(m_app->FindModule("backup"))) {
        out << "# HELP linas_backup_tasks 备份任务数量\n# TYPE linas_backup_tasks gauge\n";
        out << "linas_backup_tasks " << backup->ListTasks().size() << "\n";
        out << "# HELP linas_backup_last_run_timestamp 任务上次执行时间（unix 秒）\n"
               "# TYPE linas_backup_last_run_timestamp gauge\n";
        out << "# HELP linas_backup_last_copied 上次复制文件数\n"
               "# TYPE linas_backup_last_copied gauge\n";
        out << "# HELP linas_backup_last_error 上次是否失败（1=失败）\n"
               "# TYPE linas_backup_last_error gauge\n";
        for(const auto& t : backup->ListTasks()) {
            out << "linas_backup_last_run_timestamp{task=\"" << t.name << "\"} " << t.lastRun
                << "\n";
            out << "linas_backup_last_copied{task=\"" << t.name << "\"} " << t.lastCopied
                << "\n";
            out << "linas_backup_last_error{task=\"" << t.name << "\"} "
                << (t.lastError.empty() ? 0 : 1) << "\n";
        }
    }

    // HTTP 请求计数
    out << "# HELP linas_http_requests_total HTTP 请求数（按方法/归一化路径/状态）\n"
           "# TYPE linas_http_requests_total counter\n";
    for(const auto& kv : m_reqCounts) {
        const size_t p1 = kv.first.find('|');
        const size_t p2 = kv.first.find('|', p1 + 1);
        if(p1 == std::string::npos || p2 == std::string::npos)
            continue;
        out << "linas_http_requests_total{method=\"" << kv.first.substr(0, p1)
            << "\",path=\"" << kv.first.substr(p1 + 1, p2 - p1 - 1)
            << "\",status=\"" << kv.first.substr(p2 + 1) << "\"} " << kv.second << "\n";
    }

    const std::string body = out.str();
    response.SetHeader("Content-Type", "text/plain; version=0.0.4; charset=utf-8");
    response.End(body);
}

void CApiServer::HandleSettings(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                                uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    (void)query;

    auto jsonNumber = [&msg](const char* key, int fallback) -> int {
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr)
            return fallback;
        cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
        int value = cJSON_IsNumber(item) ? static_cast<int>(item->valuedouble) : fallback;
        cJSON_Delete(body);
        return value;
    };
    auto jsonText = [&msg](const char* key) -> std::string {
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr)
            return "";
        cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
        std::string value = cJSON_IsString(item) ? item->valuestring : "";
        cJSON_Delete(body);
        return value;
    };
    auto hasField = [&msg](const char* key) -> bool {
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr)
            return false;
        const bool found = cJSON_GetObjectItemCaseSensitive(body, key) != nullptr;
        cJSON_Delete(body);
        return found;
    };

    if(msg.method == METHOD::GET) {
        CConfig::Reload();                       // 以磁盘上的当前值为准
        cJSON* root = cJSON_CreateObject();
        cJSON* media = cJSON_CreateObject();
        cJSON_AddStringToObject(media, "scanDir", CConfig::Get("Media", "scanDir", "./media").c_str());
        cJSON_AddNumberToObject(media, "scanInterval", CConfig::GetInt("Media", "scanInterval", 300));
        cJSON_AddBoolToObject(media, "incremental", CConfig::GetBool("Media", "incremental", true));
        cJSON_AddNumberToObject(media, "thumbSize", CConfig::GetInt("Media", "thumbSize", 320));
        cJSON_AddStringToObject(media, "thumbDir", CConfig::Get("Media", "thumbDir", "./data/thumbs").c_str());
        cJSON_AddItemToObject(root, "media", media);

        cJSON* storage = cJSON_CreateObject();
        cJSON_AddNumberToObject(storage, "pollInterval", CConfig::GetInt("Storage", "pollInterval", 30));
        cJSON_AddNumberToObject(storage, "smartInterval", CConfig::GetInt("Storage", "smartInterval", 0));
        cJSON_AddItemToObject(root, "storage", storage);

        cJSON* web = cJSON_CreateObject();
        cJSON_AddNumberToObject(web, "sessionTtl", CConfig::GetInt("Web", "sessionTtl", 86400));
        cJSON_AddItemToObject(root, "web", web);

        cJSON* authObj = cJSON_CreateObject();
        cJSON_AddNumberToObject(authObj, "auditRetentionDays",
                                CConfig::GetInt("Auth", "auditRetentionDays", 90));
        cJSON_AddNumberToObject(authObj, "minPasswordLength",
                                CConfig::GetInt("Auth", "minPasswordLength", 8));
        cJSON_AddBoolToObject(authObj, "requireStrongPassword",
                              CConfig::GetBool("Auth", "requireStrongPassword", false));
        cJSON_AddItemToObject(root, "auth", authObj);

        // 需重启才能生效的设置（只读展示）
        cJSON* restart = cJSON_CreateObject();
        cJSON* share = cJSON_CreateObject();
        cJSON_AddNumberToObject(share, "ftpPort", CConfig::GetInt("Share", "ftpPort", 2121));
        cJSON_AddNumberToObject(share, "webdavPort", CConfig::GetInt("Share", "webdavPort", 8081));
        cJSON_AddNumberToObject(share, "sftpPort", CConfig::GetInt("Share", "sftpPort", 2022));
        cJSON_AddNumberToObject(share, "smbPort", CConfig::GetInt("Share", "smbPort", 445));
        cJSON_AddItemToObject(restart, "share", share);
        cJSON* webR = cJSON_CreateObject();
        cJSON_AddNumberToObject(webR, "port", m_port);
        cJSON_AddItemToObject(restart, "web", webR);
        cJSON* live = cJSON_CreateObject();
        bool haveLive = false;
        if(auto* shareMod = dynamic_cast<CShareManager*>(m_app->FindModule("share"))) {
            for(const auto& kv : shareMod->LivePorts()) {
                cJSON_AddNumberToObject(live, kv.first.c_str(), kv.second);
                haveLive = true;
            }
        } else {
            // 读取 share 进程写回的生效端口（跨进程）
            std::ifstream in(CShareManager::StateFilePath(CConfig::File()));
            std::string line;
            while(std::getline(in, line)) {
                const size_t eq = line.find('=');
                if(eq == std::string::npos || line.rfind("seen", 0) == 0)
                    continue;
                cJSON_AddNumberToObject(live, line.substr(0, eq).c_str(),
                                        std::atoi(line.c_str() + eq + 1));
                haveLive = true;
            }
        }
        if(haveLive)
            cJSON_AddItemToObject(restart, "shareLive", live);
        else
            cJSON_Delete(live);
        cJSON_AddItemToObject(root, "restartRequired", restart);

        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(msg.method != METHOD::POST) {
        SendError(response, 405, "method not allowed");
        return;
    }

    // 收集变更（仅接受白名单字段）
    std::vector<CConfigWriter::SectionValues> values;
    std::vector<std::string> changed;
    CConfigWriter::SectionValues mediaValues{"Media", {}};
    CConfigWriter::SectionValues storageValues{"Storage", {}};
    CConfigWriter::SectionValues webValues{"Web", {}};
    std::string error;

    if(hasField("scanDir") || hasField("scanInterval") || hasField("incremental")
       || hasField("thumbSize")) {
        auto* media = dynamic_cast<CMediaLibrary*>(m_app->FindModule("media"));
        CConfig::Reload();
        const std::string scanDir = hasField("scanDir") ? jsonText("scanDir")
                                                        : CConfig::Get("Media", "scanDir", "./media");
        const int interval = hasField("scanInterval") ? jsonNumber("scanInterval", 300)
                                                      : CConfig::GetInt("Media", "scanInterval", 300);
        const int thumbSize = hasField("thumbSize") ? jsonNumber("thumbSize", 320)
                                                    : CConfig::GetInt("Media", "thumbSize", 320);
        bool incremental = hasField("incremental")
                               ? jsonNumber("incremental", 1) != 0
                               : CConfig::GetBool("Media", "incremental", true);
        if(scanDir.empty()) {
            SendError(response, 400, "scanDir 不能为空");
            return;
        }
        if(interval < 0 || interval > 86400) {
            SendError(response, 400, "scanInterval 需为 0-86400 秒");
            return;
        }
        if(thumbSize < 0 || thumbSize > 4096) {
            SendError(response, 400, "thumbSize 需为 0-4096 像素");
            return;
        }
        std::error_code ec;
        if(!fs::exists(scanDir, ec) || !fs::is_directory(scanDir, ec)) {
            SendError(response, 400, "scanDir 不存在或不是目录");
            return;
        }
        mediaValues.second = {{"scanDir", scanDir},
                              {"scanInterval", std::to_string(interval)},
                              {"incremental", incremental ? "true" : "false"},
                              {"thumbSize", std::to_string(thumbSize)}};
        changed.push_back("media");
        values.push_back(mediaValues);
        if(media == nullptr)
            changed.push_back("media（本进程未加载，已写配置，其它进程重启后生效）");
    }

    if(hasField("pollInterval") || hasField("smartInterval")) {
        CConfig::Reload();
        const int poll = hasField("pollInterval") ? jsonNumber("pollInterval", 30)
                                                  : CConfig::GetInt("Storage", "pollInterval", 30);
        const int smart = hasField("smartInterval") ? jsonNumber("smartInterval", 0)
                                                    : CConfig::GetInt("Storage", "smartInterval", 0);
        if(poll < 0 || poll > 86400 || smart < 0 || smart > 86400) {
            SendError(response, 400, "周期需为 0-86400 秒");
            return;
        }
        storageValues.second = {{"pollInterval", std::to_string(poll)},
                                {"smartInterval", std::to_string(smart)}};
        changed.push_back("storage");
        values.push_back(storageValues);
    }

    if(hasField("sessionTtl")) {
        const int ttl = jsonNumber("sessionTtl", m_sessionTtl);
        if(ttl < 60 || ttl > 30 * 86400) {
            SendError(response, 400, "sessionTtl 需为 60 秒 - 30 天");
            return;
        }
        webValues.second = {{"sessionTtl", std::to_string(ttl)}};
        changed.push_back("web");
        values.push_back(webValues);
    }

    CConfigWriter::SectionValues authValues{"Auth", {}};
    if(hasField("auditRetentionDays")) {
        const int days = jsonNumber("auditRetentionDays", 90);
        if(days < 0 || days > 3650) {
            SendError(response, 400, "审计保留期需为 0-3650 天");
            return;
        }
        authValues.second.push_back({"auditRetentionDays", std::to_string(days)});
    }
    if(hasField("minPasswordLength")) {
        const int len = jsonNumber("minPasswordLength", 8);
        if(len < 4 || len > 128) {
            SendError(response, 400, "口令最小长度需为 4-128");
            return;
        }
        authValues.second.push_back({"minPasswordLength", std::to_string(len)});
    }
    if(hasField("requireStrongPassword")) {
        authValues.second.push_back({"requireStrongPassword",
                                     jsonNumber("requireStrongPassword", 0) != 0 ? "true" : "false"});
    }
    if(!authValues.second.empty()) {
        changed.push_back("auth");
        values.push_back(authValues);
    }

    if(values.empty()) {
        SendError(response, 400, "没有可修改的字段");
        return;
    }
    if(!CConfigWriter::SetValues(CConfig::File(), values, error)) {
        AuditAdmin("settings.update", "config", false, error);
        SendError(response, 500, error.c_str());
        return;
    }

    // 热应用
    if(auto* media = dynamic_cast<CMediaLibrary*>(m_app->FindModule("media")))
        media->ReloadSettings(error);
    if(auto* storage = dynamic_cast<CStorageManager*>(m_app->FindModule("storage")))
        storage->ReloadSettings(error);
    m_sessionTtl = CConfig::GetInt("Web", "sessionTtl", m_sessionTtl);
    if(!authValues.second.empty()) {
        if(auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"))) {
            CConfig::Reload();
            auth->SetAuditRetentionDays(CConfig::GetInt("Auth", "auditRetentionDays", 90));
            const int removed = auth->PruneAudit(auth->AuditRetentionDays());
            if(removed > 0)
                LINAS_INFO("审计保留期调整：清理 %d 条历史记录", removed);
        }
    }

    std::string joined;
    for(const auto& c : changed) {
        if(!joined.empty())
            joined += ",";
        joined += c;
    }
    AuditAdmin("settings.update", "config", true, "字段: " + joined);
    LINAS_INFO("运行时设置已更新: %s", joined.c_str());

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "result", "updated");
    cJSON* applied = cJSON_CreateArray();
    for(const auto& c : changed)
        cJSON_AddItemToArray(applied, cJSON_CreateString(c.c_str()));
    cJSON_AddItemToObject(root, "applied", applied);
    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::AuditAdmin(const std::string& action, const std::string& target, bool ok,
                            const std::string& detail) {
    if(auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth")))
        auth->Audit(m_currentUser, action, target, ok, detail, m_clientIp);
}

void CApiServer::HandleAuditExport(const std::string& query,
                                   uvNetPlus::Http::CHttpResponse& response) {
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }
    const int64_t from = static_cast<int64_t>(QueryInt(query, "from", 0));
    int limit = QueryInt(query, "limit", 10000);
    if(limit <= 0 || limit > 100000)
        limit = 10000;
    const auto rows = auth->ListAuditRange(from, limit);

    auto csvField = [](const std::string& value) {
        std::string out = "\"";
        for(char c : value) {
            if(c == '"')
                out += "\"\"";
            else if(c == '\n' || c == '\r')
                out += ' ';
            else
                out += c;
        }
        out += '"';
        return out;
    };

    std::string csv = "\xEF\xBB\xBF";                  // UTF-8 BOM，便于 Excel 直接打开
    csv += "ts,time,user,ip,action,target,ok,detail\n";
    for(const auto& e : rows) {
        char stamp[32] = {0};
        std::time_t t = static_cast<std::time_t>(e.ts);
        std::tm tm{};
        localtime_r(&t, &tm);
        std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm);
        csv += std::to_string(e.ts) + "," + csvField(stamp) + "," + csvField(e.user) + ","
               + csvField(e.ip) + "," + csvField(e.action) + "," + csvField(e.target) + ","
               + (e.ok ? "1" : "0") + "," + csvField(e.detail) + "\n";
    }

    AuditAdmin("audit.export", "audit_log", true,
               "导出 " + std::to_string(rows.size()) + " 条" + (from > 0 ? "（from=" + std::to_string(from) + "）" : ""));
    SendBinary(response, 200, "text/csv; charset=utf-8", csv,
               "Content-Disposition: attachment; filename=\"linas-audit.csv\"\r\n");
}

void CApiServer::HandleAuditPrune(uvNetPlus::Http::CHttpResponse& response) {
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }
    const int days = auth->AuditRetentionDays();
    const int removed = auth->PruneAudit(days);
    AuditAdmin("audit.prune", "audit_log", true,
               "保留 " + std::to_string(days) + " 天，清理 " + std::to_string(removed) + " 条");
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddNumberToObject(root, "retentionDays", days);
    cJSON_AddNumberToObject(root, "removed", removed);
    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::HandleAudit(const std::string& query, uvNetPlus::Http::CHttpResponse& response) {
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }
    const int limit = QueryInt(query, "limit", 100);
    const int offset = QueryInt(query, "offset", 0);
    const std::string userFilter = UrlDecode(QueryValue(query, "user"));
    cJSON* root = cJSON_CreateArray();
    for(const auto& e : auth->ListAudit(limit, offset, userFilter)) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "ts", static_cast<double>(e.ts));
        cJSON_AddStringToObject(item, "user", e.user.c_str());
        cJSON_AddStringToObject(item, "ip", e.ip.c_str());
        cJSON_AddStringToObject(item, "action", e.action.c_str());
        cJSON_AddStringToObject(item, "target", e.target.c_str());
        cJSON_AddBoolToObject(item, "ok", e.ok);
        cJSON_AddStringToObject(item, "detail", e.detail.c_str());
        cJSON_AddItemToArray(root, item);
    }
    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::SampleMetrics() {
    CMetadataStore::MetricSample sample;
    sample.ts = static_cast<int64_t>(std::time(nullptr));
    sample.mediaFiles = m_store.CountMedia();
    sample.mediaBytes = m_store.TotalMediaBytes();
    if(auto* storage = dynamic_cast<CStorageManager*>(m_app->FindModule("storage"))) {
        for(const auto& disk : storage->Disks()) {
            sample.diskTotal += disk.totalBytes;
            sample.diskUsed += (disk.totalBytes - disk.freeBytes);
        }
    }
    m_store.AddMetricSample(sample);

    // 健康降级边沿：仅在 ok → degraded 的状态变化时通知一次
    {
        cJSON* health = cJSON_CreateObject();
        HealthSummary(health);
        cJSON* status = cJSON_GetObjectItemCaseSensitive(health, "status");
        const bool degraded = cJSON_IsString(status)
                              && std::string(status->valuestring) == "degraded";
        if(degraded && !m_lastDegraded) {
            std::string issues;
            cJSON* list = cJSON_GetObjectItemCaseSensitive(health, "issues");
            const int count = cJSON_GetArraySize(list);
            for(int i = 0; i < count; ++i) {
                cJSON* item = cJSON_GetArrayItem(list, i);
                if(cJSON_IsString(item)) {
                    if(!issues.empty())
                        issues += "；";
                    issues += item->valuestring;
                }
            }
            CNotifier::Instance().Notify("存储/备份状态降级", issues, "warn");
        }
        m_lastDegraded = degraded;
        cJSON_Delete(health);
    }

    // 卷用量（按卷所在文件系统；与硬配额口径一致，开销恒定）
    if(auto* storage = dynamic_cast<CStorageManager*>(m_app->FindModule("storage"))) {
        for(const auto& volume : storage->ListVolumes()) {
            std::error_code ec;
            const auto space = fs::space(volume.path, ec);
            if(ec)
                continue;
            const uint64_t used = space.capacity > space.available
                                      ? space.capacity - space.available : 0;
            storage->AddVolumeSample(volume.name, used, space.capacity);
        }
    }
    if(m_metricRetentionDays > 0) {
        const int64_t cutoff = sample.ts - static_cast<int64_t>(m_metricRetentionDays) * 86400;
        m_store.PruneMetricSamples(cutoff);
        if(auto* storage = dynamic_cast<CStorageManager*>(m_app->FindModule("storage")))
            storage->PruneVolumeSamples(cutoff);
    }
}

void CApiServer::HandleMetricHistory(const std::string& query,
                                     uvNetPlus::Http::CHttpResponse& response) {
    int hours = QueryInt(query, "hours", 24);
    if(hours < 1 || hours > 24 * 30)
        hours = 24;
    const std::string scope = QueryValue(query, "scope");
    const std::string volumeName = UrlDecode(QueryValue(query, "name"));
    int points = QueryInt(query, "points", 60);
    if(points < 5 || points > 500)
        points = 60;

    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    const int64_t from = now - static_cast<int64_t>(hours) * 3600;
    if(scope == "volume") {
        if(volumeName.empty()) {
            SendError(response, 400, "缺少 name");
            return;
        }
        auto* storage = dynamic_cast<CStorageManager*>(m_app->FindModule("storage"));
        if(storage == nullptr) {
            SendError(response, 503, "storage module not available");
            return;
        }
        const auto raw = storage->ListVolumeSamples(volumeName, from);
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "volume", volumeName.c_str());
        cJSON_AddNumberToObject(root, "from", static_cast<double>(from));
        cJSON_AddNumberToObject(root, "to", static_cast<double>(now));
        cJSON* series = cJSON_CreateArray();
        for(const auto& item : raw) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddNumberToObject(node, "ts", static_cast<double>(item.ts));
            cJSON_AddNumberToObject(node, "used", static_cast<double>(item.used));
            cJSON_AddNumberToObject(node, "total", static_cast<double>(item.total));
            cJSON_AddItemToArray(series, node);
        }
        cJSON_AddItemToObject(root, "series", series);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    std::vector<MetricPoint> samples;
    for(const auto& s : m_store.ListMetricSamples(from)) {
        MetricPoint p;
        p.ts = s.ts;
        p.mediaFiles = s.mediaFiles;
        p.mediaBytes = s.mediaBytes;
        p.diskUsed = s.diskUsed;
        p.diskTotal = s.diskTotal;
        samples.push_back(p);
    }
    const auto seriesPoints = BucketMetricSamples(samples, from, now, points);

    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "from", static_cast<double>(from));
    cJSON_AddNumberToObject(root, "to", static_cast<double>(now));
    cJSON_AddNumberToObject(root, "interval", static_cast<double>(m_metricInterval));
    cJSON* series = cJSON_CreateArray();
    for(const auto& p : seriesPoints) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "ts", static_cast<double>(p.ts));
        cJSON_AddNumberToObject(item, "mediaFiles", static_cast<double>(p.mediaFiles));
        cJSON_AddNumberToObject(item, "mediaBytes", static_cast<double>(p.mediaBytes));
        cJSON_AddNumberToObject(item, "diskUsed", static_cast<double>(p.diskUsed));
        cJSON_AddNumberToObject(item, "diskTotal", static_cast<double>(p.diskTotal));
        cJSON_AddItemToArray(series, item);
    }
    cJSON_AddItemToObject(root, "series", series);
    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::HandleSystem(uvNetPlus::Http::CHttpResponse& response)
{
    CConfig::Reload();                 // 配置摘要以磁盘当前值为准
    const auto uptime = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - m_started).count();

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "app", m_app->Name().c_str());
    cJSON_AddStringToObject(root, "version", Version());
    cJSON_AddNumberToObject(root, "uptime", static_cast<double>(uptime));
    cJSON_AddStringToObject(root, "host", m_host.c_str());
    cJSON_AddNumberToObject(root, "port", m_port);
    cJSON_AddBoolToObject(root, "authRequired", m_authRequired);

    // 本进程已加载的模块（决定本进程实际提供哪些服务）
    cJSON* modules = cJSON_CreateArray();
    for(const auto& name : m_app->ModuleNames())
        cJSON_AddItemToArray(modules, cJSON_CreateString(name.c_str()));
    cJSON_AddItemToObject(root, "modules", modules);

    // 数据库结构版本（各模块自报）
    {
        cJSON* schema = cJSON_CreateObject();
        {
            CDatabase db;
            if(db.Open(CApplication::DatabaseConfig())) {
                for(const auto& kv : CSchema::All(db))
                    cJSON_AddNumberToObject(schema, kv.first.c_str(), kv.second);
            }
        }
        cJSON_AddItemToObject(root, "schema", schema);
    }

    // 配置摘要（只读展示；改配置请编辑 conf 后重启对应程序）
    cJSON* config = cJSON_CreateObject();
    const DbConfig db = CApplication::DatabaseConfig();
    cJSON_AddStringToObject(config, "database", db.Describe().c_str());
    cJSON_AddStringToObject(config, "logFile", m_app->LogFilePath().c_str());

    cJSON* media = cJSON_CreateObject();
    cJSON_AddStringToObject(media, "scanDir", CConfig::Get("Media", "scanDir", "./media").c_str());
    cJSON_AddNumberToObject(media, "scanInterval",
                            CConfig::GetInt("Media", "scanInterval", 300));
    cJSON_AddNumberToObject(media, "thumbSize", CConfig::GetInt("Media", "thumbSize", 320));
    cJSON_AddBoolToObject(media, "incremental", CConfig::GetBool("Media", "incremental", true));
    cJSON_AddItemToObject(config, "media", media);

    cJSON* share = cJSON_CreateObject();
    cJSON_AddBoolToObject(share, "enable", CConfig::GetBool("Share", "enable", true));
    cJSON_AddNumberToObject(share, "ftpPort", CConfig::GetInt("Share", "ftpPort", 2121));
    cJSON_AddNumberToObject(share, "webdavPort", CConfig::GetInt("Share", "webdavPort", 8081));
    cJSON_AddNumberToObject(share, "sftpPort", CConfig::GetInt("Share", "sftpPort", 2022));
    cJSON_AddNumberToObject(share, "smbPort", CConfig::GetInt("Share", "smbPort", 445));
    cJSON_AddBoolToObject(share, "smbEncrypt", CConfig::GetBool("Share", "smbEncrypt", false));
    cJSON_AddBoolToObject(share, "smbOplocks", CConfig::GetBool("Share", "smbOplocks", false));
    cJSON_AddBoolToObject(share, "smbLeases", CConfig::GetBool("Share", "smbLeases", false));
    cJSON_AddBoolToObject(share, "smbCompress", CConfig::GetBool("Share", "smbCompress", false));
    cJSON_AddBoolToObject(share, "smbIpc", CConfig::GetBool("Share", "smbIpc", false));
    cJSON_AddStringToObject(share, "smbDomain",
                            CConfig::Get("Share", "smbDomain", "WORKGROUP").c_str());
    cJSON_AddBoolToObject(share, "discover", CConfig::GetBool("Share", "discover", false));
    cJSON_AddNumberToObject(share, "wsdPort", CConfig::GetInt("Share", "wsdPort", 3702));
    cJSON_AddNumberToObject(share, "nbnsPort", CConfig::GetInt("Share", "nbnsPort", 137));
    cJSON_AddItemToObject(config, "share", share);

    cJSON* web = cJSON_CreateObject();
    cJSON_AddStringToObject(web, "staticDir", m_staticDir.c_str());
    cJSON_AddNumberToObject(web, "sessionTtl", m_sessionTtl);
    cJSON_AddItemToObject(config, "web", web);
    cJSON_AddItemToObject(root, "config", config);

    // 运行时概览：磁盘 / 存储池卷 / 媒体库
    cJSON* runtime = cJSON_CreateObject();
    cJSON_AddNumberToObject(runtime, "media", static_cast<double>(m_store.CountMedia()));
    if(auto* storage = dynamic_cast<CStorageManager*>(m_app->FindModule("storage"))) {
        cJSON* disks = cJSON_CreateArray();
        for(const auto& disk : storage->Disks()) {
            cJSON* d = cJSON_CreateObject();
            cJSON_AddStringToObject(d, "mountPoint", disk.mountPoint.c_str());
            cJSON_AddNumberToObject(d, "total", static_cast<double>(disk.totalBytes));
            cJSON_AddNumberToObject(d, "free", static_cast<double>(disk.freeBytes));
            cJSON_AddItemToArray(disks, d);
        }
        cJSON_AddItemToObject(runtime, "disks", disks);
        cJSON_AddNumberToObject(runtime, "pools", static_cast<double>(storage->ListPools().size()));
        cJSON_AddNumberToObject(runtime, "volumes",
                                static_cast<double>(storage->ListVolumes().size()));
    }
    cJSON_AddItemToObject(root, "runtime", runtime);

    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::HandleLogs(const std::string& query, uvNetPlus::Http::CHttpResponse& response)
{
    int lines = QueryInt(query, "lines", 200);
    if(lines <= 0)
        lines = 200;
    if(lines > 500)
        lines = 500;                    // 限制返回量

    const std::string logFile = m_app->LogFilePath();
    if(logFile.empty()) {
        SendError(response, 503, "log file not configured");
        return;
    }
    std::ifstream in(logFile, std::ios::binary);
    if(!in.is_open()) {
        SendError(response, 404, "log file not found");
        return;
    }
    // 从文件尾向前扫描取最后 lines 行（避免整文件读入内存）
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    const std::streamoff window = 256 * 1024;   // 最多回看 256 KiB
    const std::streamoff begin = size > window ? size - window : 0;
    in.seekg(begin);
    std::string buf(static_cast<size_t>(size - begin), '\0');
    in.read(&buf[0], static_cast<std::streamsize>(buf.size()));
    buf.resize(static_cast<size_t>(in.gcount()));

    std::vector<std::string> all;
    std::string cur;
    for(char c : buf) {
        if(c == '\n') {
            all.push_back(cur);
            cur.clear();
        } else if(c != '\r') {
            cur.push_back(c);
        }
    }
    if(!cur.empty())
        all.push_back(cur);
    const size_t from = all.size() > static_cast<size_t>(lines)
                            ? all.size() - static_cast<size_t>(lines) : 0;

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "file", logFile.c_str());
    cJSON_AddNumberToObject(root, "total", static_cast<double>(all.size()));
    cJSON_AddBoolToObject(root, "truncated", begin > 0);
    cJSON* arr = cJSON_CreateArray();
    for(size_t i = from; i < all.size(); ++i)
        cJSON_AddItemToArray(arr, cJSON_CreateString(all[i].c_str()));
    cJSON_AddItemToObject(root, "lines", arr);
    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::HandleShares(uvNetPlus::Http::CHttpResponse& response)
{
    // 以**磁盘上的当前配置**为准（写回共享/设置后本进程快照可能滞后）
    CConfig::Reload();
    // 本进程可能未加载 share 模块；同时给出逐服务可见性派生
    std::vector<std::string> names;
    {
        const std::string list = CConfig::Get("Share", "shares", "");
        std::string cur;
        for(char c : list) {
            if(c == ',') {
                if(!cur.empty()) names.push_back(cur);
                cur.clear();
            } else if(!std::isspace(static_cast<unsigned char>(c))) {
                cur.push_back(c);
            }
        }
        if(!cur.empty())
            names.push_back(cur);
    }

    auto splitList = [](const std::string& text) {
        std::vector<std::string> out;
        std::string cur;
        for(char c : text) {
            if(c == ',') {
                if(!cur.empty()) out.push_back(cur);
                cur.clear();
            } else if(!std::isspace(static_cast<unsigned char>(c))) {
                cur.push_back(c);
            }
        }
        if(!cur.empty())
            out.push_back(cur);
        return out;
    };

    cJSON* root = cJSON_CreateArray();
    for(const auto& name : names) {
        const std::string section = "Share." + name;
        const std::string path = CConfig::Get(section, "path", "");
        if(path.empty())
            continue;
        const bool writable = CConfig::GetBool(section, "writable", true);
        const auto roles = splitList(CConfig::Get(section, "roles", ""));
        const auto users = splitList(CConfig::Get(section, "users", ""));
        const auto services = splitList(CConfig::Get(section, "services", ""));
        auto exposed = [&services](const std::string& svc) {
            if(services.empty())
                return true;
            for(const auto& s : services)
                if(s == svc)
                    return true;
            return false;
        };

        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "name", name.c_str());
        cJSON_AddStringToObject(item, "path", path.c_str());
        cJSON_AddBoolToObject(item, "writable", writable);
        cJSON_AddBoolToObject(item, "smbEncrypt",
                              CConfig::GetBool(section, "smbEncrypt", false));
        std::error_code ec;
        cJSON_AddBoolToObject(item, "pathExists", fs::exists(path, ec));
        cJSON* r = cJSON_CreateArray();
        for(const auto& v : roles) cJSON_AddItemToArray(r, cJSON_CreateString(v.c_str()));
        cJSON_AddItemToObject(item, "roles", r);
        cJSON* u = cJSON_CreateArray();
        for(const auto& v : users) cJSON_AddItemToArray(u, cJSON_CreateString(v.c_str()));
        cJSON_AddItemToObject(item, "users", u);
        cJSON* s = cJSON_CreateArray();
        for(const auto& v : services) cJSON_AddItemToArray(s, cJSON_CreateString(v.c_str()));
        cJSON_AddItemToObject(item, "services", s);
        cJSON* vis = cJSON_CreateObject();   // 逐服务可见性（L3）
        cJSON_AddBoolToObject(vis, "ftp", exposed("ftp"));
        cJSON_AddBoolToObject(vis, "webdav", exposed("webdav"));
        cJSON_AddBoolToObject(vis, "smb", exposed("smb"));
        cJSON_AddBoolToObject(vis, "sftp", exposed("sftp"));
        cJSON_AddItemToObject(item, "visible", vis);
        cJSON_AddItemToArray(root, item);
    }
    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::HandleUsers(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                             const std::string& query, uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    (void)path;

    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }

    if(msg.method == METHOD::GET) {
        cJSON* root = cJSON_CreateArray();
        for(const auto& user : auth->ListUsers()) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddNumberToObject(item, "id", user.id);
            cJSON_AddStringToObject(item, "name", user.name.c_str());
            cJSON_AddStringToObject(item, "role", user.role.c_str());
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(msg.method == METHOD::POST && (path == "/api/users/password"
                                      || path == "/api/users/role")) {
        // 管理员重置口令 / 改角色
        const std::string target = JsonString(msg.content, "username");
        if(target.empty()) {
            SendError(response, 400, "缺少 username");
            return;
        }
        if(path == "/api/users/password") {
            const std::string password = JsonString(msg.content, "password");
            if(password.empty()) {
                SendError(response, 400, "缺少 password");
                return;
            }
            std::string error;
            if(!auth->SetPassword(target, password, error)) {
                AuditAdmin("user.password.reset", target, false, error);
                SendError(response, 400, error.empty() ? "重置失败" : error.c_str());
                return;
            }
            // 改密后吊销该用户全部会话（含其 API Token 之外的会话）
            const int revoked = auth->RevokeUserSessions(target);
            AuditAdmin("user.password.reset", target, true,
                       "吊销会话 " + std::to_string(revoked) + " 个");
            SendOk(response, 200, "password reset");
            return;
        }
        const std::string role = JsonString(msg.content, "role");
        std::string error;
        if(!auth->UpdateUserRole(target, role, error)) {
            AuditAdmin("user.role", target, false, error);
            SendError(response, 400, error.empty() ? "修改失败" : error.c_str());
            return;
        }
        AuditAdmin("user.role", target, true, "角色 " + role + "（会话已吊销）");
        SendOk(response, 200, "role updated");
        return;
    }

    if(msg.method == METHOD::POST) {
        std::string name = JsonString(msg.content, "username");
        std::string password = JsonString(msg.content, "password");
        std::string role = JsonString(msg.content, "role");
        if(role.empty())
            role = "user";
        if(name.empty() || password.empty()) {
            SendError(response, 400, "username/password required");
            return;
        }
        std::string createError;
        if(auth->CreateUser(name, password, role, true, createError)) {
            AuditAdmin("user.create", name, true, "角色 " + role);
            SendOk(response, 201, "created");
        }
        else {
            if(createError.empty())
                createError = "创建失败";
            AuditAdmin("user.create", name, false, createError);
            SendError(response, 400, createError.c_str());
        }
        return;
    }

    if(msg.method == METHOD::DEL) {
        const std::string removed = UrlDecode(QueryValue(query, "name"));
        if(auth->RemoveUser(removed)) {
            AuditAdmin("user.remove", removed, true);
            SendOk(response, 200, "removed");
        }
        else
            SendError(response, 404, "not found");
        return;
    }

    SendError(response, 405, "method not allowed");
}

void CApiServer::HandleStorage(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                               const std::string& query, uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;

    auto* storage = dynamic_cast<CStorageManager*>(m_app->FindModule("storage"));
    if(storage == nullptr) {
        SendError(response, 503, "storage module not available");
        return;
    }

    auto jsonField = [&msg](const char* key) -> std::string {
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr)
            return "";
        cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
        std::string value = cJSON_IsString(item) ? item->valuestring : "";
        cJSON_Delete(body);
        return value;
    };

    // ---- 存储池 ----
    if(path == "/api/storage/pools") {
        if(msg.method == METHOD::GET) {
            cJSON* root = cJSON_CreateArray();
            for(const auto& pool : storage->ListPools()) {
                cJSON* item = cJSON_CreateObject();
                cJSON_AddNumberToObject(item, "id", pool.id);
                cJSON_AddStringToObject(item, "name", pool.name.c_str());
                cJSON_AddStringToObject(item, "path", pool.path.c_str());
                cJSON_AddNumberToObject(item, "total", static_cast<double>(pool.totalBytes));
                cJSON_AddNumberToObject(item, "free", static_cast<double>(pool.freeBytes));
                cJSON_AddItemToArray(root, item);
            }
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        if(msg.method == METHOD::POST) {
            if(storage->CreatePool(jsonField("name"), jsonField("path"))) {
                AuditAdmin("pool.create", jsonField("name"), true, jsonField("path"));
                SendOk(response, 201, "created");
            }
            else
                SendError(response, 400, "create failed");
            return;
        }
        if(msg.method == METHOD::DEL) {
            const std::string pool = UrlDecode(QueryValue(query, "name"));
            if(storage->RemovePool(pool)) {
                AuditAdmin("pool.remove", pool, true);
                SendOk(response, 200, "removed");
            }
            else
                SendError(response, 404, "not found");
            return;
        }
    }

    // ---- 存储卷 ----
    if(path == "/api/storage/volumes") {
        if(msg.method == METHOD::GET) {
            cJSON* root = cJSON_CreateArray();
            for(const auto& volume : storage->ListVolumes()) {
                cJSON* item = cJSON_CreateObject();
                cJSON_AddNumberToObject(item, "id", volume.id);
                cJSON_AddStringToObject(item, "name", volume.name.c_str());
                cJSON_AddStringToObject(item, "pool", volume.pool.c_str());
                cJSON_AddStringToObject(item, "path", volume.path.c_str());
                cJSON_AddNumberToObject(item, "total", static_cast<double>(volume.totalBytes));
                cJSON_AddNumberToObject(item, "free", static_cast<double>(volume.freeBytes));
                cJSON_AddNumberToObject(item, "quota", static_cast<double>(volume.quota));
                cJSON_AddBoolToObject(item, "enforce", volume.enforce);
                cJSON_AddNumberToObject(item, "used", static_cast<double>(volume.usedBytes));
                cJSON_AddItemToArray(root, item);
            }
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        if(msg.method == METHOD::POST) {
            if(storage->CreateVolume(jsonField("pool"), jsonField("name"), JsonUint(msg.content, "quota")))
                SendOk(response, 201, "created");
            else
                SendError(response, 400, "create failed");
            return;
        }
        if(msg.method == METHOD::DEL) {
            if(storage->RemoveVolume(UrlDecode(QueryValue(query, "name"))))
                SendOk(response, 200, "removed");
            else
                SendError(response, 404, "not found");
            return;
        }
    }

    // ---- 卷配额 ----
    if(path == "/api/storage/volumes/quota" && msg.method == METHOD::POST) {
        const bool enforce = JsonBool(msg.content, "enforce");
        if(storage->SetQuota(jsonField("name"), JsonUint(msg.content, "quota"), enforce)) {
            AuditAdmin("storage.quota", jsonField("name"), true,
                       std::string(enforce ? "硬配额 " : "配额 ")
                       + std::to_string(JsonUint(msg.content, "quota")) + " 字节");
            SendOk(response, 200, "updated");
        }
        else
            SendError(response, 404, "not found");
        return;
    }

    // ---- 卷改名 / 换池 ----
    if(path == "/api/storage/volumes/rename" && msg.method == METHOD::POST) {
        std::string error;
        if(storage->RenameVolume(jsonField("name"), jsonField("newName"), error)) {
            AuditAdmin("volume.rename", jsonField("name"), true, "→ " + jsonField("newName"));
            SendOk(response, 200, "renamed");
        }
        else
            SendError(response, 400, error.empty() ? "rename failed" : error.c_str());
        return;
    }
    if(path == "/api/storage/volumes/move" && msg.method == METHOD::POST) {
        std::string error;
        if(storage->MoveVolume(jsonField("name"), jsonField("pool"), error)) {
            AuditAdmin("volume.move", jsonField("name"), true, "→ 池 " + jsonField("pool"));
            SendOk(response, 200, "moved");
        }
        else
            SendError(response, 400, error.empty() ? "move failed" : error.c_str());
        return;
    }

    // ---- 磁盘健康汇总（读取后台采样缓存，不阻塞事件循环）----
    if(path == "/api/storage/health" && msg.method == METHOD::GET) {
        cJSON* root = cJSON_CreateArray();
        for(const auto& disk : storage->Disks()) {
            const SmartInfo info = storage->CachedSmart(disk.name);
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "device", disk.name.c_str());
            cJSON_AddStringToObject(item, "mountPoint", disk.mountPoint.c_str());
            cJSON_AddBoolToObject(item, "available", info.available);
            cJSON_AddStringToObject(item, "health",
                                    info.health.empty() ? "UNKNOWN" : info.health.c_str());
            cJSON_AddStringToObject(item, "detail", info.detail.c_str());
            if(info.temperatureC >= 0)
                cJSON_AddNumberToObject(item, "temperature", info.temperatureC);
            if(info.reallocatedSectors >= 0)
                cJSON_AddNumberToObject(item, "reallocatedSectors",
                                        static_cast<double>(info.reallocatedSectors));
            if(info.pendingSectors >= 0)
                cJSON_AddNumberToObject(item, "pendingSectors",
                                        static_cast<double>(info.pendingSectors));
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    // ---- 磁盘 SMART ----
    if(path == "/api/storage/smart" && msg.method == METHOD::GET) {
        SmartInfo info = storage->Smart(UrlDecode(QueryValue(query, "device")));
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "device", info.device.c_str());
        cJSON_AddBoolToObject(root, "available", info.available);
        cJSON_AddStringToObject(root, "health", info.health.c_str());
        cJSON_AddStringToObject(root, "detail", info.detail.c_str());
        if(info.temperatureC >= 0)
            cJSON_AddNumberToObject(root, "temperature", info.temperatureC);
        if(info.powerOnHours >= 0)
            cJSON_AddNumberToObject(root, "powerOnHours", static_cast<double>(info.powerOnHours));
        if(info.reallocatedSectors >= 0)
            cJSON_AddNumberToObject(root, "reallocatedSectors",
                                    static_cast<double>(info.reallocatedSectors));
        if(info.pendingSectors >= 0)
            cJSON_AddNumberToObject(root, "pendingSectors",
                                    static_cast<double>(info.pendingSectors));
        if(info.mediaErrors >= 0)
            cJSON_AddNumberToObject(root, "mediaErrors", static_cast<double>(info.mediaErrors));
        if(!info.model.empty())
            cJSON_AddStringToObject(root, "model", info.model.c_str());
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    // ---- 挂载/卸载 ----
    if(path == "/api/storage/mount" && msg.method == METHOD::POST) {
        std::string error;
        if(storage->Mount(jsonField("device"), jsonField("mountPoint"), jsonField("fsType"), error))
            SendOk(response, 200, "mounted");
        else
            SendError(response, 400, error.c_str());
        return;
    }
    if(path == "/api/storage/unmount" && msg.method == METHOD::POST) {
        std::string error;
        if(storage->Unmount(jsonField("mountPoint"), error))
            SendOk(response, 200, "unmounted");
        else
            SendError(response, 400, error.c_str());
        return;
    }

    SendError(response, 404, "not found");
}

void CApiServer::ServeStatic(const std::string& path, uvNetPlus::Http::CHttpResponse& response) {
    std::string rel = path;
    if(rel.empty() || rel == "/")
        rel = "/index.html";

    fs::path fp = fs::path(m_staticDir) / rel.substr(1);
    std::error_code ec;
    if(fs::is_directory(fp, ec))
        fp /= "index.html";

    if(!fs::exists(fp, ec) || !IsUnderDir(m_staticDir, fp.string())) {
        SendError(response, 404, "not found");
        return;
    }

    std::string body;
    if(!ReadFile(fp.string(), body)) {
        SendError(response, 500, "read error");
        return;
    }
    SendBinary(response, 200, MimeType(fp.string()), body);
}


/*====================== 文件管理器 ======================*/

namespace {

/** URL 编码（Content-Disposition 的 filename* 用） */
std::string UrlEncode(const std::string& in) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    for(unsigned char c : in) {
        if((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')
           || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

} // namespace

bool CApiServer::ResolveSharePath(const User& user, const std::string& shareName,
                                  const std::string& relPath, bool write, ShareDef& share,
                                  std::string& fsPath,
                                  uvNetPlus::Http::CHttpResponse& response) {
    CConfig::Reload();                          // 以磁盘配置为准（在线编辑后即时生效）
    bool found = false;
    if(shareName == "@private") {
        // 私人空间：<usersRoot>/<用户名>，只有本人能访问（其他人连根都看不到）
        const std::string usersRoot = CConfig::Get("Files", "usersRoot", "./users");
        bool safe = !user.name.empty() && user.name != "." && user.name != "..";
        for(char c : user.name) {
            const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                            || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
            if(!ok) {
                safe = false;
                break;
            }
        }
        if(usersRoot.empty() || !safe) {
            SendError(response, 403, "私人空间不可用（用户名为空/含非法字符，或未配置 [Files] usersRoot）");
            return false;
        }
        share.name = "@private";
        share.path = (fs::path(usersRoot) / user.name).string();
        share.writable = CConfig::GetBool("Files", "writable", true);
        std::error_code mkEc;
        fs::create_directories(share.path, mkEc);
        found = true;
    }
    if(!found && (shareName.empty() || shareName == "@files")) {
        // 网盘：与「共享」是两套东西 —— 单一根目录（[Files] root），任意登录用户可读写，
        // 上传时由用户自己选择/新建子目录。
        share.name = "@files";
        share.path = CConfig::Get("Files", "root", "./files");
        share.writable = CConfig::GetBool("Files", "writable", true);
        std::error_code mkEc;
        fs::create_directories(share.path, mkEc);
        found = true;
    }
    if(!found) {
        for(const auto& item : ParseSharesFromConfig()) {
            if(item.name == shareName) {
                share = item;
                found = true;
                break;
            }
        }
    }
    if(!found || !ShareAllows(user, share, "webdav")) {
        SendError(response, 404, "share not found");
        return false;
    }
    if(write && !ShareAllowsWrite(user, share, "webdav")) {
        SendError(response, 403, "read-only share");
        return false;
    }
    // 回收站目录只由回收站 API 管理：文件管理器不得写入/改动
    if(write && CShareTrash::IsTrashRelPath(relPath)) {
        SendError(response, 403, "forbidden");
        return false;
    }

    // 相对路径归一化：拒绝 .. 越界
    std::string rel = relPath;
    while(!rel.empty() && rel.front() == '/')
        rel.erase(rel.begin());
    std::error_code ec;
    const fs::path root = fs::weakly_canonical(fs::path(share.path), ec);
    if(ec) {
        SendError(response, 404, "share path invalid");
        return false;
    }
    fs::path target = rel.empty() ? root : fs::weakly_canonical(root / rel, ec);
    if(ec) {
        target = (root / rel).lexically_normal();
    }
    const std::string rootStr = root.string();
    const std::string targetStr = target.string();
    if(targetStr.size() < rootStr.size()
       || targetStr.compare(0, rootStr.size(), rootStr) != 0
       || (targetStr.size() > rootStr.size() && targetStr[rootStr.size()] != '/')) {
        SendError(response, 403, "path escapes share");
        return false;
    }
    fsPath = targetStr;
    return true;
}

void CApiServer::HandleFiles(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                             const std::string& query, uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    User user;
    if(m_authRequired && !Authorize(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    const std::string shareName = UrlDecode(QueryValue(query, "share"));
    const std::string relPath = UrlDecode(QueryValue(query, "path"));

    if(msg.method == METHOD::GET) {
        ShareDef share;
        std::string fsPath;
        if(!ResolveSharePath(user, shareName, relPath, false, share, fsPath, response))
            return;
        std::error_code ec;
        if(!fs::is_directory(fsPath, ec)) {
            SendError(response, 404, "not a directory");
            return;
        }
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "share", share.name.c_str());
        cJSON_AddStringToObject(root, "path", relPath.c_str());
        cJSON_AddBoolToObject(root, "writable", ShareAllowsWrite(user, share, "webdav"));
        cJSON* entries = cJSON_CreateArray();
        std::vector<fs::directory_entry> items;
        for(const auto& entry : fs::directory_iterator(
                fsPath, fs::directory_options::skip_permission_denied, ec)) {
            if(ec)
                break;
            items.push_back(entry);
        }
        std::sort(items.begin(), items.end(),
                  [](const fs::directory_entry& a, const fs::directory_entry& b) {
                      std::error_code e1, e2;
                      const bool da = a.is_directory(e1);
                      const bool db = b.is_directory(e2);
                      if(da != db)
                          return da;                  // 目录在前
                      return a.path().filename().string() < b.path().filename().string();
                  });
        for(const auto& entry : items) {
            std::error_code itemEc;
            const bool isDir = entry.is_directory(itemEc);
            if(!isDir && !entry.is_regular_file(itemEc))
                continue;                              // 跳过符号链接/设备等
            if(entry.path().filename().string() == CShareTrash::TrashDirName())
                continue;                              // 隐藏回收站目录
            cJSON* item = cJSON_CreateObject();
            const std::string name = entry.path().filename().string();
            cJSON_AddStringToObject(item, "name", name.c_str());
            cJSON_AddBoolToObject(item, "isDir", isDir);
            if(!isDir)
                cJSON_AddNumberToObject(item, "size",
                                        static_cast<double>(entry.file_size(itemEc)));
            const auto ft = fs::last_write_time(entry.path(), itemEc);
            if(!itemEc) {
                const auto sys = std::chrono::system_clock::now()
                                 + (ft - fs::file_time_type::clock::now());
                cJSON_AddNumberToObject(item, "mtime",
                                        static_cast<double>(std::chrono::system_clock::to_time_t(sys)));
            }
            cJSON_AddItemToArray(entries, item);
        }
        cJSON_AddItemToObject(root, "entries", entries);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(msg.method == METHOD::POST) {
        if(path == "/api/files/mkdir") {
            ShareDef share;
            std::string fsPath;
            if(!ResolveSharePath(user, shareName, relPath, true, share, fsPath, response))
                return;
            std::error_code ec;
            if(fs::exists(fsPath, ec)) {
                SendError(response, 409, "already exists");
                return;
            }
            if(!fs::create_directories(fsPath, ec) || ec) {
                SendError(response, 500, "mkdir failed");
                return;
            }
            AuditAdmin("files.mkdir", shareName + ":" + relPath, true);
            SendOk(response, 201, "created");
            return;
        }
        if(path == "/api/files/rename") {
            const std::string newName = JsonString(msg.content, "newName");
            if(newName.empty() || newName.find('/') != std::string::npos
               || newName == "." || newName == "..") {
                SendError(response, 400, "invalid newName");
                return;
            }
            ShareDef share;
            std::string fsPath;
            if(!ResolveSharePath(user, shareName, relPath, true, share, fsPath, response))
                return;
            if(relPath.empty()) {
                SendError(response, 400, "cannot rename share root");
                return;
            }
            std::error_code ec;
            const fs::path target = fs::path(fsPath).parent_path() / newName;
            if(fs::exists(target, ec)) {
                SendError(response, 409, "target exists");
                return;
            }
            fs::rename(fsPath, target, ec);
            if(ec) {
                SendError(response, 500, "rename failed");
                return;
            }
            AuditAdmin("files.rename", shareName + ":" + relPath + " -> " + newName, true);
            SendOk(response, 200, "renamed");
            return;
        }
        SendError(response, 404, "not found");
        return;
    }

    if(msg.method == METHOD::DEL) {
        ShareDef share;
        std::string fsPath;
        if(!ResolveSharePath(user, shareName, relPath, true, share, fsPath, response))
            return;
        if(relPath.empty()) {
            SendError(response, 400, "cannot delete share root");
            return;
        }
        std::error_code ec;
        if(!fs::exists(fsPath, ec)) {
            SendError(response, 404, "not found");
            return;
        }
        // 启用回收站时删除 = 移入回收站（可还原）
        if(CShareTrash::Enabled() && !CShareTrash::IsTrashPath(fsPath)) {
            std::string trashError;
            if(!CShareTrash::MoveToTrash(share, relPath, trashError)) {
                AuditAdmin("files.delete", shareName + ":" + relPath, false, trashError);
                SendError(response, 500, trashError.c_str());
                return;
            }
            AuditAdmin("files.delete", shareName + ":" + relPath, true, "移入回收站");
            cJSON* root = cJSON_CreateObject();
            cJSON_AddBoolToObject(root, "ok", true);
            cJSON_AddStringToObject(root, "result", "trashed");
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        const auto removed = fs::remove_all(fsPath, ec);
        if(ec) {
            AuditAdmin("files.delete", shareName + ":" + relPath, false, "删除失败");
            SendError(response, 500, "delete failed");
            return;
        }
        AuditAdmin("files.delete", shareName + ":" + relPath, true, "永久删除");
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddNumberToObject(root, "removed", static_cast<double>(removed));
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    SendError(response, 405, "method not allowed");
}


/*====================== 分享链接 ======================*/

namespace {

/** HTML 转义 */
std::string HtmlEscape(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for(char c : in) {
        switch(c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&#39;"; break;
        default: out.push_back(c);
        }
    }
    return out;
}

/** 解析 Cookie 中的某个键 */
std::string CookieValue(const uvNetPlus::Http::CHttpMsg& msg, const std::string& name) {
    for(const auto& kv : msg.headers) {
        if(kv.first.size() != 6)
            continue;
        std::string key = kv.first;
        for(auto& c : key)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if(key != "cookie")
            continue;
        const std::string& raw = kv.second;
        size_t pos = 0;
        while(pos < raw.size()) {
            const size_t semi = raw.find(';', pos);
            std::string item = raw.substr(pos, semi == std::string::npos ? std::string::npos
                                                                         : semi - pos);
            const size_t eq = item.find('=');
            if(eq != std::string::npos) {
                std::string key2 = item.substr(0, eq);
                while(!key2.empty() && key2.front() == ' ')
                    key2.erase(0, 1);
                if(key2 == name)
                    return item.substr(eq + 1);
            }
            if(semi == std::string::npos)
                break;
            pos = semi + 1;
        }
    }
    return std::string();
}

std::string HumanSize(uint64_t bytes) {
    static const char* kUnits[] = {"B", "KB", "MB", "GB", "TB"};
    double value = static_cast<double>(bytes);
    int unit = 0;
    while(value >= 1024.0 && unit < 4) {
        value /= 1024.0;
        ++unit;
    }
    char buf[32] = {0};
    std::snprintf(buf, sizeof(buf), unit == 0 ? "%.0f %s" : "%.1f %s", value, kUnits[unit]);
    return buf;
}

/** 发送 HTML 应答（显式带 Content-Length：长连接下必须，否则客户端等待连接关闭） */
void SendHtml(uvNetPlus::Http::CHttpResponse& response, int status, const std::string& html,
              const std::string& extraHeaders = "") {
    std::string head = "Content-Type: text/html; charset=utf-8\r\n"
                       "Content-Length: " + std::to_string(html.size()) + "\r\n"
                       + extraHeaders;
    response.statusCode = status;
    response.WriteHead(status, "", head);
    response.End(html);
}

const char* kPageHead =
    "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
    "<title>Linas 分享</title><style>"
    "body{font-family:system-ui,-apple-system,'Segoe UI',sans-serif;margin:0;background:#f6f7f9;color:#222}"
    ".wrap{max-width:900px;margin:0 auto;padding:24px 16px}"
    "h1{font-size:18px;margin:0 0 4px}.meta{color:#666;font-size:13px;margin-bottom:16px}"
    "table{width:100%;border-collapse:collapse;background:#fff;border-radius:8px;overflow:hidden;"
    "box-shadow:0 1px 3px rgba(0,0,0,.08)}"
    "th,td{padding:10px 12px;text-align:left;border-bottom:1px solid #eee;font-size:14px}"
    "th{background:#fafafa;color:#666;font-weight:500}a{color:#2563eb;text-decoration:none}"
    "a:hover{text-decoration:underline}.box{background:#fff;border-radius:8px;padding:20px;"
    "box-shadow:0 1px 3px rgba(0,0,0,.08);text-align:center}"
    "img,video{max-width:100%;max-height:70vh;border-radius:6px}"
    "audio{width:100%}.btn{display:inline-block;margin-top:14px;padding:8px 16px;background:#2563eb;"
    "color:#fff;border-radius:6px}.err{color:#b91c1c;font-size:14px;margin-bottom:12px}"
    "input[type=password]{padding:8px 10px;border:1px solid #ccc;border-radius:6px;width:220px}"
    "button{padding:8px 14px;border-radius:6px;border:1px solid #2563eb;background:#2563eb;color:#fff}"
    "</style></head><body><div class=\"wrap\">";

} // namespace

void CApiServer::HandleBootstrap(uvNetPlus::Http::CHttpMsg& msg,
                                 uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }

    if(msg.method == METHOD::GET) {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "needed", !auth->HasUsers());
        cJSON_AddNumberToObject(root, "minPasswordLength",
                                CConfig::GetInt("Auth", "minPasswordLength", 8));
        cJSON_AddBoolToObject(root, "requireStrongPassword",
                              CConfig::GetBool("Auth", "requireStrongPassword", false));
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(msg.method != METHOD::POST) {
        SendError(response, 405, "method not allowed");
        return;
    }
    if(auth->HasUsers()) {
        SendError(response, 409, "已初始化，引导已关闭");
        return;
    }
    // 安装口令：配置 [Web] bootstrapToken 后，引导必须带上它
    // （否则首次启动窗口内，任何能访问端口的人都能创建管理员）
    const std::string bootstrapToken = CConfig::Get("Web", "bootstrapToken", "");
    if(!bootstrapToken.empty()) {
        const std::string given = JsonString(msg.content, "token");
        if(given != bootstrapToken) {
            AuditAdmin("system.bootstrap", "", false, "安装口令不正确");
            SendError(response, 403, "forbidden");
            return;
        }
    }
    const std::string username = JsonString(msg.content, "username");
    const std::string password = JsonString(msg.content, "password");
    // 用户名收敛：长度上限 + 禁控制字符（登录失败会把用户名写进审计）
    if(username.size() > 64) {
        SendError(response, 400, "invalid username");
        return;
    }
    for(char c : username) {
        const unsigned char u = static_cast<unsigned char>(c);
        if(u < 0x20 || u == 0x7f) {
            SendError(response, 400, "invalid username");
            return;
        }
    }
    if(username.empty() || password.empty()) {
        SendError(response, 400, "username/password required");
        return;
    }
    std::string error;
    if(!auth->CreateUser(username, password, "admin", true, error)) {
        SendError(response, 400, error.empty() ? "创建失败" : error.c_str());
        return;
    }
    auth->Audit(username, "bootstrap", "admin", true, "首次启动创建管理员", ClientIpOf(msg));
    LINAS_INFO("首次启动引导完成：已创建管理员 %s", username.c_str());
    SendOk(response, 201, "created");
}

void CApiServer::HandleShareLinks(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                                 uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    User user;
    if(m_authRequired && !Authorize(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    const std::string path = msg.path.substr(0, msg.path.find('?'));

    if(path == "/api/share-links" && msg.method == METHOD::GET) {
        cJSON* root = cJSON_CreateArray();
        for(const auto& link : m_links.List(user.role == "admin" ? "" : user.name)) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddNumberToObject(item, "id", static_cast<double>(link.id));
            cJSON_AddStringToObject(item, "token", link.token.c_str());
            cJSON_AddStringToObject(item, "url", ("/s/" + link.token).c_str());
            cJSON_AddStringToObject(item, "share", link.share.c_str());
            cJSON_AddStringToObject(item, "path", link.path.c_str());
            cJSON_AddBoolToObject(item, "hasPassword", link.hasPassword);
            cJSON_AddNumberToObject(item, "expiresAt", static_cast<double>(link.expiresAt));
            cJSON_AddStringToObject(item, "createdBy", link.createdBy.c_str());
            cJSON_AddNumberToObject(item, "createdAt", static_cast<double>(link.createdAt));
            cJSON_AddNumberToObject(item, "downloads", static_cast<double>(link.downloads));
            cJSON_AddBoolToObject(item, "enabled", link.enabled);
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/share-links" && msg.method == METHOD::POST) {
        const std::string shareName = JsonString(msg.content, "share");
        const std::string relPath = JsonString(msg.content, "path");
        const std::string password = JsonString(msg.content, "password");
        int64_t expiresSec = 0;
        {
            cJSON* body = cJSON_Parse(msg.content.c_str());
            if(body != nullptr) {
                cJSON* item = cJSON_GetObjectItemCaseSensitive(body, "expiresSec");
                if(cJSON_IsNumber(item))
                    expiresSec = static_cast<int64_t>(item->valuedouble);
                cJSON_Delete(body);
            }
        }
        if(expiresSec < 0 || expiresSec > 365LL * 86400)
            expiresSec = 0;
        ShareDef share;
        std::string fsPath;
        if(!ResolveSharePath(user, shareName, relPath, false, share, fsPath, response))
            return;
        std::error_code ec;
        if(!fs::exists(fsPath, ec)) {
            SendError(response, 404, "path not found");
            return;
        }
        CShareLinks::Link link;
        std::string error;
        const int64_t expiresAt = expiresSec > 0
                                      ? static_cast<int64_t>(std::time(nullptr)) + expiresSec
                                      : 0;
        if(!m_links.Create(share.name, relPath, password, expiresAt, user.name, link, error)) {
            SendError(response, 500, error.c_str());
            return;
        }
        AuditAdmin("sharelink.create", share.name + ":" + (relPath.empty() ? "/" : relPath),
                   true, link.hasPassword ? "有口令" : "无口令");
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddStringToObject(root, "token", link.token.c_str());
        cJSON_AddStringToObject(root, "url", ("/s/" + link.token).c_str());
        cJSON_AddNumberToObject(root, "expiresAt", static_cast<double>(link.expiresAt));
        cJSON_AddBoolToObject(root, "hasPassword", link.hasPassword);
        SendJson(response, root, 201);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/share-links" && msg.method == METHOD::DEL) {
        const int64_t id = std::strtoll(UrlDecode(QueryValue(query, "id")).c_str(), nullptr, 10);
        std::string error;
        if(!m_links.Remove(id, user.name, user.role == "admin", error)) {
            AuditAdmin("sharelink.remove", std::to_string(id), false, error);
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("sharelink.remove", std::to_string(id), true);
        SendOk(response, 200, "removed");
        return;
    }

    SendError(response, 405, "method not allowed");
}

bool CApiServer::FindShareByName(const std::string& name, ShareDef& out) {
    CConfig::Reload();
    for(const auto& share : ParseSharesFromConfig()) {
        if(share.name == name) {
            out = share;
            return true;
        }
    }
    return false;
}

std::string CApiServer::RenderPublicPage(const CShareLinks::Link& link, const ShareDef& share,
                                         const std::string& relPath, const std::string& token,
                                         const std::string& pwQuery,
                                         const std::string& message) {
    std::string html = kPageHead;
    const std::string base = "/s/" + token;
    const std::string quote = pwQuery.empty() ? std::string() : ("&pw=" + pwQuery);
    html += "<h1>" + HtmlEscape(share.name + (relPath.empty() ? "" : (" / " + relPath))) + "</h1>";
    if(!message.empty())
        html += "<p class=\"err\">" + HtmlEscape(message) + "</p>";

    if(!relPath.empty())
        html += "<p class=\"meta\"><a href=\"" + base + "?path="
                + UrlEncode([&] {
                      const size_t slash = relPath.find_last_of('/');
                      return slash == std::string::npos ? std::string() : relPath.substr(0, slash);
                  }()) + quote + "\">← 上一级</a></p>";

    const std::string fsPath = (fs::path(share.path) / relPath).lexically_normal().string();
    std::error_code ec;
    if(fs::is_directory(fsPath, ec)) {
        html += "<table><thead><tr><th>名称</th><th>大小</th><th></th></tr></thead><tbody>";
        std::vector<fs::directory_entry> items;
        for(const auto& entry : fs::directory_iterator(
                fsPath, fs::directory_options::skip_permission_denied, ec)) {
            if(ec)
                break;
            if(entry.path().filename().string() == CShareTrash::TrashDirName())
                continue;
            items.push_back(entry);
        }
        std::sort(items.begin(), items.end(), [](const fs::directory_entry& a,
                                                 const fs::directory_entry& b) {
            std::error_code e1, e2;
            const bool da = a.is_directory(e1);
            const bool db = b.is_directory(e2);
            if(da != db)
                return da;
            return a.path().filename().string() < b.path().filename().string();
        });
        for(const auto& entry : items) {
            std::error_code itemEc;
            const std::string name = entry.path().filename().string();
            const bool isDir = entry.is_directory(itemEc);
            const std::string rel = relPath.empty() ? name : (relPath + "/" + name);
            if(isDir) {
                html += "<tr><td>📁 <a href=\"" + base + "?path=" + UrlEncode(rel) + quote
                        + "\">" + HtmlEscape(name) + "</a></td><td>-</td><td></td></tr>";
            } else if(entry.is_regular_file(itemEc)) {
                html += "<tr><td>📄 " + HtmlEscape(name) + "</td><td>"
                        + HumanSize(static_cast<uint64_t>(entry.file_size(itemEc)))
                        + "</td><td><a href=\"" + base + "/download?path=" + UrlEncode(rel)
                        + quote + "\">下载</a></td></tr>";
            }
        }
        html += "</tbody></table>";
    } else if(fs::is_regular_file(fsPath, ec)) {
        const std::string name = fs::path(fsPath).filename().string();
        const std::string lower = [&] {
            std::string out = name;
            for(auto& c : out)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return out;
        }();
        const std::string url = base + "/download?path=" + UrlEncode(relPath) + quote;
        html += "<div class=\"box\">";
        if(lower.size() > 4 && (lower.rfind(".jpg") != std::string::npos
                                || lower.rfind(".jpeg") != std::string::npos
                                || lower.rfind(".png") != std::string::npos
                                || lower.rfind(".gif") != std::string::npos
                                || lower.rfind(".webp") != std::string::npos
                                || lower.rfind(".bmp") != std::string::npos))
            html += "<img src=\"" + url + "\" alt=\"\">";
        else if(lower.rfind(".mp4") != std::string::npos || lower.rfind(".webm") != std::string::npos
                || lower.rfind(".mkv") != std::string::npos)
            html += "<video src=\"" + url + "\" controls></video>";
        else if(lower.rfind(".mp3") != std::string::npos || lower.rfind(".flac") != std::string::npos
                || lower.rfind(".wav") != std::string::npos
                || lower.rfind(".m4a") != std::string::npos)
            html += "<audio src=\"" + url + "\" controls></audio>";
        html += "<p>" + HtmlEscape(name) + "（"
                + HumanSize(static_cast<uint64_t>(fs::file_size(fsPath, ec))) + "）</p>"
                + "<a class=\"btn\" href=\"" + url + "\">下载</a></div>";
    } else {
        html += "<p class=\"err\">内容不存在或已被移除</p>";
    }

    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    if(link.expiresAt > 0)
        html += "<p class=\"meta\">该链接将在 " + std::to_string((link.expiresAt - now) / 3600)
                + " 小时后过期</p>";
    html += "</div></body></html>";
    return html;
}

void CApiServer::HandlePublicLink(uvNetPlus::Http::CHttpMsg& msg,
                                  uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    std::string path = msg.path;
    std::string query;
    const size_t qpos = path.find('?');
    if(qpos != std::string::npos) {
        query = path.substr(qpos + 1);
        path = path.substr(0, qpos);
    }
    if(path.rfind("/s/", 0) != 0) {
        SendError(response, 404, "not found");
        return;
    }
    const std::string rest = path.substr(3);
    bool download = false;
    const size_t slash = rest.find('/');
    const std::string token = slash == std::string::npos ? rest : rest.substr(0, slash);
    if(slash != std::string::npos) {
        if(rest.substr(slash) != "/download") {
            SendError(response, 404, "not found");
            return;
        }
        download = true;
    }

    auto pageError = [&response](const std::string& message) {
        SendHtml(response, 404, std::string(kPageHead) + "<p class=\"err\">"
                 + HtmlEscape(message) + "</p></div></body></html>");
    };

    CShareLinks::Link link;
    std::string error;
    if(!m_links.Resolve(token, link, error)) {
        pageError("链接不可用：" + error);
        return;
    }
    ShareDef share;
    if(!FindShareByName(link.share, share)) {
        pageError("共享已被删除");
        return;
    }

    // ---- 口令（Cookie 会话 / query 的 pw / POST 表单）----
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    bool authed = !link.hasPassword;
    const std::string pw = UrlDecode(QueryValue(query, "pw"));
    if(!authed) {
        const std::string cookie = CookieValue(msg, "linas_sl_" + token);
        auto it = m_linkSessions.find(token);
        if(it != m_linkSessions.end() && !cookie.empty() && it->second.first == cookie
           && it->second.second > now)
            authed = true;
    }
    // 口令失败限速（公开接口此前可无限次试口令）
    auto linkFailState = [&](const std::string& tk) -> std::pair<int, int64_t>& {
        return m_linkFailures[tk];
    };
    if(!authed) {
        auto& st = linkFailState(token);
        const int64_t nowMs = static_cast<int64_t>(std::chrono::duration_cast<
            std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
        if(st.second != 0 && nowMs - st.second > 5 * 60 * 1000) {
            st.first = 0;                 // 窗口过期
            st.second = 0;
        }
        if(st.first >= 8) {
            pageError("口令错误次数过多，请稍后再试");
            return;
        }
    }
    if(!authed && msg.method == METHOD::POST) {
        const std::string key = "password=";
        const size_t pos = msg.content.find(key);
        std::string bodyPw;
        if(pos != std::string::npos) {
            const size_t end = msg.content.find('&', pos);
            bodyPw = UrlDecode(msg.content.substr(pos + key.size(),
                                                 end == std::string::npos
                                                     ? std::string::npos
                                                     : end - pos - key.size()));
        }
        if(m_links.CheckPassword(link, bodyPw)) {
            m_linkFailures.erase(token);
            // 会话值用 CSPRNG（此前用 std::rand()，可预测）
            const std::string value = std::to_string(now) + "-" + CryptoRandomHex(16);
            m_linkSessions[token] = {value, now + 12 * 3600};
            SendHtml(response, 200, RenderPublicPage(link, share, link.path, token, "", ""),
                     "Set-Cookie: linas_sl_" + token + "=" + value + "; Path=/s/" + token
                     + "; HttpOnly; SameSite=Lax\r\n");
            return;
        }
        {
            auto& st = linkFailState(token);
            st.first++;
            if(st.second == 0)
                st.second = static_cast<int64_t>(std::chrono::duration_cast<
                    std::chrono::milliseconds>(std::chrono::steady_clock::now()
                        .time_since_epoch()).count());
        }
        SendHtml(response, 200, RenderPublicPage(link, share, link.path, token, "", "口令错误"));
        return;
    }
    if(!authed && !pw.empty() && m_links.CheckPassword(link, pw)) {
        m_linkFailures.erase(token);
        const std::string value = std::to_string(now) + "-" + CryptoRandomHex(16);
        m_linkSessions[token] = {value, now + 12 * 3600};
        authed = true;
    }
    if(!authed) {
        const std::string form = std::string(kPageHead)
            + "<div class=\"box\"><h1>" + HtmlEscape(share.name) + "</h1>"
            + "<p class=\"meta\">该分享需要口令</p>"
            + "<form method=\"post\" action=\"/s/" + token + "\">"
            + "<input type=\"password\" name=\"password\" placeholder=\"请输入访问口令\"> "
            + "<button type=\"submit\">进入</button></form></div></body></html>";
        SendHtml(response, 200, form);
        return;
    }

    // ---- 路径解析：限制在共享内，且（链接指向子目录时）限制在链接子树内 ----
    const std::string reqPath = UrlDecode(QueryValue(query, "path"));
    std::string full;
    if(link.path.empty())
        full = reqPath;
    else
        full = reqPath.empty() ? link.path : (link.path + "/" + reqPath);

    std::error_code ec;
    const fs::path root = fs::weakly_canonical(fs::path(share.path), ec);
    const fs::path target = full.empty() ? root : fs::weakly_canonical(root / full, ec);
    const std::string rootStr = root.string();
    const std::string targetStr = target.string();
    if(ec || targetStr.size() < rootStr.size()
       || targetStr.compare(0, rootStr.size(), rootStr) != 0
       || (targetStr.size() > rootStr.size() && targetStr[rootStr.size()] != '/')) {
        SendError(response, 403, "forbidden");
        return;
    }
    if(!link.path.empty()) {
        const fs::path linkRoot = fs::weakly_canonical(root / link.path, ec);
        const std::string linkStr = linkRoot.string();
        if(ec || targetStr.size() < linkStr.size()
           || targetStr.compare(0, linkStr.size(), linkStr) != 0) {
            SendError(response, 403, "forbidden");
            return;
        }
    }

    if(download) {
        if(!fs::is_regular_file(targetStr, ec)) {
            SendError(response, 404, "not found");
            return;
        }
        m_links.CountDownload(link.id);
        const std::string name = fs::path(targetStr).filename().string();
        ServeFileWithRange(msg, response, targetStr, MimeType(targetStr),
                           "attachment; filename=\"" + name + "\"; filename*=UTF-8''"
                           + UrlEncode(name));
        return;
    }

    SendHtml(response, 200, RenderPublicPage(link, share, full, token,
                                            link.hasPassword ? pw : std::string(), ""));
}



/*====================== 回收站保留期 ======================*/

int CApiServer::PruneTrashes(bool verbose) {
    const int days = CConfig::GetInt("Share", "trashRetentionDays", 0);
    if(days <= 0)
        return 0;
    CConfig::Reload();
    std::vector<ShareDef> roots;
    auto add = [&roots](const std::string& path, const std::string& name) {
        if(path.empty())
            return;
        ShareDef share;
        share.name = name;
        share.path = path;
        share.writable = true;
        roots.push_back(std::move(share));
    };
    add(CConfig::Get("Media", "scanDir", "./photos"), "@album");
    add(CConfig::Get("Files", "root", "./files"), "@public");
    const std::string usersRoot = CConfig::Get("Files", "usersRoot", "./users");
    if(!usersRoot.empty()) {
        if(auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"))) {
            for(const auto& user : auth->ListUsers())
                add((fs::path(usersRoot) / user.name).string(), "@private:" + user.name);
        }
    }
    for(const auto& share : ParseSharesFromConfig())
        add(share.path, share.name);

    int total = 0;
    for(const auto& root : roots) {
        const int removed = CShareTrash::PruneOlderThan(root, days);
        if(verbose && removed > 0)
            LINAS_INFO("回收站清理 %s：%d 个条目", root.name.c_str(), removed);
        total += removed;
    }
    return total;
}



/*====================== 外部图库 ======================*/

bool CApiServer::CanAccessLib(int64_t libId) {
    if(libId < 0)
        return false;
    if(libId == 0)
        return true;                                  // 自建相册：所有登录用户
    return std::find(m_currentLibs.begin(), m_currentLibs.end(), libId) != m_currentLibs.end();
}

bool CApiServer::CheckMediaPathAccess(const std::string& fsPath, bool byThumb,
                                      uvNetPlus::Http::CHttpResponse& response) {
    if(fsPath.empty()) {
        SendError(response, 400, "path required");
        return false;
    }
    const int64_t libId = byThumb ? m_store.LibIdOfThumb(fsPath)
                                  : m_store.LibIdOfPath(fsPath);
    if(libId < 0) {
        SendError(response, 403, "forbidden");     // 未索引/越界：统一 403，不泄露索引状态
        return false;
    }
    if(!CanAccessLib(libId)) {
        SendError(response, 403, "forbidden");
        return false;
    }
    return true;
}

void CApiServer::HandleMediaLibs(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                                 const std::string& query,
                                 uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    User user;
    std::string authQuery = query;
    if(m_authRequired && !Authorize(msg, authQuery, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    const bool admin = (user.role == "admin");

    // /api/media/libs/<id>/users
    if(path.rfind("/api/media/libs/", 0) == 0) {
        if(!admin) {
            SendError(response, 403, "forbidden");
            return;
        }
        if(msg.method != METHOD::POST) {
            SendError(response, 405, "method not allowed");
            return;
        }
        const std::string tail = path.substr(std::string("/api/media/libs/").size());
        const size_t slash = tail.find('/');
        const int64_t id = std::strtoll(UrlDecode(tail.substr(0, slash)).c_str(), nullptr, 10);
        if(id <= 0 || slash == std::string::npos
           || tail.substr(slash) != "/users") {
            SendError(response, 400, "路径应为 /api/media/libs/<id>/users");
            return;
        }
        std::vector<std::string> users;
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr) {
            SendError(response, 400, "invalid json");
            return;
        }
        cJSON* arr = cJSON_GetObjectItemCaseSensitive(body, "users");
        if(cJSON_IsArray(arr)) {
            const int count = cJSON_GetArraySize(arr);
            for(int i = 0; i < count; ++i) {
                cJSON* item = cJSON_GetArrayItem(arr, i);
                if(cJSON_IsString(item) && std::string(item->valuestring) != "")
                    users.push_back(item->valuestring);
            }
        }
        cJSON_Delete(body);
        if(!m_store.SetMediaLibUsers(id, users)) {
            SendError(response, 500, "写入授权失败");
            return;
        }
        AuditAdmin("media.lib.users", std::to_string(id), true,
                   std::to_string(users.size()) + " 个用户");
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddNumberToObject(root, "users", static_cast<double>(users.size()));
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/media/libs" && msg.method == METHOD::GET) {
        cJSON* root = cJSON_CreateArray();
        for(const auto& lib : m_store.ListMediaLibs()) {
            if(!admin && !CanAccessLib(lib.id))
                continue;
            cJSON* node = cJSON_CreateObject();
            cJSON_AddNumberToObject(node, "id", static_cast<double>(lib.id));
            cJSON_AddStringToObject(node, "name", lib.name.c_str());
            cJSON_AddNumberToObject(node, "count", static_cast<double>(lib.count));
            if(admin) {
                cJSON_AddStringToObject(node, "path", lib.path.c_str());
                cJSON* users = cJSON_CreateArray();
                for(const auto& name : lib.users)
                    cJSON_AddItemToArray(users, cJSON_CreateString(name.c_str()));
                cJSON_AddItemToObject(node, "users", users);
            }
            cJSON_AddItemToArray(root, node);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/media/libs" && msg.method == METHOD::POST) {
        if(!admin) {
            SendError(response, 403, "forbidden");
            return;
        }
        const std::string name = JsonString(msg.content, "name");
        const std::string libPath = JsonString(msg.content, "path");
        int64_t id = 0;
        std::string error;
        if(!m_store.CreateMediaLib(name, libPath, id, error)) {
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("media.lib.create", name, true, libPath);
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddNumberToObject(root, "id", static_cast<double>(id));
        SendJson(response, root, 201);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/media/libs" && msg.method == METHOD::DEL) {
        if(!admin) {
            SendError(response, 403, "forbidden");
            return;
        }
        const int64_t id = std::strtoll(UrlDecode(QueryValue(query, "id")).c_str(), nullptr, 10);
        if(id <= 0) {
            SendError(response, 400, "缺少 id");
            return;
        }
        const int removed = m_store.RemoveMediaLib(id);
        AuditAdmin("media.lib.remove", std::to_string(id), true,
                   std::to_string(removed) + " 条索引（磁盘文件保留）");
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddNumberToObject(root, "removed", removed);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    SendError(response, 405, "method not allowed");
}

/*====================== 影视库 ======================*/

namespace {

cJSON* VideoToJson(const CVideoStore::Item& item) {
    cJSON* node = cJSON_CreateObject();
    cJSON_AddNumberToObject(node, "id", static_cast<double>(item.id));
    cJSON_AddStringToObject(node, "kind", item.kind.c_str());
    cJSON_AddStringToObject(node, "title",
                            (item.kind == "episode" ? item.seriesName : item.title).c_str());
    if(item.kind == "episode") {
        cJSON_AddStringToObject(node, "seriesName", item.seriesName.c_str());
        cJSON_AddStringToObject(node, "seriesKey", item.seriesKey.c_str());
        cJSON_AddNumberToObject(node, "season", item.season);
        cJSON_AddNumberToObject(node, "episode", item.episode);
        cJSON_AddStringToObject(node, "episodeLabel",
                                (std::string("S") + (item.season < 10 ? "0" : "")
                                 + std::to_string(item.season) + "E"
                                 + (item.episode < 10 ? "0" : "")
                                 + std::to_string(item.episode)).c_str());
    }
    if(item.year > 0)
        cJSON_AddNumberToObject(node, "year", item.year);
    if(!item.plot.empty())
        cJSON_AddStringToObject(node, "plot", item.plot.c_str());
    if(!item.genres.empty())
        cJSON_AddStringToObject(node, "genres", item.genres.c_str());
    if(item.rating > 0)
        cJSON_AddNumberToObject(node, "rating", item.rating);
    if(item.kind == "audio") {
        if(!item.artist.empty())
            cJSON_AddStringToObject(node, "artist", item.artist.c_str());
        if(!item.album.empty())
            cJSON_AddStringToObject(node, "album", item.album.c_str());
        if(item.trackNo > 0)
            cJSON_AddNumberToObject(node, "trackNo", item.trackNo);
    }
    cJSON_AddBoolToObject(node, "hasPoster", !item.poster.empty());
    cJSON_AddNumberToObject(node, "durationMs", static_cast<double>(item.durationMs));
    cJSON_AddNumberToObject(node, "size", static_cast<double>(item.size));
    cJSON_AddNumberToObject(node, "addedAt", static_cast<double>(item.addedAt));
    cJSON_AddStringToObject(node, "streamUrl",
                            ("/api/videos/stream?id=" + std::to_string(item.id)).c_str());
    return node;
}

void AttachProgress(cJSON* node, const CVideoStore::Progress& progress) {
    cJSON_AddNumberToObject(node, "positionMs", static_cast<double>(progress.positionMs));
    cJSON_AddBoolToObject(node, "watched", progress.watched);
}

/** 同名字幕：<stem>.srt / <stem>.zh.srt / <stem>.chs.ass … */
std::vector<std::string> FindSubtitles(const std::string& videoPath) {
    std::vector<std::string> out;
    const fs::path video(videoPath);
    const std::string stem = video.stem().string();
    std::error_code ec;
    for(const auto& entry : fs::directory_iterator(
            video.parent_path(), fs::directory_options::skip_permission_denied, ec)) {
        if(ec)
            break;
        std::error_code itemEc;
        if(!entry.is_regular_file(itemEc))
            continue;
        const std::string name = entry.path().filename().string();
        if(name.rfind(stem, 0) != 0)
            continue;
        const std::string ext = entry.path().extension().string();
        std::string lower = ext;
        for(char& c : lower)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if(lower == ".srt" || lower == ".vtt" || lower == ".ass" || lower == ".ssa")
            out.push_back(entry.path().string());
    }
    return out;
}

/** SRT → WebVTT（浏览器 <track> 只认 VTT） */
std::string SrtToVtt(const std::string& srt) {
    std::string out = "WEBVTT\n\n";
    std::istringstream lines(srt);
    std::string line;
    while(std::getline(lines, line)) {
        if(line.find("-->") != std::string::npos) {
            for(char& c : line) {
                if(c == ',')
                    c = '.';                    // 00:00:01,000 → 00:00:01.000
            }
        }
        out += line;
        out += "\n";
    }
    return out;
}

} // namespace

void CApiServer::HandleVideos(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                              const std::string& query,
                              uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    auto* video = dynamic_cast<CVideoLibrary*>(m_app->FindModule("video"));
    if(video == nullptr) {
        SendError(response, 503, "video module not available");
        return;
    }
    auto& store = video->Store();
    User user;
    std::string authQuery = query;
    if(!Authorize(msg, authQuery, user) && m_authRequired) {
        SendError(response, 401, "unauthorized");
        return;
    }
    const std::string me = user.name.empty() ? std::string("guest") : user.name;

    if(path == "/api/videos/status") {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "scanning", video->Scanning());
        cJSON_AddNumberToObject(root, "progress", video->Progress());
        cJSON_AddNumberToObject(root, "movies", static_cast<double>(store.Count("movie")));
        cJSON_AddNumberToObject(root, "episodes", static_cast<double>(store.Count("episode")));
        cJSON_AddNumberToObject(root, "roots", static_cast<double>(video->Roots().size()));
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/videos/scrape/status") {
        const auto status = video->GetScrapeStatus();
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "enabled", status.enabled);
        cJSON_AddBoolToObject(root, "running", status.running);
        cJSON_AddStringToObject(root, "provider", status.provider.c_str());
        cJSON_AddNumberToObject(root, "total", status.total);
        cJSON_AddNumberToObject(root, "done", status.done);
        cJSON_AddNumberToObject(root, "failed", status.failed);
        if(!status.lastError.empty())
            cJSON_AddStringToObject(root, "lastError", status.lastError.c_str());
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/videos/scrape" && msg.method == METHOD::POST) {
        bool missingOnly = true;
        int limit = 200;
        {
            cJSON* body = cJSON_Parse(msg.content.c_str());
            if(body != nullptr) {
                cJSON* item = cJSON_GetObjectItemCaseSensitive(body, "missingOnly");
                if(cJSON_IsBool(item))
                    missingOnly = cJSON_IsTrue(item);
                item = cJSON_GetObjectItemCaseSensitive(body, "limit");
                if(cJSON_IsNumber(item))
                    limit = static_cast<int>(item->valuedouble);
                cJSON_Delete(body);
            }
        }
        std::string error;
        if(!video->StartScrape(missingOnly, limit, error)) {
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("video.scrape", "start", true,
                   missingOnly ? "仅缺元数据" : "全部重刮");
        SendOk(response, 202, "started");
        return;
    }

    if(path == "/api/videos/rescan" && msg.method == METHOD::POST) {
        if(!video->ScanNow()) {
            SendError(response, 409, "扫描已在进行中");
            return;
        }
        AuditAdmin("video.rescan", "all", true);
        SendOk(response, 202, "started");
        return;
    }

    if(path == "/api/videos/series") {
        cJSON* root = cJSON_CreateArray();
        for(const auto& row : store.ListSeries(UrlDecode(QueryValue(query, "q")),
                                                QueryInt(query, "limit", 200))) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "key", row.seriesKey.c_str());
            cJSON_AddStringToObject(node, "name", row.seriesName.c_str());
            cJSON_AddNumberToObject(node, "episodeCount",
                                    static_cast<double>(row.episodeCount));
            cJSON_AddNumberToObject(node, "seasonCount", row.seasonCount);
            cJSON_AddNumberToObject(node, "latestAdded",
                                    static_cast<double>(row.latestAdded));
            cJSON_AddBoolToObject(node, "hasPoster", !row.poster.empty());
            cJSON_AddStringToObject(
                node, "posterUrl",
                ("/api/videos/series/poster?key=" + UrlEncode(row.seriesKey)).c_str());
            cJSON_AddItemToArray(root, node);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path.rfind("/api/videos/series/poster", 0) == 0) {
        const std::string key = UrlDecode(QueryValue(query, "key"));
        for(const auto& row : store.ListSeries(key, 200)) {
            if(row.seriesKey != key || row.poster.empty())
                continue;
            std::error_code ec;
            if(!fs::is_regular_file(row.poster, ec))
                break;
            std::string body;
            if(!ReadFile(row.poster, body))
                break;
            const std::string ext = fs::path(row.poster).extension().string();
            SendBinary(response, 200, ext == ".png" ? "image/png" : "image/jpeg", body);
            return;
        }
        SendError(response, 404, "poster not found");
        return;
    }

    if(path.rfind("/api/videos/series/", 0) == 0) {
        const std::string key = UrlDecode(path.substr(std::string("/api/videos/series/").size()));
        const auto episodes = store.ListEpisodes(key);
        if(episodes.empty()) {
            SendError(response, 404, "series not found");
            return;
        }
        std::vector<int64_t> ids;
        for(const auto& item : episodes)
            ids.push_back(item.id);
        const auto progress = store.ProgressFor(me, ids);
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "key", key.c_str());
        cJSON_AddStringToObject(root, "name", episodes.front().seriesName.c_str());
        cJSON* arr = cJSON_CreateArray();
        for(const auto& item : episodes) {
            cJSON* node = VideoToJson(item);
            auto it = progress.find(item.id);
            if(it != progress.end())
                AttachProgress(node, it->second);
            cJSON_AddItemToArray(arr, node);
        }
        cJSON_AddItemToObject(root, "episodes", arr);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/videos/albums") {
        const std::string by = UrlDecode(QueryValue(query, "by"));
        cJSON* root = cJSON_CreateArray();
        for(const auto& group : store.ListAudioGroups(by == "artist" ? "artist" : "album",
                                                      QueryInt(query, "limit", 200))) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "key", group.key.c_str());
            cJSON_AddStringToObject(node, "name", group.key.c_str());
            cJSON_AddStringToObject(node, "artist", group.artist.c_str());
            cJSON_AddNumberToObject(node, "trackCount",
                                    static_cast<double>(group.trackCount));
            cJSON_AddBoolToObject(node, "hasPoster", !group.poster.empty());
            if(!group.poster.empty()) {
                CVideoStore::Item first;
                long long total = 0;
                auto items = store.List("audio", "", "title", 1, 0, total, group.key,
                                        by == "artist" ? group.key : std::string());
                if(!items.empty())
                    cJSON_AddNumberToObject(node, "coverId", static_cast<double>(items[0].id));
            }
            cJSON_AddItemToArray(root, node);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/videos/recent") {
        const auto items = store.ListRecent(QueryInt(query, "days", 30),
                                            QueryInt(query, "limit", 24));
        cJSON* root = cJSON_CreateArray();
        for(const auto& item : items)
            cJSON_AddItemToArray(root, VideoToJson(item));
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/videos/played") {
        cJSON* root = cJSON_CreateArray();
        for(const auto& item : store.ListPlayed(me, QueryInt(query, "limit", 40))) {
            cJSON* node = VideoToJson(item);
            CVideoStore::Progress progress;
            if(store.GetProgress(item.id, me, progress))
                AttachProgress(node, progress);
            cJSON_AddItemToArray(root, node);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/videos/continue") {
        cJSON* root = cJSON_CreateArray();
        for(const auto& item : store.ListContinue(me, QueryInt(query, "limit", 20))) {
            cJSON* node = VideoToJson(item);
            CVideoStore::Progress progress;
            if(store.GetProgress(item.id, me, progress))
                AttachProgress(node, progress);
            cJSON_AddItemToArray(root, node);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/videos/item") {
        const int64_t id = std::strtoll(UrlDecode(QueryValue(query, "id")).c_str(), nullptr, 10);
        CVideoStore::Item item;
        if(!store.Get(id, item)) {
            SendError(response, 404, "not found");
            return;
        }
        cJSON* root = VideoToJson(item);
        CVideoStore::Progress progress;
        if(store.GetProgress(id, me, progress))
            AttachProgress(root, progress);
        int64_t nextId = 0;
        if(store.NextEpisode(id, nextId) && nextId > 0) {
            CVideoStore::Item next;
            if(store.Get(nextId, next)) {
                cJSON_AddNumberToObject(root, "nextEpisodeId", static_cast<double>(nextId));
                cJSON_AddStringToObject(root, "nextEpisodeLabel",
                                        (std::string("S") + (next.season < 10 ? "0" : "")
                                         + std::to_string(next.season) + "E"
                                         + (next.episode < 10 ? "0" : "")
                                         + std::to_string(next.episode)).c_str());
            }
        }
        cJSON* subs = cJSON_CreateArray();
        int index = 0;
        for(const auto& sub : FindSubtitles(item.path)) {
            const std::string ext = fs::path(sub).extension().string();
            std::string lower = ext;
            for(char& c : lower)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            cJSON* node = cJSON_CreateObject();
            cJSON_AddNumberToObject(node, "index", index);
            cJSON_AddStringToObject(node, "name", fs::path(sub).filename().string().c_str());
            cJSON_AddStringToObject(node, "format", lower.c_str());
            cJSON_AddBoolToObject(node, "webPlayable",
                                  lower == ".srt" || lower == ".vtt");
            cJSON_AddStringToObject(
                node, "url",
                ("/api/videos/subtitle?id=" + std::to_string(id) + "&index="
                 + std::to_string(index)).c_str());
            cJSON_AddItemToArray(subs, node);
            index++;
        }
        cJSON_AddItemToObject(root, "subtitles", subs);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/videos/poster") {
        const int64_t id = std::strtoll(UrlDecode(QueryValue(query, "id")).c_str(), nullptr, 10);
        CVideoStore::Item item;
        if(!store.Get(id, item) || item.poster.empty()) {
            SendError(response, 404, "poster not found");
            return;
        }
        std::string body;
        if(!ReadFile(item.poster, body)) {
            SendError(response, 404, "poster unreadable");
            return;
        }
        std::string ext = fs::path(item.poster).extension().string();
        for(char& c : ext)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        SendBinary(response, 200, ext == ".png" ? "image/png" : "image/jpeg", body);
        return;
    }

    if(path == "/api/videos/transcode") {
        const int64_t id = std::strtoll(UrlDecode(QueryValue(query, "id")).c_str(), nullptr, 10);
        CVideoStore::Item item;
        if(!store.Get(id, item)) {
            SendError(response, 404, "not found");
            return;
        }
        CTranscodeSession::Options options;
        const int maxHeight = QueryInt(query, "maxHeight", 720);
        options.maxHeight = maxHeight > 0 ? maxHeight : 0;
        options.videoBitrateKbps = std::max(200, QueryInt(query, "vBitrate", 2000));
        options.audioBitrateKbps = std::max(32, QueryInt(query, "aBitrate", 128));
        const std::string start = QueryValue(query, "start");
        options.startSec = start.empty() ? 0.0 : std::strtod(start.c_str(), nullptr);

        std::string transcodeError;
        auto session = CTranscodeSession::Create(item.path, options, transcodeError);
        if(!session) {
            // 无编码器/无 ffmpeg：明确告诉客户端，前端据此提示"这台机器不支持转码"
            SendError(response, 501, transcodeError.empty() ? "transcode unavailable"
                                                            : transcodeError.c_str());
            return;
        }
        LINAS_INFO("在线转码开始：%s（%dp, %dkbps）", item.path.c_str(), options.maxHeight,
                   options.videoBitrateKbps);
        response.async = true;
        response.chunked = true;          // 必须同时置位：否则连接会在处理函数返回时结束
        response.WriteHead(200, "OK",
                           "Content-Type: video/mp4\r\n"
                           "Transfer-Encoding: chunked\r\n"
                           "Cache-Control: no-store\r\n"
                           "Accept-Ranges: none\r\n");
        auto timerId = std::make_shared<uint64_t>(0);
        auto finished = std::make_shared<bool>(false);
        session->Start();
        // 连接断开时让转码线程尽快停下（否则会继续烧 CPU）
        response.OnClose = [session](uvNetPlus::Http::CHttpResponse&) { session->Cancel(); };
        *timerId = m_app->Scheduler().Every(15, [this, session, timerId, finished, &response]() {
            if(*finished)
                return;
            for(int i = 0; i < 8; ++i) {
                if(response.PendingBytes() >= 2 * 1024 * 1024)
                    return;                        // 背压：等发送队列排空
                auto chunk = session->Take(256 * 1024);
                if(!chunk.data.empty())
                    response.Write(chunk.data);
                if(chunk.finished) {
                    *finished = true;
                    if(*timerId != 0) {
                        m_app->Scheduler().Cancel(*timerId);
                        *timerId = 0;
                    }
                    if(!chunk.error.empty())
                        LINAS_WARN("在线转码中断：%s", chunk.error.c_str());
                    response.End();
                    return;
                }
                if(chunk.data.empty())
                    return;                        // 生产者还没产出，下个 tick 再来
            }
        });
        return;
    }

    if(path == "/api/videos/stream") {
        const int64_t id = std::strtoll(UrlDecode(QueryValue(query, "id")).c_str(), nullptr, 10);
        CVideoStore::Item item;
        if(!store.Get(id, item)) {
            SendError(response, 404, "not found");
            return;
        }
        ServeFileWithRange(msg, response, item.path, MimeType(item.path));
        return;
    }

    if(path == "/api/videos/subtitle") {
        const int64_t id = std::strtoll(UrlDecode(QueryValue(query, "id")).c_str(), nullptr, 10);
        const int index = QueryInt(query, "index", 0);
        CVideoStore::Item item;
        if(!store.Get(id, item)) {
            SendError(response, 404, "not found");
            return;
        }
        const auto subs = FindSubtitles(item.path);
        if(index < 0 || index >= static_cast<int>(subs.size())) {
            SendError(response, 404, "subtitle not found");
            return;
        }
        std::string body;
        if(!ReadFile(subs[static_cast<size_t>(index)], body)) {
            SendError(response, 404, "subtitle unreadable");
            return;
        }
        std::string ext = fs::path(subs[static_cast<size_t>(index)]).extension().string();
        for(char& c : ext)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if(ext == ".srt")
            body = SrtToVtt(body);              // 浏览器 <track> 需要 VTT
        response.async = true;
        response.WriteHead(200, "OK",
                           "Content-Type: text/vtt; charset=utf-8\r\n"
                           "Cache-Control: no-cache\r\n"
                           "Content-Length: " + std::to_string(body.size()) + "\r\n");
        response.Write(body);
        response.End();
        return;
    }

    if(path == "/api/videos/progress") {
        if(msg.method != METHOD::POST) {
            SendError(response, 405, "method not allowed");
            return;
        }
        int64_t id = 0;
        int64_t position = 0;
        int64_t duration = 0;
        bool watched = false;
        {
            cJSON* body = cJSON_Parse(msg.content.c_str());
            if(body == nullptr) {
                SendError(response, 400, "invalid json");
                return;
            }
            cJSON* item = cJSON_GetObjectItemCaseSensitive(body, "id");
            if(cJSON_IsNumber(item))
                id = static_cast<int64_t>(item->valuedouble);
            item = cJSON_GetObjectItemCaseSensitive(body, "positionMs");
            if(cJSON_IsNumber(item))
                position = static_cast<int64_t>(item->valuedouble);
            item = cJSON_GetObjectItemCaseSensitive(body, "durationMs");
            if(cJSON_IsNumber(item))
                duration = static_cast<int64_t>(item->valuedouble);
            item = cJSON_GetObjectItemCaseSensitive(body, "watched");
            watched = cJSON_IsTrue(item);
            cJSON_Delete(body);
        }
        CVideoStore::Item video_item;
        if(!store.Get(id, video_item)) {
            SendError(response, 404, "not found");
            return;
        }
        if(!watched && duration > 0 && position > duration * 95 / 100)
            watched = true;                     // 看到 95% 视为看完
        if(!store.SetProgress(id, me, position, duration, watched)) {
            SendError(response, 500, "写入失败");
            return;
        }
        SendOk(response, 200, "saved");
        return;
    }

    // 列表（默认）
    const std::string kind = UrlDecode(QueryValue(query, "kind"));
    const std::string q = UrlDecode(QueryValue(query, "q"));
    const std::string sort = UrlDecode(QueryValue(query, "sort"));
    long long total = 0;
    const auto items = store.List(kind, q, sort, QueryInt(query, "limit", 60),
                                  QueryInt(query, "offset", 0), total,
                                  UrlDecode(QueryValue(query, "album")),
                                  UrlDecode(QueryValue(query, "artist")));
    std::vector<int64_t> ids;
    for(const auto& item : items)
        ids.push_back(item.id);
    const auto progress = store.ProgressFor(me, ids);
    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "total", static_cast<double>(total));
    cJSON* arr = cJSON_CreateArray();
    for(const auto& item : items) {
        cJSON* node = VideoToJson(item);
        auto it = progress.find(item.id);
        if(it != progress.end())
            AttachProgress(node, it->second);
        cJSON_AddItemToArray(arr, node);
    }
    cJSON_AddItemToObject(root, "items", arr);
    SendJson(response, root);
    cJSON_Delete(root);
}

/*====================== AI 识别结果 ======================*/

namespace {

/** 从请求体里取一个文件结果对象（单条或批量元素） */
struct AiResultInput {
    std::string model;
    std::string path;
    int64_t     size = -1;
    int64_t     mtime = -1;
    bool        replace = true;
    std::vector<CMetadataStore::AiItem>   items;
    std::vector<CMetadataStore::AiPerson> people;
};

bool ParseAiResult(cJSON* obj, AiResultInput& out, std::string& error) {
    if(!cJSON_IsObject(obj)) {
        error = "结果项必须是对象";
        return false;
    }
    auto text = [obj](const char* key) -> std::string {
        cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
        return cJSON_IsString(item) ? item->valuestring : std::string();
    };
    out.model = text("model");
    out.path = text("path");
    cJSON* size = cJSON_GetObjectItemCaseSensitive(obj, "size");
    if(cJSON_IsNumber(size))
        out.size = static_cast<int64_t>(size->valuedouble);
    cJSON* mtime = cJSON_GetObjectItemCaseSensitive(obj, "mtime");
    if(cJSON_IsNumber(mtime))
        out.mtime = static_cast<int64_t>(mtime->valuedouble);
    cJSON* replace = cJSON_GetObjectItemCaseSensitive(obj, "replace");
    if(cJSON_IsBool(replace))
        out.replace = cJSON_IsTrue(replace);
    if(out.model.empty() || out.path.empty()) {
        error = "model/path 不能为空";
        return false;
    }
    cJSON* items = cJSON_GetObjectItemCaseSensitive(obj, "items");
    if(cJSON_IsArray(items)) {
        const int count = cJSON_GetArraySize(items);
        for(int i = 0; i < count; ++i) {
            cJSON* node = cJSON_GetArrayItem(items, i);
            if(!cJSON_IsObject(node))
                continue;
            CMetadataStore::AiItem item;
            cJSON* kind = cJSON_GetObjectItemCaseSensitive(node, "kind");
            cJSON* label = cJSON_GetObjectItemCaseSensitive(node, "label");
            if(!cJSON_IsString(kind) || !cJSON_IsString(label))
                continue;
            item.kind = kind->valuestring;
            item.label = label->valuestring;
            cJSON* score = cJSON_GetObjectItemCaseSensitive(node, "score");
            if(cJSON_IsNumber(score))
                item.score = score->valuedouble;
            cJSON* box = cJSON_GetObjectItemCaseSensitive(node, "box");
            if(cJSON_IsString(box))
                item.box = box->valuestring;
            cJSON* extra = cJSON_GetObjectItemCaseSensitive(node, "extra");
            if(cJSON_IsString(extra))
                item.extra = extra->valuestring;
            out.items.push_back(std::move(item));
        }
    }
    cJSON* people = cJSON_GetObjectItemCaseSensitive(obj, "people");
    if(cJSON_IsArray(people)) {
        const int count = cJSON_GetArraySize(people);
        for(int i = 0; i < count; ++i) {
            cJSON* node = cJSON_GetArrayItem(people, i);
            if(!cJSON_IsObject(node))
                continue;
            CMetadataStore::AiPerson person;
            cJSON* key = cJSON_GetObjectItemCaseSensitive(node, "key");
            if(!cJSON_IsString(key) || std::string(key->valuestring).empty())
                continue;
            person.key = key->valuestring;
            cJSON* name = cJSON_GetObjectItemCaseSensitive(node, "name");
            if(cJSON_IsString(name))
                person.name = name->valuestring;
            cJSON* cover = cJSON_GetObjectItemCaseSensitive(node, "cover");
            if(cJSON_IsString(cover))
                person.cover = cover->valuestring;
            out.people.push_back(std::move(person));
        }
    }
    return true;
}

} // namespace

void CApiServer::HandleAi(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                          const std::string& query, uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;

    if(path == "/api/ai/models") {
        if(msg.method == METHOD::GET) {
            cJSON* root = cJSON_CreateArray();
            for(const auto& model : m_store.ListAiModels()) {
                cJSON* item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "name", model.name.c_str());
                cJSON_AddStringToObject(item, "version", model.version.c_str());
                cJSON_AddStringToObject(item, "kind", model.kind.c_str());
                cJSON_AddNumberToObject(item, "createdAt",
                                        static_cast<double>(model.createdAt));
                cJSON_AddItemToArray(root, item);
            }
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        if(msg.method == METHOD::POST) {
            const std::string name = JsonString(msg.content, "name");
            const std::string version = JsonString(msg.content, "version");
            const std::string kind = JsonString(msg.content, "kind");
            if(!m_store.RegisterAiModel(name, version, kind)) {
                SendError(response, 400, "name/version 不能为空");
                return;
            }
            SendOk(response, 201, "created");
            return;
        }
        SendError(response, 405, "method not allowed");
        return;
    }

    if(path == "/api/ai/media") {
        if(msg.method != METHOD::GET) {
            SendError(response, 405, "method not allowed");
            return;
        }
        const std::string model = UrlDecode(QueryValue(query, "model"));
        const int64_t since = QueryInt(query, "since", 0);
        const std::string after = UrlDecode(QueryValue(query, "after"));
        int limit = QueryInt(query, "limit", 100);
        if(limit <= 0 || limit > 500)
            limit = 100;
        long long total = 0;
        const auto items = m_store.ListAiWork(model, since, after, limit, total);
        cJSON* root = cJSON_CreateObject();
        cJSON_AddNumberToObject(root, "total", static_cast<double>(total));
        cJSON_AddStringToObject(root, "model", model.c_str());
        cJSON* list = cJSON_CreateArray();
        for(const auto& item : items) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "path", item.record.path.c_str());
            cJSON_AddStringToObject(node, "name", item.record.name.c_str());
            cJSON_AddStringToObject(node, "format", item.record.format.c_str());
            cJSON_AddNumberToObject(node, "kind",
                                    static_cast<double>(MediaKindToInt(item.record.kind)));
            cJSON_AddNumberToObject(node, "size", static_cast<double>(item.record.size));
            cJSON_AddNumberToObject(node, "mtime", static_cast<double>(item.record.mtime));
            cJSON_AddNumberToObject(node, "taken", static_cast<double>(item.record.taken));
            cJSON_AddBoolToObject(node, "analyzed", item.analyzed);
            if(!item.record.thumb.empty())
                cJSON_AddStringToObject(node, "thumb", item.record.thumb.c_str());
            cJSON_AddStringToObject(node, "fileUrl",
                                    ("/api/media/file?path=" + UrlEncode(item.record.path)).c_str());
            cJSON_AddStringToObject(node, "thumbUrl",
                                    ("/api/media/thumb?path=" + UrlEncode(item.record.thumb)).c_str());
            cJSON_AddItemToArray(list, node);
        }
        cJSON_AddItemToObject(root, "items", list);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/ai/results") {
        if(msg.method == METHOD::DEL) {
            const std::string file = UrlDecode(QueryValue(query, "path"));
            const std::string model = UrlDecode(QueryValue(query, "model"));
            if(file.empty()) {
                SendError(response, 400, "缺少 path");
                return;
            }
            if(!m_store.ClearAiResults(file, model)) {
                SendError(response, 500, "清理失败");
                return;
            }
            SendOk(response, 200, "cleared");
            return;
        }
        if(msg.method != METHOD::POST) {
            SendError(response, 405, "method not allowed");
            return;
        }
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr) {
            SendError(response, 400, "invalid json");
            return;
        }
        // 单条或批量：{"results":[{...},...]} / {...}
        std::vector<cJSON*> nodes;
        cJSON* batch = cJSON_GetObjectItemCaseSensitive(body, "results");
        if(cJSON_IsArray(batch)) {
            const int count = cJSON_GetArraySize(batch);
            for(int i = 0; i < count; ++i)
                nodes.push_back(cJSON_GetArrayItem(batch, i));
        } else {
            nodes.push_back(body);
        }

        int accepted = 0;
        int rejected = 0;
        cJSON* results = cJSON_CreateArray();
        for(cJSON* node : nodes) {
            AiResultInput input;
            std::string error;
            cJSON* item = cJSON_CreateObject();
            if(!ParseAiResult(node, input, error)) {
                cJSON_AddBoolToObject(item, "ok", false);
                cJSON_AddStringToObject(item, "error", error.c_str());
                cJSON_AddItemToArray(results, item);
                rejected++;
                continue;
            }
            cJSON_AddStringToObject(item, "path", input.path.c_str());
            cJSON_AddStringToObject(item, "model", input.model.c_str());

            MediaRecord media;
            if(!m_store.GetMedia(input.path, media)) {
                cJSON_AddBoolToObject(item, "ok", false);
                cJSON_AddStringToObject(item, "error", "文件不存在");
                cJSON_AddItemToArray(results, item);
                rejected++;
                continue;
            }
            // 版本校验：AI 分析的必须是当前版本，否则让它重取（避免把旧结果挂到新文件上）
            if(input.size >= 0 && input.mtime >= 0
               && (static_cast<uint64_t>(input.size) != media.size
                   || input.mtime != media.mtime)) {
                cJSON_AddBoolToObject(item, "ok", false);
                cJSON_AddStringToObject(item, "error", "文件已变更，请重新拉取");
                cJSON_AddNumberToObject(item, "currentSize",
                                        static_cast<double>(media.size));
                cJSON_AddNumberToObject(item, "currentMtime",
                                        static_cast<double>(media.mtime));
                cJSON_AddItemToArray(results, item);
                rejected++;
                continue;
            }
            const int64_t size = input.size >= 0 ? input.size
                                                 : static_cast<int64_t>(media.size);
            const int64_t mtime = input.mtime >= 0 ? input.mtime : media.mtime;
            if(!m_store.ReplaceAiResults(input.path, input.model, input.replace,
                                         input.items, input.people, size, mtime, error)) {
                cJSON_AddBoolToObject(item, "ok", false);
                cJSON_AddStringToObject(item, "error", error.c_str());
                cJSON_AddItemToArray(results, item);
                rejected++;
                continue;
            }
            cJSON_AddBoolToObject(item, "ok", true);
            cJSON_AddNumberToObject(item, "items", static_cast<double>(input.items.size()));
            cJSON_AddNumberToObject(item, "people", static_cast<double>(input.people.size()));
            cJSON_AddItemToArray(results, item);
            accepted++;
        }
        cJSON_Delete(body);

        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", rejected == 0);
        cJSON_AddNumberToObject(root, "accepted", accepted);
        cJSON_AddNumberToObject(root, "rejected", rejected);
        cJSON_AddItemToObject(root, "results", results);
        SendJson(response, root, accepted > 0 ? 200 : 400);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/ai/stats") {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddNumberToObject(root, "media", static_cast<double>(m_store.CountMedia()));
        cJSON* models = cJSON_CreateArray();
        for(const auto& stat : m_store.AiStats()) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "model", stat.model.c_str());
            cJSON_AddNumberToObject(item, "analyzed", static_cast<double>(stat.analyzed));
            cJSON_AddNumberToObject(item, "stale", static_cast<double>(stat.stale));
            cJSON_AddItemToArray(models, item);
        }
        cJSON_AddItemToObject(root, "models", models);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    SendError(response, 404, "not found");
}

void CApiServer::HandlePeople(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                              const std::string& query, uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;

    if(path == "/api/media/people") {
        if(msg.method != METHOD::GET) {
            SendError(response, 405, "method not allowed");
            return;
        }
        cJSON* root = cJSON_CreateArray();
        for(const auto& person : m_store.ListPeople()) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddNumberToObject(item, "id", static_cast<double>(person.id));
            cJSON_AddStringToObject(item, "key", person.key.c_str());
            cJSON_AddStringToObject(item, "name", person.name.c_str());
            cJSON_AddNumberToObject(item, "count", static_cast<double>(person.count));
            if(!person.cover.empty()) {
                cJSON_AddStringToObject(item, "cover", person.cover.c_str());
                MediaRecord cover;
                if(m_store.GetMedia(person.cover, cover) && !cover.thumb.empty())
                    cJSON_AddStringToObject(item, "coverThumb", cover.thumb.c_str());
            }
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    // /api/media/people/<id>
    if(msg.method != METHOD::POST) {
        SendError(response, 405, "method not allowed");
        return;
    }
    const std::string tail = path.substr(std::string("/api/media/people/").size());
    const int64_t id = std::strtoll(UrlDecode(tail).c_str(), nullptr, 10);
    if(id <= 0) {
        SendError(response, 400, "无效的人物 id");
        return;
    }
    const std::string name = JsonString(msg.content, "name");
    int64_t mergeInto = 0;
    {
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body != nullptr) {
            cJSON* item = cJSON_GetObjectItemCaseSensitive(body, "mergeInto");
            if(cJSON_IsNumber(item))
                mergeInto = static_cast<int64_t>(item->valuedouble);
            cJSON_Delete(body);
        }
    }
    if(mergeInto > 0) {
        if(!m_store.MergePeople(id, mergeInto)) {
            SendError(response, 400, "合并不允许（来源/目标无效或相同）");
            return;
        }
        AuditAdmin("media.people.merge", std::to_string(id) + " -> "
                   + std::to_string(mergeInto), true);
        SendOk(response, 200, "merged");
        return;
    }
    if(!m_store.RenamePerson(id, name)) {
        SendError(response, 400, "改名失败");
        return;
    }
    AuditAdmin("media.people.rename", std::to_string(id), true, name);
    SendOk(response, 200, "renamed");
}

/*====================== 转封装（remux）======================*/

namespace {

struct RemuxJob {
    uv_work_t            req{};
    CApiServer*          self = nullptr;
    std::string          path;
    std::string          output;
    CVideoRemux::Result  result;
    bool                 ok = false;
    std::string          error;
};

} // namespace

void CApiServer::HandleRemux(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                             uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    User user;
    if(m_authRequired && !Authorize(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    if(msg.method == METHOD::GET) {
        cJSON* root = cJSON_CreateObject();
        cJSON* active = cJSON_CreateArray();
        {
            std::lock_guard<std::mutex> lock(m_remuxMutex);
            for(const auto& path : m_remuxActive)
                cJSON_AddItemToArray(active, cJSON_CreateString(path.c_str()));
        }
        cJSON_AddItemToObject(root, "active", active);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    if(msg.method != METHOD::POST) {
        SendError(response, 405, "method not allowed");
        return;
    }

    const std::string file = JsonString(msg.content, "path");
    const std::string mediaRoot = CConfig::Get("Media", "scanDir", "./media");
    if(file.empty() || !IsUnderDir(mediaRoot, file)) {
        SendError(response, 400, "path 必须位于媒体目录内");
        return;
    }
    std::error_code ec;
    if(!fs::is_regular_file(file, ec)) {
        SendError(response, 404, "文件不存在");
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_remuxMutex);
        if(m_remuxActive.count(file) != 0) {
            SendError(response, 409, "该文件正在转封装");
            return;
        }
        m_remuxActive.insert(file);
    }

    auto job = new RemuxJob();
    job->self = this;
    job->req.data = job;
    job->path = file;
    job->output = CVideoRemux::SuggestOutput(file);

    uv_queue_work(m_app->Loop(), &job->req,
        [](uv_work_t* req) {
            RemuxJob* job = static_cast<RemuxJob*>(req->data);
            job->ok = CVideoRemux::Run(job->path, job->output, &job->result, job->error);
        },
        [](uv_work_t* req, int) {
            RemuxJob* job = static_cast<RemuxJob*>(req->data);
            CApiServer* self = job->self;
            {
                std::lock_guard<std::mutex> lock(self->m_remuxMutex);
                self->m_remuxActive.erase(job->path);
            }
            cJSON* payload = cJSON_CreateObject();
            cJSON_AddStringToObject(payload, "state", job->ok ? "done" : "error");
            cJSON_AddStringToObject(payload, "path", job->path.c_str());
            cJSON_AddStringToObject(payload, "output", job->output.c_str());
            if(!job->ok)
                cJSON_AddStringToObject(payload, "error", job->error.c_str());
            char* text = cJSON_PrintUnformatted(payload);
            CEventBus::Instance().Publish("media.remux", text != nullptr ? text : "{}");
            cJSON_free(text);
            cJSON_Delete(payload);
            if(job->ok) {
                LINAS_INFO("转封装完成: %s -> %s（视频 %d / 音频 %d 流）", job->path.c_str(),
                           job->output.c_str(), job->result.videoStreams,
                           job->result.audioStreams);
                if(auto* media = dynamic_cast<CMediaLibrary*>(self->m_app->FindModule("media")))
                    media->ScanNow();                  // 增量扫描收录新文件
            } else {
                LINAS_WARN("转封装失败: %s（%s）", job->path.c_str(), job->error.c_str());
            }
            delete job;
        });

    AuditAdmin("media.remux", file, true, "启动转封装");
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "started", true);
    cJSON_AddStringToObject(root, "output", job->output.c_str());
    SendJson(response, root, 202);
    cJSON_Delete(root);
}

/*====================== 重复文件检测 ======================*/

namespace {

/** 后台扫描任务（uv_queue_work） */
struct DedupJob {
    uv_work_t                            req{};
    CApiServer*                          self = nullptr;
    std::vector<CApiServer::DedupRoot>   roots;
    std::vector<CApiServer::DedupGroup>  groups;
    std::atomic<int>                     processed{0};
    std::string                          error;
};

} // namespace

std::vector<CApiServer::DedupRoot> CApiServer::DedupRootsFor(const User& user) {
    CConfig::Reload();
    std::vector<DedupRoot> roots;
    auto add = [&roots](const std::string& path, const std::string& name, bool writable) {
        if(path.empty())
            return;
        std::error_code ec;
        const std::string abs = fs::weakly_canonical(fs::path(path), ec).string();
        if(ec || abs.empty())
            return;
        // 已经被更上层的根覆盖就跳过（避免同一文件被重复统计）
        for(const auto& existing : roots) {
            if(abs == existing.path || (abs.size() > existing.path.size()
                && abs.compare(0, existing.path.size(), existing.path) == 0
                && abs[existing.path.size()] == '/'))
                return;
        }
        DedupRoot root;
        root.path = abs;
        root.share.name = name;
        root.share.path = path;
        root.share.writable = writable;
        roots.push_back(std::move(root));
    };

    // 相册（照片/视频）—— 与网盘是两套存储，这里都覆盖
    add(CConfig::Get("Media", "scanDir", "./photos"), "@album", true);
    // 公共空间
    add(CConfig::Get("Files", "root", "./files"), "@public", true);
    // 私人空间（只有自己）
    const std::string usersRoot = CConfig::Get("Files", "usersRoot", "./users");
    if(!usersRoot.empty() && !user.name.empty())
        add((fs::path(usersRoot) / user.name).string(), "@private", true);
    // 用户可读的共享
    for(const auto& share : ParseSharesFromConfig()) {
        if(!ShareAllows(user, share, ""))
            continue;
        add(share.path, share.name, share.writable);
    }
    return roots;
}

bool CApiServer::StartDedupScan(const User& user) {
    if(m_dedupRunning.exchange(true))
        return false;                                // 已在跑

    auto job = new DedupJob();
    job->self = this;
    job->req.data = job;                             // uv_queue_work 回调通过 req->data 取回
    job->roots = DedupRootsFor(user);
    m_dedupScope = user.name;
    m_dedupRoots = job->roots;
    m_dedupTotal = 0;
    m_dedupProcessed = 0;

    uv_queue_work(m_app->Loop(), &job->req,
        [](uv_work_t* req) {
            DedupJob* job = static_cast<DedupJob*>(req->data);
            // 1) 枚举所有根下的候选文件（跳过回收站与上传中的临时文件）
            std::vector<std::pair<std::string, uint64_t>> files;
            for(const auto& root : job->roots) {
                std::error_code ec;
                for(const auto& entry : fs::recursive_directory_iterator(
                        root.path, fs::directory_options::skip_permission_denied, ec)) {
                    if(ec)
                        break;
                    std::error_code itemEc;
                    if(!entry.is_regular_file(itemEc))
                        continue;
                    if(entry.path().filename().string()
                           .rfind(".linas-part-", 0) == 0)
                        continue;
                    if(CShareTrash::IsTrashPath(entry.path().string()))
                        continue;
                    const uint64_t size = static_cast<uint64_t>(entry.file_size(itemEc));
                    if(itemEc || size == 0)
                        continue;
                    files.emplace_back(entry.path().string(), size);
                }
            }
            job->self->m_dedupTotal = static_cast<int>(files.size());

            // 2) 先按大小分组，只有同尺寸的才需要算哈希
            std::map<uint64_t, std::vector<std::string>> bySize;
            for(const auto& item : files)
                bySize[item.second].push_back(item.first);
            std::vector<std::string> candidates;
            for(const auto& kv : bySize) {
                if(kv.second.size() < 2)
                    continue;
                for(const auto& path : kv.second)
                    candidates.push_back(path);
            }
            job->self->m_dedupTotal = static_cast<int>(candidates.size());

            std::map<std::string, CApiServer::DedupGroup> byHash;
            for(const auto& path : candidates) {
                crypto::SHA1 sha;
                uint8_t digest[20] = {0};
                if(sha.File(path.c_str(), digest) != nullptr) {
                    static const char* kHex = "0123456789abcdef";
                    std::string hex;
                    for(uint8_t b : digest) {
                        hex.push_back(kHex[b >> 4]);
                        hex.push_back(kHex[b & 0x0F]);
                    }
                    CApiServer::DedupGroup& group = byHash[hex];
                    group.hash = hex;
                    std::error_code ec;
                    group.size = static_cast<uint64_t>(fs::file_size(path, ec));
                    group.paths.push_back(path);
                }
                job->processed++;
                job->self->m_dedupProcessed = job->processed.load();
            }
            for(auto& kv : byHash) {
                if(kv.second.paths.size() > 1)
                    job->groups.push_back(std::move(kv.second));
            }
        },
        [](uv_work_t* req, int) {
            DedupJob* job = static_cast<DedupJob*>(req->data);
            CApiServer* self = job->self;
            {
                std::lock_guard<std::mutex> lock(self->m_dedupMutex);
                self->m_dedupGroups = std::move(job->groups);
                self->m_dedupScannedAt = static_cast<int64_t>(std::time(nullptr));
            }
            self->m_dedupRunning = false;
            self->m_dedupProcessed = self->m_dedupTotal.load();
            LINAS_INFO("重复文件检测完成：扫描 %zu 个根，候选 %d 个，重复组 %zu 组",
                       self->m_dedupRoots.size(), self->m_dedupTotal.load(),
                       self->m_dedupGroups.size());
            {
                cJSON* payload = cJSON_CreateObject();
                cJSON_AddStringToObject(payload, "state", "done");
                cJSON_AddNumberToObject(payload, "groups", static_cast<double>(
                    self->m_dedupGroups.size()));
                char* text = cJSON_PrintUnformatted(payload);
                CEventBus::Instance().Publish("media.dedup", text != nullptr ? text : "{}");
                cJSON_free(text);
                cJSON_Delete(payload);
            }
            delete job;
        });
    m_dedupRunning = true;
    return true;
}

bool CApiServer::RemoveDuplicate(const std::string& fsPath, std::string& error) {
    error.clear();
    std::error_code ec;
    if(!fs::is_regular_file(fsPath, ec)) {
        error = "文件不存在";
        return false;
    }
    const std::string target = fs::weakly_canonical(fs::path(fsPath), ec).string();
    if(ec) {
        error = "无法解析路径";
        return false;
    }
    // 必须落在本次扫描覆盖的某个根内（防止越权删除）
    const DedupRoot* matched = nullptr;
    size_t bestLen = 0;
    for(const auto& root : m_dedupRoots) {
        if(target.size() > root.path.size()
           && target.compare(0, root.path.size(), root.path) == 0
           && target[root.path.size()] == '/' && root.path.size() > bestLen) {
            matched = &root;
            bestLen = root.path.size();
        }
    }
    if(matched == nullptr) {
        error = "路径不在可管理范围内";
        return false;
    }
    const std::string rel = target.substr(matched->path.size() + 1);
    if(CShareTrash::Enabled() && CShareTrash::MoveToTrash(matched->share, rel, error))
        return true;
    if(!error.empty())
        return false;
    fs::remove(target, ec);
    if(ec) {
        error = "删除失败: " + ec.message();
        return false;
    }
    return true;
}

void CApiServer::HandleDedup(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                             const std::string& query, uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    User user;
    if(m_authRequired && !Authorize(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    // 兜底：去重会删除磁盘文件，仅管理员可操作
    if(user.role != "admin") {
        SendError(response, 403, "forbidden");
        return;
    }

    if(path == "/api/media/dedup/scan" && msg.method == METHOD::POST) {
        if(!StartDedupScan(user)) {
            SendError(response, 409, "扫描已在进行中");
            return;
        }
        LINAS_INFO("开始重复文件检测（候选 %d 个）", m_dedupTotal.load());
        AuditAdmin("media.dedup", "scan", true, "启动扫描");
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "started", true);
        SendJson(response, root, 202);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/media/dedup" && msg.method == METHOD::GET) {
        cJSON* root = cJSON_CreateObject();
        // 结果按用户隔离：换人看必须自己再扫（私人空间不串）
        const bool mine = (m_dedupScope == user.name);
        if(!mine) {
            cJSON_AddBoolToObject(root, "running", false);
            cJSON_AddNumberToObject(root, "processed", 0);
            cJSON_AddNumberToObject(root, "total", 0);
            cJSON_AddNumberToObject(root, "scannedAt", 0);
            cJSON_AddItemToObject(root, "groups", cJSON_CreateArray());
            cJSON_AddStringToObject(root, "note", "尚未按当前用户扫描");
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        cJSON_AddBoolToObject(root, "running", m_dedupRunning.load());
        cJSON_AddNumberToObject(root, "processed", m_dedupProcessed.load());
        cJSON_AddNumberToObject(root, "total", m_dedupTotal.load());
        cJSON_AddNumberToObject(root, "scannedAt", static_cast<double>(m_dedupScannedAt));
        cJSON* groups = cJSON_CreateArray();
        {
            std::lock_guard<std::mutex> lock(m_dedupMutex);
            for(const auto& group : m_dedupGroups) {
                cJSON* item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "hash", group.hash.c_str());
                cJSON_AddNumberToObject(item, "size", static_cast<double>(group.size));
                cJSON_AddNumberToObject(item, "count",
                                        static_cast<double>(group.paths.size()));
                cJSON* files = cJSON_CreateArray();
                for(const auto& file : group.paths)
                    cJSON_AddItemToArray(files, cJSON_CreateString(file.c_str()));
                cJSON_AddItemToObject(item, "files", files);
                cJSON_AddItemToArray(groups, item);
            }
        }
        cJSON_AddItemToObject(root, "groups", groups);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/media/dedup/delete" && msg.method == METHOD::POST) {
        std::vector<std::string> files;
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr) {
            SendError(response, 400, "invalid json");
            return;
        }
        cJSON* arr = cJSON_GetObjectItemCaseSensitive(body, "paths");
        if(cJSON_IsArray(arr)) {
            const int count = cJSON_GetArraySize(arr);
            for(int i = 0; i < count; ++i) {
                cJSON* item = cJSON_GetArrayItem(arr, i);
                if(cJSON_IsString(item))
                    files.push_back(item->valuestring);
            }
        }
        cJSON_Delete(body);
        if(files.empty()) {
            SendError(response, 400, "缺少 paths");
            return;
        }
        // 删除前刷新一次可管理范围（含相册/公共/私人/共享），并校验每个路径都在其中
        m_dedupRoots = DedupRootsFor(user);
        int removed = 0;
        std::string firstError;
        for(const auto& file : files) {
            std::string error;
            if(RemoveDuplicate(file, error)) {
                m_store.RemoveMedia(file);
                removed++;
            } else if(firstError.empty()) {
                firstError = error;
            }
        }
        AuditAdmin("media.dedup.delete", std::to_string(removed) + " 个文件", removed > 0,
                   firstError);
        if(removed == 0 && !firstError.empty()) {
            SendError(response, 400, firstError.c_str());
            return;
        }
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddNumberToObject(root, "removed", removed);
        if(!firstError.empty())
            cJSON_AddStringToObject(root, "warning", firstError.c_str());
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    SendError(response, 405, "method not allowed");
}

void CApiServer::HandleMediaMeta(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                                 const std::string& query, uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    User user;
    if(m_authRequired && !Authorize(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    if(path == "/api/media/tags" && msg.method == METHOD::GET) {
        cJSON* root = cJSON_CreateArray();
        for(const auto& kv : m_store.AllTags(m_currentUser)) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "tag", kv.first.c_str());
            cJSON_AddNumberToObject(item, "count", static_cast<double>(kv.second));
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    if(msg.method != METHOD::POST) {
        SendError(response, 405, "method not allowed");
        return;
    }

    if(path == "/api/media/favorite") {
        const std::string file = JsonString(msg.content, "path");
        if(file.empty()) {
            SendError(response, 400, "缺少 path");
            return;
        }
        bool favorite = true;
        {
            cJSON* body = cJSON_Parse(msg.content.c_str());
            if(body != nullptr) {
                cJSON* item = cJSON_GetObjectItemCaseSensitive(body, "favorite");
                if(cJSON_IsBool(item) || cJSON_IsNumber(item))
                    favorite = cJSON_IsTrue(item) || (cJSON_IsNumber(item) && item->valuedouble != 0);
                cJSON_Delete(body);
            }
        }
        if(!CanAccessLib(m_store.LibIdOfPath(file))) {
            SendError(response, 403, "forbidden");
            return;
        }
        if(!m_store.SetFavorite(file, favorite, m_currentUser)) {
            SendError(response, 500, "更新失败");
            return;
        }
        AuditAdmin(favorite ? "media.favorite" : "media.unfavorite", file, true);
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddBoolToObject(root, "favorite", favorite);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/media/tags") {
        const std::string file = JsonString(msg.content, "path");
        if(file.empty()) {
            SendError(response, 400, "缺少 path");
            return;
        }
        std::vector<std::string> tags;
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr) {
            SendError(response, 400, "invalid json");
            return;
        }
        cJSON* arr = cJSON_GetObjectItemCaseSensitive(body, "tags");
        if(cJSON_IsArray(arr)) {
            const int count = cJSON_GetArraySize(arr);
            for(int i = 0; i < count; ++i) {
                cJSON* item = cJSON_GetArrayItem(arr, i);
                if(cJSON_IsString(item))
                    tags.push_back(item->valuestring);
            }
        }
        cJSON_Delete(body);
        if(!CanAccessLib(m_store.LibIdOfPath(file))) {
            SendError(response, 403, "forbidden");
            return;
        }
        if(!m_store.SetTags(file, tags, m_currentUser)) {
            SendError(response, 500, "更新失败");
            return;
        }
        AuditAdmin("media.tags", file, true, std::to_string(tags.size()) + " 个标签");
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON* out = cJSON_CreateArray();
        for(const auto& tag : tags)
            cJSON_AddItemToArray(out, cJSON_CreateString(tag.c_str()));
        cJSON_AddItemToObject(root, "tags", out);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    SendError(response, 404, "not found");
}


/*====================== 备份：浏览 / 下载 / 恢复 ======================*/

namespace {

/** 恢复任务（uv_queue_work） */
struct RestoreJob {
    uv_work_t   req{};
    CApiServer* self = nullptr;
    std::string task;
    std::string version;
    std::string contentRoot;
    std::string target;                       // 空 = 恢复到源目录
    std::vector<std::string> paths;
    bool        overwrite = false;
    int         restored = 0;
    int         skipped = 0;
    int         failed = 0;
    std::string error;
};

/** 递归复制（保持相对路径），返回复制文件数；overwrite=false 时跳过已存在文件 */
int CopyTreeForRestore(const fs::path& src, const fs::path& dst, bool overwrite,
                       int& skipped, std::string& error) {
    std::error_code ec;
    if(!fs::exists(src, ec)) {
        error = "源不存在: " + src.string();
        return -1;
    }
    if(!fs::is_directory(src, ec)) {
        if(!overwrite && fs::exists(dst, ec)) {
            skipped++;
            return 0;
        }
        fs::create_directories(dst.parent_path(), ec);
        fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
        if(ec) {
            error = "复制失败: " + src.string() + "（" + ec.message() + "）";
            return -1;
        }
        return 1;
    }
    int copied = 0;
    for(const auto& entry : fs::recursive_directory_iterator(
            src, fs::directory_options::skip_permission_denied, ec)) {
        if(ec)
            break;
        if(!entry.is_regular_file(ec))
            continue;
        if(entry.path().filename().string().rfind(".linas-backup-index", 0) == 0)
            continue;                                  // 跳过内部清单
        const fs::path relative = fs::relative(entry.path(), src, ec);
        const fs::path out = dst / relative;
        if(!overwrite && fs::exists(out, ec)) {
            skipped++;
            continue;
        }
        std::error_code mkEc;
        fs::create_directories(out.parent_path(), mkEc);
        std::error_code copyEc;
        fs::copy_file(entry.path(), out, fs::copy_options::overwrite_existing, copyEc);
        if(copyEc) {
            error = "复制失败: " + entry.path().string() + "（" + copyEc.message() + "）";
            return -1;
        }
        copied++;
    }
    return copied;
}

} // namespace


/*====================== 认证增强 ======================*/

void CApiServer::HandleSessions(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                                uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }
    User user;
    if(m_authRequired && !Authorize(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }

    if(msg.method == METHOD::GET) {
        const bool isAdmin = user.role == "admin";
        const std::string currentId = auth->SessionIdOf(ExtractToken(msg, query));
        cJSON* root = cJSON_CreateArray();
        for(const auto& session : auth->ListSessions(isAdmin ? "" : user.name)) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "id", session.id.c_str());
            cJSON_AddStringToObject(item, "user", session.user.c_str());
            cJSON_AddStringToObject(item, "role", session.role.c_str());
            cJSON_AddStringToObject(item, "ip", session.ip.c_str());
            cJSON_AddNumberToObject(item, "createdAt", static_cast<double>(session.createdAt));
            cJSON_AddNumberToObject(item, "lastSeenAt", static_cast<double>(session.lastSeenAt));
            cJSON_AddNumberToObject(item, "expiresAt", static_cast<double>(session.expiresAt));
            cJSON_AddBoolToObject(item, "current", session.id == currentId);
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(msg.method == METHOD::DEL) {
        const std::string id = UrlDecode(QueryValue(query, "id"));
        std::string error;
        if(!auth->KickSession(id, user.name, user.role == "admin", error)) {
            AuditAdmin("session.kick", id, false, error);
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("session.kick", id, true);
        SendOk(response, 200, "kicked");
        return;
    }

    SendError(response, 405, "method not allowed");
}

void CApiServer::HandleApiTokens(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                                 uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }
    User user;
    if(m_authRequired && !Authorize(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }

    if(msg.method == METHOD::GET) {
        const bool isAdmin = user.role == "admin";
        cJSON* root = cJSON_CreateArray();
        for(const auto& token : auth->ListApiTokens(isAdmin ? "" : user.name)) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddNumberToObject(item, "id", static_cast<double>(token.id));
            cJSON_AddStringToObject(item, "name", token.name.c_str());
            cJSON_AddStringToObject(item, "user", token.user.c_str());
            cJSON_AddStringToObject(item, "scope", token.scope.c_str());
            cJSON_AddStringToObject(item, "prefix", token.prefix.c_str());
            cJSON_AddNumberToObject(item, "expiresAt", static_cast<double>(token.expiresAt));
            cJSON_AddNumberToObject(item, "createdAt", static_cast<double>(token.createdAt));
            cJSON_AddNumberToObject(item, "lastUsedAt", static_cast<double>(token.lastUsedAt));
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(msg.method == METHOD::POST) {
        const std::string name = JsonString(msg.content, "name");
        std::string scope = JsonString(msg.content, "scope");
        int64_t expiresSec = 0;
        {
            cJSON* body = cJSON_Parse(msg.content.c_str());
            if(body != nullptr) {
                cJSON* item = cJSON_GetObjectItemCaseSensitive(body, "expiresSec");
                if(cJSON_IsNumber(item))
                    expiresSec = static_cast<int64_t>(item->valuedouble);
                cJSON_Delete(body);
            }
        }
        if(name.empty()) {
            SendError(response, 400, "缺少名称");
            return;
        }
        if(scope != "read" && scope != "ai")
            scope = "full";
        // ai 范围 Token 能读写全部 AI 结果与媒体路径：仅管理员可创建
        if(scope == "ai" && user.role != "admin") {
            SendError(response, 403, "forbidden");
            return;
        }
        const int64_t expiresAt = expiresSec > 0
                                      ? static_cast<int64_t>(std::time(nullptr)) + expiresSec
                                      : 0;
        std::string token, error;
        if(!auth->CreateApiToken(user.name, name, scope, expiresAt, token, error)) {
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("apitoken.create", name, true, scope);
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddStringToObject(root, "token", token.c_str());   // 仅此一次返回完整令牌
        cJSON_AddStringToObject(root, "scope", scope.c_str());
        cJSON_AddNumberToObject(root, "expiresAt", static_cast<double>(expiresAt));
        SendJson(response, root, 201);
        cJSON_Delete(root);
        return;
    }

    if(msg.method == METHOD::DEL) {
        const int64_t id = std::strtoll(UrlDecode(QueryValue(query, "id")).c_str(), nullptr, 10);
        std::string error;
        if(!auth->RemoveApiToken(id, user.name, user.role == "admin", error)) {
            AuditAdmin("apitoken.remove", std::to_string(id), false, error);
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("apitoken.remove", std::to_string(id), true);
        SendOk(response, 200, "removed");
        return;
    }

    SendError(response, 405, "method not allowed");
}

void CApiServer::HandleTwoFactor(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                                 uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }
    User user;
    std::string query;
    {
        const size_t qpos = msg.path.find('?');
        if(qpos != std::string::npos)
            query = msg.path.substr(qpos + 1);
    }
    if(m_authRequired && !Authorize(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    if(msg.method != METHOD::POST) {
        SendError(response, 405, "method not allowed");
        return;
    }

    if(path == "/api/2fa/status" || path == "/api/2fa/setup") {
        if(path == "/api/2fa/status") {
            cJSON* root = cJSON_CreateObject();
            cJSON_AddBoolToObject(root, "enabled", auth->TwoFactorEnabled(user.name));
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        std::string secret, otpauth;
        if(!auth->StartTwoFactorSetup(user.name, secret, otpauth)) {
            SendError(response, 409, "已启用 2FA，请先关闭");
            return;
        }
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddStringToObject(root, "secret", secret.c_str());
        cJSON_AddStringToObject(root, "otpauth", otpauth.c_str());
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/2fa/enable") {
        const std::string code = JsonString(msg.content, "code");
        std::vector<std::string> recovery;
        std::string error;
        if(!auth->EnableTwoFactor(user.name, code, recovery, error)) {
            AuditAdmin("2fa.enable", user.name, false, error);
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("2fa.enable", user.name, true);
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON* arr = cJSON_CreateArray();
        for(const auto& item : recovery)
            cJSON_AddItemToArray(arr, cJSON_CreateString(item.c_str()));
        cJSON_AddItemToObject(root, "recoveryCodes", arr);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/2fa/disable") {
        const std::string password = JsonString(msg.content, "password");
        const std::string code = JsonString(msg.content, "code");
        std::string error;
        if(!auth->DisableTwoFactor(user.name, password, code, error)) {
            AuditAdmin("2fa.disable", user.name, false, error);
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("2fa.disable", user.name, true);
        SendOk(response, 200, "disabled");
        return;
    }

    SendError(response, 404, "not found");
}

void CApiServer::HandleLogin2FA(uvNetPlus::Http::CHttpMsg& msg,
                                uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    if(msg.method != METHOD::POST) {
        SendError(response, 405, "method not allowed");
        return;
    }
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }
    const std::string challenge = JsonString(msg.content, "challenge");
    const std::string code = JsonString(msg.content, "code");
    std::string reason;
    const std::string token = auth->LoginTwoFactor(challenge, code, &reason);
    if(token.empty()) {
        SendError(response, 401, reason.empty() ? "验证失败" : reason.c_str());
        return;
    }
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "token", token.c_str());
    cJSON_AddNumberToObject(root, "expiresIn", m_sessionTtl);
    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::HandleBackupBrowse(const std::string& query,
                                    uvNetPlus::Http::CHttpResponse& response) {
    auto* backup = dynamic_cast<CBackupManager*>(m_app->FindModule("backup"));
    if(backup == nullptr) {
        SendError(response, 503, "backup module not available");
        return;
    }
    const std::string task = UrlDecode(QueryValue(query, "task"));
    const std::string version = UrlDecode(QueryValue(query, "version"));
    const std::string path = UrlDecode(QueryValue(query, "path"));

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "task", task.c_str());
    cJSON_AddStringToObject(root, "version", version.c_str());
    cJSON_AddStringToObject(root, "path", path.c_str());

    cJSON* versions = cJSON_CreateArray();
    for(const auto& v : backup->ListVersions(task))
        cJSON_AddItemToArray(versions, cJSON_CreateString(v.c_str()));
    cJSON_AddItemToObject(root, "versions", versions);

    std::vector<CBackupManager::BrowseEntry> entries;
    std::string contentRoot;
    std::string error;
    if(version.empty() && !backup->ListVersions(task).empty()) {
        // 版本化任务：先让前端挑一个版本（200，不当作错误）
        cJSON_AddBoolToObject(root, "needsVersion", true);
        cJSON_AddItemToObject(root, "entries", cJSON_CreateArray());
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    if(!backup->Browse(task, version, path, entries, contentRoot, error)) {
        cJSON_AddStringToObject(root, "error", error.c_str());
        SendJson(response, root, error == "路径越界" ? 403 : 404);
        cJSON_Delete(root);
        return;
    }
    cJSON* list = cJSON_CreateArray();
    for(const auto& item : entries) {
        cJSON* node = cJSON_CreateObject();
        cJSON_AddStringToObject(node, "name", item.name.c_str());
        cJSON_AddBoolToObject(node, "isDir", item.isDir);
        cJSON_AddNumberToObject(node, "size", static_cast<double>(item.size));
        cJSON_AddNumberToObject(node, "mtime", static_cast<double>(item.mtime));
        cJSON_AddItemToArray(list, node);
    }
    cJSON_AddItemToObject(root, "entries", list);
    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::HandleBackupDownload(const uvNetPlus::Http::CHttpMsg& msg,
                                      const std::string& query,
                                      uvNetPlus::Http::CHttpResponse& response) {
    auto* backup = dynamic_cast<CBackupManager*>(m_app->FindModule("backup"));
    if(backup == nullptr) {
        SendError(response, 503, "backup module not available");
        return;
    }
    const std::string task = UrlDecode(QueryValue(query, "task"));
    const std::string version = UrlDecode(QueryValue(query, "version"));
    const std::string path = UrlDecode(QueryValue(query, "path"));
    std::string contentRoot;
    std::string error;
    if(!backup->ContentRoot(task, version, contentRoot, error)) {
        SendError(response, 404, error.c_str());
        return;
    }
    std::error_code ec;
    const fs::path root = fs::weakly_canonical(fs::path(contentRoot), ec);
    const fs::path target = path.empty() ? root : fs::weakly_canonical(root / path, ec);
    const std::string targetStr = target.string();
    const std::string rootStr = root.string();
    if(ec || targetStr.size() <= rootStr.size()
       || targetStr.compare(0, rootStr.size(), rootStr) != 0) {
        SendError(response, 403, "路径越界");
        return;
    }
    if(!fs::is_regular_file(targetStr, ec)) {
        SendError(response, 404, "not found");
        return;
    }
    const std::string name = fs::path(targetStr).filename().string();
    ServeFileWithRange(msg, response, targetStr, MimeType(targetStr),
                       "attachment; filename=\"" + name + "\"; filename*=UTF-8''"
                       + UrlEncode(name),
                       static_cast<uint64_t>(CConfig::GetInt("Web", "downloadMaxBytesPerSec", 0)));
}

void CApiServer::HandleBackupRestore(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                                     uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    auto* backup = dynamic_cast<CBackupManager*>(m_app->FindModule("backup"));
    if(backup == nullptr) {
        SendError(response, 503, "backup module not available");
        return;
    }
    if(msg.method != METHOD::POST) {
        SendError(response, 405, "method not allowed");
        return;
    }
    std::string task, version, target, error;
    std::vector<std::string> paths;
    bool overwrite = false;
    {
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr) {
            SendError(response, 400, "invalid json");
            return;
        }
        auto text = [body](const char* key) -> std::string {
            cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
            return cJSON_IsString(item) ? item->valuestring : std::string();
        };
        task = text("task");
        version = text("version");
        target = text("target");
        cJSON* ov = cJSON_GetObjectItemCaseSensitive(body, "overwrite");
        overwrite = cJSON_IsTrue(ov) || (cJSON_IsNumber(ov) && ov->valuedouble != 0);
        cJSON* arr = cJSON_GetObjectItemCaseSensitive(body, "paths");
        if(cJSON_IsArray(arr)) {
            const int count = cJSON_GetArraySize(arr);
            for(int i = 0; i < count; ++i) {
                cJSON* item = cJSON_GetArrayItem(arr, i);
                if(cJSON_IsString(item))
                    paths.push_back(item->valuestring);
            }
        }
        cJSON_Delete(body);
    }
    if(target.empty()) {
        SendError(response, 400, "必须指定 target（恢复目标目录）");
        return;
    }
    if(paths.empty())
        paths.push_back("");                      // 空路径 = 整个备份

    std::string contentRoot;
    if(!backup->ContentRoot(task, version, contentRoot, error)) {
        SendError(response, 404, error.c_str());
        return;
    }

    auto job = new RestoreJob();
    job->self = this;
    job->req.data = job;
    job->task = task;
    job->version = version;
    job->contentRoot = contentRoot;
    job->target = target;
    job->paths = paths;
    job->overwrite = overwrite;
    uv_queue_work(m_app->Loop(), &job->req,
        [](uv_work_t* req) {
            RestoreJob* job = static_cast<RestoreJob*>(req->data);
            std::error_code ec;
            if(!fs::exists(job->target, ec)) {
                fs::create_directories(job->target, ec);
                if(ec) {
                    job->error = "无法创建恢复目标目录";
                    job->failed++;
                    return;
                }
            }
            for(const auto& path : job->paths) {
                const fs::path src = path.empty() ? fs::path(job->contentRoot)
                                                  : (fs::path(job->contentRoot) / path);
                const fs::path dst = path.empty() ? fs::path(job->target)
                                                  : (fs::path(job->target) / path);
                std::string copyError;
                const int copied = CopyTreeForRestore(src, dst, job->overwrite,
                                                      job->skipped, copyError);
                if(copied < 0) {
                    job->failed++;
                    if(job->error.empty())
                        job->error = copyError;
                } else {
                    job->restored += copied;
                }
            }
        },
        [](uv_work_t* req, int) {
            RestoreJob* job = static_cast<RestoreJob*>(req->data);
            CApiServer* self = job->self;
            LINAS_INFO("备份恢复完成: 任务 %s → %s（恢复 %d，跳过 %d，失败 %d）",
                       job->task.c_str(), job->target.c_str(), job->restored, job->skipped,
                       job->failed);
            cJSON* payload = cJSON_CreateObject();
            cJSON_AddStringToObject(payload, "state", job->failed > 0 ? "error" : "done");
            cJSON_AddStringToObject(payload, "task", job->task.c_str());
            cJSON_AddNumberToObject(payload, "restored", job->restored);
            cJSON_AddNumberToObject(payload, "skipped", job->skipped);
            cJSON_AddNumberToObject(payload, "failed", job->failed);
            char* text = cJSON_PrintUnformatted(payload);
            CEventBus::Instance().Publish("backup.restore", text != nullptr ? text : "{}");
            cJSON_free(text);
            cJSON_Delete(payload);
            delete job;
        });

    AuditAdmin("backup.restore", task + " → " + target, true,
               std::to_string(paths.size()) + " 项，overwrite=" + (overwrite ? "1" : "0"));
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "started", true);
    SendJson(response, root, 202);
    cJSON_Delete(root);
}

void CApiServer::HandleTrash(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                             const std::string& query, uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    User user;
    if(m_authRequired && !Authorize(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    const std::string shareName = UrlDecode(QueryValue(query, "share"));

    // 回收站保留期：立即清理所有根的过期条目（管理员）
    if(path == "/api/trash/prune") {
        if(msg.method != METHOD::POST) {
            SendError(response, 405, "method not allowed");
            return;
        }
        const int removed = PruneTrashes(true);
        AuditAdmin("trash.prune", "all", true, std::to_string(removed) + " 个条目");
        const std::string message = "pruned " + std::to_string(removed);
        SendOk(response, 200, message.c_str());
        return;
    }

    if(path == "/api/trash" && msg.method == METHOD::GET) {
        ShareDef share;
        std::string fsPath;
        if(!ResolveSharePath(user, shareName, "", false, share, fsPath, response))
            return;
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "share", share.name.c_str());
        cJSON_AddBoolToObject(root, "enabled", CShareTrash::Enabled());
        cJSON_AddBoolToObject(root, "writable", ShareAllowsWrite(user, share, "webdav"));
        cJSON* entries = cJSON_CreateArray();
        for(const auto& item : CShareTrash::List(share)) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "id", item.id.c_str());
            cJSON_AddStringToObject(node, "path", item.relPath.c_str());
            cJSON_AddBoolToObject(node, "isDir", item.isDir);
            cJSON_AddNumberToObject(node, "size", static_cast<double>(item.size));
            cJSON_AddNumberToObject(node, "ts", static_cast<double>(item.ts));
            cJSON_AddItemToArray(entries, node);
        }
        cJSON_AddItemToObject(root, "entries", entries);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(msg.method == METHOD::POST
       && (path == "/api/trash/restore" || path == "/api/trash/purge")) {
        ShareDef share;
        std::string fsPath;
        if(!ResolveSharePath(user, shareName, "", true, share, fsPath, response))
            return;
        const std::string id = JsonString(msg.content, "id");
        std::string error;
        if(path == "/api/trash/restore") {
            if(!CShareTrash::Restore(share, id, error)) {
                AuditAdmin("trash.restore", shareName + ":" + id, false, error);
                SendError(response, 400, error.c_str());
                return;
            }
            AuditAdmin("trash.restore", shareName + ":" + id, true);
            SendOk(response, 200, "restored");
            return;
        }
        if(!CShareTrash::Purge(share, id, error)) {
            AuditAdmin("trash.purge", shareName + ":" + id, false, error);
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("trash.purge", shareName + ":" + (id.empty() ? "(全部)" : id), true);
        SendOk(response, 200, "purged");
        return;
    }

    SendError(response, 405, "method not allowed");
}

void CApiServer::HandleFilesZip(const uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                                uvNetPlus::Http::CHttpResponse& response) {
    User user;
    if(m_authRequired && !const_cast<CApiServer*>(this)->Authorize(
            const_cast<uvNetPlus::Http::CHttpMsg&>(msg), query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    const std::string shareName = UrlDecode(QueryValue(query, "share"));
    const std::string relPath = UrlDecode(QueryValue(query, "path"));
    ShareDef share;
    std::string fsPath;
    if(!ResolveSharePath(user, shareName, relPath, false, share, fsPath, response))
        return;
    std::error_code ec;
    if(!fs::is_directory(fsPath, ec)) {
        SendError(response, 400, "path 必须是目录");
        return;
    }

    const std::string baseName = fs::path(fsPath).filename().string();
    auto zip = std::make_shared<CZipStream>(*m_app, response,
                                            (baseName.empty() ? std::string("files")
                                                              : baseName) + ".zip");
    size_t added = 0;
    const std::string trashName = CShareTrash::TrashDirName();
    for(const auto& entry : fs::recursive_directory_iterator(
            fsPath, fs::directory_options::skip_permission_denied, ec)) {
        if(ec)
            break;
        if(!entry.is_regular_file(ec))
            continue;
        const std::string name = entry.path().filename().string();
        if(name.rfind(".linas-backup-index", 0) == 0
           || CShareTrash::IsTrashPath(entry.path().string()))
            continue;                              // 内部清单与回收站不进归档
        const fs::path relative = fs::relative(entry.path(), fsPath, ec);
        if(ec)
            break;
        if(zip->AddFile(entry.path().string(), relative.string()))
            added++;
    }
    if(added == 0) {
        // 空目录：仍返回一个合法的空 zip
        zip->Start();
        return;
    }
    AuditAdmin("files.zip", shareName + ":" + relPath, true,
               std::to_string(added) + " 个文件");
    zip->Start();
}

void CApiServer::HandleFileDownload(const uvNetPlus::Http::CHttpMsg& msg,
                                    const std::string& query,
                                    uvNetPlus::Http::CHttpResponse& response) {
    User user;
    if(m_authRequired && !const_cast<CApiServer*>(this)->Authorize(
            const_cast<uvNetPlus::Http::CHttpMsg&>(msg), query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    const std::string shareName = UrlDecode(QueryValue(query, "share"));
    const std::string relPath = UrlDecode(QueryValue(query, "path"));
    ShareDef share;
    std::string fsPath;
    if(!ResolveSharePath(user, shareName, relPath, false, share, fsPath, response))
        return;
    std::error_code ec;
    if(!fs::is_regular_file(fsPath, ec)) {
        SendError(response, 404, "not found");
        return;
    }
    const std::string name = fs::path(fsPath).filename().string();
    ServeFileWithRange(msg, response, fsPath, MimeType(fsPath),
                       "attachment; filename=\"" + name + "\"; filename*=UTF-8''"
                       + UrlEncode(name),
                       static_cast<uint64_t>(CConfig::GetInt("Web", "downloadMaxBytesPerSec", 0)));
}

bool CApiServer::HandleUploadHeaders(uvNetPlus::Http::CHttpMsg& msg,
                                     uvNetPlus::Http::CHttpResponse& response) {
    if(msg.method != uvNetPlus::Http::METHOD::PUT)
        return true;
    std::string path = msg.path;
    std::string query;
    const size_t qpos = path.find('?');
    if(qpos != std::string::npos) {
        query = path.substr(qpos + 1);
        path = path.substr(0, qpos);
    }
    if(path != "/api/files/upload")
        return true;

    User user;
    if(m_authRequired && !Authorize(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return false;
    }
    // 只读 Token 不得写文件（在接收请求体之前拒绝，避免白写临时文件）
    if(user.scope == "read" || user.scope == "ai") {
        SendError(response, 403, "forbidden");
        return false;
    }
    const std::string shareName = UrlDecode(QueryValue(query, "share"));
    const std::string relPath = UrlDecode(QueryValue(query, "path"));
    if(relPath.empty() || relPath.back() == '/') {
        SendError(response, 400, "path must be a file");
        return false;
    }

    ShareDef share;
    std::string fsPath;
    if(!ResolveSharePath(user, shareName, relPath, true, share, fsPath, response))
        return false;

    std::error_code ec;
    if(fs::is_directory(fsPath, ec)) {
        SendError(response, 409, "target is a directory");
        return false;
    }
    // 硬配额：Content-Length 已知时按该值预检（不足 → 507，请求体不会被接收）
    if(auto* storage = dynamic_cast<CStorageManager*>(m_app->FindModule("storage"))) {
        std::string quotaError;
        if(!storage->CheckWriteAllowed(fsPath, msg.contentLen, quotaError)) {
            LINAS_WARN("文件上传被配额拒绝: %s（%s）", fsPath.c_str(), quotaError.c_str());
            response.WriteHead(507, "Insufficient Storage", "Content-Length: 0\r\n");
            response.End();
            return false;
        }
    }

    if(fs::path(fsPath).has_parent_path())
        fs::create_directories(fs::path(fsPath).parent_path(), ec);

    auto state = std::make_shared<UploadState>();
    state->fsPath = fsPath;
    state->share = shareName;
    state->relPath = relPath;
    state->tmpPath = fsPath + ".linas-upload";
    state->out = std::make_shared<std::ofstream>(state->tmpPath,
                                                 std::ios::binary | std::ios::trunc);
    if(!*state->out) {
        SendError(response, 500, "cannot write file");
        return false;
    }
    const void* key = &msg;
    m_uploads[key] = state;
    // 客户端中断上传：关闭并删除临时文件（避免残留 .linas-upload）
    response.OnClose = [this, key, state](uvNetPlus::Http::CHttpResponse&) {
        if(state->out)
            state->out->close();
        std::error_code rmEc;
        fs::remove(state->tmpPath, rmEc);
        auto it = m_uploads.find(key);
        if(it != m_uploads.end() && it->second == state)
            m_uploads.erase(it);
        LINAS_WARN("上传中断，已清理临时文件: %s", state->tmpPath.c_str());
    };
    msg.bodySink = [state](const char* data, size_t len) -> bool {
        state->out->write(data, static_cast<std::streamsize>(len));
        if(!state->out->good()) {
            state->failed = true;
            return false;
        }
        state->written += len;
        return true;
    };
    return true;                                  // 接管请求体
}

void CApiServer::ServeMediaFile(const uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                                uvNetPlus::Http::CHttpResponse& response) {
    const std::string file = UrlDecode(QueryValue(query, "path"));
    // 图库授权：外面目录直接 403；索引内条目还要按图库授权判定
    if(!CheckMediaPathAccess(file, false, response))
        return;
    std::error_code ec;
    if(!fs::is_regular_file(file, ec)) {
        SendError(response, 404, "not found");
        return;
    }
    ServeFileWithRange(msg, response, file, MimeType(file));
}

void CApiServer::ServeFileWithRange(const uvNetPlus::Http::CHttpMsg& msg,
                                    uvNetPlus::Http::CHttpResponse& response,
                                    const std::string& fsPath, const std::string& contentType,
                                    const std::string& disposition, uint64_t bytesPerSec) {
    std::error_code ec;
    const uint64_t total = static_cast<uint64_t>(fs::file_size(fsPath, ec));
    if(ec) {
        SendError(response, 404, "not found");
        return;
    }

    // ---- 解析 Range（仅支持单区间）----
    uint64_t start = 0;
    uint64_t end = total > 0 ? total - 1 : 0;
    bool partial = false;
    const std::string range = GetHeader(msg, "Range");
    if(!range.empty() && range.rfind("bytes=", 0) == 0 && range.find(',') == std::string::npos) {
        const std::string spec = range.substr(6);
        const size_t dash = spec.find('-');
        if(dash == std::string::npos) {
            SendError(response, 400, "bad range");
            return;
        }
        const std::string first = spec.substr(0, dash);
        const std::string last = spec.substr(dash + 1);
        if(first.empty()) {                       // bytes=-N → 末尾 N 字节
            const uint64_t suffix = std::strtoull(last.c_str(), nullptr, 10);
            if(suffix > 0) {
                start = suffix >= total ? 0 : total - suffix;
                partial = true;
            }
        } else {
            start = std::strtoull(first.c_str(), nullptr, 10);
            if(!last.empty()) {
                end = std::strtoull(last.c_str(), nullptr, 10);
                if(end >= total && total > 0)
                    end = total - 1;
            }
            partial = true;
        }
        if(total == 0 || start >= total || start > end) {
            std::string head = "Content-Range: bytes */" + std::to_string(total)
                               + "\r\nContent-Length: 0\r\nAccept-Ranges: bytes\r\n";
            response.statusCode = 416;
            response.WriteHead(416, "Range Not Satisfiable", head);
            response.End();
            return;
        }
    }

    const uint64_t length = total == 0 ? 0 : (end - start + 1);
    std::string head;
    head += "Content-Type: " + contentType + "\r\n";
    head += "Content-Length: " + std::to_string(length) + "\r\n";
    head += "Accept-Ranges: bytes\r\n";
    head += "Cache-Control: private, max-age=60\r\n";
    head += "X-Content-Type-Options: nosniff\r\n";
    if(!disposition.empty())
        head += "Content-Disposition: " + disposition + "\r\n";
    if(partial)
        head += "Content-Range: bytes " + std::to_string(start) + "-" + std::to_string(end)
                + "/" + std::to_string(total) + "\r\n";

    const int status = partial ? 206 : 200;
    response.async = true;                        // 回调返回后继续发送
    response.statusCode = status;
    response.WriteHead(status, partial ? "Partial Content" : "", head);

    if(length == 0) {
        response.End();
        return;
    }

    struct Stream {
        std::shared_ptr<std::ifstream> in;
        uint64_t remaining = 0;
        uint64_t timer = 0;
        bool     cancelled = false;
    };
    auto st = std::make_shared<Stream>();
    st->in = std::make_shared<std::ifstream>(fsPath, std::ios::binary);
    st->in->seekg(static_cast<std::streamoff>(start), std::ios::beg);
    if(!*st->in) {
        response.End();
        return;
    }
    st->remaining = length;

    response.OnClose = [this, st](uvNetPlus::Http::CHttpResponse&) {
        st->cancelled = true;
        if(st->timer != 0) {
            m_app->Scheduler().Cancel(st->timer);
            st->timer = 0;
        }
    };

    // 背压：发送队列积压低于阈值才继续读下一块。
    // 限速（bytesPerSec>0）通过调整块大小与泵间隔实现，避免在事件循环里 sleep。
    size_t kChunk = 256 * 1024;
    const size_t kHighWater = 2 * 1024 * 1024;
    uint64_t pumpIntervalMs = 1;
    if(bytesPerSec > 0) {
        kChunk = static_cast<size_t>(std::max<uint64_t>(16 * 1024, bytesPerSec / 4));
        kChunk = std::min<size_t>(kChunk, 256 * 1024);
        pumpIntervalMs = std::max<uint64_t>(1, static_cast<uint64_t>(kChunk) * 1000
                                                  / bytesPerSec);
    }
    // 限速时每个 tick 只发一块（配合间隔实现速率）；不限速时按队列水位尽量发满
    const size_t tickBudget = bytesPerSec > 0 ? kChunk : kHighWater;
    auto pump = [this, &response, st, kChunk, kHighWater, tickBudget, pumpIntervalMs]() {
        auto& res = response;
        if(st->cancelled) {
            m_app->Scheduler().Cancel(st->timer);
            st->timer = 0;
            return;
        }
        size_t sentThisTick = 0;
        while(st->remaining > 0 && res.PendingBytes() < kHighWater
              && sentThisTick < tickBudget) {
            const size_t want = static_cast<size_t>(
                std::min<uint64_t>(kChunk, st->remaining));
            std::vector<char> buf(want);
            st->in->read(buf.data(), static_cast<std::streamsize>(want));
            const std::streamsize got = st->in->gcount();
            if(got <= 0) {                        // 文件被截断：按已发送长度结束
                st->remaining = 0;
                break;
            }
            res.Write(std::string_view(buf.data(), static_cast<size_t>(got)));
            st->remaining -= static_cast<uint64_t>(got);
            sentThisTick += static_cast<size_t>(got);
        }
        if(st->remaining == 0) {
            m_app->Scheduler().Cancel(st->timer);
            st->timer = 0;
            res.End();
        }
    };
    // 注意：Scheduler::Every 的首次触发延迟为 0，会立刻执行一次，
    // 因此这里不要再手动调用 pump()（否则会在同一 tick 多发一块，破坏限速节奏）。
    st->timer = m_app->Scheduler().Every(pumpIntervalMs, pump);
}

void CApiServer::ServeThumb(const std::string& query, uvNetPlus::Http::CHttpResponse& response) {
    std::string thumb = UrlDecode(QueryValue(query, "path"));
    if(!CheckMediaPathAccess(thumb, true, response))
        return;

    std::string body;
    if(!ReadFile(thumb, body)) {
        SendError(response, 404, "not found");
        return;
    }
    SendBinary(response, 200, "image/png", body);
}

LINAS_REGISTER_MODULE("webapi", CApiServer);

} // namespace linas

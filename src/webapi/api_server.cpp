#include "api_server.h"

#include <cstdlib>

#include "application.h"
#include "auth_manager.h"
#include "config.h"
#include "cJSON.h"
#include "disk_manager.h"
#include "log.h"
#include "media_library.h"

namespace linas {

namespace {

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

void SendJson(uvNetPlus::Http::CHttpResponse& response, cJSON* root, int status = 200) {
    char* text = cJSON_PrintUnformatted(root);
    std::string body = text != nullptr ? text : "";
    if(text != nullptr)
        cJSON_free(text);

    std::string head = "Content-Type: application/json\r\nContent-Length: "
        + std::to_string(body.size()) + "\r\n";
    response.WriteHead(status, "", head);
    response.End(body);
}

void SendError(uvNetPlus::Http::CHttpResponse& response, int status, const char* message) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "error", message);
    SendJson(response, root, status);
    cJSON_Delete(root);
}

} // namespace

bool CApiServer::Init(CApplication& app) {
    m_app = &app;
    m_host = CConfig::Get("Web", "host", "0.0.0.0");
    m_port = CConfig::GetInt("Web", "port", 8080);
    m_authRequired = CConfig::GetBool("Web", "authRequired", true);
    m_sessionTtl = CConfig::GetInt("Web", "sessionTtl", 86400);

    std::string dbFile = CConfig::Get("Database", "file", "./data/linas.db");
    m_store.Open(dbFile);
    return true;
}

void CApiServer::Start() {
    m_started = std::chrono::steady_clock::now();

    m_server = m_app->Net()->CreateHttpServer();
    m_server->OnRequest = [this](uvNetPlus::Http::CHttpServer&,
                                 uvNetPlus::Http::CHttpMsg& msg,
                                 uvNetPlus::Http::CHttpResponse& response) {
        Handle(msg, response);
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

void CApiServer::Stop() {
    if(m_server) {
        m_server->Close();
        m_server.reset();
    }
    m_store.Close();
}

bool CApiServer::Authorize(uvNetPlus::Http::CHttpMsg& msg, const std::string& query) {
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        // 未注册认证模块时不做限制（便于单独运行 webapi）
        return true;
    }

    std::string token = ExtractToken(msg, query);
    User user;
    return auth->Validate(token, user);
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

    std::string token = auth->Login(username, password, m_sessionTtl);
    if(token.empty()) {
        SendError(response, 401, "invalid credentials");
        return;
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "token", token.c_str());
    cJSON_AddNumberToObject(root, "expiresIn", m_sessionTtl);
    cJSON_AddStringToObject(root, "username", username.c_str());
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
        cJSON_AddStringToObject(root, "status", "ok");
        cJSON_AddStringToObject(root, "app", m_app->Name().c_str());
        cJSON_AddStringToObject(root, "version", Version());
        cJSON_AddNumberToObject(root, "uptime", static_cast<double>(uptime));
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    if(path == "/api/login") {
        HandleLogin(msg, response);
        return;
    }
    if(path == "/api/logout") {
        HandleLogout(msg, query, response);
        return;
    }

    // ---- 鉴权中间件 ----
    if(m_authRequired && !Authorize(msg, query)) {
        SendError(response, 401, "unauthorized");
        return;
    }

    if(msg.method != METHOD::GET) {
        SendError(response, 405, "method not allowed");
        return;
    }

    // ---- 受保护接口 ----
    if(path == "/api/disks") {
        cJSON* root = cJSON_CreateArray();
        auto* disks = dynamic_cast<CDiskManager*>(m_app->FindModule("storage"));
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

    if(path == "/api/media") {
        int limit = QueryInt(query, "limit", 100);
        int offset = QueryInt(query, "offset", 0);
        cJSON* root = cJSON_CreateArray();
        for(const auto& record : m_store.ListMedia(limit, offset)) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "path", record.path.c_str());
            cJSON_AddStringToObject(item, "name", record.name.c_str());
            cJSON_AddStringToObject(item, "format", record.format.c_str());
            cJSON_AddStringToObject(item, "kind", MediaKindName(record.kind));
            cJSON_AddNumberToObject(item, "size", static_cast<double>(record.size));
            cJSON_AddNumberToObject(item, "mtime", static_cast<double>(record.mtime));
            cJSON_AddNumberToObject(item, "taken", static_cast<double>(record.taken));
            if(!record.thumb.empty())
                cJSON_AddStringToObject(item, "thumb", record.thumb.c_str());
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/users") {
        cJSON* root = cJSON_CreateArray();
        auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
        if(auth != nullptr) {
            for(const auto& user : auth->ListUsers()) {
                cJSON* item = cJSON_CreateObject();
                cJSON_AddNumberToObject(item, "id", user.id);
                cJSON_AddStringToObject(item, "name", user.name.c_str());
                cJSON_AddStringToObject(item, "role", user.role.c_str());
                cJSON_AddItemToArray(root, item);
            }
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    SendError(response, 404, "not found");
}

} // namespace linas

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

} // namespace

bool CApiServer::Init(CApplication& app) {
    m_app = &app;
    m_host = CConfig::Get("Web", "host", "0.0.0.0");
    m_port = CConfig::GetInt("Web", "port", 8080);

    std::string dbFile = CConfig::Get("Database", "file", "./data/linas.db");
    m_store.Open(dbFile);
    return true;
}

void CApiServer::Start() {
    m_started = std::chrono::steady_clock::now();

    m_server = m_app->Net()->CreateHttpServer();
    m_server->OnRequest = [this](uvNetPlus::Http::CHttpServer& server,
                                 uvNetPlus::Http::CHttpMsg& msg,
                                 uvNetPlus::Http::CHttpResponse& response) {
        Handle(server, msg, response);
    };
    m_server->OnListen = [](uvNetPlus::Http::CHttpServer&, std::string_view err) {
        if(err.empty())
            LINAS_INFO("HTTP API 服务已启动");
        else
            LINAS_ERROR("HTTP 监听失败: %.*s", static_cast<int>(err.size()), err.data());
    };

    if(m_server->Listen(m_host, static_cast<uint32_t>(m_port)))
        LINAS_INFO("HTTP API 监听 %s:%d", m_host.c_str(), m_port);
}

void CApiServer::Stop() {
    if(m_server) {
        m_server->Close();
        m_server.reset();
    }
    m_store.Close();
}

void CApiServer::Handle(uvNetPlus::Http::CHttpServer& server,
                        uvNetPlus::Http::CHttpMsg& msg,
                        uvNetPlus::Http::CHttpResponse& response) {
    (void)server;

    std::string path = msg.path;
    std::string query;
    size_t qpos = path.find('?');
    if(qpos != std::string::npos) {
        query = path.substr(qpos + 1);
        path = path.substr(0, qpos);
    }

    if(msg.method != uvNetPlus::Http::METHOD::GET) {
        cJSON* err = cJSON_CreateObject();
        cJSON_AddStringToObject(err, "error", "method not allowed");
        SendJson(response, err, 405);
        cJSON_Delete(err);
        return;
    }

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

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "error", "not found");
    SendJson(response, root, 404);
    cJSON_Delete(root);
}

} // namespace linas

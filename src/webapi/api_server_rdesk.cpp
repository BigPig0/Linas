// 远程桌面（RustDesk）客户端 API + 管理页数据接口。
//
// 背景：RustDesk 桌面客户端在「API 服务器」配置后，会调用固定的 /api/login、
// /api/currentUser、/api/ab 等端点（路径由客户端硬编码，无法加前缀）。linas-web
// 自身的 /api/login 已被管理页占用，因此这里用独立监听（[RDesk] apiPort，
// 默认 21114）提供客户端 API；鉴权直接复用 CAuthManager（同一套用户/会话表）。
//
// 地址簿采用客户端的 legacy 模式：/api/ab/personal 返回 null（未实现新式
// 多地址簿 guid 体系），客户端回落到 GET/POST /api/ab 整本同步——数据按用户
// 原样存 rdesk_ab，服务端不解析内容，协议上完全兼容官方客户端。

#include "api_server.h"

#include <cctype>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <vector>

#include "api_server_util.h"
#include "application.h"
#include "config.h"
#include "config_writer.h"
#include "database.h"
#include "i_http.h"
#include "log.h"
#include "rdesk_server.h"

namespace linas {

namespace {

constexpr const char* kRdeskCors =
    "Access-Control-Allow-Origin: *\r\n"
    "Access-Control-Allow-Headers: Authorization, Content-Type\r\n"
    "Access-Control-Allow-Methods: GET, POST, PUT, DELETE, OPTIONS\r\n";

void SendRdeskJson(uvNetPlus::Http::CHttpResponse& response, cJSON* root, int status = 200) {
    SendJson(response, root, status, kRdeskCors);
}

void SendRdeskError(uvNetPlus::Http::CHttpResponse& response, int status, const char* message) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "error", message);
    SendRdeskJson(response, root, status);
    cJSON_Delete(root);
}

/** SQL 字符串字面量（单引号转义；仅用于用户名/固定列）。 */
std::string SqlStr(const std::string& value) {
    std::string out = "'";
    for(char c : value) {
        if(c == '\'')
            out += "''";
        else
            out += c;
    }
    out += "'";
    return out;
}

/** RustDesk 客户端期望的 UserPayload（flutter/lib/common/hbbs/hbbs.dart）。 */
cJSON* UserPayloadJson(const User& user) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "name", user.name.c_str());
    cJSON_AddStringToObject(root, "display_name", user.name.c_str());
    cJSON_AddStringToObject(root, "avatar", "");
    cJSON_AddStringToObject(root, "email", "");
    cJSON_AddStringToObject(root, "note", "");
    cJSON_AddNumberToObject(root, "status", 1);
    cJSON_AddBoolToObject(root, "is_admin", user.role == "admin");
    return root;
}

/** 读服务器公钥（客户端 Key）：keyFile + ".pub" 的内容。 */
std::string ReadServerKey(const std::string& keyFile) {
    if(keyFile.empty())
        return "";
    std::ifstream in(keyFile + ".pub");
    if(!in)
        return "";
    std::string key;
    std::getline(in, key);
    while(!key.empty() && std::isspace(static_cast<unsigned char>(key.back())))
        key.pop_back();
    return key;
}

} // namespace

/**
 * rdesk 数据连接：rdesk 模块同进程（linas-web 内嵌形态）时直接复用其连接，
 * 避免两个 sqlite 连接写同一文件；独立运行 webapi 时回落到自己的 m_rdeskDb。
 */
CDatabase* CApiServer::RdeskDb() {
    if(auto* rdesk = dynamic_cast<rdesk::CRdeskServer*>(m_app->FindModule("rdesk")))
        return rdesk->Db().IsOpen() ? &rdesk->Db() : nullptr;
    if(!m_rdeskDb.IsOpen()
       && !m_rdeskDb.Open(CApplication::DatabaseConfig()))
        return nullptr;
    return &m_rdeskDb;
}

/** 免密凭据表（登录用户私有：设备密码 hash，网页端「登录即控」用）。 */
bool CApiServer::EnsureRdeskCredTable() {
    CDatabase* db = RdeskDb();
    if(db == nullptr)
        return false;
    return db->Execute(
        "CREATE TABLE IF NOT EXISTS rdesk_cred ("
        "username varchar(255) not null,"
        "peer_id varchar(100) not null,"
        "hash varchar(128) not null,"
        "updated_at integer not null default 0,"
        "primary key (username, peer_id))");
}

/**
 * GET  → {"credentials": {peerId: hashB64, ...}}（调用者本人）
 * POST {peerId, hash} → 保存/覆盖本人对该设备的免密 hash
 */
void CApiServer::HandleRdeskCredentials(uvNetPlus::Http::CHttpMsg& msg,
                                        uvNetPlus::Http::CHttpResponse& response) {
    CDatabase* db = RdeskDb();
    if(db == nullptr || !EnsureRdeskCredTable()) {
        SendRdeskError(response, 503, "database unavailable");
        return;
    }
    if(msg.method == uvNetPlus::Http::METHOD::GET) {
        auto result = db->Query("SELECT peer_id, hash FROM rdesk_cred WHERE username = "
                                + SqlStr(m_currentUser) + " ORDER BY peer_id");
        cJSON* creds = cJSON_CreateObject();
        if(result != nullptr) {
            while(result->Next())
                cJSON_AddStringToObject(creds, result->GetString(1).c_str(),
                                        result->GetString(2).c_str());
        }
        cJSON* root = cJSON_CreateObject();
        cJSON_AddItemToObject(root, "credentials", creds);
        SendRdeskJson(response, root);
        cJSON_Delete(root);
        return;
    }
    if(msg.method == uvNetPlus::Http::METHOD::POST) {
        const std::string peerId = JsonString(msg.content, "peerId");
        const std::string hash = JsonString(msg.content, "hash");
        if(peerId.empty() || hash.empty() || hash.size() > 128) {
            SendRdeskError(response, 400, "peerId/hash required");
            return;
        }
        const long long now = static_cast<long long>(std::time(nullptr));
        db->Execute("DELETE FROM rdesk_cred WHERE username = " + SqlStr(m_currentUser)
                    + " AND peer_id = " + SqlStr(peerId));
        if(!db->Execute("INSERT INTO rdesk_cred (username, peer_id, hash, updated_at) VALUES ("
                        + SqlStr(m_currentUser) + ", " + SqlStr(peerId) + ", "
                        + SqlStr(hash) + ", " + std::to_string(now) + ")")) {
            SendRdeskError(response, 500, "write failed");
            return;
        }
        cJSON* root = cJSON_CreateNull();
        SendRdeskJson(response, root);
        cJSON_Delete(root);
        return;
    }
    SendRdeskError(response, 405, "method not allowed");
}

/**
 * POST {id, alias}：设置/清空设备别名（「地址簿」等价能力）。
 * 权限：管理员任意；owner 本人可改自己的；其他拒绝。
 */
void CApiServer::HandleRdeskAlias(uvNetPlus::Http::CHttpMsg& msg,
                                  uvNetPlus::Http::CHttpResponse& response) {
    CDatabase* db = RdeskDb();
    if(db == nullptr) {
        SendRdeskError(response, 503, "database unavailable");
        return;
    }
    const std::string id = JsonString(msg.content, "id");
    std::string alias = JsonString(msg.content, "alias");
    if(id.empty() || alias.size() > 300) {
        SendRdeskError(response, 400, "id/alias required");
        return;
    }
    if(!m_currentAdmin) {
        auto result = db->Query("SELECT owner FROM rdesk_peer WHERE id = " + SqlStr(id));
        std::string owner;
        if(result != nullptr && result->Next())
            owner = result->GetString(1);
        if(owner.empty() || owner != m_currentUser) {
            SendError(response, 403, "仅设备 owner 或管理员可改别名");
            return;
        }
    }
    if(auto* rdesk = dynamic_cast<rdesk::CRdeskServer*>(m_app->FindModule("rdesk"))) {
        if(rdesk->Peers() != nullptr && !rdesk->Peers()->SetAlias(id, alias)) {
            SendRdeskError(response, 500, "write failed");
            return;
        }
    } else if(!db->Execute("UPDATE rdesk_peer SET alias = " + SqlStr(alias) +
                           " WHERE id = " + SqlStr(id))) {
        SendRdeskError(response, 500, "write failed");
        return;
    }
    AuditAdmin("rdesk.alias", id, true, alias.empty() ? "清空别名" : "别名 → " + alias);
    cJSON* root = cJSON_CreateNull();
    SendJson(response, root);
    cJSON_Delete(root);
}

/**
 * 保存 & 重启：把变更写盘后安排进程优雅退出（Restart=always 的 systemd
 * 单元会自动拉起）。webapi 自身运行的 linas-web 也是被重启对象。
 */
void appScheduleRestart(CApplication* app, int delayMs) {
    app->Scheduler().Every(0x7FFFFFFF, [app]() { app->Stop(); },
                           static_cast<uint64_t>(delayMs));
}

/** GET 返回当前端口设置；POST {port, relayPort, apiPort, restart} 写盘。 */
void CApiServer::HandleRdeskConfig(uvNetPlus::Http::CHttpMsg& msg,
                                   uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    auto jsonNumber = [&msg](const char* key, int fallback) -> int {
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr)
            return fallback;
        cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
        int value = cJSON_IsNumber(item) ? static_cast<int>(item->valuedouble) : fallback;
        cJSON_Delete(body);
        return value;
    };
    if(!m_currentAdmin) {
        SendError(response, 403, "仅管理员可修改服务设置");
        return;
    }
    if(msg.method == METHOD::GET) {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddNumberToObject(root, "port",
                                CConfig::GetInt("RDesk", "port", 21116));
        cJSON_AddNumberToObject(root, "relayPort",
                                CConfig::GetInt("RDesk", "relayPort", 21117));
        cJSON_AddNumberToObject(root, "apiPort",
                                CConfig::GetInt("RDesk", "apiPort", 21114));
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    if(msg.method == METHOD::POST) {
        std::vector<CConfigWriter::SectionValues> values;
        CConfigWriter::SectionValues rv{"RDesk", {}};
        int port = jsonNumber("port", 21116);
        int relayPort = jsonNumber("relayPort", 21117);
        int apiPort = jsonNumber("apiPort", 21114);
        if(port <= 0 || port > 65535 || relayPort <= 0 || relayPort > 65535 ||
           apiPort < 0 || apiPort > 65535) {
            SendError(response, 400, "端口需为 1-65535（apiPort 可为 0 表示禁用）");
            return;
        }
        if(port == relayPort) {
            SendError(response, 400, "信令端口与中继端口不能相同");
            return;
        }
        rv.second.push_back({"port", std::to_string(port)});
        rv.second.push_back({"relayPort", std::to_string(relayPort)});
        rv.second.push_back({"apiPort", std::to_string(apiPort)});
        values.push_back(rv);
        std::string err;
        if(!CConfig::SetRuntimeValues(values, err)) {
            SendError(response, 500, ("写配置失败: " + err).c_str());
            return;
        }
        CConfig::Reload();
        AuditAdmin("rdesk.config", "linas.conf", true,
                   "port=" + std::to_string(port) + " relayPort=" +
                   std::to_string(relayPort) + " apiPort=" + std::to_string(apiPort));
        const int restart = jsonNumber("restart", 0);
        if(restart) {
            SendOk(response, 200, "已写入，服务重启中…");
            appScheduleRestart(m_app, 300);
            return;
        }
        SendOk(response, 200, "已写入（重启服务后生效）");
        return;
    }
    SendError(response, 405, "method not allowed");
}

/** POST {restart}：重生成 rdesk 服务器 Ed25519 密钥对（写文件；重启后生效）。 */
void CApiServer::HandleRdeskRegenKey(uvNetPlus::Http::CHttpMsg& msg,
                                     uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    auto jsonNumber = [&msg](const char* key, int fallback) -> int {
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr)
            return fallback;
        cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
        int value = cJSON_IsNumber(item) ? static_cast<int>(item->valuedouble) : fallback;
        cJSON_Delete(body);
        return value;
    };
    if(!m_currentAdmin) {
        SendError(response, 403, "仅管理员可重生成密钥");
        return;
    }
    const std::string keyFile =
        CConfig::Get("RDesk", "keyFile", "./data/rdesk/id_ed25519");
    std::error_code ec;
    fs::remove(keyFile, ec);
    fs::remove(keyFile + ".pub", ec);
    // 生成逻辑在 CKeyStore::Load（缺文件即生成）——直接以临时 KeyPair 调用，
    // **不更新运行中的 m_key**：旧 Key 在重启前继续有效。
    linas::rdesk::RdeskKeyPair fresh;
    std::string err;
    if(!linas::rdesk::CKeyStore::Load(keyFile, fresh, err)) {
        SendError(response, 500, ("密钥生成失败: " + err).c_str());
        return;
    }
    AuditAdmin("rdesk.regen-key", keyFile, true, "新 Key " + fresh.pubKeyBase64);
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "key", fresh.pubKeyBase64.c_str());
    const int restart = jsonNumber("restart", 1);
    SendJson(response, root);
    cJSON_Delete(root);
    if(restart) {
        // 300ms 后优雅退出，交给 systemd Restart=always 自动拉起
        appScheduleRestart(m_app, 300);
    }
}

/** POST {id, owner}：绑定/解除设备归属（仅管理员；owner 空 = 解除绑定）。 */
void CApiServer::HandleRdeskOwner(uvNetPlus::Http::CHttpMsg& msg,
                                  uvNetPlus::Http::CHttpResponse& response) {
    if(!m_currentAdmin) {
        SendError(response, 403, "仅管理员可绑定设备归属");
        return;
    }
    CDatabase* db = RdeskDb();
    if(db == nullptr) {
        SendRdeskError(response, 503, "database unavailable");
        return;
    }
    const std::string id = JsonString(msg.content, "id");
    std::string owner = JsonString(msg.content, "owner");
    if(id.empty()) {
        SendRdeskError(response, 400, "id required");
        return;
    }
    if(owner.size() > 255) owner.resize(255);
    if(!db->Execute("UPDATE rdesk_peer SET owner = " + SqlStr(owner)
                    + " WHERE id = " + SqlStr(id))) {
        SendRdeskError(response, 500, "write failed");
        return;
    }
    AuditAdmin("rdesk.owner", id, true, owner.empty() ? "解除归属" : "归属 → " + owner);
    cJSON* root = cJSON_CreateNull();
    SendJson(response, root);
    cJSON_Delete(root);
}

bool CApiServer::EnsureRdeskAbTable() {
    CDatabase* db = RdeskDb();
    if(db == nullptr) {
        LINAS_WARN("[rdesk-api] 数据库不可用，地址簿同步禁用");
        return false;
    }
    return db->Execute(
        "CREATE TABLE IF NOT EXISTS rdesk_ab ("
        "username varchar(255) primary key not null,"
        "data text not null,"
        "updated_at integer not null default 0)");
}

void CApiServer::StartRdeskApi() {
    const int port = CConfig::GetInt("RDesk", "apiPort", 21114);
    if(port <= 0) {
        LINAS_INFO("[rdesk-api] 已禁用（[RDesk] apiPort<=0）");
        return;
    }
    if(!EnsureRdeskAbTable())
        LINAS_WARN("[rdesk-api] 地址簿表初始化失败（登录/在线心跳仍可用）");
    if(!EnsureRdeskCredTable())
        LINAS_WARN("[rdesk-api] 免密凭据表初始化失败（网页端登录即控不可用）");

    m_rdeskServer = m_app->Net()->CreateHttpServer();
    if(!m_rdeskServer) {
        LINAS_ERROR("[rdesk-api] 创建 HTTP 服务失败");
        return;
    }
    m_rdeskServer->OnRequest = [this](uvNetPlus::Http::CHttpServer&,
                                      uvNetPlus::Http::CHttpMsg& msg,
                                      uvNetPlus::Http::CHttpResponse& response) {
        const size_t qpos = msg.path.find('?');
        const std::string query =
            qpos == std::string::npos ? std::string() : msg.path.substr(qpos + 1);
        HandleRdeskApi(msg, query, response);
    };
    m_rdeskServer->SetKeepAlive(180);
    if(m_rdeskServer->Listen("0.0.0.0", static_cast<uint32_t>(port)))
        LINAS_INFO("[rdesk-api] RustDesk 客户端 API 监听 0.0.0.0:%d（登录/地址簿）", port);
    else {
        LINAS_ERROR("[rdesk-api] 监听失败: %d（端口被占用？）", port);
        m_rdeskServer.reset();
    }
}

bool CApiServer::RdeskAuthorize(const uvNetPlus::Http::CHttpMsg& msg,
                                const std::string& query, User& out) {
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr)
        return false;
    const std::string token = ExtractToken(msg, query);
    if(token.empty())
        return false;
    return auth->Validate(token, out);
}

void CApiServer::HandleRdeskApi(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                                uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;

    const std::string path = msg.path.substr(0, msg.path.find('?'));
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));

    // CORS 预检（网页版客户端可能跨源访问）
    if(msg.method == METHOD::OPTIONS) {
        response.statusCode = 204;
        response.WriteHead(204, "No Content",
                           std::string("Content-Length: 0\r\n") + kRdeskCors +
                               "Connection: keep-alive\r\n" + SecurityHeaders());
        response.End();
        return;
    }

    // ---- 登录：{username,password,id,uuid,deviceInfo,...} → {access_token,type,user} ----
    if(path == "/api/login" && msg.method == METHOD::POST) {
        if(auth == nullptr) {
            SendRdeskError(response, 503, "auth module not available");
            return;
        }
        const std::string username = JsonString(msg.content, "username");
        const std::string password = JsonString(msg.content, "password");
        if(username.empty() || password.empty()) {
            SendRdeskError(response, 400, "用户名或口令不能为空");
            return;
        }
        std::string reason;
        const std::string token =
            auth->Login(username, password, m_sessionTtl, &reason, ClientIpOf(msg));
        if(token.empty()) {
            std::string message = reason.empty() ? "用户名或密码错误" : reason;
            if(message.rfind("2fa:", 0) == 0)   // CAuthManager 返回 2fa:<challenge>
                message = "该账号已启用二次验证，RustDesk 客户端登录暂不支持（请使用未启用 2FA 的账号）";
            SendRdeskError(response, 401, message.c_str());
            return;
        }
        User user;
        auth->Validate(token, user);
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "access_token", token.c_str());
        cJSON_AddStringToObject(root, "type", "access_token");
        cJSON_AddItemToObject(root, "user", UserPayloadJson(user));
        SendRdeskJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/login-options" && msg.method == METHOD::GET) {
        cJSON* root = cJSON_CreateArray();   // 仅账号密码登录，无第三方 OIDC
        SendRdeskJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/logout" && msg.method == METHOD::POST) {
        const std::string token = ExtractToken(msg, query);
        if(auth != nullptr && !token.empty())
            auth->Logout(token);
        cJSON* root = cJSON_CreateNull();
        SendRdeskJson(response, root);
        cJSON_Delete(root);
        return;
    }

    // ---- 当前用户：客户端刷新会话/检测 401 ----
    if(path == "/api/currentUser" && msg.method == METHOD::POST) {
        User user;
        if(!RdeskAuthorize(msg, query, user)) {
            SendRdeskError(response, 401, "unauthorized");
            return;
        }
        cJSON* root = UserPayloadJson(user);
        SendRdeskJson(response, root);
        cJSON_Delete(root);
        return;
    }

    // ---- 在线心跳：客户端登录后周期上报 {id,uuid,ver}（刷新管理页 last_seen） ----
    // **自动归属**：谁登录的客户端，控制的就是谁的设备（rdesk_peer.owner = 当前
    // 用户）。RustDesk 客户端每 12s 会上报，服务端按 owner 空值时补写，
    // 管理页「我的设备」/ 自研客户端「登录即见」靠的就是这一字段。
    if(path == "/api/heartbeat") {
        const std::string id = JsonString(msg.content, "id");
        const std::string uuid = JsonString(msg.content, "uuid");
        CDatabase* db = RdeskDb();
        if(!id.empty() && !uuid.empty() && db != nullptr) {
            const long long now = static_cast<long long>(std::time(nullptr));
            db->Execute("UPDATE rdesk_peer SET last_seen = " + std::to_string(now) +
                        " WHERE id = " + SqlStr(id) + " AND last_seen < " +
                        std::to_string(now - 25));
            // 自动归属：owner 已有值（含自己是本人）则不动，未绑定则归属当前用户
            db->Execute(
                "UPDATE rdesk_peer SET owner = " + SqlStr(m_currentUser) +
                " WHERE id = " + SqlStr(id) +
                " AND (owner IS NULL OR owner = '')");
        }
        cJSON* root = cJSON_CreateObject();
        SendRdeskJson(response, root);
        cJSON_Delete(root);
        return;
    }

    // ---- 地址簿（legacy 模式：整本 JSON 原样存取） ----
    if(path == "/api/ab") {
        User user;
        if(!RdeskAuthorize(msg, query, user)) {
            SendRdeskError(response, 401, "unauthorized");
            return;
        }
        if(msg.method == METHOD::GET) {
            cJSON* root = nullptr;
            CDatabase* db = RdeskDb();
            if(db != nullptr) {
                auto result = db->Query("SELECT data FROM rdesk_ab WHERE username = " +
                                        SqlStr(user.name));
                if(result != nullptr && result->Next()) {
                    root = cJSON_CreateObject();
                    cJSON_AddStringToObject(root, "data", result->GetString(1).c_str());
                    cJSON_AddNumberToObject(root, "licensed_devices", 999999);
                }
            }
            if(root == nullptr)
                root = cJSON_CreateNull();   // 空地址簿：客户端按 "null" 处理
            SendRdeskJson(response, root);
            cJSON_Delete(root);
            return;
        }
        if(msg.method == METHOD::POST) {
            const std::string data = JsonString(msg.content, "data");
            if(data.empty()) {
                SendRdeskError(response, 400, "data required");
                return;
            }
            CDatabase* db = RdeskDb();
            if(db == nullptr || !EnsureRdeskAbTable()) {
                SendRdeskError(response, 503, "database unavailable");
                return;
            }
            const long long now = static_cast<long long>(std::time(nullptr));
            // sqlite/mysql 通用写法：先删后插（地址簿仅本进程写）
            db->Execute("DELETE FROM rdesk_ab WHERE username = " + SqlStr(user.name));
            if(!db->Execute("INSERT INTO rdesk_ab (username, data, updated_at) VALUES (" +
                            SqlStr(user.name) + ", " + SqlStr(data) + ", " +
                            std::to_string(now) + ")")) {
                SendRdeskError(response, 500, "write failed");
                return;
            }
            cJSON* root = cJSON_CreateNull();
            SendRdeskJson(response, root);
            cJSON_Delete(root);
            return;
        }
        SendRdeskError(response, 405, "method not allowed");
        return;
    }

    // ---- 群组/用户/设备列表：Linas 不做多用户共享设备，返回空集（客户端不报错） ----
    if(path == "/api/users" || path == "/api/peers" ||
       path == "/api/device-group/accessible") {
        User user;
        if(!RdeskAuthorize(msg, query, user)) {
            SendRdeskError(response, 401, "unauthorized");
            return;
        }
        cJSON* root = cJSON_CreateObject();
        cJSON_AddNumberToObject(root, "total", 0);
        cJSON_AddItemToObject(root, "data", cJSON_CreateArray());
        SendRdeskJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/version") {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "version", "linas");
        SendRdeskJson(response, root);
        cJSON_Delete(root);
        return;
    }
    if(path == "/api" || path == "/api/") {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "name", "Linas RustDesk API");
        SendRdeskJson(response, root);
        cJSON_Delete(root);
        return;
    }

    SendRdeskError(response, 404, "not found");
}

void CApiServer::HandleRdeskPeers(uvNetPlus::Http::CHttpResponse& response) {
    cJSON* root = cJSON_CreateObject();

    // 活动中继会话（rdesk 模块周期落库的快照，5s 粒度）
    CDatabase* rdeskDb = RdeskDb();
    std::set<std::string> busyIds;  // 正被远控的设备 ID
    cJSON* sessions = cJSON_CreateArray();
    if(rdeskDb != nullptr) {
        auto result = rdeskDb->Query(
            "SELECT peer_id, requester, started FROM rdesk_session ORDER BY started");
        if(result != nullptr) {
            while(result->Next()) {
                cJSON* node = cJSON_CreateObject();
                cJSON_AddStringToObject(node, "peerId", result->GetString(1).c_str());
                cJSON_AddStringToObject(node, "requester", result->GetString(2).c_str());
                cJSON_AddNumberToObject(node, "started",
                                        static_cast<double>(result->GetInt64(3)));
                busyIds.insert(result->GetString(1));
                cJSON_AddItemToArray(sessions, node);
            }
        }
    }
    cJSON_AddItemToObject(root, "sessions", sessions);

    // 非管理员只能看到 owner 是自己的设备；管理员全量可见
    cJSON* peers = cJSON_CreateArray();
    if(rdeskDb != nullptr) {
        std::string query =
            "SELECT id, info, last_seen, owner, alias FROM rdesk_peer ORDER BY id";
        if(!m_currentAdmin)
            query = "SELECT id, info, last_seen, owner, alias FROM rdesk_peer WHERE owner = "
                  + SqlStr(m_currentUser) + " ORDER BY id";
        auto result = rdeskDb->Query(query);
        if(result != nullptr) {
            const long long now = static_cast<long long>(std::time(nullptr));
            while(result->Next()) {
                const std::string id = result->GetString(1);
                const std::string info = result->GetString(2);
                const long long lastSeen = result->GetInt64(3);
                const std::string owner = result->GetString(4);
                const std::string alias = result->GetString(5);

                std::string ip;
                cJSON* infoJson = cJSON_Parse(info.c_str());
                if(infoJson != nullptr) {
                    cJSON* ipItem = cJSON_GetObjectItemCaseSensitive(infoJson, "ip");
                    if(cJSON_IsString(ipItem) && ipItem->valuestring != nullptr)
                        ip = ipItem->valuestring;
                    cJSON_Delete(infoJson);
                }

                cJSON* node = cJSON_CreateObject();
                cJSON_AddStringToObject(node, "id", id.c_str());
                cJSON_AddStringToObject(node, "ip", ip.c_str());
                cJSON_AddNumberToObject(node, "lastSeen", static_cast<double>(lastSeen));
                // 90s 窗口：客户端心跳可能是 register_peer（~12s），也可能因 key 未确认
                // 而发 register_pk（~60s），取足够宽的窗口避免误报离线。
                cJSON_AddBoolToObject(node, "online", lastSeen > 0 && now - lastSeen <= 90);
                cJSON_AddBoolToObject(node, "busy", busyIds.count(id) != 0);
                cJSON_AddStringToObject(node, "owner", owner.c_str());
                cJSON_AddStringToObject(node, "alias", alias.c_str());
                cJSON_AddItemToArray(peers, node);
            }
        }
    }
    cJSON_AddItemToObject(root, "peers", peers);

    // 客户端配置提示（管理页展示，便于对照填写）
    cJSON_AddNumberToObject(root, "apiPort", CConfig::GetInt("RDesk", "apiPort", 21114));
    cJSON_AddNumberToObject(root, "port", CConfig::GetInt("RDesk", "port", 21116));
    cJSON_AddNumberToObject(root, "relayPort", CConfig::GetInt("RDesk", "relayPort", 21117));
    cJSON_AddStringToObject(root, "relayServer",
                            CConfig::Get("RDesk", "relayServer", "").c_str());
    cJSON_AddStringToObject(root, "localIp", CConfig::Get("RDesk", "localIp", "").c_str());
    const std::string key = ReadServerKey(CConfig::Get("RDesk", "keyFile", ""));
    cJSON_AddStringToObject(root, "key", key.c_str());

    SendJson(response, root);
    cJSON_Delete(root);
}

/**
 * GET /api/rdesk/addressbook：当前用户同步到服务端的官方地址簿。
 *
 * 客户端 legacy 模式把整本地址簿 JSON 原样存进 rdesk_ab.data，形如
 *   {"tags":[...],"peers":[{id,alias,username,hostname,platform,note,...}],
 *    "tag_colors":{...}}
 * 管理页只需要 peers；这里抽取字段并合并 rdesk_peer 的在线/会话中状态。
 */
void CApiServer::HandleRdeskAddressBook(uvNetPlus::Http::CHttpResponse& response) {
    cJSON* root = cJSON_CreateObject();
    cJSON* out = cJSON_CreateArray();
    cJSON_AddItemToObject(root, "peers", out);

    CDatabase* db = RdeskDb();
    if(db == nullptr) {
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    auto result = db->Query("SELECT data FROM rdesk_ab WHERE username = " + SqlStr(m_currentUser));
    if(result == nullptr || !result->Next()) {
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    // 在线状态（与 /api/rdesk/peers 同口径：90s 内收到过心跳）
    std::map<std::string, long long> lastSeen;
    auto peersResult = db->Query("SELECT id, last_seen FROM rdesk_peer");
    if(peersResult != nullptr) {
        while(peersResult->Next())
            lastSeen[peersResult->GetString(1)] = peersResult->GetInt64(2);
    }
    std::set<std::string> busyIds;
    auto sessions = db->Query("SELECT peer_id FROM rdesk_session");
    if(sessions != nullptr) {
        while(sessions->Next())
            busyIds.insert(sessions->GetString(1));
    }
    const long long now = static_cast<long long>(std::time(nullptr));

    cJSON* ab = cJSON_Parse(result->GetString(1).c_str());
    if(ab != nullptr) {
        auto strField = [](cJSON* obj, const char* key) -> std::string {
            cJSON* v = cJSON_GetObjectItemCaseSensitive(obj, key);
            return (cJSON_IsString(v) && v->valuestring != nullptr) ? v->valuestring
                                                                   : std::string();
        };
        cJSON* list = cJSON_GetObjectItemCaseSensitive(ab, "peers");
        if(cJSON_IsArray(list)) {
            cJSON* item = nullptr;
            cJSON_ArrayForEach(item, list) {
                if(!cJSON_IsObject(item))
                    continue;
                const std::string id = strField(item, "id");
                if(id.empty())
                    continue;
                const long long seen = lastSeen.count(id) ? lastSeen[id] : 0;
                cJSON* node = cJSON_CreateObject();
                cJSON_AddStringToObject(node, "id", id.c_str());
                cJSON_AddStringToObject(node, "alias", strField(item, "alias").c_str());
                cJSON_AddStringToObject(node, "username",
                                        strField(item, "username").c_str());
                cJSON_AddStringToObject(node, "hostname",
                                        strField(item, "hostname").c_str());
                cJSON_AddStringToObject(node, "platform",
                                        strField(item, "platform").c_str());
                cJSON_AddStringToObject(node, "note", strField(item, "note").c_str());
                // 官方地址簿 peer 的标签（字符串数组），供管理页「切换标签」筛选
                cJSON* tags = cJSON_GetObjectItemCaseSensitive(item, "tags");
                if(cJSON_IsArray(tags))
                    cJSON_AddItemToObject(node, "tags", cJSON_Duplicate(tags, 1));
                cJSON_AddNumberToObject(node, "lastSeen", static_cast<double>(seen));
                cJSON_AddBoolToObject(node, "online", seen > 0 && now - seen <= 90);
                cJSON_AddBoolToObject(node, "busy", busyIds.count(id) != 0);
                cJSON_AddItemToArray(out, node);
            }
        }
        cJSON_Delete(ab);
    }

    SendJson(response, root);
    cJSON_Delete(root);
}

/**
 * 管理页卡片菜单「删除」（发现 / 可访问的设备标签）：从注册表移除设备。
 * owner 本人或管理员；同时清理该设备的免密凭据。设备重新上线会自动重新注册
 * （与官方 discovered 删除语义一致）。
 */
void CApiServer::HandleRdeskPeersDelete(uvNetPlus::Http::CHttpMsg& msg,
                                        uvNetPlus::Http::CHttpResponse& response) {
    CDatabase* db = RdeskDb();
    if(db == nullptr) {
        SendRdeskError(response, 503, "database unavailable");
        return;
    }
    const std::vector<std::string> ids = JsonStringList(msg.content, "ids");
    if(ids.empty()) {
        SendRdeskError(response, 400, "ids required");
        return;
    }
    // 逐个校验权限（非管理员需为设备 owner）
    std::vector<std::string> valid;
    for(const auto& id : ids) {
        if(id.empty())
            continue;
        if(!m_currentAdmin) {
            auto result = db->Query("SELECT owner FROM rdesk_peer WHERE id = " + SqlStr(id));
            std::string owner;
            if(result != nullptr && result->Next())
                owner = result->GetString(1);
            if(owner.empty() || owner != m_currentUser) {
                SendError(response, 403, "仅设备 owner 或管理员可删除设备");
                return;
            }
        }
        valid.push_back(id);
    }
    if(valid.empty()) {
        SendRdeskError(response, 400, "ids required");
        return;
    }
    for(const auto& id : valid) {
        db->Execute("DELETE FROM rdesk_peer WHERE id = " + SqlStr(id));
        db->Execute("DELETE FROM rdesk_cred WHERE peer_id = " + SqlStr(id));
    }
    AuditAdmin("rdesk.peers.delete", valid.size() == 1 ? valid[0] : "*",
               true, "删除 " + std::to_string(valid.size()) + " 台设备（注册表）");
    cJSON* root = cJSON_CreateNull();
    SendJson(response, root);
    cJSON_Delete(root);
}

/**
 * 管理页卡片菜单「删除」（地址簿标签）：从当前用户的官方地址簿移除设备。
 * legacy 模式整本 JSON 原样存 rdesk_ab.data；这里仅从 peers 数组剔除，
 * tags/tag_colors 等其余字段原样保留。
 */
void CApiServer::HandleRdeskAddressBookDelete(uvNetPlus::Http::CHttpMsg& msg,
                                              uvNetPlus::Http::CHttpResponse& response) {
    CDatabase* db = RdeskDb();
    if(db == nullptr) {
        SendRdeskError(response, 503, "database unavailable");
        return;
    }
    if(!EnsureRdeskAbTable()) {
        SendRdeskError(response, 503, "database unavailable");
        return;
    }
    const std::vector<std::string> ids = JsonStringList(msg.content, "ids");
    if(ids.empty()) {
        SendRdeskError(response, 400, "ids required");
        return;
    }
    auto result = db->Query("SELECT data FROM rdesk_ab WHERE username = " + SqlStr(m_currentUser));
    std::string data;
    if(result != nullptr && result->Next())
        data = result->GetString(1);
    if(data.empty()) {
        cJSON* root = cJSON_CreateNull();   // 本来就没有地址簿：视为已删除
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    cJSON* ab = cJSON_Parse(data.c_str());
    if(ab == nullptr) {
        SendRdeskError(response, 500, "address book data corrupted");
        return;
    }
    cJSON* list = cJSON_GetObjectItemCaseSensitive(ab, "peers");
    if(!cJSON_IsArray(list)) {
        cJSON_Delete(ab);
        SendRdeskError(response, 500, "address book data corrupted");
        return;
    }
    cJSON* kept = cJSON_CreateArray();
    cJSON* item = nullptr;
    cJSON_ArrayForEach(item, list) {
        if(!cJSON_IsObject(item))
            continue;
        cJSON* v = cJSON_GetObjectItemCaseSensitive(item, "id");
        const std::string id = (cJSON_IsString(v) && v->valuestring != nullptr)
                                   ? v->valuestring : std::string();
        bool drop = false;
        for(const auto& delId : ids) {
            if(id == delId) {
                drop = true;
                break;
            }
        }
        if(!drop)
            cJSON_AddItemToArray(kept, cJSON_Duplicate(item, 1));
    }
    cJSON_ReplaceItemInObjectCaseSensitive(ab, "peers", kept);
    char* out = cJSON_PrintUnformatted(ab);
    cJSON_Delete(ab);
    if(out == nullptr) {
        SendRdeskError(response, 500, "write failed");
        return;
    }
    const std::string newText = out;
    cJSON_free(out);
    if(!db->Execute("UPDATE rdesk_ab SET data = " + SqlStr(newText)
                    + ", updated_at = " + std::to_string(static_cast<long long>(std::time(nullptr)))
                    + " WHERE username = " + SqlStr(m_currentUser))) {
        SendRdeskError(response, 500, "write failed");
        return;
    }
    AuditAdmin("rdesk.ab.delete", m_currentUser, true, "从地址簿删除设备");
    cJSON* root = cJSON_CreateNull();
    SendJson(response, root);
    cJSON_Delete(root);
}

} // namespace linas

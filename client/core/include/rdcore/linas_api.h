#pragma once

#include <string>
#include <vector>

#include "rdcore/http_client.h"

namespace lrd {

struct FeatureInfo {
    std::string key;
    std::string label;
};

struct LoginResult {
    bool ok = false;
    bool need2fa = false;
    std::string token;
    std::string username;
    std::string role;
    std::string error;
};

/**
 * Linas 服务端 REST API 客户端（对齐管理页 www/app.js 的调用方式）。
 * 同步阻塞调用 —— 调用方自行放后台线程，UI 结果经 Dispatcher 回投。
 */
class LinasApi {
public:
    LinasApi() = default;
    explicit LinasApi(std::string baseUrl);

    void setBaseUrl(const std::string& baseUrl);
    void setToken(const std::string& token) { m_http.setToken(token); }

    /** POST /api/login {username,password} → {token,expiresIn,username,role} */
    LoginResult login(const std::string& username, const std::string& password);

    /** POST /api/logout（尽力而为） */
    void logout();

    /** POST /api/ticket → 短时票据（校验 token 有效性） */
    bool ticket(std::string& ticketOut);

    /** GET /api/permissions → 功能权限清单（管理员） */
    bool features(std::vector<FeatureInfo>& out);

    /** 通用调用（带 Bearer 头） */
    HttpResponse get(const std::string& path) { return m_http.get(path); }
    HttpResponse postJson(const std::string& path, const std::string& json) {
        return m_http.postJson(path, json);
    }

private:
    HttpClient m_http;
};

} // namespace lrd

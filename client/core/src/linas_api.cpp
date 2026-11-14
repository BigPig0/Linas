#include "rdcore/linas_api.h"

#include <cJSON.h>

namespace lrd {

namespace {

// 从 {"error": "..."} 或纯文本响应里提取可读错误
std::string ExtractError(const HttpResponse& resp, const std::string& fallback) {
    cJSON* body = cJSON_Parse(resp.body.c_str());
    if (body != nullptr) {
        cJSON* err = cJSON_GetObjectItemCaseSensitive(body, "error");
        std::string msg = (cJSON_IsString(err) && err->valuestring) ? err->valuestring : "";
        cJSON_Delete(body);
        if (!msg.empty()) return msg + "（HTTP " + std::to_string(resp.status) + "）";
    }
    if (!resp.error.empty()) return resp.error;
    if (!resp.body.empty() && resp.body.size() < 200) return resp.body;
    return fallback + "（HTTP " + std::to_string(resp.status) + "）";
}

} // namespace

LinasApi::LinasApi(std::string baseUrl) { m_http = HttpClient(std::move(baseUrl)); }

void LinasApi::setBaseUrl(const std::string& baseUrl) { m_http = HttpClient(baseUrl); }

LoginResult LinasApi::login(const std::string& username, const std::string& password) {
    LoginResult out;
    cJSON* body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "username", username.c_str());
    cJSON_AddStringToObject(body, "password", password.c_str());
    char* text = cJSON_PrintUnformatted(body);
    const std::string payload = text ? text : "{}";
    cJSON_free(text);
    cJSON_Delete(body);

    const HttpResponse resp = postJson("/api/login", payload);
    if (!resp.error.empty()) {
        out.error = resp.error;
        return out;
    }
    if (!resp.ok()) {
        out.error = resp.status == 401 ? "用户名或密码错误" : ExtractError(resp, "登录失败");
        return out;
    }
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) {
        out.error = "登录响应解析失败";
        return out;
    }
    cJSON* need2fa = cJSON_GetObjectItemCaseSensitive(root, "need2fa");
    if (cJSON_IsBool(need2fa) && cJSON_IsTrue(need2fa)) {
        out.need2fa = true;
        out.error = "暂不支持两步验证，请使用未开启 2FA 的账号";
        cJSON_Delete(root);
        return out;
    }
    cJSON* token = cJSON_GetObjectItemCaseSensitive(root, "token");
    cJSON* uname = cJSON_GetObjectItemCaseSensitive(root, "username");
    cJSON* role = cJSON_GetObjectItemCaseSensitive(root, "role");
    if (cJSON_IsString(token) && token->valuestring) {
        out.ok = true;
        out.token = token->valuestring;
        out.username = (cJSON_IsString(uname) && uname->valuestring) ? uname->valuestring : username;
        out.role = (cJSON_IsString(role) && role->valuestring) ? role->valuestring : "user";
    } else {
        out.error = "登录响应缺少 token";
    }
    cJSON_Delete(root);
    return out;
}

void LinasApi::logout() { postJson("/api/logout", "{}"); }

bool LinasApi::ticket(std::string& ticketOut) {
    const HttpResponse resp = postJson("/api/ticket", "{}");
    if (!resp.ok()) return false;
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) return false;
    cJSON* t = cJSON_GetObjectItemCaseSensitive(root, "ticket");
    const bool ok = cJSON_IsString(t) && t->valuestring;
    if (ok) ticketOut = t->valuestring;
    cJSON_Delete(root);
    return ok;
}

bool LinasApi::features(std::vector<FeatureInfo>& out) {
    const HttpResponse resp = get("/api/permissions");
    if (!resp.ok()) return false;
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) return false;
    cJSON* list = cJSON_GetObjectItemCaseSensitive(root, "features");
    if (cJSON_IsArray(list)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, list) {
            cJSON* key = cJSON_GetObjectItemCaseSensitive(item, "key");
            cJSON* label = cJSON_GetObjectItemCaseSensitive(item, "label");
            if (cJSON_IsString(key) && key->valuestring)
                out.push_back({key->valuestring,
                               (cJSON_IsString(label) && label->valuestring)
                                   ? label->valuestring : key->valuestring});
        }
    }
    cJSON_Delete(root);
    return true;
}

} // namespace lrd

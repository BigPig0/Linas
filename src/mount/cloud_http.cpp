#include "cloud_http.h"

#include <cctype>
#include <cstdlib>
#include <ctime>

#include "cJSON.h"
#include "i_http.h"
#include "log.h"
#include "uvnetplus.h"

namespace linas {

namespace {

uvNetPlus::Http::METHOD MethodOf(const std::string& method) {
    using uvNetPlus::Http::METHOD;
    if(method == "POST") return METHOD::POST;
    if(method == "PUT") return METHOD::PUT;
    if(method == "DELETE") return METHOD::DEL;
    if(method == "HEAD") return METHOD::HEAD;
    if(method == "PROPFIND") return METHOD::PROPFIND;
    if(method == "PATCH") return METHOD::PATCH;
    return METHOD::GET;
}

} // namespace

CCloudHttp::CCloudHttp(std::shared_ptr<uvNetPlus::Http::CHttpClient> client)
    : m_client(std::move(client)) {
    if(m_client)
        m_client->SetFollowRedirects(true, 5);
}

void CCloudHttp::SetFollowRedirects(bool follow, int maxRedirects) {
    if(m_client)
        m_client->SetFollowRedirects(follow, maxRedirects);
}

void CCloudHttp::Request(const std::string& method, const std::string& url,
                         const std::string& body,
                         const std::map<std::string, std::string>& headers, Cb cb,
                         HeaderCb headerCb) {
    if(!m_client) {
        cb(false, 0, "", "HTTP 客户端不可用");
        return;
    }
    struct State {
        bool done = false;
        bool headersSent = false;
    };
    auto st = std::make_shared<State>();
    auto finish = [cb, st](bool ok, int status, const std::string& data,
                           const std::string& err) {
        if(st->done)
            return;
        st->done = true;
        cb(ok, status, data, err);
    };
    const bool hasBody = (method == "POST" || method == "PUT" || method == "PATCH");
    m_client->Request(url, std::any{},
        [method, body, headers, hasBody, finish, headerCb, st, url, keepAlive = m_keepAlive](
            uvNetPlus::Http::CHttpRequest& req, const std::any&, std::string_view err) {
            if(!err.empty()) {
                finish(false, 0, "", std::string(err));
                return;
            }
            req.keepAlive = keepAlive;
            req.method = MethodOf(method);
            for(const auto& kv : headers)
                req.SetHeader(kv.first, kv.second);
            req.OnResponse = [finish, headerCb, st, url, method](
                uvNetPlus::Http::CHttpRequest&, uvNetPlus::Http::CHttpMsg& res) {
                if(headerCb && !st->headersSent) {
                    st->headersSent = true;
                    for(const auto& kv : res.headers)
                        headerCb(kv.first, kv.second);
                }
                if(!res.complete)
                    return;
                const bool ok = res.statusCode >= 200 && res.statusCode < 300;
                finish(ok, res.statusCode, res.content, "");
            };
            req.OnError = [finish, url, method](uvNetPlus::Http::CHttpRequest&,
                                   uvNetPlus::ErrorCode, std::string_view e) {
                finish(false, 0, "", std::string(e));
            };
            if(hasBody)
                req.End(body);
            else
                req.End();
        });
}

std::string JsonStr(const std::string& json, const char* key, const std::string& def) {
    cJSON* root = cJSON_Parse(json.c_str());
    if(root == nullptr)
        return def;
    cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
    std::string out = def;
    if(cJSON_IsString(item) && item->valuestring)
        out = item->valuestring;
    cJSON_Delete(root);
    return out;
}

long long JsonInt(const std::string& json, const char* key, long long def) {
    cJSON* root = cJSON_Parse(json.c_str());
    if(root == nullptr)
        return def;
    cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
    long long out = def;
    if(cJSON_IsNumber(item))
        out = static_cast<long long>(item->valuedouble);
    else if(cJSON_IsString(item) && item->valuestring)
        out = std::strtoll(item->valuestring, nullptr, 10);
    cJSON_Delete(root);
    return out;
}

int64_t ParseIso8601(const std::string& text) {
    if(text.size() < 19)
        return 0;
    std::tm tm{};
    char* end = strptime(text.c_str(), "%Y-%m-%dT%H:%M:%S", &tm);
    if(end == nullptr)
        return 0;
    // 可选毫秒/时区：统一按 UTC 处理（Aliyun/Graph 均返回 UTC）
    return static_cast<int64_t>(timegm(&tm));
}

} // namespace linas

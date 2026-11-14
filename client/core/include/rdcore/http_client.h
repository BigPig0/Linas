#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace lrd {

/** URL 解析（M1 仅支持 http://；https 返回 tls=true，请求时报错） */
struct UrlParts {
    std::string scheme, host, path = "/";
    uint16_t port = 80;
    bool ok = false;
    bool tls = false;
};
UrlParts ParseUrl(const std::string& url);

struct HttpResponse {
    int status = 0;
    std::string body;
    std::string error;          // 传输层错误（非 HTTP 状态错误）
    bool ok() const { return status >= 200 && status < 300; }
};

/**
 * 极简 HTTP/1.1 客户端（阻塞式，Connection: close）。
 * M1 仅 http://；TLS 后续接入。每请求独立连接，调用方自行放后台线程。
 */
class HttpClient {
public:
    HttpClient() = default;
    explicit HttpClient(std::string baseUrl);

    void setBaseUrl(const std::string& baseUrl) { m_baseUrl = std::move(baseUrl); }
    void setToken(const std::string& token) { m_token = token; }

    HttpResponse request(const std::string& method, const std::string& path,
                         const std::string& body = {});
    HttpResponse get(const std::string& path) { return request("GET", path); }
    HttpResponse postJson(const std::string& path, const std::string& json) {
        return request("POST", path, json);
    }

private:
    std::string m_baseUrl;
    std::string m_token;
};
}

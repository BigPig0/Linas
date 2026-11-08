#pragma once

// webapi 各编译单元共用的助手（拆分前全部藏在 api_server.cpp 的匿名命名空间里）。
// 全部 inline，避免多编译单元重复定义。

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "cJSON.h"
#include "config.h"
#include "i_http.h"
#include "uv.h"

namespace linas {

namespace fs = std::filesystem;


/** 规范化路径（弱规范：存在则解析符号链接，不存在则按 cwd 归一化） */
inline std::string CanonicalPath(const std::string& path) {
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
inline std::string ClientIpOf(const uvNetPlus::Http::CHttpMsg& msg) {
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


inline int QueryInt(const std::string& query, const std::string& key, int defaultValue) {
    std::string token = key + "=";
    size_t pos = query.find(token);
    if(pos == std::string::npos)
        return defaultValue;
    pos += token.size();
    size_t end = query.find('&', pos);
    return std::atoi(query.substr(pos, end == std::string::npos ? end : end - pos).c_str());
}

inline std::string QueryValue(const std::string& query, const std::string& key) {
    std::string token = key + "=";
    size_t pos = query.find(token);
    if(pos == std::string::npos)
        return "";
    pos += token.size();
    size_t end = query.find('&', pos);
    return query.substr(pos, end == std::string::npos ? end : end - pos);
}

/** 大小写不敏感地取请求头。 */
inline std::string GetHeader(const uvNetPlus::Http::CHttpMsg& msg, const std::string& name) {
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
inline std::string ExtractToken(const uvNetPlus::Http::CHttpMsg& msg, const std::string& query) {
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

/**
 * 内容安全策略。
 * 管理页：脚本仅同源（无内联脚本）；样式允许内联（动态 style/分享页 <style>）。
 * /rdesk-web/：RustDesk Web 客户端（Flutter + CanvasKit + FFmpeg）需要内联启动脚本、
 * WASM 编译（unsafe-eval/wasm-unsafe-eval）、Worker 与 blob，单独放宽；仍然只允许同源资源。
 */
inline const char* ContentSecurityPolicy(bool webClient = false) {
    if(webClient)
        return "default-src 'self'; "
               "script-src 'self' 'unsafe-inline' 'unsafe-eval' 'wasm-unsafe-eval' blob:; "
               "worker-src 'self' blob:; style-src 'self' 'unsafe-inline'; "
               "img-src 'self' data: blob:; media-src 'self' blob: data:; "
               "connect-src 'self' ws: wss: data: blob:; font-src 'self' data:; "
               "frame-src 'self'; child-src 'self' blob:; object-src 'none'; "
               "base-uri 'self'; form-action 'self'; frame-ancestors 'self'";
    return "default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; "
           "img-src 'self' data: blob:; media-src 'self' blob: data:; "
           "connect-src 'self' ws: wss:; object-src 'none'; base-uri 'self'; "
           "form-action 'self'; frame-ancestors 'none'";
}

/** 原始头字符串（HTTP/1.1 的 WriteHead 路径显式追加）。 */
inline const std::string& SecurityHeaders(bool webClient = false) {
    static const std::string kHeaders =
        "X-Content-Type-Options: nosniff\r\n"
        "X-Frame-Options: DENY\r\n"
        "Referrer-Policy: no-referrer\r\n"
        "Permissions-Policy: camera=(), microphone=(), geolocation=(), payment=()\r\n"
        "Cross-Origin-Resource-Policy: same-origin\r\n"
        "Content-Security-Policy: " + std::string(ContentSecurityPolicy()) + "\r\n";
    static const std::string kWebHeaders =
        "X-Content-Type-Options: nosniff\r\n"
        "X-Frame-Options: SAMEORIGIN\r\n"
        "Referrer-Policy: no-referrer\r\n"
        "Permissions-Policy: camera=(), microphone=(), geolocation=(), payment=()\r\n"
        "Cross-Origin-Resource-Policy: same-origin\r\n"
        "Content-Security-Policy: " + std::string(ContentSecurityPolicy(true)) + "\r\n";
    return webClient ? kWebHeaders : kHeaders;
}

/** SetHeader 路径（/metrics、HTTP/2 等）在请求入口兜底。 */
inline void SetSecurityHeaders(uvNetPlus::Http::CHttpResponse& response, bool webClient = false) {
    response.SetHeader("X-Content-Type-Options", "nosniff");
    // /rdesk-web/ 的控制台页要内嵌同源引擎页（iframe），放行同源框架。
    response.SetHeader("X-Frame-Options", webClient ? "SAMEORIGIN" : "DENY");
    response.SetHeader("Referrer-Policy", "no-referrer");
    response.SetHeader("Permissions-Policy",
                       "camera=(), microphone=(), geolocation=(), payment=()");
    response.SetHeader("Cross-Origin-Resource-Policy", "same-origin");
    response.SetHeader("Content-Security-Policy", ContentSecurityPolicy(webClient));
}

inline void SendJson(uvNetPlus::Http::CHttpResponse& response, cJSON* root, int status = 200,
              const std::string& extraHeaders = "") {
    char* text = cJSON_PrintUnformatted(root);
    std::string body = text != nullptr ? text : "";
    if(text != nullptr)
        cJSON_free(text);

    std::string head = "Content-Type: application/json\r\nContent-Length: "
        + std::to_string(body.size()) + "\r\n" + extraHeaders + SecurityHeaders();
    response.statusCode = status;              // 供请求计数/日志观测（WriteHead 不改该字段）
    response.WriteHead(status, "", head);
    response.End(body);
}

inline void SendError(uvNetPlus::Http::CHttpResponse& response, int status, const char* message) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "error", message);
    SendJson(response, root, status);
    cJSON_Delete(root);
}

inline void SendOk(uvNetPlus::Http::CHttpResponse& response, int status, const char* result) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "result", result);
    SendJson(response, root, status);
    cJSON_Delete(root);
}

inline void SendBinary(uvNetPlus::Http::CHttpResponse& response, int status,
                const std::string& contentType, const std::string& body,
                const std::string& extraHeaders = "", bool webClient = false) {
    std::string head = "Content-Type: " + contentType + "\r\n"
        + "Content-Length: " + std::to_string(body.size()) + "\r\n" + extraHeaders
        + SecurityHeaders(webClient);
    response.statusCode = status;
    response.WriteHead(status, "", head);
    response.End(body);
}

inline std::string UrlDecode(const std::string& in) {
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

inline bool JsonBool(const std::string& content, const char* key) {
    cJSON* root = cJSON_Parse(content.c_str());
    if(root == nullptr)
        return false;
    cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
    const bool value = cJSON_IsTrue(item) || (cJSON_IsNumber(item) && item->valuedouble != 0);
    cJSON_Delete(root);
    return value;
}

inline uint64_t JsonUint(const std::string& content, const char* key) {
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

inline std::string JsonString(const std::string& content, const char* key) {
    cJSON* body = cJSON_Parse(content.c_str());
    if(body == nullptr)
        return "";
    cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
    std::string value = cJSON_IsString(item) ? item->valuestring : "";
    cJSON_Delete(body);
    return value;
}

/** JSON 字符串数组（也接受 "a,b,c" 逗号分隔写法） */
inline std::vector<std::string> JsonStringList(const std::string& content, const char* key) {
    std::vector<std::string> out;
    cJSON* body = cJSON_Parse(content.c_str());
    if(body == nullptr)
        return out;
    cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
    if(cJSON_IsArray(item)) {
        cJSON* e = nullptr;
        cJSON_ArrayForEach(e, item) {
            if(cJSON_IsString(e) && e->valuestring && e->valuestring[0])
                out.push_back(e->valuestring);
        }
    } else if(cJSON_IsString(item) && item->valuestring) {
        std::string text = item->valuestring;
        size_t start = 0;
        while(start <= text.size()) {
            const size_t end = text.find(',', start);
            std::string part = text.substr(start, end == std::string::npos
                                                   ? std::string::npos : end - start);
            const size_t b = part.find_first_not_of(" \t\r\n");
            const size_t e = part.find_last_not_of(" \t\r\n");
            if(b != std::string::npos)
                out.push_back(part.substr(b, e - b + 1));
            if(end == std::string::npos)
                break;
            start = end + 1;
        }
    }
    cJSON_Delete(body);
    return out;
}

inline std::string MimeType(const std::string& path) {
    size_t dot = path.find_last_of('.');
    std::string ext = dot == std::string::npos ? "" : path.substr(dot + 1);
    for(char& c : ext)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if(ext == "html" || ext == "htm") return "text/html; charset=utf-8";
    if(ext == "js" || ext == "mjs") return "application/javascript; charset=utf-8";
    if(ext == "css") return "text/css; charset=utf-8";
    if(ext == "json" || ext == "map") return "application/json";
    if(ext == "wasm") return "application/wasm";
    if(ext == "otf") return "font/otf";
    if(ext == "ttf") return "font/ttf";
    if(ext == "woff") return "font/woff";
    if(ext == "woff2") return "font/woff2";
    if(ext == "png") return "image/png";
    if(ext == "jpg" || ext == "jpeg") return "image/jpeg";
    if(ext == "gif") return "image/gif";
    if(ext == "webp") return "image/webp";
    if(ext == "bmp") return "image/bmp";
    if(ext == "avif") return "image/avif";
    if(ext == "svg") return "image/svg+xml";
    if(ext == "ico") return "image/x-icon";
    if(ext == "mp4" || ext == "m4v") return "video/mp4";
    if(ext == "webm") return "video/webm";
    if(ext == "mkv") return "video/x-matroska";
    if(ext == "mov") return "video/quicktime";
    if(ext == "ogv") return "video/ogg";
    if(ext == "mp3") return "audio/mpeg";
    if(ext == "m4a") return "audio/mp4";
    if(ext == "aac") return "audio/aac";
    if(ext == "flac") return "audio/flac";
    if(ext == "wav") return "audio/wav";
    if(ext == "ogg" || ext == "opus") return "audio/ogg";
    if(ext == "pdf") return "application/pdf";
    if(ext == "txt" || ext == "log" || ext == "md") return "text/plain; charset=utf-8";
    if(ext == "zip") return "application/zip";
    return "application/octet-stream";
}

inline bool ReadFile(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if(!in)
        return false;
    std::ostringstream buffer;
    buffer << in.rdbuf();
    out = buffer.str();
    return true;
}

/** 文件页本地库（[Files] libraries=逗号分隔的绝对路径；只读浏览）。 */
inline std::vector<std::string> FilesLibraries() {
    std::vector<std::string> out;
    std::string list = CConfig::Get("Files", "libraries", "");
    std::string cur;
    for(char c : list) {
        if(c == ',' || c == ';' || c == '\n') {
            if(!cur.empty())
                out.push_back(cur);
            cur.clear();
        } else if(c != ' ' && c != '\t' && c != '\r') {
            cur.push_back(c);
        }
    }
    if(!cur.empty())
        out.push_back(cur);
    return out;
}

/** 文件网盘根目录（公共空间）；私人空间自动为 <root>/.users/<用户名>。 */
inline std::string FilesRoot() {
    return CConfig::Get("Files", "root", "./files");
}

/** 判断 path 是否位于 dir 目录之内（防止目录穿越）。 */inline bool IsUnderDir(const std::string& dir, const std::string& path) {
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


/** URL 编码（Content-Disposition 的 filename* 用） */
inline std::string UrlEncode(const std::string& in) {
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

} // namespace linas

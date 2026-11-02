#include "cloud_http.h"

#include <cctype>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <strings.h>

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

void CCloudHttp::RequestFile(const std::string& method, const std::string& url,
                             const std::string& filePath, uint64_t size,
                             const std::map<std::string, std::string>& headers,
                             Cb cb, HeaderCb headerCb, uint64_t offset,
                             uint64_t length) {
    if(offset > size) {
        cb(false, 0, "", "区间越界");
        return;
    }
    const uint64_t sendSize = length == 0 ? size - offset : length;
    if(sendSize > size - offset) {
        cb(false, 0, "", "区间长度非法");
        return;
    }
    RequestMultipartFile(method, url, std::string(), std::string(), filePath,
                         offset, sendSize, headers, cb, headerCb);
}

void CCloudHttp::RequestMultipartFile(
    const std::string& method, const std::string& url, const std::string& prefix,
    const std::string& suffix, const std::string& filePath, uint64_t offset,
    uint64_t length, const std::map<std::string, std::string>& headers, Cb cb,
    HeaderCb headerCb) {
    if(!m_client) {
        cb(false, 0, "", "HTTP 客户端不可用");
        return;
    }
    const uint64_t total = static_cast<uint64_t>(prefix.size())
                           + length + static_cast<uint64_t>(suffix.size());
    if(total > 0xFFFFFFFFull) {
        cb(false, 0, "", "请求体超过 4GB");
        return;
    }
    auto file = std::make_shared<std::ifstream>(filePath, std::ios::binary);
    if(!*file) {
        cb(false, 0, "", "无法打开临时文件");
        return;
    }
    if(offset > 0)
        file->seekg(static_cast<std::streamoff>(offset));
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
    auto phase = std::make_shared<int>(0);   // 0=prefix 1=file 2=suffix 3=end
    auto sent = std::make_shared<uint64_t>(0);
    const size_t chunkSize = 256 * 1024;
    auto step = std::make_shared<std::function<void(uvNetPlus::Http::CHttpRequest&)>>();
    *step = [file, prefix, suffix, phase, sent, length, chunkSize, step, finish](
                uvNetPlus::Http::CHttpRequest& req) {
        for(;;) {
            if(*phase == 0) {
                *phase = 1;
                if(!prefix.empty()) {
                    req.Write(prefix, [step](uvNetPlus::Http::CHttpRequest& r) {
                        (*step)(r);
                    });
                    return;
                }
            }
            if(*phase == 1) {
                if(*sent >= length) {
                    *phase = 2;
                    continue;
                }
                const size_t take = static_cast<size_t>(
                    std::min<uint64_t>(chunkSize, length - *sent));
                std::string buf(take, '\0');
                file->read(&buf[0], static_cast<std::streamsize>(take));
                const size_t got = static_cast<size_t>(file->gcount());
                if(got == 0) {
                    finish(false, 0, "", "读取临时文件失败");
                    return;
                }
                buf.resize(got);
                *sent += got;
                req.Write(buf, [step](uvNetPlus::Http::CHttpRequest& r) {
                    (*step)(r);
                });
                return;
            }
            if(*phase == 2) {
                *phase = 3;
                if(!suffix.empty()) {
                    req.Write(suffix, [step](uvNetPlus::Http::CHttpRequest& r) {
                        (*step)(r);
                    });
                    return;
                }
            }
            req.End();
            return;
        }
    };
    m_client->Request(url, std::any{},
        [step, headers, finish, headerCb, st, method, total,
         keepAlive = m_keepAlive](
            uvNetPlus::Http::CHttpRequest& req, const std::any&, std::string_view err) {
            if(!err.empty()) {
                finish(false, 0, "", std::string(err));
                return;
            }
            req.keepAlive = keepAlive;
            req.method = MethodOf(method);
            for(const auto& kv : headers)
                req.SetHeader(kv.first, kv.second);
            req.SetContentLen(static_cast<uint32_t>(total));
            req.OnResponse = [finish, headerCb, st](
                                 uvNetPlus::Http::CHttpRequest&,
                                 uvNetPlus::Http::CHttpMsg& res) {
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
            req.OnError = [finish](uvNetPlus::Http::CHttpRequest&,
                                   uvNetPlus::ErrorCode, std::string_view e) {
                finish(false, 0, "", std::string(e));
            };
            // 首块同步发出：uvnetplus 的 URL 便捷接口只在回调未开始发送时才自动
            // End；这里 Write 后即视为已开始，后续由 OnDrain 逐块续发。
            (*step)(req);
        });
}

void CCloudHttp::DownloadToFile(const std::string& url, const std::string& filePath,
                                const std::map<std::string, std::string>& headers,
                                ProgressCb progress, Cb cb) {
    if(!m_client) {
        cb(false, 0, "", "HTTP 客户端不可用");
        return;
    }
    struct State {
        bool done = false;
        uint64_t total = 0;
    };
    auto st = std::make_shared<State>();
    auto finish = [cb, st](bool ok, int status, const std::string& data,
                           const std::string& err) {
        if(st->done)
            return;
        st->done = true;
        cb(ok, status, data, err);
    };
    auto out = std::make_shared<std::ofstream>(filePath, std::ios::binary | std::ios::trunc);
    if(!*out) {
        finish(false, 0, "", "无法创建下载临时文件");
        return;
    }
    auto written = std::make_shared<uint64_t>(0);
    m_client->Request(url, std::any{},
        [out, written, progress, finish, st, headers](
            uvNetPlus::Http::CHttpRequest& req, const std::any&, std::string_view err) {
            if(!err.empty()) {
                out->close();
                finish(false, 0, "", std::string(err));
                return;
            }
            req.method = uvNetPlus::Http::METHOD::GET;
            for(const auto& kv : headers)
                req.SetHeader(kv.first, kv.second);
            req.OnHeaders = [st, progress](uvNetPlus::Http::CHttpRequest&,
                                           uvNetPlus::Http::CHttpMsg& res) {
                // Content-Length 用于进度总大小（头名大小写不敏感）
                for(const auto& kv : res.headers) {
                    if(strcasecmp(kv.first.c_str(), "Content-Length") == 0) {
                        st->total = static_cast<uint64_t>(
                            std::strtoull(kv.second.c_str(), nullptr, 10));
                        break;
                    }
                }
                if(progress)
                    progress(0, st->total);
            };
            req.OnResponse = [out, finish, st](uvNetPlus::Http::CHttpRequest&,
                                               uvNetPlus::Http::CHttpMsg& res) {
                if(!res.complete)
                    return;
                out->close();
                const bool ok = res.statusCode >= 200 && res.statusCode < 300;
                finish(ok, res.statusCode, "",
                       ok ? "" : ("HTTP " + std::to_string(res.statusCode)));
            };
            req.OnError = [out, finish](uvNetPlus::Http::CHttpRequest&,
                                        uvNetPlus::ErrorCode,
                                        std::string_view e) {
                out->close();
                finish(false, 0, "", std::string(e));
            };
            req.bodySink = [out, written, progress, st](const char* data, size_t len) {
                if(*written + len > 0xFFFFFFFFull)
                    return false;                 // 超过 4GB，停止接收
                out->write(data, static_cast<std::streamsize>(len));
                if(!out->good())
                    return false;
                *written += len;
                if(progress)
                    progress(*written, st->total);
                return true;
            };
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

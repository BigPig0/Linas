#include "baidu_driver.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <ctime>
#include <vector>

#include "cJSON.h"
#include "cloud_http.h"
#include "i_http.h"
#include "log.h"
#include "md5.h"
#include "uvnetplus.h"

namespace linas {

namespace {

constexpr const char* kUserAgent = "pan.baidu.com";
constexpr size_t kSliceSize = 4ull * 1024 * 1024;

std::string Md5Hex(const std::string& data) {
    crypto::MD5 md5;
    md5.Compute(data.data(), static_cast<int>(data.size()));
    return md5.HexDigest();
}

std::string JsonEscape(const std::string& value) {
    std::string out;
    out.reserve(value.size() + 8);
    for(char c : value) {
        switch(c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if(static_cast<unsigned char>(c) < 0x20) {
                char buf[8];
                snprintf(buf, sizeof(buf), "\\u%04x", c);
                out += buf;
            } else {
                out.push_back(c);
            }
        }
    }
    return out;
}

int64_t NowSec() {
    return static_cast<int64_t>(std::time(nullptr));
}

std::string QueryJoin(const std::string& path,
                      const std::map<std::string, std::string>& params) {
    std::string out = path;
    bool first = true;
    for(const auto& kv : params) {
        out += first ? "?" : "&";
        first = false;
        out += kv.first + "=" + kv.second;
    }
    return out;
}

} // namespace

std::shared_ptr<CBaiduPanDriver> CBaiduPanDriver::Create(const std::string& config,
                                                         uvNetPlus::CNet* net,
                                                         std::string& error) {
    error.clear();
    std::map<std::string, std::string> cfg;
    if(!ParseDriverConfig(config, cfg, error))
        return nullptr;
    if(net == nullptr) {
        error = "网络环境不可用";
        return nullptr;
    }
    auto driver = std::shared_ptr<CBaiduPanDriver>(new CBaiduPanDriver());
    driver->m_apiBase = DriverConfigValue(cfg, "apiBase", "https://pan.baidu.com");
    driver->m_uploadBase = DriverConfigValue(cfg, "uploadBase",
                                             "https://d.pcs.baidu.com");
    driver->m_oauthBase = DriverConfigValue(cfg, "oauthBase",
                                            "https://openapi.baidu.com/oauth/2.0/token");
    for(auto* base : {&driver->m_apiBase, &driver->m_uploadBase, &driver->m_oauthBase}) {
        while(!base->empty() && base->back() == '/')
            base->pop_back();
    }
    driver->m_clientId = DriverConfigValue(cfg, "clientId");
    driver->m_clientSecret = DriverConfigValue(cfg, "clientSecret");
    driver->m_refreshToken = DriverConfigValue(cfg, "refreshToken");
    driver->m_accessToken = DriverConfigValue(cfg, "accessToken");
    const std::string root = DriverConfigValue(cfg, "rootDir", "/");
    const std::string norm = NormalizeDriverPath(root);
    if(norm.empty()) {
        error = "rootDir 非法";
        return nullptr;
    }
    driver->m_rootDir = norm;
    if(driver->m_accessToken.empty()
       && (driver->m_refreshToken.empty() || driver->m_clientId.empty()
           || driver->m_clientSecret.empty())) {
        error = "百度网盘需要 accessToken，或 refreshToken+clientId+clientSecret";
        return nullptr;
    }
    driver->m_http = std::make_shared<CCloudHttp>(net->CreateHttpClient());
    driver->m_http->SetFollowRedirects(false, 0);   // 下载自行处理 302
    return driver;
}

std::string CBaiduPanDriver::FormValue(const std::string& text) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    for(unsigned char c : text) {
        if(std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else if(c == ' ') {
            out.push_back('+');
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

std::string CBaiduPanDriver::FormEncode(
        const std::map<std::string, std::string>& values) {
    std::string out;
    for(const auto& kv : values) {
        if(!out.empty())
            out += "&";
        out += FormValue(kv.first) + "=" + FormValue(kv.second);
    }
    return out;
}

std::string CBaiduPanDriver::FullPath(const std::string& path) const {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty())
        return std::string();
    std::string full = m_rootDir;
    if(full == "/")
        full.clear();
    full += norm;
    return full.empty() ? std::string("/") : full;
}

std::string CBaiduPanDriver::ParentPath(const std::string& path) const {
    const std::string full = FullPath(path);
    const size_t slash = full.rfind('/');
    if(slash == std::string::npos || slash == 0)
        return "/";
    return full.substr(0, slash);
}

std::string CBaiduPanDriver::BaseName(const std::string& path) const {
    const std::string norm = NormalizeDriverPath(path);
    const size_t slash = norm.rfind('/');
    return slash == std::string::npos ? norm : norm.substr(slash + 1);
}

void CBaiduPanDriver::EnsureAuth(std::function<void(bool, const std::string&)> done) {
    if(!m_accessToken.empty()
       && (m_expiresAt == 0 || NowSec() < m_expiresAt - 60)) {
        done(true, "");
        return;
    }
    if(m_refreshToken.empty() || m_clientId.empty() || m_clientSecret.empty()) {
        if(!m_accessToken.empty()) {
            done(true, "");
            return;
        }
        done(false, "缺少百度网盘访问令牌");
        return;
    }
    const std::string url = m_oauthBase + "?grant_type=refresh_token&refresh_token="
        + FormValue(m_refreshToken) + "&client_id=" + FormValue(m_clientId)
        + "&client_secret=" + FormValue(m_clientSecret);
    m_http->Request("GET", url, "", {}, [this, done](bool ok, int status,
                                                      const std::string& resp,
                                                      const std::string& err) {
        if(!ok) {
            done(false, err.empty() ? ("OAuth HTTP " + std::to_string(status)) : err);
            return;
        }
        const std::string token = JsonStr(resp, "access_token");
        if(token.empty()) {
            done(false, "OAuth 响应缺少 access_token");
            return;
        }
        m_accessToken = token;
        const std::string refresh = JsonStr(resp, "refresh_token");
        if(!refresh.empty())
            m_refreshToken = refresh;
        m_expiresAt = NowSec() + JsonInt(resp, "expires_in", 2592000);
        done(true, "");
    });
}

void CBaiduPanDriver::Get(const std::string& apiPath,
                          const std::map<std::string, std::string>& params, Cb cb,
                          CCloudHttp::HeaderCb headerCb) {
    auto self = shared_from_this();
    auto doGet = [self, apiPath, params, cb, headerCb]() {
        auto p = params;
        p["access_token"] = self->m_accessToken;
        const std::string url = self->m_apiBase + QueryJoin(apiPath, p);
        self->m_http->Request("GET", url, "",
                              {{"User-Agent", kUserAgent}}, cb, headerCb);
    };
    EnsureAuth([doGet, cb](bool ok, const std::string& err) mutable {
        if(!ok) {
            cb(false, 0, "", err);
            return;
        }
        doGet();
    });
}

void CBaiduPanDriver::PostForm(const std::string& apiPath,
                               const std::map<std::string, std::string>& params,
                               const std::string& form, Cb cb) {
    auto self = shared_from_this();
    auto doPost = [self, apiPath, params, form, cb]() {
        auto p = params;
        p["access_token"] = self->m_accessToken;
        const std::string url = self->m_apiBase + QueryJoin(apiPath, p);
        self->m_http->Request("POST", url, form,
                              {{"Content-Type", "application/x-www-form-urlencoded"},
                               {"User-Agent", kUserAgent}}, cb);
    };
    EnsureAuth([doPost, cb](bool ok, const std::string& err) mutable {
        if(!ok) {
            cb(false, 0, "", err);
            return;
        }
        doPost();
    });
}

void CBaiduPanDriver::PostMultipart(const std::string& url,
                                    const std::map<std::string, std::string>& params,
                                    const std::string& fileName,
                                    const std::string& part, Cb cb) {
    auto self = shared_from_this();
    auto doPost = [self, url, params, fileName, part, cb]() {
        auto p = params;
        p["access_token"] = self->m_accessToken;
        const std::string boundary = "----linasbaidu7d91";
        std::string body;
        body += "--" + boundary + "\r\n";
        body += "Content-Disposition: form-data; name=\"file\"; filename=\""
                + FormValue(fileName) + "\"\r\n";
        body += "Content-Type: application/octet-stream\r\n\r\n";
        body += part;
        body += "\r\n--" + boundary + "--\r\n";
        const std::string fullUrl = url + QueryJoin("", p);
        self->m_http->Request("POST", fullUrl, body,
                              {{"Content-Type", "multipart/form-data; boundary=" + boundary},
                               {"User-Agent", kUserAgent}}, cb);
    };
    EnsureAuth([doPost, cb](bool ok, const std::string& err) mutable {
        if(!ok) {
            cb(false, 0, "", err);
            return;
        }
        doPost();
    });
}

void CBaiduPanDriver::PostMultipartFile(const std::string& url,
                                        const std::map<std::string, std::string>& params,
                                        const std::string& fileName,
                                        const std::string& filePath, uint64_t offset,
                                        uint64_t length, Cb cb) {
    auto self = shared_from_this();
    auto doPost = [self, url, params, fileName, filePath, offset, length, cb]() {
        auto p = params;
        p["access_token"] = self->m_accessToken;
        const std::string boundary = "----linasbaidu7d91";
        std::string prefix = "--" + boundary + "\r\n";
        prefix += "Content-Disposition: form-data; name=\"file\"; filename=\""
                  + FormValue(fileName) + "\"\r\n";
        prefix += "Content-Type: application/octet-stream\r\n\r\n";
        const std::string suffix = "\r\n--" + boundary + "--\r\n";
        const std::string fullUrl = url + QueryJoin("", p);
        self->m_http->RequestMultipartFile(
            "POST", fullUrl, prefix, suffix, filePath, offset, length,
            {{"Content-Type", "multipart/form-data; boundary=" + boundary},
             {"User-Agent", kUserAgent}}, cb);
    };
    EnsureAuth([doPost, cb](bool ok, const std::string& err) mutable {
        if(!ok) {
            cb(false, 0, "", err);
            return;
        }
        doPost();
    });
}

MountEntry CBaiduPanDriver::ParseItem(const std::string& json) {
    MountEntry e;
    e.name = JsonStr(json, "server_filename");
    e.isDir = JsonInt(json, "isdir", 0) == 1;
    e.size = static_cast<uint64_t>(JsonInt(json, "size", 0));
    e.mtime = JsonInt(json, "server_mtime", 0);
    return e;
}

void CBaiduPanDriver::ResolveId(const std::string& path, IdCb cb) {
    const std::string full = FullPath(path);
    if(full.empty()) {
        cb(false, 0, false, "路径非法");
        return;
    }
    if(full == "/") {
        cb(true, 0, true, "");                     // 根目录没有 fs_id
        return;
    }
    const std::string parent = ParentPath(path);
    const std::string name = BaseName(path);
    auto self = shared_from_this();
    auto start = std::make_shared<int>(0);
    auto step = std::make_shared<std::function<void()>>();
    *step = [self, cb, parent, name, start, step]() {
        std::map<std::string, std::string> params;
        params["method"] = "list";
        params["dir"] = FormValue(parent);
        params["start"] = std::to_string(*start);
        params["limit"] = "1000";
        params["web"] = "web";
        self->Get("/rest/2.0/xpan/file", params,
            [self, cb, name, start, step](bool ok, int status, const std::string& resp,
                                          const std::string& err) {
            if(!ok) {
                cb(false, 0, false, err.empty() ? ("list HTTP "
                                                   + std::to_string(status)) : err);
                return;
            }
            cJSON* root = cJSON_Parse(resp.c_str());
            cJSON* arr = root ? cJSON_GetObjectItemCaseSensitive(root, "list") : nullptr;
            if(cJSON_IsArray(arr)) {
                cJSON* item = nullptr;
                cJSON_ArrayForEach(item, arr) {
                    cJSON* n = cJSON_GetObjectItemCaseSensitive(item, "server_filename");
                    cJSON* id = cJSON_GetObjectItemCaseSensitive(item, "fs_id");
                    if(cJSON_IsString(n) && name == n->valuestring) {
                        cJSON* dirItem = cJSON_GetObjectItemCaseSensitive(item, "isdir");
                        const bool isDir = cJSON_IsNumber(dirItem)
                                           && static_cast<int>(dirItem->valuedouble) == 1;
                        const long long fsId = cJSON_IsNumber(id)
                                                   ? static_cast<long long>(id->valuedouble)
                                                   : 0;
                        if(root)
                            cJSON_Delete(root);
                        cb(true, fsId, isDir, "");
                        return;
                    }
                }
            }
            const int count = cJSON_IsArray(arr) ? cJSON_GetArraySize(arr) : 0;
            if(root)
                cJSON_Delete(root);
            if(count < 1000) {
                cb(false, 0, false, "路径不存在: " + name);
                return;
            }
            *start += 1000;
            (*step)();
        });
    };
    (*step)();
}

void CBaiduPanDriver::List(const std::string& path, ListCb cb) {
    const std::string full = FullPath(path);
    if(full.empty()) {
        cb(false, {}, "路径非法");
        return;
    }
    auto self = shared_from_this();
    auto entries = std::make_shared<std::vector<MountEntry>>();
    auto start = std::make_shared<int>(0);
    auto step = std::make_shared<std::function<void()>>();
    *step = [self, cb, full, entries, start, step]() {
        std::map<std::string, std::string> params;
        params["method"] = "list";
        params["dir"] = FormValue(full);
        params["start"] = std::to_string(*start);
        params["limit"] = "1000";
        params["web"] = "web";
        self->Get("/rest/2.0/xpan/file", params,
            [self, cb, entries, start, step](bool ok, int status,
                                             const std::string& resp,
                                             const std::string& err) {
            if(!ok) {
                cb(false, {}, err.empty() ? ("list HTTP " + std::to_string(status)) : err);
                return;
            }
            cJSON* root = cJSON_Parse(resp.c_str());
            cJSON* arr = root ? cJSON_GetObjectItemCaseSensitive(root, "list") : nullptr;
            int count = 0;
            if(cJSON_IsArray(arr)) {
                count = cJSON_GetArraySize(arr);
                cJSON* item = nullptr;
                cJSON_ArrayForEach(item, arr) {
                    char* text = cJSON_PrintUnformatted(item);
                    if(text != nullptr) {
                        entries->push_back(ParseItem(text));
                        cJSON_free(text);
                    }
                }
            }
            if(root)
                cJSON_Delete(root);
            if(count >= 1000) {
                *start += 1000;
                (*step)();
                return;
            }
            std::sort(entries->begin(), entries->end(),
                      [](const MountEntry& a, const MountEntry& b) {
                if(a.isDir != b.isDir)
                    return a.isDir;
                return a.name < b.name;
            });
            cb(true, *entries, "");
        });
    };
    (*step)();
}

void CBaiduPanDriver::Stat(const std::string& path, StatCb cb) {
    const std::string full = FullPath(path);
    if(full == "/") {
        MountEntry e;
        e.name = "/";
        e.isDir = true;
        cb(true, e, "");
        return;
    }
    ResolveId(path, [this, cb, path](bool ok, long long fsId, bool isDir,
                                     const std::string& err) {
        if(!ok) {
            cb(false, {}, err);
            return;
        }
        MountEntry e;
        e.name = BaseName(path);
        e.isDir = isDir;
        if(!isDir) {
            std::map<std::string, std::string> params;
            params["method"] = "filemetas";
            params["fsids"] = "[" + std::to_string(fsId) + "]";
            params["dlink"] = "0";
            Get("/rest/2.0/xpan/multimedia", params,
                [cb, e](bool good, int status, const std::string& resp,
                        const std::string& er) mutable {
                if(good) {
                    cJSON* root = cJSON_Parse(resp.c_str());
                    cJSON* arr = root ? cJSON_GetObjectItemCaseSensitive(root, "list")
                                      : nullptr;
                    if(cJSON_IsArray(arr)) {
                        cJSON* item = cJSON_GetArrayItem(arr, 0);
                        if(cJSON_IsObject(item)) {
                            char* t = cJSON_PrintUnformatted(item);
                            if(t) {
                                e.size = static_cast<uint64_t>(JsonInt(t, "size", 0));
                                e.mtime = JsonInt(t, "server_mtime", 0);
                                cJSON_free(t);
                            }
                        }
                    }
                    if(root)
                        cJSON_Delete(root);
                }
                cb(true, e, "");
            });
            return;
        }
        cb(true, e, "");
    });
}

void CBaiduPanDriver::ReadRange(const std::string& path, uint64_t offset,
                                uint64_t length, DataCb cb) {
    if(length == 0) {
        cb(false, {}, "路径非法");
        return;
    }
    ResolveId(path, [this, cb, offset, length](bool ok, long long fsId, bool isDir,
                                               const std::string& err) {
        if(!ok) {
            cb(false, {}, err);
            return;
        }
        if(isDir) {
            cb(false, {}, "是目录");
            return;
        }
        std::map<std::string, std::string> params;
        params["method"] = "filemetas";
        params["fsids"] = "[" + std::to_string(fsId) + "]";
        params["dlink"] = "1";
        Get("/rest/2.0/xpan/multimedia", params,
            [this, cb, offset, length](bool good, int status, const std::string& resp,
                                       const std::string& e) {
            if(!good) {
                cb(false, {}, e.empty() ? ("filemetas HTTP " + std::to_string(status)) : e);
                return;
            }
            cJSON* root = cJSON_Parse(resp.c_str());
            cJSON* arr = root ? cJSON_GetObjectItemCaseSensitive(root, "list") : nullptr;
            std::string dlink;
            if(cJSON_IsArray(arr)) {
                cJSON* item = cJSON_GetArrayItem(arr, 0);
                if(cJSON_IsObject(item)) {
                    char* t = cJSON_PrintUnformatted(item);
                    if(t) {
                        dlink = JsonStr(t, "dlink");
                        cJSON_free(t);
                    }
                }
            }
            if(root)
                cJSON_Delete(root);
            if(dlink.empty()) {
                cb(false, {}, "没有下载地址");
                return;
            }
            dlink += (dlink.find('?') == std::string::npos ? "?" : "&");
            dlink += "access_token=" + m_accessToken;
            const std::string range = "bytes=" + std::to_string(offset) + "-"
                                      + std::to_string(offset + length - 1);
            auto answered = std::make_shared<bool>(false);
            auto deliver = [cb, offset, answered](bool ok, int st,
                                                  const std::string& data) {
                if(*answered)
                    return;
                *answered = true;
                if(!ok) {
                    cb(false, {}, "download HTTP " + std::to_string(st));
                    return;
                }
                std::string out = data;
                if(st == 200 && offset > 0) {
                    if(out.size() <= offset) {
                        cb(true, std::string(), "");
                        return;
                    }
                    out = out.substr(static_cast<size_t>(offset));
                }
                cb(true, out, "");
            };
            // 百度返回 302；先取 Location，再带 Range 请求真实地址
            m_http->Request("GET", dlink, "",
                            {{"User-Agent", kUserAgent}},
                            [deliver](bool good2, int st2, const std::string& data,
                                      const std::string& de) {
                if(st2 == 302)
                    return;                    // 等 Location 回调
                if(!good2) {
                    deliver(false, st2, de);
                    return;
                }
                deliver(true, st2, data);
            }, [this, range, deliver](const std::string& name, const std::string& value) {
                if(name.empty() || value.empty())
                    return;
                std::string lower = name;
                std::transform(lower.begin(), lower.end(), lower.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if(lower != "location")
                    return;
                m_http->Request("GET", value, "",
                                {{"Range", range}, {"User-Agent", kUserAgent}},
                                [deliver](bool ok3, int st3, const std::string& d3,
                                          const std::string&) {
                    deliver(ok3, st3, d3);
                });
            });
        });
    });
}

void CBaiduPanDriver::Write(const std::string& path, const std::string& data, OpCb cb) {
    if(data.empty()) {
        cb(false, "百度网盘不允许上传空文件");
        return;
    }
    const std::string full = FullPath(path);
    if(full.empty() || full == "/") {
        cb(false, "路径非法");
        return;
    }
    std::vector<std::string> blocks;
    for(size_t off = 0; off < data.size(); off += kSliceSize)
        blocks.push_back(Md5Hex(data.substr(off, kSliceSize)));
    std::string blockList = "[";
    for(size_t i = 0; i < blocks.size(); ++i) {
        if(i)
            blockList += ",";
        blockList += "\"" + blocks[i] + "\"";
    }
    blockList += "]";
    const std::string contentMd5 = Md5Hex(data);
    const std::string sliceMd5 = Md5Hex(
        data.substr(0, std::min<size_t>(data.size(), 256 * 1024)));
    Upload(full, data.size(), "", data, blockList, contentMd5, sliceMd5, cb);
}

void CBaiduPanDriver::WriteFile(const std::string& path, const std::string& filePath,
                                uint64_t size, OpCb cb) {
    if(size == 0) {
        cb(false, "百度网盘不允许上传空文件");
        return;
    }
    const std::string full = FullPath(path);
    if(full.empty() || full == "/") {
        cb(false, "路径非法");
        return;
    }
    std::string error;
    std::string blockList = "[";
    for(uint64_t off = 0; off < size; off += kSliceSize) {
        std::string part;
        const uint64_t take = std::min<uint64_t>(kSliceSize, size - off);
        if(!ReadFileRange(filePath, off, take, part, error)) {
            cb(false, error);
            return;
        }
        if(off > 0)
            blockList += ",";
        blockList += "\"" + Md5Hex(part) + "\"";
    }
    blockList += "]";
    std::string contentMd5;
    if(!Md5FileHex(filePath, contentMd5, error)) {
        cb(false, error);
        return;
    }
    std::string head;
    if(!ReadFileRange(filePath, 0, std::min<uint64_t>(size, 256 * 1024), head, error)) {
        cb(false, error);
        return;
    }
    Upload(full, size, filePath, std::string(), blockList, contentMd5,
           Md5Hex(head), cb);
}

void CBaiduPanDriver::Upload(const std::string& full, uint64_t size,
                             const std::string& filePath, const std::string& data,
                             const std::string& blockList, const std::string& contentMd5,
                             const std::string& sliceMd5, OpCb cb) {
    auto self = shared_from_this();
    std::map<std::string, std::string> preParams;
    preParams["method"] = "precreate";
    std::map<std::string, std::string> preForm;
    preForm["path"] = full;
    preForm["size"] = std::to_string(size);
    preForm["isdir"] = "0";
    preForm["autoinit"] = "1";
    preForm["rtype"] = "3";
    preForm["block_list"] = blockList;
    preForm["content-md5"] = contentMd5;
    preForm["slice-md5"] = sliceMd5;
    PostForm("/rest/2.0/xpan/file", preParams, FormEncode(preForm),
        [self, cb, size, filePath, data, blockList, full](bool ok, int status,
                                                          const std::string& resp,
                                                          const std::string& err) {
        if(!ok) {
            cb(false, err.empty() ? ("precreate HTTP " + std::to_string(status)) : err);
            return;
        }
        if(JsonInt(resp, "return_type", 0) == 2) {
            cb(true, "");                       // 秒传
            return;
        }
        const std::string uploadId = JsonStr(resp, "uploadid");
        if(uploadId.empty()) {
            cb(false, "precreate 响应缺少 uploadid");
            return;
        }
        auto index = std::make_shared<size_t>(0);
        auto step = std::make_shared<std::function<void()>>();
        *step = [self, cb, size, filePath, data, blockList, full, uploadId, index, step]() {
            const size_t total = static_cast<size_t>(
                (size + kSliceSize - 1) / kSliceSize);
            if(*index >= total) {
                std::map<std::string, std::string> params;
                params["method"] = "create";
                std::map<std::string, std::string> form;
                form["path"] = full;
                form["size"] = std::to_string(size);
                form["isdir"] = "0";
                form["rtype"] = "3";
                form["uploadid"] = uploadId;
                form["block_list"] = blockList;
                self->PostForm("/rest/2.0/xpan/file", params, self->FormEncode(form),
                    [cb](bool good, int st, const std::string&, const std::string& e) {
                    cb(good, good ? "" : (e.empty() ? ("create HTTP "
                                                       + std::to_string(st)) : e));
                });
                return;
            }
            const uint64_t off = static_cast<uint64_t>(*index) * kSliceSize;
            const uint64_t take = std::min<uint64_t>(kSliceSize, size - off);
            std::map<std::string, std::string> params;
            params["method"] = "upload";
            params["type"] = "tmpfile";
            params["path"] = full;
            params["uploadid"] = uploadId;
            params["partseq"] = std::to_string(*index);
            auto afterPart = [cb, index, step](bool good, int st,
                                               const std::string&,
                                               const std::string& e) {
                if(!good) {
                    cb(false, e.empty() ? ("upload part HTTP " + std::to_string(st)) : e);
                    return;
                }
                (*index)++;
                (*step)();
            };
            if(filePath.empty()) {
                const std::string part = data.substr(
                    static_cast<size_t>(off), static_cast<size_t>(take));
                self->PostMultipart(self->m_uploadBase + "/rest/2.0/pcs/superfile2",
                    params, "blob", part, afterPart);
            } else {
                self->PostMultipartFile(
                    self->m_uploadBase + "/rest/2.0/pcs/superfile2", params, "blob",
                    filePath, off, take, afterPart);
            }
        };
        (*step)();
    });
}

void CBaiduPanDriver::Mkdir(const std::string& path, OpCb cb) {
    const std::string full = FullPath(path);
    if(full.empty() || full == "/") {
        cb(false, "路径非法");
        return;
    }
    std::map<std::string, std::string> params;
    params["method"] = "create";
    std::map<std::string, std::string> form;
    form["path"] = full;
    form["size"] = "0";
    form["isdir"] = "1";
    form["rtype"] = "3";
    PostForm("/rest/2.0/xpan/file", params, FormEncode(form),
        [cb](bool ok, int status, const std::string&, const std::string& err) {
        cb(ok, ok ? "" : (err.empty() ? ("mkdir HTTP " + std::to_string(status)) : err));
    });
}

void CBaiduPanDriver::Remove(const std::string& path, OpCb cb) {
    const std::string full = FullPath(path);
    if(full.empty() || full == "/") {
        cb(false, "路径非法");
        return;
    }
    std::map<std::string, std::string> params;
    params["method"] = "filemanager";
    params["opera"] = "delete";
    std::map<std::string, std::string> form;
    form["async"] = "0";
    form["filelist"] = "[\"" + JsonEscape(full) + "\"]";
    form["ondup"] = "fail";
    PostForm("/rest/2.0/xpan/file", params, FormEncode(form),
        [cb](bool ok, int status, const std::string&, const std::string& err) {
        cb(ok, ok ? "" : (err.empty() ? ("delete HTTP " + std::to_string(status)) : err));
    });
}

void CBaiduPanDriver::Rename(const std::string& from, const std::string& to, OpCb cb) {
    const std::string src = FullPath(from);
    const std::string dst = FullPath(to);
    if(src.empty() || dst.empty() || src == "/" || dst == "/") {
        cb(false, "路径非法");
        return;
    }
    const bool sameDir = ParentPath(from) == ParentPath(to);
    std::map<std::string, std::string> params;
    params["method"] = "filemanager";
    std::map<std::string, std::string> form;
    form["async"] = "0";
    form["ondup"] = "fail";
    if(sameDir) {
        params["opera"] = "rename";
        form["filelist"] = "[{\"path\":\"" + JsonEscape(src) + "\",\"newname\":\""
                           + JsonEscape(BaseName(dst)) + "\"}]";
    } else {
        params["opera"] = "move";
        form["filelist"] = "[{\"path\":\"" + JsonEscape(src) + "\",\"dest\":\""
                           + JsonEscape(ParentPath(to)) + "\",\"newname\":\""
                           + JsonEscape(BaseName(dst)) + "\"}]";
    }
    PostForm("/rest/2.0/xpan/file", params, FormEncode(form),
        [cb](bool ok, int status, const std::string&, const std::string& err) {
        cb(ok, ok ? "" : (err.empty() ? ("rename HTTP " + std::to_string(status)) : err));
    });
}

} // namespace linas

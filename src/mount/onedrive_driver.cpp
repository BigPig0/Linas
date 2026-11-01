#include "onedrive_driver.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <ctime>

#include "cJSON.h"
#include "cloud_http.h"
#include "i_http.h"
#include "log.h"
#include "uvnetplus.h"

namespace linas {

namespace {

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

std::string UrlEncodeComponent(const std::string& text) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    for(unsigned char c : text) {
        if(std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

std::string DirnameOf(const std::string& path) {
    const std::string norm = NormalizeDriverPath(path);
    const size_t slash = norm.rfind('/');
    if(slash == std::string::npos || slash == 0)
        return "/";
    return norm.substr(0, slash);
}

std::string BasenameOf(const std::string& path) {
    const std::string norm = NormalizeDriverPath(path);
    const size_t slash = norm.rfind('/');
    return slash == std::string::npos ? norm : norm.substr(slash + 1);
}

int64_t NowSec() {
    return static_cast<int64_t>(std::time(nullptr));
}

} // namespace

std::shared_ptr<COneDriveDriver> COneDriveDriver::Create(const std::string& config,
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
    auto driver = std::shared_ptr<COneDriveDriver>(new COneDriveDriver());
    driver->m_apiBase = DriverConfigValue(cfg, "apiBase", "https://graph.microsoft.com/v1.0");
    while(!driver->m_apiBase.empty() && driver->m_apiBase.back() == '/')
        driver->m_apiBase.pop_back();
    const std::string tenant = DriverConfigValue(cfg, "tenant", "common");
    driver->m_oauthBase = DriverConfigValue(
        cfg, "oauthBase",
        "https://login.microsoftonline.com/" + tenant + "/oauth2/v2.0");
    while(!driver->m_oauthBase.empty() && driver->m_oauthBase.back() == '/')
        driver->m_oauthBase.pop_back();
    driver->m_clientId = DriverConfigValue(cfg, "clientId");
    driver->m_clientSecret = DriverConfigValue(cfg, "clientSecret");
    driver->m_refreshToken = DriverConfigValue(cfg, "refreshToken");
    driver->m_accessToken = DriverConfigValue(cfg, "accessToken");
    driver->m_driveId = DriverConfigValue(cfg, "driveId");
    const std::string root = DriverConfigValue(cfg, "root");
    if(!root.empty() && root != "/") {
        const std::string norm = NormalizeDriverPath(root);
        if(norm.empty()) {
            error = "root 非法";
            return nullptr;
        }
        driver->m_root = norm;
    }
    if(driver->m_accessToken.empty()
       && (driver->m_refreshToken.empty() || driver->m_clientId.empty()
           || driver->m_clientSecret.empty())) {
        error = "OneDrive 需要 accessToken，或 refreshToken+clientId+clientSecret";
        return nullptr;
    }
    driver->m_driveBase = driver->m_apiBase
                          + (driver->m_driveId.empty() ? "/me/drive"
                                                       : "/drives/" + driver->m_driveId);
    driver->m_http = std::make_shared<CCloudHttp>(net->CreateHttpClient());
    return driver;
}

void COneDriveDriver::EnsureAuth(std::function<void(bool, const std::string&)> done) {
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
        done(false, "缺少 OneDrive 访问令牌");
        return;
    }
    std::string form = "client_id=" + UrlEncodeComponent(m_clientId)
                       + "&client_secret=" + UrlEncodeComponent(m_clientSecret)
                       + "&grant_type=refresh_token"
                       + "&refresh_token=" + UrlEncodeComponent(m_refreshToken)
                       + "&scope=" + UrlEncodeComponent(
                             "https://graph.microsoft.com/.default offline_access");
    m_http->Request("POST", m_oauthBase + "/token", form,
                    {{"Content-Type", "application/x-www-form-urlencoded"}},
                    [this, done](bool ok, int status, const std::string& resp,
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
        m_expiresAt = NowSec() + JsonInt(resp, "expires_in", 3600);
        done(true, "");
    });
}

std::string COneDriveDriver::EncodePath(const std::string& path) {
    const std::string norm = NormalizeDriverPath(path);
    std::string out;
    for(char c : norm) {
        if(c == '/')
            out.push_back('/');
        else {
            std::string piece(1, c);
            out += UrlEncodeComponent(piece);
        }
    }
    return out;
}

std::string COneDriveDriver::RootUrl(const std::string& path) const {
    const std::string norm = NormalizeDriverPath(path);
    std::string full = norm;
    if(!m_root.empty()) {
        full = m_root + (norm == "/" ? "" : norm);
        if(full.empty())
            full = "/";
    }
    if(full == "/" || full.empty())
        return m_driveBase + "/root";
    return m_driveBase + "/root:" + EncodePath(full) + ":";
}

std::string COneDriveDriver::ItemUrl(const std::string& path, bool childOfItem) const {
    std::string url = RootUrl(path);
    if(childOfItem)
        url += "/children";
    return url;
}

void COneDriveDriver::Api(const std::string& method, const std::string& url,
                          const std::string& body, const std::string& contentType,
                          bool withAuth, Cb cb) {
    std::map<std::string, std::string> headers;
    if(!body.empty() && !contentType.empty())
        headers["Content-Type"] = contentType;
    auto doRequest = [this, method, url, body, headers, withAuth, cb]() mutable {
        if(withAuth)
            headers["Authorization"] = "Bearer " + m_accessToken;
        m_http->Request(method, url, body, headers, cb);
    };
    if(!withAuth) {
        doRequest();
        return;
    }
    EnsureAuth([doRequest, cb](bool ok, const std::string& err) mutable {
        if(!ok) {
            cb(false, 0, "", err);
            return;
        }
        doRequest();
    });
}

bool COneDriveDriver::IsFolderJson(const std::string& json) {
    cJSON* root = cJSON_Parse(json.c_str());
    if(root == nullptr)
        return false;
    cJSON* folder = cJSON_GetObjectItemCaseSensitive(root, "folder");
    // "folder": null 表示文件；只有对象/true 才是目录
    const bool isFolder = cJSON_IsObject(folder) || cJSON_IsTrue(folder);
    cJSON_Delete(root);
    return isFolder;
}

MountEntry COneDriveDriver::ParseItem(const std::string& json) {
    MountEntry e;
    e.name = JsonStr(json, "name");
    e.isDir = IsFolderJson(json);
    e.size = static_cast<uint64_t>(JsonInt(json, "size", 0));
    e.mtime = ParseIso8601(JsonStr(json, "lastModifiedDateTime"));
    return e;
}

void COneDriveDriver::ResolveId(const std::string& path, IdCb cb) {
    Api("GET", RootUrl(path) + "?$select=id", "", "", true,
        [cb](bool ok, int status, const std::string& resp, const std::string& err) {
        if(!ok) {
            cb(false, "", err.empty() ? ("stat HTTP " + std::to_string(status)) : err);
            return;
        }
        const std::string id = JsonStr(resp, "id");
        if(id.empty()) {
            cb(false, "", "响应缺少 id");
            return;
        }
        cb(true, id, "");
    });
}

void COneDriveDriver::List(const std::string& path, ListCb cb) {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty()) {
        cb(false, {}, "路径非法");
        return;
    }
    auto entries = std::make_shared<std::vector<MountEntry>>();
    auto self = shared_from_this();
    auto step = std::make_shared<std::function<void(const std::string&)>>();
    *step = [self, entries, cb, step](const std::string& url) {
        self->Api("GET", url, "", "", true,
            [self, entries, cb, step](bool ok, int status, const std::string& resp,
                                      const std::string& err) {
            if(!ok) {
                cb(false, {}, err.empty() ? ("list HTTP " + std::to_string(status)) : err);
                return;
            }
            cJSON* root = cJSON_Parse(resp.c_str());
            if(root == nullptr) {
                cb(false, {}, "响应不是合法 JSON");
                return;
            }
            cJSON* arr = cJSON_GetObjectItemCaseSensitive(root, "value");
            if(cJSON_IsArray(arr)) {
                cJSON* item = nullptr;
                cJSON_ArrayForEach(item, arr) {
                    char* text = cJSON_PrintUnformatted(item);
                    if(text != nullptr) {
                        entries->push_back(ParseItem(text));
                        cJSON_free(text);
                    }
                }
            }
            const std::string next = JsonStr(resp, "@odata.nextLink");
            cJSON_Delete(root);
            if(!next.empty()) {
                (*step)(next);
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
    const std::string url = ItemUrl(norm, true)
                            + "?$top=200&$select=name,size,lastModifiedDateTime,folder,file";
    (*step)(url);
}

void COneDriveDriver::Stat(const std::string& path, StatCb cb) {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty()) {
        cb(false, {}, "路径非法");
        return;
    }
    Api("GET", RootUrl(norm) + "?$select=name,size,lastModifiedDateTime,folder,file",
        "", "", true,
        [norm, cb](bool ok, int status, const std::string& resp, const std::string& err) {
        if(!ok) {
            cb(false, {}, err.empty() ? ("stat HTTP " + std::to_string(status)) : err);
            return;
        }
        MountEntry e = ParseItem(resp);
        if(e.name.empty())
            e.name = BasenameOf(norm);
        cb(true, e, "");
    });
}

void COneDriveDriver::ReadRange(const std::string& path, uint64_t offset,
                                uint64_t length, DataCb cb) {
    if(length == 0) {
        cb(false, {}, "路径非法");
        return;
    }
    const std::string norm = NormalizeDriverPath(path);
    Api("GET", RootUrl(norm) + "?$select=@microsoft.graph.downloadUrl", "", "", true,
        [this, cb, offset, length](bool ok, int status, const std::string& resp,
                                   const std::string& err) {
        if(!ok) {
            cb(false, {}, err.empty() ? ("metadata HTTP " + std::to_string(status)) : err);
            return;
        }
        cJSON* root = cJSON_Parse(resp.c_str());
        std::string url;
        if(root != nullptr) {
            cJSON* item = cJSON_GetObjectItemCaseSensitive(
                root, "@microsoft.graph.downloadUrl");
            if(cJSON_IsString(item) && item->valuestring)
                url = item->valuestring;
            cJSON_Delete(root);
        }
        if(url.empty()) {
            cb(false, {}, "没有下载地址");
            return;
        }
        const std::string range = "bytes=" + std::to_string(offset) + "-"
                                  + std::to_string(offset + length - 1);
        m_http->Request("GET", url, "",
                        {{"Range", range}},
                        [cb, offset](bool good, int dlStatus, const std::string& data,
                                     const std::string& de) {
            if(!good) {
                cb(false, {}, de.empty() ? ("download HTTP "
                                            + std::to_string(dlStatus)) : de);
                return;
            }
            std::string out = data;
            if(dlStatus == 200 && offset > 0) {
                if(out.size() <= offset) {
                    cb(true, std::string(), "");
                    return;
                }
                out = out.substr(static_cast<size_t>(offset));
            }
            cb(true, out, "");
        });
    });
}

void COneDriveDriver::Write(const std::string& path, const std::string& data, OpCb cb) {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty() || norm == "/") {
        cb(false, "路径非法");
        return;
    }
    Upload(norm, data.size(), "", data, cb);
}

void COneDriveDriver::WriteFile(const std::string& path, const std::string& filePath,
                                uint64_t size, OpCb cb) {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty() || norm == "/") {
        cb(false, "路径非法");
        return;
    }
    Upload(norm, size, filePath, std::string(), cb);
}

void COneDriveDriver::Upload(const std::string& norm, uint64_t size,
                             const std::string& filePath, const std::string& data,
                             OpCb cb) {
    auto simple = [this, norm, size, filePath, data, cb]() {
        std::map<std::string, std::string> headers = {
            {"Content-Type", "application/octet-stream"},
            {"Authorization", "Bearer " + m_accessToken}};
        auto done = [cb](bool ok, int status, const std::string&,
                         const std::string& err) {
            cb(ok, ok ? "" : (err.empty() ? ("upload HTTP " + std::to_string(status)) : err));
        };
        if(filePath.empty())
            m_http->Request("PUT", RootUrl(norm) + "/content", data, headers, done);
        else
            m_http->RequestFile("PUT", RootUrl(norm) + "/content", filePath, size,
                                headers, done);
    };
    if(size <= 4ull * 1024 * 1024) {
        EnsureAuth([simple, cb](bool ok, const std::string& err) {
            if(!ok) {
                cb(false, err);
                return;
            }
            simple();
        });
        return;
    }
    // 大文件：上传会话（分片 10×320KiB，Graph 要求非末片为 320KiB 的整数倍）
    const std::string sessionBody =
        "{\"item\":{\"@microsoft.graph.conflictBehavior\":\"replace\"}}";
    Api("POST", RootUrl(norm) + "/createUploadSession", sessionBody,
        "application/json", true,
        [this, cb, size, filePath, data](bool ok, int status, const std::string& resp,
                                         const std::string& err) {
        if(!ok) {
            cb(false, err.empty() ? ("createUploadSession HTTP "
                                     + std::to_string(status)) : err);
            return;
        }
        const std::string uploadUrl = JsonStr(resp, "uploadUrl");
        if(uploadUrl.empty()) {
            cb(false, "上传会话缺少 uploadUrl");
            return;
        }
        const uint64_t chunk = 10ull * 320 * 1024;
        auto offset = std::make_shared<uint64_t>(0);
        auto step = std::make_shared<std::function<void()>>();
        *step = [this, cb, size, filePath, data, uploadUrl, offset, step, chunk]() {
            if(*offset >= size) {
                cb(true, "");
                return;
            }
            const size_t take = static_cast<size_t>(
                std::min<uint64_t>(chunk, size - *offset));
            const std::string range = "bytes " + std::to_string(*offset) + "-"
                                      + std::to_string(*offset + take - 1) + "/"
                                      + std::to_string(size);
            auto done = [cb, offset, take, step](bool good, int status,
                                                 const std::string&,
                                                 const std::string& de) {
                if(!good && status != 202) {
                    cb(false, de.empty() ? ("chunk HTTP " + std::to_string(status)) : de);
                    return;
                }
                *offset += take;
                (*step)();
            };
            if(filePath.empty()) {
                const std::string part = data.substr(static_cast<size_t>(*offset), take);
                m_http->Request("PUT", uploadUrl, part,
                                {{"Content-Range", range},
                                 {"Content-Type", "application/octet-stream"}},
                                done);
            } else {
                m_http->RequestFile("PUT", uploadUrl, filePath, size,
                                    {{"Content-Range", range},
                                     {"Content-Type", "application/octet-stream"}},
                                    done, {}, *offset, take);
            }
        };
        (*step)();
    });
}

void COneDriveDriver::Mkdir(const std::string& path, OpCb cb) {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty() || norm == "/") {
        cb(false, "路径非法");
        return;
    }
    const std::string name = BasenameOf(norm);
    const std::string body = "{\"name\":\"" + JsonEscape(name)
                             + "\",\"folder\":{},"
                             "\"@microsoft.graph.conflictBehavior\":\"fail\"}";
    Api("POST", ItemUrl(DirnameOf(norm), true), body, "application/json", true,
        [cb](bool ok, int status, const std::string&, const std::string& err) {
        cb(ok, ok ? "" : (err.empty() ? ("mkdir HTTP " + std::to_string(status)) : err));
    });
}

void COneDriveDriver::Remove(const std::string& path, OpCb cb) {
    Api("DELETE", RootUrl(path), "", "", true,
        [cb](bool ok, int status, const std::string&, const std::string& err) {
        cb(ok, ok ? "" : (err.empty() ? ("delete HTTP " + std::to_string(status)) : err));
    });
}

void COneDriveDriver::Rename(const std::string& from, const std::string& to, OpCb cb) {
    const std::string src = NormalizeDriverPath(from);
    const std::string dst = NormalizeDriverPath(to);
    if(src.empty() || dst.empty()) {
        cb(false, "路径非法");
        return;
    }
    const std::string name = BasenameOf(dst);
    if(DirnameOf(src) == DirnameOf(dst)) {
        const std::string body = "{\"name\":\"" + JsonEscape(name) + "\"}";
        Api("PATCH", RootUrl(src), body, "application/json", true,
            [cb](bool ok, int status, const std::string&, const std::string& err) {
            cb(ok, ok ? "" : (err.empty() ? ("rename HTTP " + std::to_string(status)) : err));
        });
        return;
    }
    ResolveId(DirnameOf(dst),
        [this, cb, src, name](bool ok, const std::string& parentId,
                              const std::string& err) {
        if(!ok) {
            cb(false, err);
            return;
        }
        const std::string body = "{\"name\":\"" + JsonEscape(name)
                                 + "\",\"parentReference\":{\"id\":\""
                                 + JsonEscape(parentId) + "\"}}";
        Api("PATCH", RootUrl(src), body, "application/json", true,
            [cb](bool good, int status, const std::string&, const std::string& e) {
            cb(good, good ? "" : (e.empty() ? ("move HTTP " + std::to_string(status)) : e));
        });
    });
}

} // namespace linas

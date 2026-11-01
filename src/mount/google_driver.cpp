#include "google_driver.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <ctime>
#include <strings.h>
#include <vector>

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

std::string UrlEncode(const std::string& text) {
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

constexpr const char* kFolderMime = "application/vnd.google-apps.folder";

} // namespace

std::shared_ptr<CGoogleDriveDriver> CGoogleDriveDriver::Create(const std::string& config,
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
    auto driver = std::shared_ptr<CGoogleDriveDriver>(new CGoogleDriveDriver());
    driver->m_apiBase = DriverConfigValue(cfg, "apiBase",
                                          "https://www.googleapis.com/drive/v3");
    driver->m_uploadBase = DriverConfigValue(cfg, "uploadBase",
                                             "https://www.googleapis.com/upload/drive/v3");
    driver->m_oauthBase = DriverConfigValue(cfg, "oauthBase",
                                            "https://oauth2.googleapis.com/token");
    for(auto* base : {&driver->m_apiBase, &driver->m_uploadBase, &driver->m_oauthBase}) {
        while(!base->empty() && base->back() == '/')
            base->pop_back();
    }
    driver->m_clientId = DriverConfigValue(cfg, "clientId");
    driver->m_clientSecret = DriverConfigValue(cfg, "clientSecret");
    driver->m_refreshToken = DriverConfigValue(cfg, "refreshToken");
    driver->m_accessToken = DriverConfigValue(cfg, "accessToken");
    driver->m_rootId = DriverConfigValue(cfg, "rootFolderId", "root");
    driver->m_driveId = DriverConfigValue(cfg, "driveId");
    if(driver->m_accessToken.empty()
       && (driver->m_refreshToken.empty() || driver->m_clientId.empty()
           || driver->m_clientSecret.empty())) {
        error = "Google Drive 需要 accessToken，或 refreshToken+clientId+clientSecret";
        return nullptr;
    }
    driver->m_http = std::make_shared<CCloudHttp>(net->CreateHttpClient());
    return driver;
}

std::string CGoogleDriveDriver::Encode(const std::string& text) {
    return UrlEncode(text);
}

void CGoogleDriveDriver::EnsureAuth(std::function<void(bool, const std::string&)> done) {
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
        done(false, "缺少 Google Drive 访问令牌");
        return;
    }
    const std::string form = "client_id=" + UrlEncode(m_clientId)
        + "&client_secret=" + UrlEncode(m_clientSecret)
        + "&grant_type=refresh_token&refresh_token=" + UrlEncode(m_refreshToken);
    m_http->Request("POST", m_oauthBase, form,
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
        m_expiresAt = NowSec() + JsonInt(resp, "expires_in", 3600);
        done(true, "");
    });
}

void CGoogleDriveDriver::Api(const std::string& method, const std::string& url,
                             const std::string& body, const std::string& contentType,
                             bool withAuth, Cb cb, CCloudHttp::HeaderCb headerCb) {
    auto doRequest = [this, method, url, body, contentType, cb, headerCb]() {
        std::map<std::string, std::string> headers;
        if(!body.empty() && !contentType.empty())
            headers["Content-Type"] = contentType;
        headers["Authorization"] = "Bearer " + m_accessToken;
        m_http->Request(method, url, body, headers, cb, headerCb);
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

std::string CGoogleDriveDriver::FilesUrl() const {
    std::string url = m_apiBase + "/files";
    return url;
}

std::string CGoogleDriveDriver::Query(const std::string& q) const {
    std::string url = FilesUrl() + "?q=" + Encode(q)
        + "&fields=files(id,name,mimeType,size,modifiedTime)&pageSize=200"
        + "&orderBy=folder,name&supportsAllDrives=true&includeItemsFromAllDrives=true";
    if(!m_driveId.empty())
        url += "&corpora=drive&driveId=" + Encode(m_driveId);
    return url;
}

void CGoogleDriveDriver::ResolveId(const std::string& path, IdCb cb) {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty()) {
        cb(false, "", "路径非法");
        return;
    }
    if(norm == "/") {
        cb(true, m_rootId, "");
        return;
    }
    auto it = m_pathIds.find(norm);
    if(it != m_pathIds.end()) {
        cb(true, it->second, "");
        return;
    }
    auto self = shared_from_this();
    auto parent = std::make_shared<std::string>(m_rootId);
    auto parts = std::make_shared<std::vector<std::string>>();
    std::string cur;
    for(char c : norm) {
        if(c == '/') {
            if(!cur.empty())
                parts->push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if(!cur.empty())
        parts->push_back(cur);
    auto index = std::make_shared<size_t>(0);
    auto prefix = std::make_shared<std::string>("");
    auto step = std::make_shared<std::function<void()>>();
    *step = [self, parent, parts, index, prefix, cb, step]() {
        if(*index >= parts->size()) {
            cb(true, *parent, "");
            return;
        }
        const std::string name = (*parts)[*index];
        const std::string childPrefix = *prefix + "/" + name;
        auto cached = self->m_pathIds.find(childPrefix);
        if(cached != self->m_pathIds.end()) {
            *parent = cached->second;
            *prefix = childPrefix;
            (*index)++;
            (*step)();
            return;
        }
        // 不限定 folder：文件名也可能在末级出现（下载/改名/删除需要解析到文件）
        const std::string q = "name='" + name + "' and '" + *parent
                              + "' in parents and trashed=false";
        self->Api("GET", self->Query(q), "", "", true,
            [self, parent, parts, index, prefix, name, childPrefix, cb, step](
                bool ok, int status, const std::string& resp, const std::string& err) {
            if(!ok) {
                cb(false, "", err.empty() ? ("query HTTP " + std::to_string(status)) : err);
                return;
            }
            cJSON* root = cJSON_Parse(resp.c_str());
            cJSON* arr = root ? cJSON_GetObjectItemCaseSensitive(root, "files") : nullptr;
            std::string id;
            if(cJSON_IsArray(arr)) {
                cJSON* item = cJSON_GetArrayItem(arr, 0);
                if(cJSON_IsObject(item)) {
                    char* text = cJSON_PrintUnformatted(item);
                    if(text != nullptr) {
                        id = JsonStr(text, "id");
                        cJSON_free(text);
                    }
                }
            }
            if(root)
                cJSON_Delete(root);
            if(id.empty()) {
                cb(false, "", "路径不存在: " + name);
                return;
            }
            *parent = id;
            self->m_pathIds[childPrefix] = id;
            *prefix = childPrefix;
            (*index)++;
            (*step)();
        });
    };
    (*step)();
}

MountEntry CGoogleDriveDriver::ParseItem(const std::string& json) {
    MountEntry e;
    e.name = JsonStr(json, "name");
    e.isDir = JsonStr(json, "mimeType") == kFolderMime;
    if(!e.isDir)
        e.size = static_cast<uint64_t>(JsonInt(json, "size", 0));
    e.mtime = ParseIso8601(JsonStr(json, "modifiedTime"));
    return e;
}

void CGoogleDriveDriver::List(const std::string& path, ListCb cb) {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty()) {
        cb(false, {}, "路径非法");
        return;
    }
    ResolveId(norm, [this, cb](bool ok, const std::string& id,
                               const std::string& err) {
        if(!ok) {
            cb(false, {}, err);
            return;
        }
        auto entries = std::make_shared<std::vector<MountEntry>>();
        auto self = shared_from_this();
        auto step = std::make_shared<std::function<void(const std::string&)>>();
        *step = [self, entries, cb, step](const std::string& url) {
            self->Api("GET", url, "", "", true,
                [self, entries, cb, step, url](bool good, int status,
                                               const std::string& resp,
                                               const std::string& e) {
                if(!good) {
                    cb(false, {}, e.empty() ? ("list HTTP " + std::to_string(status)) : e);
                    return;
                }
                cJSON* root = cJSON_Parse(resp.c_str());
                cJSON* arr = root ? cJSON_GetObjectItemCaseSensitive(root, "files") : nullptr;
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
                const std::string next = JsonStr(resp, "nextPageToken");
                if(root)
                    cJSON_Delete(root);
                if(!next.empty()) {
                    std::string nextUrl = url;
                    const size_t pos = nextUrl.find("&pageToken=");
                    if(pos != std::string::npos)
                        nextUrl.erase(pos);
                    nextUrl += "&pageToken=" + CGoogleDriveDriver::Encode(next);
                    (*step)(nextUrl);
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
        (*step)(Query("'" + id + "' in parents and trashed=false"));
    });
}

void CGoogleDriveDriver::Stat(const std::string& path, StatCb cb) {
    ResolveId(path, [this, cb, path](bool ok, const std::string& id,
                                     const std::string& err) {
        if(!ok) {
            cb(false, {}, err);
            return;
        }
        const std::string url = FilesUrl() + "/" + Encode(id)
            + "?fields=id,name,mimeType,size,modifiedTime&supportsAllDrives=true";
        Api("GET", url, "", "", true,
            [cb, path](bool good, int status, const std::string& resp,
                       const std::string& e) {
            if(!good) {
                cb(false, {}, e.empty() ? ("get HTTP " + std::to_string(status)) : e);
                return;
            }
            MountEntry entry = ParseItem(resp);
            if(entry.name.empty())
                entry.name = BasenameOf(path);
            cb(true, entry, "");
        });
    });
}

void CGoogleDriveDriver::ReadRange(const std::string& path, uint64_t offset,
                                   uint64_t length, DataCb cb) {
    if(length == 0) {
        cb(false, {}, "路径非法");
        return;
    }
    ResolveId(path, [this, cb, offset, length](bool ok, const std::string& id,
                                               const std::string& err) {
        if(!ok) {
            cb(false, {}, err);
            return;
        }
        const std::string url = FilesUrl() + "/" + Encode(id)
            + "?alt=media&supportsAllDrives=true";
        const std::string range = "bytes=" + std::to_string(offset) + "-"
                                  + std::to_string(offset + length - 1);
        auto doGet = [this, cb, offset, range, url]() {
            m_http->Request("GET", url, "",
                            {{"Range", range}, {"Authorization", "Bearer " + m_accessToken}},
                            [cb, offset](bool good, int status, const std::string& data,
                                         const std::string& de) {
                if(!good) {
                    cb(false, {}, de.empty() ? ("download HTTP " + std::to_string(status))
                                             : de);
                    return;
                }
                std::string out = data;
                if(status == 200 && offset > 0) {
                    if(out.size() <= offset) {
                        cb(true, std::string(), "");
                        return;
                    }
                    out = out.substr(static_cast<size_t>(offset));
                }
                cb(true, out, "");
            });
        };
        EnsureAuth([doGet, cb](bool good, const std::string& e) mutable {
            if(!good) {
                cb(false, {}, e);
                return;
            }
            doGet();
        });
    });
}

void CGoogleDriveDriver::Write(const std::string& path, const std::string& data, OpCb cb) {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty() || norm == "/") {
        cb(false, "路径非法");
        return;
    }
    Upload(norm, data.size(), "", data, cb);
}

void CGoogleDriveDriver::WriteFile(const std::string& path, const std::string& filePath,
                                   uint64_t size, OpCb cb) {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty() || norm == "/") {
        cb(false, "路径非法");
        return;
    }
    Upload(norm, size, filePath, std::string(), cb);
}

void CGoogleDriveDriver::Upload(const std::string& norm, uint64_t size,
                                const std::string& filePath, const std::string& data,
                                OpCb cb) {
    const std::string name = BasenameOf(norm);
    ResolveId(DirnameOf(norm),
        [this, cb, name, size, filePath, data](bool ok, const std::string& parentId,
                                               const std::string& err) {
        if(!ok) {
            cb(false, err);
            return;
        }
        const std::string meta = "{\"name\":\"" + JsonEscape(name)
                                 + "\",\"parents\":[\"" + JsonEscape(parentId) + "\"]}";
        // 空文件不建可续传会话（无请求体无法收尾），直接走 multipart
        if(size == 0 || (filePath.empty() && size <= 5ull * 1024 * 1024)) {
            const std::string boundary = "linas-gdrive-boundary";
            std::string body;
            body += "--" + boundary + "\r\n";
            body += "Content-Type: application/json; charset=UTF-8\r\n\r\n";
            body += meta + "\r\n";
            body += "--" + boundary + "\r\n";
            body += "Content-Type: application/octet-stream\r\n\r\n";
            body += data;
            body += "\r\n--" + boundary + "--\r\n";
            Api("POST", m_uploadBase + "/files?uploadType=multipart&fields=id,name,size"
                                      "&supportsAllDrives=true",
                body, "multipart/related; boundary=" + boundary, true,
                [this, cb](bool good, int status, const std::string&,
                           const std::string& e) {
                if(good)
                    ClearPathCache();
                cb(good, good ? "" : (e.empty() ? ("upload HTTP "
                                                   + std::to_string(status)) : e));
            });
            return;
        }
        // 大文件/临时文件：可续传上传（先取 upload session 的 Location 头）
        auto gotLocation = std::make_shared<bool>(false);
        Api("POST", m_uploadBase + "/files?uploadType=resumable&fields=id,name,size"
                                   "&supportsAllDrives=true",
            meta, "application/json; charset=UTF-8", true,
            [cb, gotLocation](bool good, int status, const std::string&,
                              const std::string& e) {
            if(!good) {
                cb(false, e.empty() ? ("resumable HTTP " + std::to_string(status)) : e);
                return;
            }
            if(!*gotLocation)
                cb(false, "缺少上传会话地址");
        }, [this, cb, size, filePath, data, gotLocation](const std::string& name,
                                                         const std::string& value) {
            // 只取 Location 头（其余响应头不能当上传地址）
            if(strcasecmp(name.c_str(), "Location") != 0 || value.empty())
                return;
            *gotLocation = true;
            const std::string uploadUrl = value;
            const uint64_t chunk = 10ull * 1024 * 1024;
            auto offset = std::make_shared<uint64_t>(0);
            auto step = std::make_shared<std::function<void()>>();
            *step = [this, cb, size, filePath, data, uploadUrl, offset, step, chunk]() {
                if(*offset >= size) {
                    ClearPathCache();
                    cb(true, "");
                    return;
                }
                const size_t take = static_cast<size_t>(
                    std::min<uint64_t>(chunk, size - *offset));
                const std::string range = "bytes " + std::to_string(*offset) + "-"
                                          + std::to_string(*offset + take - 1) + "/"
                                          + std::to_string(size);
                auto done = [cb, offset, take, step](bool ok, int st,
                                                     const std::string&,
                                                     const std::string& de) {
                    if(!ok && st != 308 && st != 200 && st != 201) {
                        cb(false, de.empty() ? ("chunk HTTP " + std::to_string(st)) : de);
                        return;
                    }
                    *offset += take;
                    (*step)();
                };
                std::map<std::string, std::string> headers = {
                    {"Content-Range", range},
                    {"Content-Type", "application/octet-stream"},
                    {"Authorization", "Bearer " + m_accessToken}};
                if(filePath.empty()) {
                    const std::string part = data.substr(
                        static_cast<size_t>(*offset), take);
                    m_http->Request("PUT", uploadUrl, part, headers, done);
                } else {
                    m_http->RequestFile("PUT", uploadUrl, filePath, size, headers,
                                        done, {}, *offset, take);
                }
            };
            (*step)();
        });
    });
}

void CGoogleDriveDriver::Mkdir(const std::string& path, OpCb cb) {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty() || norm == "/") {
        cb(false, "路径非法");
        return;
    }
    const std::string name = BasenameOf(norm);
    ResolveId(DirnameOf(norm), [this, cb, name](bool ok, const std::string& parentId,
                                                const std::string& err) {
        if(!ok) {
            cb(false, err);
            return;
        }
        const std::string body = "{\"name\":\"" + JsonEscape(name)
                                 + "\",\"mimeType\":\"" + kFolderMime
                                 + "\",\"parents\":[\"" + JsonEscape(parentId) + "\"]}";
        Api("POST", FilesUrl() + "?supportsAllDrives=true", body,
            "application/json; charset=UTF-8", true,
            [this, cb](bool good, int status, const std::string&,
                       const std::string& e) {
            if(good)
                ClearPathCache();
            cb(good, good ? "" : (e.empty() ? ("mkdir HTTP " + std::to_string(status)) : e));
        });
    });
}

void CGoogleDriveDriver::Remove(const std::string& path, OpCb cb) {
    ResolveId(path, [this, cb](bool ok, const std::string& id,
                               const std::string& err) {
        if(!ok) {
            cb(false, err);
            return;
        }
        Api("DELETE", FilesUrl() + "/" + Encode(id) + "?supportsAllDrives=true", "",
            "", true,
            [this, cb](bool good, int status, const std::string&,
                       const std::string& e) {
            if(good)
                ClearPathCache();
            cb(good, good ? "" : (e.empty() ? ("delete HTTP " + std::to_string(status)) : e));
        });
    });
}

void CGoogleDriveDriver::Rename(const std::string& from, const std::string& to, OpCb cb) {
    const std::string src = NormalizeDriverPath(from);
    const std::string dst = NormalizeDriverPath(to);
    if(src.empty() || dst.empty()) {
        cb(false, "路径非法");
        return;
    }
    const std::string name = BasenameOf(dst);
    const std::string body = "{\"name\":\"" + JsonEscape(name) + "\"}";
    if(DirnameOf(src) == DirnameOf(dst)) {
        ResolveId(src, [this, cb, body](bool ok, const std::string& id,
                                        const std::string& err) {
            if(!ok) {
                cb(false, err);
                return;
            }
            Api("PATCH", FilesUrl() + "/" + Encode(id) + "?supportsAllDrives=true",
                body, "application/json; charset=UTF-8", true,
                [this, cb](bool good, int status, const std::string&,
                           const std::string& e) {
                if(good)
                    ClearPathCache();
                cb(good, good ? "" : (e.empty() ? ("rename HTTP "
                                                   + std::to_string(status)) : e));
            });
        });
        return;
    }
    // 跨目录移动：PATCH addParents/removeParents
    ResolveId(src, [this, cb, body, dst](bool ok, const std::string& id,
                                         const std::string& err) {
        if(!ok) {
            cb(false, err);
            return;
        }
        ResolveId(DirnameOf(dst), [this, cb, body, id, dst](
                                      bool ok2, const std::string& dstParent,
                                      const std::string& err2) {
            if(!ok2) {
                cb(false, err2);
                return;
            }
            ResolveId(DirnameOf(dst), [this, cb, body, id, dstParent](
                                          bool ok3, const std::string&,
                                          const std::string& err3) {
                if(!ok3) {
                    cb(false, err3);
                    return;
                }
                // 取当前父目录
                Api("GET", FilesUrl() + "/" + Encode(id)
                        + "?fields=parents&supportsAllDrives=true", "", "", true,
                    [this, cb, body, id, dstParent](bool good, int st,
                                                    const std::string& resp,
                                                    const std::string& e) {
                    if(!good) {
                        cb(false, e.empty() ? ("get parents HTTP "
                                               + std::to_string(st)) : e);
                        return;
                    }
                    cJSON* root = cJSON_Parse(resp.c_str());
                    cJSON* arr = root ? cJSON_GetObjectItemCaseSensitive(root, "parents")
                                      : nullptr;
                    std::string curParent;
                    if(cJSON_IsArray(arr)) {
                        cJSON* first = cJSON_GetArrayItem(arr, 0);
                        if(cJSON_IsString(first))
                            curParent = first->valuestring;
                    }
                    if(root)
                        cJSON_Delete(root);
                    std::string url = FilesUrl() + "/" + Encode(id)
                        + "?supportsAllDrives=true&addParents=" + Encode(dstParent);
                    if(!curParent.empty())
                        url += "&removeParents=" + Encode(curParent);
                    Api("PATCH", url, body, "application/json; charset=UTF-8", true,
                        [this, cb](bool ok4, int st4, const std::string&,
                                   const std::string& e4) {
                        if(ok4)
                            ClearPathCache();
                        cb(ok4, ok4 ? "" : (e4.empty() ? ("move HTTP "
                                                          + std::to_string(st4)) : e4));
                    });
                });
            });
        });
    });
}

} // namespace linas

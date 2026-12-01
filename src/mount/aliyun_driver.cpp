#include "aliyun_driver.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <ctime>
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

std::string UrlEncode(const std::string& value) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() + 8);
    for(unsigned char c : value) {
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

} // namespace

std::shared_ptr<CAliyunDrive> CAliyunDrive::Create(const std::string& config,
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
    auto driver = std::shared_ptr<CAliyunDrive>(new CAliyunDrive());
    driver->m_apiBase = DriverConfigValue(cfg, "apiBase", "https://openapi.alipan.com");
    while(!driver->m_apiBase.empty() && driver->m_apiBase.back() == '/')
        driver->m_apiBase.pop_back();
    driver->m_clientId = DriverConfigValue(cfg, "clientId");
    driver->m_clientSecret = DriverConfigValue(cfg, "clientSecret");
    driver->m_refreshToken = DriverConfigValue(cfg, "refreshToken");
    driver->m_accessToken = DriverConfigValue(cfg, "accessToken");
    driver->m_driveId = DriverConfigValue(cfg, "driveId");
    driver->m_rootId = DriverConfigValue(cfg, "rootFileId", "root");
    driver->m_renewApi = DriverConfigValue(cfg, "renewApi");
    if(driver->m_accessToken.empty() && driver->m_refreshToken.empty()) {
        error = "阿里云盘需要 accessToken 或 refreshToken";
        return nullptr;
    }
    if(driver->m_accessToken.empty()
       && (driver->m_clientId.empty() || driver->m_clientSecret.empty())
       && driver->m_renewApi.empty()) {
        error = "使用 refreshToken 时需要 clientId/clientSecret，或配置 renewApi 令牌服务";
        return nullptr;
    }
    driver->m_http = std::make_shared<CCloudHttp>(net->CreateHttpClient());
    return driver;
}

void CAliyunDrive::EnsureAuth(std::function<void(bool, const std::string&)> done) {
    if(!m_accessToken.empty()
       && (m_expiresAt == 0 || NowSec() < m_expiresAt - 60)) {
        done(true, "");
        return;
    }
    if((m_clientId.empty() || m_clientSecret.empty())
       && !m_renewApi.empty() && !m_refreshToken.empty()) {
        RefreshOnline(done);
        return;
    }
    if(m_refreshToken.empty() || m_clientId.empty() || m_clientSecret.empty()) {
        if(!m_accessToken.empty()) {
            done(true, "");          // 直接给的长期令牌
            return;
        }
        done(false, "缺少阿里云盘访问令牌");
        return;
    }
    const std::string body =
        "{\"client_id\":\"" + JsonEscape(m_clientId) + "\",\"client_secret\":\""
        + JsonEscape(m_clientSecret) + "\",\"grant_type\":\"refresh_token\","
        "\"refresh_token\":\"" + JsonEscape(m_refreshToken) + "\"}";
    m_http->Request("POST", m_apiBase + "/oauth/access_token", body,
                    {{"Content-Type", "application/json"}},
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
        const std::string newRefresh = JsonStr(resp, "refresh_token");
        if(!newRefresh.empty())
            m_refreshToken = newRefresh;
        const long long expires = JsonInt(resp, "expires_in", 7200);
        m_expiresAt = NowSec() + expires;
        done(true, "");
    });
}

void CAliyunDrive::RefreshOnline(std::function<void(bool, const std::string&)> done) {
    std::string url = m_renewApi;
    url += (url.find('?') == std::string::npos ? "?" : "&");
    url += "apps_types=alicloud_go&server_use=true&refresh_ui=" + UrlEncode(m_refreshToken);
    m_http->Request("GET", url, "", {},
        [this, done](bool ok, int status, const std::string& resp,
                     const std::string& err) {
            // 令牌服务对无效/过期令牌返回 4xx/5xx + JSON（{"text": "..."}），有响应体就展示原因
            if(!ok && resp.empty()) {
                done(false, err.empty() ? ("令牌服务 HTTP " + std::to_string(status)) : err);
                return;
            }
            const std::string token = JsonStr(resp, "access_token");
            if(token.empty()) {
                std::string why = JsonStr(resp, "text");
                if(why.empty())
                    why = JsonStr(resp, "message");
                if(why.empty())
                    why = err.empty() ? ("令牌服务 HTTP " + std::to_string(status)) : err;
                done(false, why);
                return;
            }
            m_accessToken = token;
            const std::string next = JsonStr(resp, "refresh_token");
            if(!next.empty() && next != m_refreshToken) {
                m_refreshToken = next;
                if(m_onToken)
                    m_onToken(next);      // 阿里刷新会轮换令牌，交给上层写回配置
            }
            const long long expires = JsonInt(resp, "expires_in", 7200);
            m_expiresAt = NowSec() + (expires > 0 ? expires : 7200);
            done(true, "");
        });
}

void CAliyunDrive::EnsureDrive(std::function<void(bool, const std::string&)> done) {
    if(!m_driveId.empty()) {
        done(true, "");
        return;
    }
    EnsureAuth([this, done](bool ok, const std::string& err) {
        if(!ok) {
            done(false, err);
            return;
        }
        // 官方接口是 POST（OpenList 同样用 POST；GET 会返回 400）
        ApiUrl("POST", m_apiBase + "/adrive/v1.0/user/getDriveInfo", "", true,
               [this, done](bool good, int status, const std::string& resp,
                            const std::string& e) {
            if(!good) {
                done(false, e.empty() ? ("getDriveInfo HTTP " + std::to_string(status)) : e);
                return;
            }
            std::string id = JsonStr(resp, "resource_drive_id");
            if(id.empty())
                id = JsonStr(resp, "default_drive_id");
            if(id.empty())
                id = JsonStr(resp, "backup_drive_id");
            if(id.empty()) {
                done(false, "无法获取 drive_id");
                return;
            }
            m_driveId = id;
            done(true, "");
        });
    });
}

void CAliyunDrive::ApiUrl(const std::string& method, const std::string& url,
                          const std::string& body, bool withAuth, Cb cb) {
    ApiUrlOnce(method, url, body, withAuth, cb, true);
}

void CAliyunDrive::ApiUrlOnce(const std::string& method, const std::string& url,
                              const std::string& body, bool withAuth, Cb cb,
                              bool allowRetry) {
    std::map<std::string, std::string> headers;
    if(!body.empty())
        headers["Content-Type"] = "application/json";
    if(withAuth)
        headers["Authorization"] = "Bearer " + m_accessToken;
    m_http->Request(method, url, body, headers,
        [this, method, url, body, withAuth, cb, allowRetry](
            bool ok, int status, const std::string& resp, const std::string& err) {
            // 令牌可能被其它客户端刷新轮换而提前失效：强制刷新一次再重试
            if(!ok && status == 401 && withAuth && allowRetry) {
                m_accessToken.clear();
                m_expiresAt = 0;
                EnsureAuth([this, method, url, body, cb](bool authOk,
                                                         const std::string& authErr) {
                    if(!authOk) {
                        cb(false, 401, "", authErr);
                        return;
                    }
                    ApiUrlOnce(method, url, body, true, cb, false);
                });
                return;
            }
            // 阿里错误体是 {"code":"...","message":"..."}：把原因带出来，避免只看到 HTTP 403
            if(!ok && err.empty()) {
                std::string why = JsonStr(resp, "message");
                if(why.empty())
                    why = JsonStr(resp, "code");
                if(!why.empty()) {
                    cb(false, status, resp,
                       why + "（HTTP " + std::to_string(status) + "）");
                    return;
                }
            }
            cb(ok, status, resp, err);
        });
}

void CAliyunDrive::Api(const std::string& method, const std::string& path,
                       const std::string& body, Cb cb) {
    EnsureDrive([this, method, path, body, cb](bool ok, const std::string& err) {
        if(!ok) {
            cb(false, 0, "", err);
            return;
        }
        // 首次调用时 drive_id 还没有解析出来（body 里是空串），这里补上，
        // 否则第一次 list/stat 会被阿里拒绝：user not allowed access drive
        std::string fixed = body;
        if(!m_driveId.empty()) {
            const std::string empty = "\"drive_id\":\"\"";
            size_t pos = 0;
            while((pos = fixed.find(empty, pos)) != std::string::npos) {
                const std::string value = "\"drive_id\":\"" + JsonEscape(m_driveId) + "\"";
                fixed.replace(pos, empty.size(), value);
                pos += value.size();
            }
        }
        ApiUrl(method, m_apiBase + path, fixed, true, cb);
    });
}

void CAliyunDrive::ListAll(const std::string& parentId,
                           std::function<void(bool, const std::string&,
                                              const std::string&)> cb) {
    auto items = std::make_shared<std::string>();
    auto marker = std::make_shared<std::string>();
    auto self = shared_from_this();
    auto step = std::make_shared<std::function<void()>>();
    *step = [self, parentId, items, marker, cb, step]() {
        std::string body = "{\"drive_id\":\"" + JsonEscape(self->m_driveId)
                           + "\",\"parent_file_id\":\"" + JsonEscape(parentId)
                           + "\",\"limit\":100";
        if(!marker->empty())
            body += ",\"marker\":\"" + JsonEscape(*marker) + "\"";
        body += ",\"order_by\":\"name\",\"order_direction\":\"ASC\"}";
        self->Api("POST", "/adrive/v1.0/openFile/list", body,
            [self, items, marker, cb, step](bool ok, int status, const std::string& resp,
                                            const std::string& err) {
            if(!ok) {
                cb(false, "", err.empty() ? ("list HTTP " + std::to_string(status)) : err);
                return;
            }
            cJSON* root = cJSON_Parse(resp.c_str());
            if(root == nullptr) {
                cb(false, "", "响应不是合法 JSON");
                return;
            }
            cJSON* arr = cJSON_GetObjectItemCaseSensitive(root, "items");
            if(cJSON_IsArray(arr)) {
                cJSON* item = nullptr;
                cJSON_ArrayForEach(item, arr) {
                    char* text = cJSON_PrintUnformatted(item);
                    if(text != nullptr) {
                        if(!items->empty())
                            *items += ",";
                        *items += text;
                        cJSON_free(text);
                    }
                }
            }
            const std::string next = JsonStr(resp, "next_marker");
            cJSON_Delete(root);
            if(!next.empty() && next != *marker) {
                *marker = next;
                (*step)();
                return;
            }
            cb(true, *items, "");
        });
    };
    (*step)();
}

void CAliyunDrive::ResolveId(const std::string& path, IdCb cb) {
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
    // 逐级解析（缓存已解析前缀）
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
        self->ListAll(*parent, [self, parent, parts, index, prefix, name, childPrefix, cb, step](
                                    bool ok, const std::string& items,
                                    const std::string& err) {
            if(!ok) {
                cb(false, "", err);
                return;
            }
            cJSON* arr = cJSON_Parse(("[" + items + "]").c_str());
            if(arr == nullptr) {
                cb(false, "", "列表响应非法");
                return;
            }
            bool found = false;
            cJSON* item = nullptr;
            cJSON_ArrayForEach(item, arr) {
                cJSON* n = cJSON_GetObjectItemCaseSensitive(item, "name");
                cJSON* id = cJSON_GetObjectItemCaseSensitive(item, "file_id");
                if(cJSON_IsString(n) && cJSON_IsString(id)
                   && name == n->valuestring) {
                    *parent = id->valuestring;
                    found = true;
                    break;
                }
            }
            cJSON_Delete(arr);
            if(!found) {
                cb(false, "", "路径不存在: " + name);
                return;
            }
            self->m_pathIds[childPrefix] = *parent;
            *prefix = childPrefix;
            (*index)++;
            (*step)();
        });
    };
    (*step)();
}

MountEntry CAliyunDrive::ParseItem(const std::string& item) {
    MountEntry e;
    e.name = JsonStr(item, "name");
    e.isDir = JsonStr(item, "type") == "folder";
    e.size = static_cast<uint64_t>(JsonInt(item, "size", 0));
    e.mtime = ParseIso8601(JsonStr(item, "updated_at"));
    if(e.mtime == 0)
        e.mtime = ParseIso8601(JsonStr(item, "created_at"));
    return e;
}

void CAliyunDrive::List(const std::string& path, ListCb cb) {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty()) {
        cb(false, {}, "路径非法");
        return;
    }
    ResolveId(norm, [this, cb, norm](bool ok, const std::string& id,
                                     const std::string& err) {
        if(!ok) {
            cb(false, {}, err);
            return;
        }
        ListAll(id, [norm, cb](bool good, const std::string& items,
                               const std::string& e) {
            if(!good) {
                cb(false, {}, e);
                return;
            }
            cJSON* arr = cJSON_Parse(("[" + items + "]").c_str());
            if(arr == nullptr) {
                cb(false, {}, "列表响应非法");
                return;
            }
            std::vector<MountEntry> entries;
            cJSON* item = nullptr;
            cJSON_ArrayForEach(item, arr) {
                char* text = cJSON_PrintUnformatted(item);
                if(text != nullptr) {
                    entries.push_back(ParseItem(text));
                    cJSON_free(text);
                }
            }
            cJSON_Delete(arr);
            std::sort(entries.begin(), entries.end(), [](const MountEntry& a,
                                                         const MountEntry& b) {
                if(a.isDir != b.isDir)
                    return a.isDir;
                return a.name < b.name;
            });
            cb(true, entries, "");
        });
    });
}

void CAliyunDrive::Stat(const std::string& path, StatCb cb) {
    ResolveId(path, [this, cb, path](bool ok, const std::string& id,
                                     const std::string& err) {
        if(!ok) {
            cb(false, {}, err);
            return;
        }
        const std::string body = "{\"drive_id\":\"" + JsonEscape(m_driveId)
                                 + "\",\"file_id\":\"" + JsonEscape(id) + "\"}";
        Api("POST", "/adrive/v1.0/openFile/get", body,
            [cb, path, id](bool good, int status, const std::string& resp,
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

void CAliyunDrive::ReadRange(const std::string& path, uint64_t offset,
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
        const std::string body = "{\"drive_id\":\"" + JsonEscape(m_driveId)
                                 + "\",\"file_id\":\"" + JsonEscape(id)
                                 + "\",\"expire_sec\":14400}";
        Api("POST", "/adrive/v1.0/openFile/getDownloadUrl", body,
            [this, cb, offset, length](bool good, int status, const std::string& resp,
                                       const std::string& e) {
            if(!good) {
                cb(false, {}, e.empty() ? ("getDownloadUrl HTTP "
                                           + std::to_string(status)) : e);
                return;
            }
            const std::string url = JsonStr(resp, "url");
            if(url.empty()) {
                cb(false, {}, "下载地址为空");
                return;
            }
            const std::string range = "bytes=" + std::to_string(offset) + "-"
                                      + std::to_string(offset + length - 1);
            ApiUrl("GET", url, "", false,
                   [cb, offset, status](bool dlOk, int dlStatus, const std::string& data,
                                        const std::string& de) {
                if(!dlOk) {
                    cb(false, {}, de.empty() ? ("下载 HTTP " + std::to_string(dlStatus)) : de);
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
    });
}

void CAliyunDrive::Write(const std::string& path, const std::string& data, OpCb cb) {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty() || norm == "/") {
        cb(false, "路径非法");
        return;
    }
    Upload(norm, data.size(), "", data, cb);
}

void CAliyunDrive::WriteFile(const std::string& path, const std::string& filePath,
                             uint64_t size, OpCb cb) {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty() || norm == "/") {
        cb(false, "路径非法");
        return;
    }
    Upload(norm, size, filePath, std::string(), cb);
}

void CAliyunDrive::Upload(const std::string& norm, uint64_t size,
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
        const std::string body = "{\"drive_id\":\"" + JsonEscape(m_driveId)
                                 + "\",\"parent_file_id\":\"" + JsonEscape(parentId)
                                 + "\",\"name\":\"" + JsonEscape(name)
                                 + "\",\"type\":\"file\",\"size\":" + std::to_string(size)
                                 + ",\"check_name_mode\":\"overwrite\"}";
        Api("POST", "/adrive/v1.0/openFile/create", body,
            [this, cb, size, filePath, data](bool good, int status, const std::string& resp,
                                             const std::string& e) {
            if(!good) {
                cb(false, e.empty() ? ("create HTTP " + std::to_string(status)) : e);
                return;
            }
            const std::string fileId = JsonStr(resp, "file_id");
            const std::string uploadId = JsonStr(resp, "upload_id");
            if(fileId.empty()) {
                cb(false, "create 响应缺少 file_id");
                return;
            }
            // 收集 part 上传地址（part_number → url）
            auto urls = std::make_shared<std::map<int, std::string>>();
            cJSON* root = cJSON_Parse(resp.c_str());
            cJSON* parts = root ? cJSON_GetObjectItemCaseSensitive(root, "part_info_list")
                                : nullptr;
            if(cJSON_IsArray(parts)) {
                cJSON* p = nullptr;
                cJSON_ArrayForEach(p, parts) {
                    cJSON* num = cJSON_GetObjectItemCaseSensitive(p, "part_number");
                    cJSON* url = cJSON_GetObjectItemCaseSensitive(p, "upload_url");
                    if(cJSON_IsNumber(num) && cJSON_IsString(url))
                        (*urls)[static_cast<int>(num->valuedouble)] = url->valuestring;
                }
            }
            if(root)
                cJSON_Delete(root);
            if(urls->empty()) {
                // 空文件：直接完成
                const std::string doneBody = "{\"drive_id\":\"" + JsonEscape(m_driveId)
                    + "\",\"file_id\":\"" + JsonEscape(fileId) + "\",\"upload_id\":\""
                    + JsonEscape(uploadId) + "\"}";
                Api("POST", "/adrive/v1.0/openFile/complete", doneBody,
                    [cb](bool doneOk, int s, const std::string&, const std::string& de) {
                    cb(doneOk, doneOk ? "" : (de.empty() ? ("complete HTTP "
                                                            + std::to_string(s)) : de));
                });
                return;
            }
            const size_t partSize = 4ull * 1024 * 1024;
            auto offset = std::make_shared<uint64_t>(0);
            auto partNo = std::make_shared<int>(1);
            auto step = std::make_shared<std::function<void()>>();
            *step = [this, cb, size, filePath, data, urls, fileId, uploadId, offset,
                     partNo, step, partSize]() {
                if(*offset >= size) {
                    const std::string doneBody = "{\"drive_id\":\"" + JsonEscape(m_driveId)
                        + "\",\"file_id\":\"" + JsonEscape(fileId) + "\",\"upload_id\":\""
                        + JsonEscape(uploadId) + "\"}";
                    Api("POST", "/adrive/v1.0/openFile/complete", doneBody,
                        [cb](bool doneOk, int s, const std::string&, const std::string& de) {
                        cb(doneOk, doneOk ? "" : (de.empty() ? ("complete HTTP "
                                                                + std::to_string(s)) : de));
                    });
                    return;
                }
                const size_t take = static_cast<size_t>(
                    std::min<uint64_t>(partSize, size - *offset));
                auto it = urls->find(*partNo);
                if(it == urls->end()) {
                    cb(false, "create 响应缺少 part " + std::to_string(*partNo));
                    return;
                }
                auto afterPart = [cb, offset, partNo, take, step](bool okPart, int stPart,
                                                                  const std::string&,
                                                                  const std::string& errPart) {
                    if(!okPart) {
                        cb(false, errPart.empty() ? ("上传分片 HTTP "
                                                     + std::to_string(stPart)) : errPart);
                        return;
                    }
                    *offset += take;
                    (*partNo)++;
                    (*step)();
                };
                if(filePath.empty()) {
                    const std::string part = data.substr(*offset, take);
                    ApiUrl("PUT", it->second, part, false, afterPart);
                } else {
                    m_http->RequestFile("PUT", it->second, filePath, size, {},
                                        afterPart, {}, *offset, take);
                }
            };
            (*step)();
        });
    });
}

void CAliyunDrive::Mkdir(const std::string& path, OpCb cb) {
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
        const std::string body = "{\"drive_id\":\"" + JsonEscape(m_driveId)
                                 + "\",\"parent_file_id\":\"" + JsonEscape(parentId)
                                 + "\",\"name\":\"" + JsonEscape(name)
                                 + "\",\"type\":\"folder\",\"check_name_mode\":\"refuse\"}";
        Api("POST", "/adrive/v1.0/openFile/create", body,
            [cb](bool good, int status, const std::string&, const std::string& e) {
            cb(good, good ? "" : (e.empty() ? ("create HTTP " + std::to_string(status)) : e));
        });
    });
}

void CAliyunDrive::Remove(const std::string& path, OpCb cb) {
    ResolveId(path, [this, cb](bool ok, const std::string& id,
                               const std::string& err) {
        if(!ok) {
            cb(false, err);
            return;
        }
        const std::string body = "{\"drive_id\":\"" + JsonEscape(m_driveId)
                                 + "\",\"file_id\":\"" + JsonEscape(id) + "\"}";
        Api("POST", "/adrive/v1.0/openFile/recycle", body,
            [this, cb](bool good, int status, const std::string&, const std::string& e) {
            ClearPathCache();
            cb(good, good ? "" : (e.empty() ? ("recycle HTTP " + std::to_string(status)) : e));
        });
    });
}

void CAliyunDrive::Rename(const std::string& from, const std::string& to, OpCb cb) {
    const std::string src = NormalizeDriverPath(from);
    const std::string dst = NormalizeDriverPath(to);
    if(src.empty() || dst.empty()) {
        cb(false, "路径非法");
        return;
    }
    const bool sameDir = DirnameOf(src) == DirnameOf(dst);
    ResolveId(src, [this, cb, src, dst, sameDir](bool ok, const std::string& id,
                                                 const std::string& err) {
        if(!ok) {
            cb(false, err);
            return;
        }
        if(sameDir) {
            const std::string body = "{\"drive_id\":\"" + JsonEscape(m_driveId)
                                     + "\",\"file_id\":\"" + JsonEscape(id)
                                     + "\",\"name\":\"" + JsonEscape(BasenameOf(dst)) + "\"}";
            Api("POST", "/adrive/v1.0/openFile/update", body,
                [this, cb](bool good, int status, const std::string&,
                           const std::string& e) {
                ClearPathCache();
                cb(good, good ? "" : (e.empty() ? ("update HTTP " + std::to_string(status)) : e));
            });
            return;
        }
        ResolveId(DirnameOf(dst), [this, cb, id, dst](bool ok2, const std::string& parentId,
                                                      const std::string& err2) {
            if(!ok2) {
                cb(false, err2);
                return;
            }
            const std::string body = "{\"drive_id\":\"" + JsonEscape(m_driveId)
                                     + "\",\"file_id\":\"" + JsonEscape(id)
                                     + "\",\"to_parent_file_id\":\"" + JsonEscape(parentId)
                                     + "\",\"new_name\":\"" + JsonEscape(BasenameOf(dst))
                                     + "\"}";
            Api("POST", "/adrive/v1.0/openFile/move", body,
                [this, cb](bool good, int status, const std::string&,
                           const std::string& e) {
                ClearPathCache();
                cb(good, good ? "" : (e.empty() ? ("move HTTP " + std::to_string(status)) : e));
            });
        });
    });
}

} // namespace linas

#include "quark_driver.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "cJSON.h"
#include "cloud_http.h"
#include "i_http.h"
#include "log.h"
#include "mount_sha256.h"
#include "random.h"
#include "uvnetplus.h"

namespace linas {

namespace {

std::string UrlEncode(const std::string& value) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() + 8);
    for(unsigned char c : value) {
        if((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
           || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.'
           || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

std::string QueryJoin(const std::map<std::string, std::string>& query) {
    std::string out;
    for(const auto& kv : query) {
        if(!out.empty())
            out += '&';
        out += UrlEncode(kv.first) + "=" + UrlEncode(kv.second);
    }
    return out;
}

int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::string Uuid() {
    const std::string h = CryptoRandomHex(16);        // 32 个十六进制字符
    if(h.size() < 32)
        return h;
    return h.substr(0, 8) + "-" + h.substr(8, 4) + "-" + h.substr(12, 4)
           + "-" + h.substr(16, 4) + "-" + h.substr(20, 12);
}

bool JsonBool(const std::string& json, const char* key, bool def) {
    cJSON* root = cJSON_Parse(json.c_str());
    if(root == nullptr)
        return def;
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
    bool out = def;
    if(cJSON_IsBool(item))
        out = cJSON_IsTrue(item);
    else if(cJSON_IsNumber(item))
        out = item->valuedouble != 0;
    cJSON_Delete(root);
    return out;
}

std::string BaseOf(const std::string& path) {
    const std::string norm = NormalizeDriverPath(path);
    const size_t slash = norm.rfind('/');
    return slash == std::string::npos ? norm : norm.substr(slash + 1);
}

std::string DirOf(const std::string& path) {
    const std::string norm = NormalizeDriverPath(path);
    const size_t slash = norm.rfind('/');
    if(slash == std::string::npos || slash == 0)
        return "/";
    return norm.substr(0, slash);
}

std::string JsonField(const cJSON* obj, const char* key) {
    if(obj == nullptr)
        return {};
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    if(cJSON_IsString(item) && item->valuestring != nullptr)
        return item->valuestring;
    return {};
}

} // namespace

std::shared_ptr<CQuarkDriver> CQuarkDriver::Create(const std::string& config,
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
    auto driver = std::shared_ptr<CQuarkDriver>(new CQuarkDriver());
    driver->m_apiBase = DriverConfigValue(cfg, "apiBase",
                                          "https://open-api-drive.quark.cn");
    while(!driver->m_apiBase.empty() && driver->m_apiBase.back() == '/')
        driver->m_apiBase.pop_back();
    driver->m_appId = DriverConfigValue(cfg, "appId");
    driver->m_signKey = DriverConfigValue(cfg, "signKey");
    driver->m_refreshToken = DriverConfigValue(cfg, "refreshToken");
    driver->m_accessToken = DriverConfigValue(cfg, "accessToken");
    driver->m_renewApi = DriverConfigValue(cfg, "renewApi");
    driver->m_deviceId = DriverConfigValue(cfg, "deviceId");
    driver->m_rootId = DriverConfigValue(cfg, "rootParentId", "0");
    // 公共 agent 授权（deviceId 非空）使用夸克 CLI 的公开凭据签名
    if(!driver->m_deviceId.empty()) {
        if(driver->m_appId.empty())
            driver->m_appId = "third_party_agent";
        if(driver->m_signKey.empty())
            driver->m_signKey = "cf134812e2de4032bd1cb7c3727e84b3";
    }
    if(driver->m_accessToken.empty() && driver->m_refreshToken.empty()) {
        error = "夸克 Open 需要 refreshToken（或短期 accessToken）";
        return nullptr;
    }
    if(driver->m_renewApi.empty()
       && (driver->m_appId.empty() || driver->m_signKey.empty())) {
        error = "使用自有应用时需要 AppID 与 SignKey；没有应用请配置 renewApi";
        return nullptr;
    }
    if(!driver->m_accessToken.empty()
       && (driver->m_appId.empty() || driver->m_signKey.empty())) {
        error = "直接使用 accessToken 时需要同时填写 AppID 与 SignKey";
        return nullptr;
    }
    driver->m_http = std::make_shared<CCloudHttp>(net->CreateHttpClient());
    return driver;
}

std::string CQuarkDriver::SignToken(const std::string& method,
                                    const std::string& path,
                                    const std::string& tm) const {
    return Sha256Hex(method + "&" + path + "&" + tm + "&" + m_signKey);
}

void CQuarkDriver::Api(const std::string& method, const std::string& path,
                       const std::map<std::string, std::string>& query,
                       const std::string& body, Cb cb, bool allowRetry) {
    if(m_accessToken.empty()) {
        if(!allowRetry) {
            cb(false, 401, "", "缺少 access_token");
            return;
        }
        RefreshToken([this, method, path, query, body, cb](bool ok,
                                                           const std::string& err) {
            if(!ok) {
                cb(false, 401, "", err);
                return;
            }
            Api(method, path, query, body, cb, false);
        });
        return;
    }
    std::map<std::string, std::string> q = query;
    q["req_id"] = Uuid();
    q["access_token"] = m_accessToken;
    const std::string tm = std::to_string(NowMs());
    std::map<std::string, std::string> headers = {
        {"Accept", "application/json, text/plain, */*"},
        {"x-pan-client-id", m_appId},
        {"x-pan-tm", tm},
        {"x-pan-token", SignToken(method, path, tm)},
        {"User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                       "AppleWebKit/537.36 (KHTML, like Gecko) "
                       "Chrome/122.0.0.0 Safari/537.36"}};
    if(!body.empty())
        headers["Content-Type"] = "application/json";
    const std::string url = m_apiBase + path + "?" + QueryJoin(q);
    m_http->Request(method, url, body, headers,
        [this, method, path, query, body, cb, allowRetry](
            bool ok, int status, const std::string& resp, const std::string& err) {
            cJSON* root = cJSON_Parse(resp.c_str());
            const int errnoValue = root ? static_cast<int>(JsonInt(resp, "errno", 0)) : 0;
            const int state = root ? static_cast<int>(JsonInt(resp, "status", 0)) : 0;
            const std::string info = root ? JsonStr(resp, "error_info") : std::string();
            if(root != nullptr)
                cJSON_Delete(root);

            const bool tokenExpired =
                status == 401 || errnoValue == 11001
                || (errnoValue == 14001
                    && info.find("access_token") != std::string::npos);
            if(tokenExpired && allowRetry) {
                m_accessToken.clear();
                RefreshToken([this, method, path, query, body, cb](
                                 bool refreshOk, const std::string& refreshErr) {
                    if(!refreshOk) {
                        cb(false, 401, "", refreshErr);
                        return;
                    }
                    Api(method, path, query, body, cb, false);
                });
                return;
            }
            if(!ok) {
                cb(false, status, resp, info.empty() ? err : info);
                return;
            }
            if(errnoValue != 0 || state >= 400) {
                std::string why = info;
                if(why.empty())
                    why = errnoValue != 0 ? ("errno " + std::to_string(errnoValue))
                                          : ("HTTP " + std::to_string(state));
                cb(false, status, resp, why);
                return;
            }
            cb(true, status, resp, "");
        });
}

void CQuarkDriver::RefreshToken(std::function<void(bool, const std::string&)> done) {
    if(m_refreshing) {
        m_refreshWaiters.push_back(std::move(done));
        return;
    }
    m_refreshing = true;
    auto finish = [this](bool ok, const std::string& err) {
        m_refreshing = false;
        std::vector<std::function<void(bool, const std::string&)>> waiters;
        waiters.swap(m_refreshWaiters);
        for(auto& waiter : waiters)
            waiter(ok, err);
    };
    auto complete = [this, done = std::move(done), finish](
                        bool ok, const std::string& err) mutable {
        done(ok, err);
        finish(ok, err);
    };
    if(!m_deviceId.empty())
        RefreshAgent(complete);
    else if(!m_renewApi.empty())
        RefreshOnline(complete);
    else
        RefreshOwn(complete);
}

void CQuarkDriver::RefreshOnline(std::function<void(bool, const std::string&)> done) {
    if(m_refreshToken.empty()) {
        done(false, "缺少刷新令牌");
        return;
    }
    std::string url = m_renewApi;
    url += (url.find('?') == std::string::npos ? "?" : "&");
    url += "refresh_ui=" + UrlEncode(m_refreshToken)
           + "&server_use=true&driver_txt=quarkyun_oa";
    m_http->Request("GET", url, "", {},
        [this, done](bool ok, int status, const std::string& resp,
                     const std::string& err) {
            if(!ok && resp.empty()) {
                done(false, err.empty() ? ("令牌服务 HTTP " + std::to_string(status)) : err);
                return;
            }
            cJSON* root = cJSON_Parse(resp.c_str());
            std::string refresh;
            std::string access;
            std::string appId;
            std::string signKey;
            std::string text;
            if(root != nullptr) {
                refresh = JsonField(root, "refresh_token");
                access = JsonField(root, "access_token");
                appId = JsonField(root, "app_id");
                signKey = JsonField(root, "sign_key");
                text = JsonField(root, "text");
                cJSON_Delete(root);
            }
            if(refresh.empty() || access.empty()) {
                done(false, text.empty() ? "在线刷新未返回令牌" : text);
                return;
            }
            m_refreshToken = refresh;
            m_accessToken = access;
            if(!appId.empty())
                m_appId = appId;
            if(!signKey.empty())
                m_signKey = signKey;
            if(m_appId.empty() || m_signKey.empty()) {
                done(false, "在线刷新未返回 AppID/SignKey，请切换到「自己的应用」填写");
                return;
            }
            if(m_onToken)
                m_onToken(m_refreshToken, m_appId, m_signKey);
            done(true, "");
        });
}

void CQuarkDriver::RefreshAgent(std::function<void(bool, const std::string&)> done) {
    if(m_refreshToken.empty() || m_deviceId.empty()) {
        done(false, "缺少刷新令牌或设备 ID");
        return;
    }
    const std::string path = "/agent/v1/oauth/access_token/rotate";
    const std::string tm = std::to_string(NowMs());
    std::map<std::string, std::string> headers = {
        {"Content-Type", "application/json"},
        {"Accept", "application/json"},
        {"x-pan-client-id", m_appId},
        {"x-pan-tm", tm},
        {"x-pan-token", SignToken("POST", path, tm)}};
    cJSON* body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "refresh_token", m_refreshToken.c_str());
    cJSON_AddStringToObject(body, "device_id", m_deviceId.c_str());
    char* raw = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    const std::string payload = raw != nullptr ? raw : "{}";
    if(raw != nullptr)
        cJSON_free(raw);
    const std::string url = m_apiBase + path + "?req_id=" + Uuid();
    m_http->Request("POST", url, payload, headers,
        [this, done](bool ok, int status, const std::string& resp,
                     const std::string& err) {
            if(!ok && resp.empty()) {
                done(false, err.empty() ? ("刷新令牌 HTTP " + std::to_string(status)) : err);
                return;
            }
            cJSON* root = cJSON_Parse(resp.c_str());
            const cJSON* data = root ? cJSON_GetObjectItemCaseSensitive(root, "data")
                                     : nullptr;
            std::string access;
            std::string refresh;
            std::string message;
            if(root != nullptr) {
                access = JsonField(data, "access_token");
                refresh = JsonField(data, "refresh_token");
                message = JsonField(root, "error_info");
                if(message.empty())
                    message = JsonField(root, "message");
                cJSON_Delete(root);
            }
            if(access.empty()) {
                done(false, message.empty() ? "刷新令牌失败" : message);
                return;
            }
            m_accessToken = access;
            if(!refresh.empty())
                m_refreshToken = refresh;
            if(m_onToken)
                m_onToken(m_refreshToken, m_appId, m_signKey);
            done(true, "");
        });
}

void CQuarkDriver::RefreshOwn(std::function<void(bool, const std::string&)> done) {
    if(m_appId.empty() || m_signKey.empty()) {
        done(false, "自有应用需要 AppID 与 SignKey");
        return;
    }
    if(m_refreshToken.empty()) {
        done(false, "缺少刷新令牌");
        return;
    }
    std::map<std::string, std::string> query = {
        {"grant_type", "refresh_token"},
        {"refresh_token", m_refreshToken},
        {"client_id", m_appId},
        {"client_secret", m_signKey},
        {"scope", "clouddrive.base clouddrive.netdisk"},
        {"req_id", Uuid()},
    };
    const std::string url = m_apiBase + "/open/v1/oauth/token?" + QueryJoin(query);
    const std::string tm = std::to_string(NowMs());
    std::map<std::string, std::string> headers = {
        {"x-pan-client-id", m_appId},
        {"x-pan-tm", tm},
        {"x-pan-token", SignToken("GET", "/open/v1/oauth/token", tm)},
        {"Accept", "application/json"}};
    m_http->Request("GET", url, "", headers,
        [this, done](bool ok, int status, const std::string& resp,
                     const std::string& err) {
            if(!ok && resp.empty()) {
                done(false, err.empty() ? ("刷新令牌 HTTP " + std::to_string(status)) : err);
                return;
            }
            cJSON* root = cJSON_Parse(resp.c_str());
            std::string access;
            std::string refresh;
            std::string message;
            if(root != nullptr) {
                const cJSON* data = cJSON_GetObjectItemCaseSensitive(root, "data");
                if(cJSON_IsObject(data)) {
                    access = JsonField(data, "access_token");
                    refresh = JsonField(data, "refresh_token");
                }
                message = JsonField(root, "error_info");
                if(message.empty())
                    message = JsonField(root, "message");
                if(message.empty())
                    message = JsonField(root, "error_description");
                cJSON_Delete(root);
            }
            if(access.empty()) {
                done(false, message.empty() ? "刷新令牌失败" : message);
                return;
            }
            m_accessToken = access;
            if(!refresh.empty())
                m_refreshToken = refresh;
            if(m_onToken)
                m_onToken(m_refreshToken, m_appId, m_signKey);
            done(true, "");
        });
}

void CQuarkDriver::ListChildren(const std::string& parentId,
                                std::function<void(bool, const std::vector<Item>&,
                                                   const std::string&)> cb) {
    auto self = shared_from_this();
    auto items = std::make_shared<std::vector<Item>>();
    auto cursor = std::make_shared<std::string>();
    auto step = std::make_shared<std::function<void()>>();
    *step = [self, items, cursor, parentId, cb, step]() {
        cJSON* body = cJSON_CreateObject();
        cJSON_AddStringToObject(body, "parent_fid", parentId.c_str());
        cJSON_AddNumberToObject(body, "size", 100);
        cJSON_AddStringToObject(body, "sort", "file_name:asc");
        if(!cursor->empty()) {
            cJSON* cur = cJSON_Parse(cursor->c_str());
            if(cur != nullptr)
                cJSON_AddItemToObject(body, "query_cursor", cur);
        }
        char* raw = cJSON_PrintUnformatted(body);
        cJSON_Delete(body);
        const std::string payload = raw != nullptr ? raw : "{}";
        if(raw != nullptr)
            cJSON_free(raw);

        self->Api("POST", "/open/v1/file/list", {}, payload,
            [self, items, cursor, cb, step](bool ok, int status,
                                            const std::string& resp,
                                            const std::string& err) {
                if(!ok) {
                    cb(false, {}, err.empty() ? ("list HTTP " + std::to_string(status)) : err);
                    return;
                }
                cJSON* root = cJSON_Parse(resp.c_str());
                cJSON* data = root ? cJSON_GetObjectItemCaseSensitive(root, "data")
                                   : nullptr;
                cJSON* list = data ? cJSON_GetObjectItemCaseSensitive(data, "file_list")
                                   : nullptr;
                if(cJSON_IsArray(list)) {
                    cJSON* item = nullptr;
                    cJSON_ArrayForEach(item, list) {
                        char* text = cJSON_PrintUnformatted(item);
                        if(text != nullptr) {
                            Item entry;
                            entry.fid = JsonStr(text, "fid");
                            entry.name = JsonStr(text, "filename");
                            if(entry.name.empty())
                                entry.name = JsonStr(text, "file_name");
                            const std::string type = JsonStr(text, "file_type");
                            entry.isDir = (type == "0") || JsonBool(text, "dir", false);
                            entry.size = static_cast<uint64_t>(JsonInt(text, "size", 0));
                            entry.mtime = JsonInt(text, "updated_at", 0);
                            if(entry.mtime > 100000000000LL)
                                entry.mtime /= 1000;
                            cJSON_free(text);
                            if(!entry.fid.empty() && !entry.name.empty())
                                items->push_back(entry);
                        }
                    }
                }
                bool last = false;
                std::string next;
                if(data != nullptr) {
                    const cJSON* lastItem = cJSON_GetObjectItemCaseSensitive(data, "last_page");
                    last = cJSON_IsTrue(lastItem);
                    const cJSON* cur = cJSON_GetObjectItemCaseSensitive(data, "next_query_cursor");
                    if(cJSON_IsObject(cur)) {
                        char* text = cJSON_PrintUnformatted(cur);
                        if(text != nullptr) {
                            next = text;
                            cJSON_free(text);
                        }
                    }
                }
                if(root != nullptr)
                    cJSON_Delete(root);
                if(!last && !next.empty() && next != *cursor) {
                    *cursor = next;
                    (*step)();
                    return;
                }
                std::sort(items->begin(), items->end(), [](const Item& a, const Item& b) {
                    if(a.isDir != b.isDir)
                        return a.isDir;
                    return a.name < b.name;
                });
                cb(true, *items, "");
            });
    };
    (*step)();
}

void CQuarkDriver::Resolve(const std::string& path, ItemCb cb) {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty()) {
        cb(false, {}, "路径非法");
        return;
    }
    if(norm == "/") {
        Item root;
        root.fid = m_rootId;
        root.name = "/";
        root.isDir = true;
        cb(true, root, "");
        return;
    }
    auto cached = m_cache.find(norm);
    if(cached != m_cache.end()) {
        cb(true, cached->second, "");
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
    auto prefix = std::make_shared<std::string>();
    auto step = std::make_shared<std::function<void()>>();
    *step = [self, parent, parts, index, prefix, cb, step]() {
        if(*index >= parts->size()) {
            cb(false, {}, "路径不存在");
            return;
        }
        const std::string name = (*parts)[*index];
        self->ListChildren(*parent,
            [self, parent, parts, index, prefix, name, cb, step](
                bool ok, const std::vector<Item>& items, const std::string& err) {
                if(!ok) {
                    cb(false, {}, err);
                    return;
                }
                for(const auto& item : items) {
                    if(item.name != name)
                        continue;
                    const std::string childPath = *prefix + "/" + name;
                    self->m_cache[childPath] = item;
                    *parent = item.fid;
                    *prefix = childPath;
                    (*index)++;
                    if(*index >= parts->size()) {
                        cb(true, item, "");
                        return;
                    }
                    (*step)();
                    return;
                }
                cb(false, {}, "路径不存在: " + name);
            });
    };
    (*step)();
}

void CQuarkDriver::List(const std::string& path, ListCb cb) {
    Resolve(path, [this, cb](bool ok, const Item& item, const std::string& err) {
        if(!ok) {
            cb(false, {}, err);
            return;
        }
        if(!item.isDir) {
            cb(false, {}, "不是目录");
            return;
        }
        ListChildren(item.fid, [cb](bool good, const std::vector<Item>& items,
                                    const std::string& error) {
            if(!good) {
                cb(false, {}, error);
                return;
            }
            std::vector<MountEntry> out;
            out.reserve(items.size());
            for(const auto& entry : items) {
                MountEntry mountEntry;
                mountEntry.name = entry.name;
                mountEntry.isDir = entry.isDir;
                mountEntry.size = entry.size;
                mountEntry.mtime = entry.mtime;
                out.push_back(mountEntry);
            }
            cb(true, out, "");
        });
    });
}

void CQuarkDriver::Stat(const std::string& path, StatCb cb) {
    Resolve(path, [cb](bool ok, const Item& item, const std::string& err) {
        if(!ok) {
            cb(false, {}, err);
            return;
        }
        MountEntry entry;
        entry.name = item.name;
        entry.isDir = item.isDir;
        entry.size = item.size;
        entry.mtime = item.mtime;
        cb(true, entry, "");
    });
}

void CQuarkDriver::ReadRange(const std::string& path, uint64_t offset,
                             uint64_t length, DataCb cb) {
    Resolve(path, [this, offset, length, cb](bool ok, const Item& item,
                                             const std::string& err) {
        if(!ok) {
            cb(false, "", err);
            return;
        }
        if(item.isDir) {
            cb(false, "", "不能读取目录");
            return;
        }
        cJSON* body = cJSON_CreateObject();
        cJSON_AddStringToObject(body, "fid", item.fid.c_str());
        char* raw = cJSON_PrintUnformatted(body);
        cJSON_Delete(body);
        const std::string payload = raw != nullptr ? raw : "{}";
        if(raw != nullptr)
            cJSON_free(raw);
        Api("POST", "/open/v1/file/get_download_url", {}, payload,
            [this, offset, length, cb](bool good, int status,
                                       const std::string& resp,
                                       const std::string& error) {
                if(!good) {
                    cb(false, "", error.empty() ? ("download HTTP " + std::to_string(status))
                                                : error);
                    return;
                }
                cJSON* root = cJSON_Parse(resp.c_str());
                const cJSON* data = root ? cJSON_GetObjectItemCaseSensitive(root, "data")
                                         : nullptr;
                const std::string url = data ? JsonField(data, "download_url")
                                             : std::string();
                if(root != nullptr)
                    cJSON_Delete(root);
                if(url.empty()) {
                    cb(false, "", "未返回下载地址");
                    return;
                }
                std::map<std::string, std::string> headers = {
                    {"Cookie", "x_pan_client_id=" + m_appId
                               + "; x_pan_access_token=" + m_accessToken},
                    {"User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                                   "AppleWebKit/537.36 (KHTML, like Gecko) "
                                   "Chrome/122.0.0.0 Safari/537.36"}};
                if(length > 0) {
                    headers["Range"] = "bytes=" + std::to_string(offset) + "-"
                                       + std::to_string(offset + length - 1);
                } else if(offset > 0) {
                    headers["Range"] = "bytes=" + std::to_string(offset) + "-";
                }
                m_http->Request("GET", url, "", headers,
                    [cb](bool rangeOk, int rangeStatus, const std::string& data,
                         const std::string& rangeErr) {
                        if(!rangeOk) {
                            cb(false, "",
                               rangeErr.empty() ? ("download HTTP "
                                                   + std::to_string(rangeStatus))
                                                : rangeErr);
                            return;
                        }
                        cb(true, data, "");
                    });
            });
    });
}

void CQuarkDriver::Write(const std::string& path, const std::string& data, OpCb cb) {
    (void)path;
    (void)data;
    cb(false, "夸克 Open 驱动暂不支持上传");
}

void CQuarkDriver::WriteFile(const std::string& path, const std::string& filePath,
                             uint64_t size, OpCb cb) {
    (void)path;
    (void)filePath;
    (void)size;
    cb(false, "夸克 Open 驱动暂不支持上传");
}

void CQuarkDriver::Mkdir(const std::string& path, OpCb cb) {
    const std::string parentPath = DirOf(path);
    const std::string name = BaseOf(path);
    if(name.empty()) {
        cb(false, "目录名不能为空");
        return;
    }
    Resolve(parentPath, [this, name, cb](bool ok, const Item& parent,
                                         const std::string& err) {
        if(!ok) {
            cb(false, err);
            return;
        }
        cJSON* body = cJSON_CreateObject();
        cJSON_AddStringToObject(body, "dir_path", name.c_str());
        cJSON_AddStringToObject(body, "pdir_fid", parent.fid.c_str());
        char* raw = cJSON_PrintUnformatted(body);
        cJSON_Delete(body);
        const std::string payload = raw != nullptr ? raw : "{}";
        if(raw != nullptr)
            cJSON_free(raw);
        Api("POST", "/open/v1/dir", {}, payload,
            [this, cb](bool good, int status, const std::string& resp,
                       const std::string& error) {
                (void)resp;
                if(!good) {
                    cb(false, error.empty() ? ("mkdir HTTP " + std::to_string(status))
                                            : error);
                    return;
                }
                m_cache.clear();
                cb(true, "");
            });
    });
}

void CQuarkDriver::Remove(const std::string& path, OpCb cb) {
    Resolve(path, [this, cb](bool ok, const Item& item, const std::string& err) {
        if(!ok) {
            cb(false, err);
            return;
        }
        cJSON* body = cJSON_CreateObject();
        cJSON_AddNumberToObject(body, "action_type", 1);
        cJSON* ids = cJSON_CreateArray();
        cJSON_AddItemToArray(ids, cJSON_CreateString(item.fid.c_str()));
        cJSON_AddItemToObject(body, "fid_list", ids);
        char* raw = cJSON_PrintUnformatted(body);
        cJSON_Delete(body);
        const std::string payload = raw != nullptr ? raw : "{}";
        if(raw != nullptr)
            cJSON_free(raw);
        Api("POST", "/open/v1/file/delete", {}, payload,
            [this, cb](bool good, int status, const std::string& resp,
                       const std::string& error) {
                (void)resp;
                if(!good) {
                    cb(false, error.empty() ? ("delete HTTP " + std::to_string(status))
                                            : error);
                    return;
                }
                m_cache.clear();
                cb(true, "");
            });
    });
}

void CQuarkDriver::Rename(const std::string& from, const std::string& to, OpCb cb) {
    const std::string fromNorm = NormalizeDriverPath(from);
    const std::string toNorm = NormalizeDriverPath(to);
    if(fromNorm.empty() || toNorm.empty()) {
        cb(false, "路径非法");
        return;
    }
    const std::string oldParent = DirOf(fromNorm);
    const std::string newParent = DirOf(toNorm);
    const std::string newName = BaseOf(toNorm);
    if(newName.empty()) {
        cb(false, "新名称不能为空");
        return;
    }
    Resolve(fromNorm, [this, oldParent, newParent, newName, cb](
                          bool ok, const Item& item, const std::string& err) {
        if(!ok) {
            cb(false, err);
            return;
        }
        Resolve(newParent, [this, item, oldParent, newParent, newName, cb](
                               bool parentOk, const Item& parent,
                               const std::string& parentErr) {
            if(!parentOk) {
                cb(false, parentErr);
                return;
            }
            auto doRename = [this, item, newName, cb]() {
                cJSON* body = cJSON_CreateObject();
                cJSON_AddStringToObject(body, "fid", item.fid.c_str());
                cJSON_AddStringToObject(body, "file_name", newName.c_str());
                cJSON_AddStringToObject(body, "conflict_mode", "REUSE");
                char* raw = cJSON_PrintUnformatted(body);
                cJSON_Delete(body);
                const std::string payload = raw != nullptr ? raw : "{}";
                if(raw != nullptr)
                    cJSON_free(raw);
                Api("POST", "/open/v1/file/rename", {}, payload,
                    [this, cb](bool good, int status, const std::string& resp,
                               const std::string& error) {
                        (void)resp;
                        if(!good) {
                            cb(false, error.empty()
                                          ? ("rename HTTP " + std::to_string(status))
                                          : error);
                            return;
                        }
                        m_cache.clear();
                        cb(true, "");
                    });
            };
            if(oldParent == newParent) {
                doRename();
                return;
            }
            cJSON* body = cJSON_CreateObject();
            cJSON_AddNumberToObject(body, "action_type", 1);
            cJSON* ids = cJSON_CreateArray();
            cJSON_AddItemToArray(ids, cJSON_CreateString(item.fid.c_str()));
            cJSON_AddItemToObject(body, "fid_list", ids);
            cJSON_AddStringToObject(body, "to_pdir_fid", parent.fid.c_str());
            char* raw = cJSON_PrintUnformatted(body);
            cJSON_Delete(body);
            const std::string payload = raw != nullptr ? raw : "{}";
            if(raw != nullptr)
                cJSON_free(raw);
            Api("POST", "/open/v1/file/move", {}, payload,
                [this, doRename, cb](bool good, int status,
                                     const std::string& resp,
                                     const std::string& error) {
                    (void)resp;
                    if(!good) {
                        cb(false, error.empty()
                                      ? ("move HTTP " + std::to_string(status))
                                      : error);
                        return;
                    }
                    m_cache.clear();
                    doRename();
                });
        });
    });
}

} // namespace linas

#include "pan115_driver.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <strings.h>
#include <vector>

#include "base64.h"
#include "cJSON.h"
#include "cloud_http.h"
#include "i_http.h"
#include "log.h"
#include "sha1.h"
#include "uvnetplus.h"

namespace linas {

namespace {

const char kUserAgent[] =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
    "(KHTML, like Gecko) Chrome/122.0.0.0 Safari/537.36 115Browser/27.0.5.7";

std::string DirOf(const std::string& path) {
    const std::string norm = NormalizeDriverPath(path);
    const size_t slash = norm.rfind('/');
    if(slash == std::string::npos || slash == 0)
        return "/";
    return norm.substr(0, slash);
}

std::string BaseOf(const std::string& path) {
    const std::string norm = NormalizeDriverPath(path);
    const size_t slash = norm.rfind('/');
    return slash == std::string::npos ? norm : norm.substr(slash + 1);
}

std::string UrlEncode(const std::string& text) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(text.size() * 3);
    for(unsigned char c : text) {
        if(std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
            out.push_back(static_cast<char>(c));
        else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

std::string FormEncode(const std::map<std::string, std::string>& params) {
    std::string out;
    for(const auto& kv : params) {
        if(!out.empty())
            out.push_back('&');
        out += UrlEncode(kv.first) + "=" + UrlEncode(kv.second);
    }
    return out;
}

bool JsonBool(const std::string& json, const char* key, bool def) {
    cJSON* root = cJSON_Parse(json.c_str());
    if(root == nullptr)
        return def;
    cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
    bool out = def;
    if(cJSON_IsBool(item))
        out = cJSON_IsTrue(item) != 0;
    else if(cJSON_IsNumber(item))
        out = item->valuedouble != 0;
    cJSON_Delete(root);
    return out;
}

std::string DataText(const std::string& json) {
    cJSON* root = cJSON_Parse(json.c_str());
    if(root == nullptr)
        return "{}";
    cJSON* data = cJSON_GetObjectItemCaseSensitive(root, "data");
    std::string out = "{}";
    if(data != nullptr) {
        char* text = cJSON_PrintUnformatted(data);
        if(text != nullptr) {
            out = text;
            cJSON_free(text);
        }
    }
    cJSON_Delete(root);
    return out;
}

std::string MessageOf(const std::string& json) {
    std::string msg = JsonStr(json, "message");
    if(msg.empty())
        msg = JsonStr(json, "error");
    if(msg.empty())
        msg = "115 接口返回失败";
    return msg;
}

std::string Sha1Raw(const std::string& data) {
    crypto::SHA1 sha;
    uint8_t out[20];
    sha.Compute(reinterpret_cast<const uint8_t*>(data.data()), data.size(), out);
    return std::string(reinterpret_cast<char*>(out), sizeof(out));
}

std::string Sha1HexUpper(const std::string& data) {
    static const char* kHex = "0123456789ABCDEF";
    const std::string raw = Sha1Raw(data);
    std::string out;
    out.reserve(raw.size() * 2);
    for(unsigned char c : raw) {
        out.push_back(kHex[c >> 4]);
        out.push_back(kHex[c & 0x0F]);
    }
    return out;
}

std::string HmacSha1Raw(const std::string& key, const std::string& data) {
    const size_t block = 64;
    std::string k = key.size() > block ? Sha1Raw(key) : key;
    k.resize(block, '\0');
    std::string ipad(block, '\0'), opad(block, '\0');
    for(size_t i = 0; i < block; ++i) {
        ipad[i] = static_cast<char>(k[i] ^ 0x36);
        opad[i] = static_cast<char>(k[i] ^ 0x5c);
    }
    return Sha1Raw(opad + Sha1Raw(ipad + data));
}

std::string HttpDateNow() {
    char buf[64];
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&now, &tm);
    std::strftime(buf, sizeof(buf), "%a, %d %b %Y %H:%M:%S GMT", &tm);
    return buf;
}

/** 编码 OSS object 路径（保留 '/'） */
std::string EncodeObjectPath(const std::string& object) {
    std::string out;
    for(char c : object) {
        if(c == '/')
            out.push_back('/');
        else
            out += UrlEncode(std::string(1, c));
    }
    return out;
}

std::string StripScheme(const std::string& endpoint, std::string& protocol) {
    const size_t pos = endpoint.find("://");
    if(pos == std::string::npos) {
        protocol = "https";
        return endpoint;
    }
    protocol = endpoint.substr(0, pos);
    return endpoint.substr(pos + 3);
}

} // namespace

std::string CPan115Driver::JsonEscape(const std::string& text) {
    std::string out;
    out.reserve(text.size() + 8);
    for(char c : text) {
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

std::shared_ptr<CPan115Driver> CPan115Driver::Create(const std::string& config,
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
    auto driver = std::shared_ptr<CPan115Driver>(new CPan115Driver());
    driver->m_apiBase = DriverConfigValue(cfg, "apiBase", "https://proapi.115.com");
    driver->m_passportBase = DriverConfigValue(cfg, "passportBase",
                                               "https://passportapi.115.com");
    while(!driver->m_apiBase.empty() && driver->m_apiBase.back() == '/')
        driver->m_apiBase.pop_back();
    while(!driver->m_passportBase.empty() && driver->m_passportBase.back() == '/')
        driver->m_passportBase.pop_back();
    driver->m_accessToken = DriverConfigValue(cfg, "accessToken");
    driver->m_refreshToken = DriverConfigValue(cfg, "refreshToken");
    driver->m_rootId = DriverConfigValue(cfg, "rootParentId", "0");
    if(driver->m_accessToken.empty()) {
        error = "115 需要 accessToken（官方开放平台令牌）";
        return nullptr;
    }
    driver->m_http = std::make_shared<CCloudHttp>(net->CreateHttpClient());
    return driver;
}

void CPan115Driver::RefreshToken(std::function<void(bool, const std::string&)> done) {
    if(m_refreshToken.empty()) {
        done(false, "115 access_token 已过期且没有 refreshToken");
        return;
    }
    const std::string body = "refresh_token=" + UrlEncode(m_refreshToken);
    m_http->Request("POST", m_passportBase + "/open/refreshToken", body,
        {{"Content-Type", "application/x-www-form-urlencoded"},
         {"Accept", "application/json"},
         {"User-Agent", kUserAgent}},
        [this, done](bool ok, int status, const std::string& resp,
                     const std::string& err) {
        if(!ok) {
            done(false, err.empty() ? ("refresh HTTP " + std::to_string(status)) : err);
            return;
        }
        const std::string dataJson = DataText(resp);
        const std::string access = JsonStr(dataJson, "access_token");
        const std::string refresh = JsonStr(dataJson, "refresh_token");
        if(access.empty()) {
            done(false, "刷新 115 token 失败");
            return;
        }
        m_accessToken = access;
        if(!refresh.empty())
            m_refreshToken = refresh;
        done(true, "");
    });
}

void CPan115Driver::Api(const std::string& method, const std::string& path,
                        const std::map<std::string, std::string>& params,
                        const std::string& body, bool form, Cb cb, bool retried) {
    std::string url = m_apiBase + path;
    std::string payload;
    std::map<std::string, std::string> headers = {
        {"Authorization", "Bearer " + m_accessToken},
        {"Accept", "application/json"},
        {"User-Agent", kUserAgent}};
    if(method == "GET" || !form) {
        if(!params.empty())
            url += (url.find('?') == std::string::npos ? "?" : "&") + FormEncode(params);
        payload = body;
        if(form && !body.empty())
            headers["Content-Type"] = "application/json";
    } else {
        payload = FormEncode(params);
        headers["Content-Type"] = "application/x-www-form-urlencoded";
    }
    m_http->Request(method, url, payload, headers,
        [this, cb, method, path, params, body, form, retried](
                bool ok, int status, const std::string& resp, const std::string& err) {
        if(!ok) {
            cb(false, status, "", err.empty() ? ("HTTP " + std::to_string(status)) : err);
            return;
        }
        if(JsonBool(resp, "state", false)) {
            cb(true, status, resp, "");
            return;
        }
        const long long code = JsonInt(resp, "code", 0);
        const std::string codeText = std::to_string(code);
        const bool authError = code == 99 || codeText.rfind("401", 0) == 0;
        if(authError && !retried && !m_refreshToken.empty()) {
            this->RefreshToken([this, cb, method, path, params, body, form](
                                   bool good, const std::string& e) {
                if(!good) {
                    cb(false, 0, "", e);
                    return;
                }
                Api(method, path, params, body, form, cb, true);
            });
            return;
        }
        cb(false, status, resp, MessageOf(resp));
    });
}

CPan115Driver::Item CPan115Driver::ParseItem(const std::string& json) {
    Item item;
    item.fid = JsonStr(json, "fid");
    item.pid = JsonStr(json, "pid");
    item.pickCode = JsonStr(json, "pc");
    item.name = JsonStr(json, "fn");
    item.isDir = JsonStr(json, "fc") == "0";
    item.size = static_cast<uint64_t>(JsonInt(json, "fs", 0));
    item.mtime = JsonInt(json, "upt", 0);
    item.sha1 = JsonStr(json, "sha1");
    return item;
}

void CPan115Driver::ListChildren(const std::string& parentId,
                                 std::function<void(bool, const std::vector<Item>&,
                                                    const std::string&)> cb) {
    auto all = std::make_shared<std::vector<Item>>();
    auto self = shared_from_this();
    auto offset = std::make_shared<long long>(0);
    auto total = std::make_shared<long long>(-1);
    auto step = std::make_shared<std::function<void()>>();
    *step = [self, all, offset, total, parentId, cb, step]() {
        std::map<std::string, std::string> q = {
            {"cid", parentId}, {"limit", "200"},
            {"offset", std::to_string(*offset)}, {"show_dir", "1"},
            {"asc", "0"}, {"o", ""}, {"custom_order", "0"},
            {"stdir", "0"}, {"star", "0"}, {"cur", "0"},
            {"type", ""}, {"suffix", ""}};
        self->Api("GET", "/open/ufile/files", q, "", false,
            [self, all, offset, total, cb, step](bool ok, int status,
                                                 const std::string& resp,
                                                 const std::string& err) {
            if(!ok) {
                cb(false, {}, err.empty() ? ("list HTTP " + std::to_string(status)) : err);
                return;
            }
            *total = JsonInt(resp, "count", -1);
            cJSON* root = cJSON_Parse(resp.c_str());
            cJSON* data = root ? cJSON_GetObjectItemCaseSensitive(root, "data") : nullptr;
            int count = 0;
            if(cJSON_IsArray(data)) {
                count = cJSON_GetArraySize(data);
                cJSON* item = nullptr;
                cJSON_ArrayForEach(item, data) {
                    char* text = cJSON_PrintUnformatted(item);
                    if(text != nullptr) {
                        all->push_back(CPan115Driver::ParseItem(text));
                        cJSON_free(text);
                    }
                }
            }
            if(root)
                cJSON_Delete(root);
            if(count > 0 && (*total < 0 || static_cast<long long>(all->size()) < *total)) {
                *offset += count;
                (*step)();
                return;
            }
            std::sort(all->begin(), all->end(), [](const Item& a, const Item& b) {
                if(a.isDir != b.isDir)
                    return a.isDir;
                return a.name < b.name;
            });
            cb(true, *all, "");
        });
    };
    (*step)();
}

void CPan115Driver::Resolve(const std::string& path, ItemCb cb) {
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
    auto it = m_cache.find(norm);
    if(it != m_cache.end()) {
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
            cb(false, {}, "路径不存在");
            return;
        }
        const std::string name = (*parts)[*index];
        self->ListChildren(*parent, [self, parent, parts, index, prefix, name, cb, step](
                                       bool ok, const std::vector<Item>& items,
                                       const std::string& err) {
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

void CPan115Driver::List(const std::string& path, ListCb cb) {
    Resolve(path, [this, cb, path](bool ok, const Item& item, const std::string& err) {
        if(!ok) {
            cb(false, {}, err);
            return;
        }
        if(!item.isDir) {
            cb(false, {}, "不是目录");
            return;
        }
        ListChildren(item.fid, [this, cb, path](
                bool good, const std::vector<Item>& items, const std::string& e) {
            if(!good) {
                cb(false, {}, e);
                return;
            }
            const std::string norm = NormalizeDriverPath(path);
            std::vector<MountEntry> out;
            for(const auto& it : items) {
                MountEntry entry;
                entry.name = it.name;
                entry.isDir = it.isDir;
                entry.size = it.size;
                entry.mtime = it.mtime;
                out.push_back(std::move(entry));
                m_cache[norm + (norm == "/" ? "" : "/") + it.name] = it;
            }
            cb(true, out, "");
        });
    });
}

void CPan115Driver::Stat(const std::string& path, StatCb cb) {
    Resolve(path, [cb](bool ok, const Item& item, const std::string& err) {
        if(!ok) {
            cb(false, {}, err);
            return;
        }
        MountEntry e;
        e.name = item.name;
        e.isDir = item.isDir;
        e.size = item.size;
        e.mtime = item.mtime;
        cb(true, e, "");
    });
}

void CPan115Driver::ReadRange(const std::string& path, uint64_t offset,
                              uint64_t length, DataCb cb) {
    if(length == 0) {
        cb(false, {}, "路径非法");
        return;
    }
    Resolve(path, [this, cb, offset, length](bool ok, const Item& item,
                                             const std::string& err) {
        if(!ok) {
            cb(false, {}, err);
            return;
        }
        if(item.pickCode.empty()) {
            cb(false, {}, "文件缺少 pick_code");
            return;
        }
        Api("POST", "/open/ufile/downurl", {{"pick_code", item.pickCode}}, "", true,
            [this, cb, offset, length, fid = item.fid](bool good, int status,
                                                       const std::string& resp,
                                                       const std::string& e) {
            if(!good) {
                cb(false, {}, e.empty() ? ("downurl HTTP " + std::to_string(status)) : e);
                return;
            }
            std::string url;
            cJSON* root = cJSON_Parse(DataText(resp).c_str());
            if(cJSON_IsObject(root)) {
                cJSON* entry = cJSON_GetObjectItemCaseSensitive(root, fid.c_str());
                if(entry == nullptr && cJSON_GetArraySize(root) > 0)
                    entry = cJSON_GetArrayItem(root, 0);
                if(cJSON_IsObject(entry)) {
                    cJSON* u = cJSON_GetObjectItemCaseSensitive(entry, "url");
                    if(cJSON_IsObject(u)) {
                        char* t = cJSON_PrintUnformatted(u);
                        if(t) {
                            url = JsonStr(t, "url");
                            cJSON_free(t);
                        }
                    }
                }
            }
            if(root)
                cJSON_Delete(root);
            if(url.empty()) {
                cb(false, {}, "没有下载地址");
                return;
            }
            const std::string range = "bytes=" + std::to_string(offset) + "-"
                                      + std::to_string(offset + length - 1);
            this->m_http->Request("GET", url, "",
                {{"Range", range}, {"User-Agent", kUserAgent}},
                [cb](bool dlOk, int dlStatus, const std::string& dataBody,
                     const std::string& de) {
                if(!dlOk) {
                    cb(false, {}, de.empty() ? ("download HTTP "
                                                + std::to_string(dlStatus)) : de);
                    return;
                }
                cb(true, dataBody, "");
            });
        });
    });
}

void CPan115Driver::Write(const std::string& path, const std::string& data, OpCb cb) {
    if(data.size() > 512ull * 1024 * 1024) {
        cb(false, "文件超过 512MB");
        return;
    }
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty() || norm == "/") {
        cb(false, "路径非法");
        return;
    }
    const std::string sha1 = Sha1HexUpper(data);
    const std::string pre = Sha1HexUpper(data.substr(0, 128 * 1024));
    Upload(norm, data.size(), sha1, pre, "", data, cb);
}

void CPan115Driver::WriteFile(const std::string& path, const std::string& filePath,
                              uint64_t size, OpCb cb) {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty() || norm == "/") {
        cb(false, "路径非法");
        return;
    }
    std::string sha1, error;
    if(!Sha1FileHexUpper(filePath, sha1, error)) {
        cb(false, error);
        return;
    }
    std::string head;
    if(!ReadFileRange(filePath, 0, std::min<uint64_t>(size, 128 * 1024), head, error)) {
        cb(false, error);
        return;
    }
    Upload(norm, size, sha1, Sha1HexUpper(head), filePath, std::string(), cb);
}

void CPan115Driver::Upload(const std::string& norm, uint64_t size,
                           const std::string& sha1, const std::string& pre,
                           const std::string& filePath, const std::string& data,
                           OpCb cb) {
    const std::string name = BaseOf(norm);
    Resolve(DirOf(norm),
            [this, cb, size, name, sha1, pre, filePath, data](
                bool ok, const Item& parent, const std::string& err) {
        if(!ok) {
            cb(false, err);
            return;
        }
        struct Ctx {
            std::map<std::string, std::string> form;
            std::string filePath;
            std::string data;
            uint64_t size = 0;
            std::function<void(const std::string&, const std::string&)> step;
        };
        auto ctx = std::make_shared<Ctx>();
        ctx->data = data;
        ctx->filePath = filePath;
        ctx->size = size;
        ctx->form = {
            {"file_name", name}, {"file_size", std::to_string(size)},
            {"target", "U_1_" + parent.fid}, {"fileid", sha1},
            {"preid", pre}, {"pick_code", ""}, {"topupload", ""},
            {"sign_key", ""}, {"sign_val", ""}};
        std::weak_ptr<Ctx> weak = ctx;
        ctx->step = [this, cb, weak](const std::string& signKey,
                                     const std::string& signVal) {
            auto self = weak.lock();
            if(self == nullptr)
                return;
            std::map<std::string, std::string> f = self->form;
            f["sign_key"] = signKey;
            f["sign_val"] = signVal;
            this->Api("POST", "/open/upload/init", f, "", true,
                [this, cb, self](bool good, int status, const std::string& resp,
                                 const std::string& e) {
                if(!good) {
                    cb(false, e.empty() ? ("upload/init HTTP "
                                           + std::to_string(status)) : e);
                    return;
                }
                const std::string dataJson = DataText(resp);
                const long long st = JsonInt(dataJson, "status", 0);
                if(st == 2) {
                    this->ClearCache();
                    cb(true, "");
                    return;
                }
                if(st == 6 || st == 7 || st == 8) {
                    const std::string signCheck = JsonStr(dataJson, "sign_check");
                    const std::string signKey = JsonStr(dataJson, "sign_key");
                    const size_t dash = signCheck.find('-');
                    if(!signKey.empty() && dash != std::string::npos) {
                        const uint64_t start = std::strtoull(
                            signCheck.substr(0, dash).c_str(), nullptr, 10);
                        const uint64_t end = std::strtoull(
                            signCheck.substr(dash + 1).c_str(), nullptr, 10);
                        std::string range;
                        if(self->filePath.empty()) {
                            if(start < self->data.size() && end >= start) {
                                range = self->data.substr(
                                    static_cast<size_t>(start),
                                    static_cast<size_t>(
                                        std::min(end + 1, self->data.size()) - start));
                            }
                        } else {
                            std::string rerr;
                            if(!ReadFileRange(self->filePath, start,
                                              end >= start ? end + 1 - start : 0,
                                              range, rerr)) {
                                cb(false, rerr);
                                return;
                            }
                        }
                        if(!range.empty()) {
                            self->step(signKey, Sha1HexUpper(range));
                            return;
                        }
                    }
                }
                const std::string bucket = JsonStr(dataJson, "bucket");
                const std::string object = JsonStr(dataJson, "object");
                if(bucket.empty() || object.empty()) {
                    cb(false, "upload/init 缺少 bucket/object");
                    return;
                }
                std::string callback, callbackVar;
                cJSON* root = cJSON_Parse(dataJson.c_str());
                cJSON* cbNode = root
                    ? cJSON_GetObjectItemCaseSensitive(root, "callback") : nullptr;
                if(cJSON_IsObject(cbNode)) {
                    char* t = cJSON_PrintUnformatted(cbNode);
                    if(t) {
                        callback = JsonStr(t, "callback");
                        callbackVar = JsonStr(t, "callback_var");
                        cJSON_free(t);
                    }
                }
                if(root)
                    cJSON_Delete(root);
                this->Api("GET", "/open/upload/get_token", {}, "", false,
                    [this, cb, self, bucket, object, callback, callbackVar](
                            bool tokOk, int tokStatus, const std::string& tokResp,
                            const std::string& tokErr) {
                    if(!tokOk) {
                        cb(false, tokErr.empty() ? ("get_token HTTP "
                                                   + std::to_string(tokStatus)) : tokErr);
                        return;
                    }
                    const std::string tok = DataText(tokResp);
                    Token token;
                    token.endpoint = JsonStr(tok, "endpoint");
                    token.accessKeyId = JsonStr(tok, "AccessKeyId");
                    if(token.accessKeyId.empty())
                        token.accessKeyId = JsonStr(tok, "access_key_id");
                    token.accessKeySecret = JsonStr(tok, "AccessKeySecret");
                    if(token.accessKeySecret.empty())
                        token.accessKeySecret = JsonStr(tok, "access_key_secret");
                    token.securityToken = JsonStr(tok, "SecurityToken");
                    if(token.securityToken.empty())
                        token.securityToken = JsonStr(tok, "security_token");
                    if(token.endpoint.empty() || token.accessKeyId.empty()
                       || token.accessKeySecret.empty()) {
                        cb(false, "get_token 返回的 OSS 凭证不完整");
                        return;
                    }
                    auto afterPut = [this, cb](bool putOk, const std::string& putErr) {
                        if(putOk)
                            this->ClearCache();
                        cb(putOk, putErr);
                    };
                    if(self->filePath.empty())
                        this->OssPut(token, bucket, object, callback, callbackVar,
                                     self->data, afterPut);
                    else
                        this->OssPutFile(token, bucket, object, callback, callbackVar,
                                         self->filePath, self->size, afterPut);
                });
            });
        };
        ctx->step("", "");
    });
}

bool CPan115Driver::BuildOssPut(const Token& token, const std::string& bucket,
                                const std::string& object, const std::string& callback,
                                const std::string& callbackVar, std::string& url,
                                std::map<std::string, std::string>& headers,
                                std::string& error) {
    error.clear();
    url.clear();
    headers.clear();
    std::string protocol;
    const std::string endpoint = StripScheme(token.endpoint, protocol);
    std::string base = endpoint;
    while(!base.empty() && base.back() == '/')
        base.pop_back();
    const std::string hostPart = base.substr(0, base.find('/'));
    const bool ipLike = !hostPart.empty()
        && (hostPart.find(':') != std::string::npos || std::isdigit(hostPart[0]));
    if(ipLike)
        url = protocol + "://" + base + "/" + bucket + "/" + EncodeObjectPath(object);
    else
        url = protocol + "://" + bucket + "." + base + "/" + EncodeObjectPath(object);

    const std::string date = HttpDateNow();
    const std::string contentType = "application/octet-stream";
    const std::string callbackB64 = callback.empty()
        ? std::string() : crypto::Base64::Encode(callback);
    const std::string callbackVarB64 = callbackVar.empty()
        ? std::string() : crypto::Base64::Encode(callbackVar);
    headers = {
        {"Date", date},
        {"Content-Type", contentType},
        {"x-oss-security-token", token.securityToken}};
    std::string canonicalHeaders;
    auto addCanonical = [&canonicalHeaders](const std::string& name,
                                            const std::string& value) {
        if(!value.empty())
            canonicalHeaders += name + ":" + value + "\n";
    };
    addCanonical("x-oss-callback", callbackB64);
    addCanonical("x-oss-callback-var", callbackVarB64);
    addCanonical("x-oss-security-token", token.securityToken);
    if(!callbackB64.empty())
        headers["x-oss-callback"] = callbackB64;
    if(!callbackVarB64.empty())
        headers["x-oss-callback-var"] = callbackVarB64;

    const std::string stringToSign = "PUT\n\n" + contentType + "\n" + date + "\n"
        + canonicalHeaders + "/" + bucket + "/" + object;
    const std::string signature = crypto::Base64::Encode(
        HmacSha1Raw(token.accessKeySecret, stringToSign));
    headers["Authorization"] = "OSS " + token.accessKeyId + ":" + signature;
    return true;
}

void CPan115Driver::OssPut(const Token& token, const std::string& bucket,
                           const std::string& object, const std::string& callback,
                           const std::string& callbackVar, const std::string& data,
                           OpCb cb) {
    std::string url, error;
    std::map<std::string, std::string> headers;
    if(!BuildOssPut(token, bucket, object, callback, callbackVar, url, headers, error)) {
        cb(false, error);
        return;
    }
    m_http->Request("PUT", url, data, headers,
        [cb](bool ok, int status, const std::string& resp, const std::string& err) {
        if(!ok) {
            cb(false, err.empty() ? ("OSS PUT HTTP " + std::to_string(status)) : err);
            return;
        }
        // callback 结果：{"state":true,"data":{"file_id":...}}
        if(JsonBool(resp, "state", true)) {
            cb(true, "");
            return;
        }
        cb(false, MessageOf(resp));
    });
}

void CPan115Driver::OssPutFile(const Token& token, const std::string& bucket,
                               const std::string& object, const std::string& callback,
                               const std::string& callbackVar,
                               const std::string& filePath, uint64_t size, OpCb cb) {
    std::string url, error;
    std::map<std::string, std::string> headers;
    if(!BuildOssPut(token, bucket, object, callback, callbackVar, url, headers, error)) {
        cb(false, error);
        return;
    }
    m_http->RequestFile("PUT", url, filePath, size, headers,
        [cb](bool ok, int status, const std::string& resp, const std::string& err) {
        if(!ok) {
            cb(false, err.empty() ? ("OSS PUT HTTP " + std::to_string(status)) : err);
            return;
        }
        if(JsonBool(resp, "state", true)) {
            cb(true, "");
            return;
        }
        cb(false, MessageOf(resp));
    });
}

void CPan115Driver::Mkdir(const std::string& path, OpCb cb) {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty() || norm == "/") {
        cb(false, "路径非法");
        return;
    }
    const std::string name = BaseOf(norm);
    Resolve(DirOf(norm), [this, cb, name](bool ok, const Item& parent,
                                          const std::string& err) {
        if(!ok) {
            cb(false, err);
            return;
        }
        Api("POST", "/open/folder/add",
            {{"pid", parent.fid}, {"file_name", name}}, "", true,
            [this, cb](bool good, int status, const std::string&,
                       const std::string& e) {
            if(good)
                ClearCache();
            cb(good, good ? "" : (e.empty() ? ("mkdir HTTP " + std::to_string(status)) : e));
        });
    });
}

void CPan115Driver::Remove(const std::string& path, OpCb cb) {
    Resolve(path, [this, cb](bool ok, const Item& item, const std::string& err) {
        if(!ok) {
            cb(false, err);
            return;
        }
        Api("POST", "/open/ufile/delete",
            {{"file_ids", item.fid}, {"parent_id", item.pid}}, "", true,
            [this, cb](bool good, int status, const std::string&,
                       const std::string& e) {
            if(good)
                ClearCache();
            cb(good, good ? "" : (e.empty() ? ("delete HTTP " + std::to_string(status)) : e));
        });
    });
}

void CPan115Driver::Rename(const std::string& from, const std::string& to, OpCb cb) {
    const std::string src = NormalizeDriverPath(from);
    const std::string dst = NormalizeDriverPath(to);
    if(src.empty() || dst.empty()) {
        cb(false, "路径非法");
        return;
    }
    Resolve(src, [this, cb, src, dst](bool ok, const Item& item, const std::string& err) {
        if(!ok) {
            cb(false, err);
            return;
        }
        auto rename = [this, cb, item, dst]() {
            Api("POST", "/open/ufile/update",
                {{"file_id", item.fid}, {"file_name", BaseOf(dst)}}, "", true,
                [this, cb](bool good, int status, const std::string&,
                           const std::string& e) {
                if(good)
                    ClearCache();
                cb(good, good ? "" : (e.empty() ? ("rename HTTP "
                                                   + std::to_string(status)) : e));
            });
        };
        if(DirOf(src) == DirOf(dst)) {
            rename();
            return;
        }
        Resolve(DirOf(dst), [this, cb, item, dst, rename](bool ok2, const Item& parent,
                                                          const std::string& err2) {
            if(!ok2) {
                cb(false, err2);
                return;
            }
            Api("POST", "/open/ufile/move",
                {{"file_ids", item.fid}, {"to_cid", parent.fid}}, "", true,
                [this, cb, rename](bool good, int status, const std::string&,
                                   const std::string& e) {
                if(!good) {
                    cb(false, e.empty() ? ("move HTTP " + std::to_string(status)) : e);
                    return;
                }
                ClearCache();
                rename();
            });
        });
    });
}

} // namespace linas

#include "pan123_driver.h"

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <vector>

#include "base64.h"
#include "cJSON.h"
#include "cloud_http.h"
#include "crc.h"
#include "md5.h"
#include "mount_sha256.h"
#include "i_http.h"
#include "log.h"
#include "uvnetplus.h"

namespace linas {

namespace {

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

std::string QueryJoin(const std::map<std::string, std::string>& params,
                      const std::string& extra) {
    std::string out;
    for(const auto& kv : params) {
        out += out.empty() ? "?" : "&";
        out += kv.first + "=" + kv.second;
    }
    if(!extra.empty()) {
        out += out.empty() ? "?" : "&";
        out += extra;
    }
    return out;
}

} // namespace

std::string CPan123Driver::JsonEscape(const std::string& text) {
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

std::shared_ptr<CPan123Driver> CPan123Driver::Create(const std::string& config,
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
    auto driver = std::shared_ptr<CPan123Driver>(new CPan123Driver());
    driver->m_apiBase = DriverConfigValue(cfg, "apiBase", "https://yun.123pan.com/b/api");
    driver->m_loginBase = DriverConfigValue(cfg, "loginBase",
                                            "https://login.123pan.com/api");
    while(!driver->m_apiBase.empty() && driver->m_apiBase.back() == '/')
        driver->m_apiBase.pop_back();
    while(!driver->m_loginBase.empty() && driver->m_loginBase.back() == '/')
        driver->m_loginBase.pop_back();
    driver->m_username = DriverConfigValue(cfg, "username");
    driver->m_password = DriverConfigValue(cfg, "password");
    driver->m_token = DriverConfigValue(cfg, "token");
    driver->m_platform = DriverConfigValue(cfg, "platform", "web");
    driver->m_rootId = DriverConfigValue(cfg, "rootParentId", "0");
    if(driver->m_token.empty()
       && (driver->m_username.empty() || driver->m_password.empty())) {
        error = "123pan 需要 username/password，或直接提供 token";
        return nullptr;
    }
    std::srand(static_cast<unsigned>(std::time(nullptr) ^ 0x5f3759df));
    driver->m_http = std::make_shared<CCloudHttp>(net->CreateHttpClient());
    return driver;
}

std::string CPan123Driver::SignKey(const std::string& path) const {
    static const char kTable[] = "adefghlmyijnopkqrstubcvwsz";
    std::time_t now = std::time(nullptr);
    const std::string timestamp = std::to_string(static_cast<long long>(now));
    std::tm cst{};
    const std::time_t shifted = now + 8 * 3600;
    gmtime_r(&shifted, &cst);
    char dateBuf[16];
    std::strftime(dateBuf, sizeof(dateBuf), "%Y%m%d%H%M", &cst);
    std::string mapped;
    for(const char* p = dateBuf; *p; ++p)
        mapped.push_back(kTable[*p - '0']);
    const std::string timeSign = std::to_string(
        crypto::CRC::CRC32_ADCCP(reinterpret_cast<uint8_t*>(&mapped[0]),
                                 static_cast<uint32_t>(mapped.size())));
    const std::string random = std::to_string(1000000 + std::rand() % 9000000);
    const std::string data = timestamp + "|" + random + "|" + path + "|"
                             + m_platform + "|3|" + timeSign;
    const std::string sig = std::to_string(
        crypto::CRC::CRC32_ADCCP(reinterpret_cast<uint8_t*>(
                                     const_cast<char*>(data.data())),
                                 static_cast<uint32_t>(data.size())));
    return timeSign + "=" + timestamp + "-" + random + "-" + sig;
}

void CPan123Driver::EnsureAuth(std::function<void(bool, const std::string&)> done) {
    if(!m_token.empty()) {
        done(true, "");
        return;
    }
    if(m_username.empty() || m_password.empty()) {
        done(false, "缺少账号或令牌");
        return;
    }
    std::string body;
    if(m_username.find('@') != std::string::npos) {
        body = "{\"mail\":\"" + JsonEscape(m_username) + "\",\"password\":\""
               + JsonEscape(m_password) + "\",\"type\":2}";
    } else {
        body = "{\"passport\":\"" + JsonEscape(m_username) + "\",\"password\":\""
               + JsonEscape(m_password) + "\",\"remember\":true}";
    }
    m_http->Request("POST", m_loginBase + "/user/sign_in", body,
                    {{"Content-Type", "application/json"},
                     {"origin", "https://yun.123pan.com"},
                     {"referer", "https://yun.123pan.com/"},
                     {"platform", m_platform},
                     {"app-version", "3"},
                     {"user-agent", "Mozilla/5.0 openlist-client"}},
                    [this, done](bool ok, int status, const std::string& resp,
                                 const std::string& err) {
        if(!ok) {
            done(false, err.empty() ? ("login HTTP " + std::to_string(status)) : err);
            return;
        }
        cJSON* root = cJSON_Parse(resp.c_str());
        cJSON* data = root ? cJSON_GetObjectItemCaseSensitive(root, "data") : nullptr;
        cJSON* token = data ? cJSON_GetObjectItemCaseSensitive(data, "token") : nullptr;
        if(!cJSON_IsString(token)) {
            const std::string message = JsonStr(resp, "message", "登录失败");
            if(root)
                cJSON_Delete(root);
            done(false, message);
            return;
        }
        m_token = token->valuestring;
        cJSON_Delete(root);
        done(true, "");
    });
}

void CPan123Driver::Api(const std::string& method, const std::string& path,
                        const std::map<std::string, std::string>& query,
                        const std::string& body, Cb cb) {
    auto self = shared_from_this();
    auto run = [self, method, path, query, body, cb]() {
        const std::string fullPath = self->m_apiBase + path;
        const size_t schemePos = fullPath.find("://");
        const size_t slashPos = schemePos == std::string::npos
                                    ? std::string::npos
                                    : fullPath.find('/', schemePos + 3);
        const std::string sign = self->SignKey(
            slashPos == std::string::npos ? "/" : fullPath.substr(slashPos));
        const std::string url = fullPath + QueryJoin(query, sign);
        std::map<std::string, std::string> headers = {
            {"Authorization", "Bearer " + self->m_token},
            {"platform", self->m_platform},
            {"app-version", "3"},
            {"origin", "https://yun.123pan.com"},
            {"referer", "https://yun.123pan.com/"},
            {"user-agent", "Mozilla/5.0 openlist-client"}};
        if(!body.empty())
            headers["Content-Type"] = "application/json";
        self->m_http->Request(method, url, body, headers, cb);
    };
    EnsureAuth([run, cb](bool ok, const std::string& err) mutable {
        if(!ok) {
            cb(false, 0, "", err);
            return;
        }
        run();
    });
}

CPan123Driver::Item CPan123Driver::ParseItem(const std::string& json) {
    Item item;
    item.fileId = JsonStr(json, "fileId");
    if(item.fileId.empty())
        item.fileId = JsonStr(json, "file_id");
    item.name = JsonStr(json, "fileName");
    if(item.name.empty())
        item.name = JsonStr(json, "file_name");
    item.type = static_cast<int>(JsonInt(json, "type", 0));
    item.isDir = item.type == 1;
    item.size = static_cast<uint64_t>(JsonInt(json, "size", 0));
    item.mtime = JsonInt(json, "updateAt", 0);
    if(item.mtime > 100000000000LL)
        item.mtime /= 1000;
    item.etag = JsonStr(json, "etag");
    item.s3KeyFlag = JsonStr(json, "s3KeyFlag");
    if(item.s3KeyFlag.empty())
        item.s3KeyFlag = JsonStr(json, "s3keyFlag");
    return item;
}

void CPan123Driver::ListChildren(const std::string& parentId,
                                 std::function<void(bool, const std::vector<Item>&,
                                                    const std::string&)> cb) {
    auto all = std::make_shared<std::vector<Item>>();
    auto self = shared_from_this();
    auto page = std::make_shared<int>(1);
    auto step = std::make_shared<std::function<void()>>();
    *step = [self, all, page, parentId, cb, step]() {
        std::map<std::string, std::string> q = {
            {"driveId", "0"}, {"limit", "100"}, {"next", "0"},
            {"orderBy", "file_id"}, {"orderDirection", "desc"},
            {"parentFileId", parentId}, {"trashed", "false"},
            {"SearchData", ""}, {"Page", std::to_string(*page)},
            {"OnlyLookAbnormalFile", "0"}, {"event", "homeListFile"},
            {"operateType", "4"}, {"inDirectSpace", "false"}};
        self->Api("GET", "/file/list/new", q, "",
            [self, all, page, cb, step](bool ok, int status, const std::string& resp,
                                        const std::string& err) {
            if(!ok) {
                cb(false, {}, err.empty() ? ("list HTTP " + std::to_string(status)) : err);
                return;
            }
            cJSON* root = cJSON_Parse(resp.c_str());
            cJSON* data = root ? cJSON_GetObjectItemCaseSensitive(root, "data") : nullptr;
            cJSON* list = data ? cJSON_GetObjectItemCaseSensitive(data, "InfoList")
                               : nullptr;
            int count = 0;
            if(cJSON_IsArray(list)) {
                count = cJSON_GetArraySize(list);
                cJSON* item = nullptr;
                cJSON_ArrayForEach(item, list) {
                    char* text = cJSON_PrintUnformatted(item);
                    if(text != nullptr) {
                        all->push_back(CPan123Driver::ParseItem(text));
                        cJSON_free(text);
                    }
                }
            }
            std::string next = data ? JsonStr(
                [data]() {
                    char* t = cJSON_PrintUnformatted(data);
                    std::string s = t ? t : "{}";
                    if(t) cJSON_free(t);
                    return s;
                }(), "Next", "-1") : "-1";
            if(root)
                cJSON_Delete(root);
            if(count >= 100 && next != "-1") {
                (*page)++;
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

void CPan123Driver::Resolve(const std::string& path, ItemCb cb) {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty()) {
        cb(false, {}, "路径非法");
        return;
    }
    if(norm == "/") {
        Item root;
        root.fileId = m_rootId;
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
                *parent = item.fileId;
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

void CPan123Driver::List(const std::string& path, ListCb cb) {
    Resolve(path, [this, cb, path](bool ok, const Item& item, const std::string& err) {
        if(!ok) {
            cb(false, {}, err);
            return;
        }
        if(!item.isDir) {
            cb(false, {}, "不是目录");
            return;
        }
        ListChildren(item.fileId, [this, cb, path](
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

void CPan123Driver::Stat(const std::string& path, StatCb cb) {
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

void CPan123Driver::ReadRange(const std::string& path, uint64_t offset,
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
        const std::string body = "{\"driveId\":0,\"etag\":\"" + JsonEscape(item.etag)
            + "\",\"fileId\":\"" + JsonEscape(item.fileId) + "\",\"fileName\":\""
            + JsonEscape(item.name) + "\",\"s3keyFlag\":\"" + JsonEscape(item.s3KeyFlag)
            + "\",\"size\":" + std::to_string(item.size) + ",\"type\":"
            + std::to_string(item.type) + "}";
        Api("POST", "/file/download_info", {}, body,
            [this, cb, offset, length](bool good, int status, const std::string& resp,
                                       const std::string& e) {
            if(!good) {
                cb(false, {}, e.empty() ? ("download_info HTTP "
                                           + std::to_string(status)) : e);
                return;
            }
            cJSON* root = cJSON_Parse(resp.c_str());
            cJSON* data = root ? cJSON_GetObjectItemCaseSensitive(root, "data") : nullptr;
            std::string url;
            if(cJSON_IsObject(data)) {
                char* t = cJSON_PrintUnformatted(data);
                if(t) {
                    url = JsonStr(t, "DownloadUrl");
                    if(url.empty())
                        url = JsonStr(t, "downloadUrl");
                    cJSON_free(t);
                }
            }
            if(root)
                cJSON_Delete(root);
            if(url.empty()) {
                cb(false, {}, "没有下载地址");
                return;
            }
            // params=<base64 真实地址> 的解码
            const size_t p = url.find("params=");
            if(p != std::string::npos) {
                std::string encoded = url.substr(p + 7);
                const size_t amp = encoded.find('&');
                if(amp != std::string::npos)
                    encoded = encoded.substr(0, amp);
                size_t outLen = 0;
                const std::string decoded = crypto::Base64::Decode(
                    encoded.c_str(), encoded.size(), outLen);
                if(outLen > 0)
                    url = decoded;
            }
            const std::string range = "bytes=" + std::to_string(offset) + "-"
                                      + std::to_string(offset + length - 1);
            this->m_http->Request("GET", url, "",
                {{"Range", range}, {"Referer", "https://yun.123pan.com/"},
                 {"user-agent", "Mozilla/5.0 openlist-client"}},
                [cb, offset](bool dlOk, int dlStatus, const std::string& dataBody,
                             const std::string& de) {
                if(!dlOk) {
                    cb(false, {}, de.empty() ? ("download HTTP "
                                                + std::to_string(dlStatus)) : de);
                    return;
                }
                // 有的响应是 JSON：{"data":{"redirect_url":"..."}}；这里首期直接返回内容
                std::string out = dataBody;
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

bool CPan123Driver::PrepareS3Put(const std::string& endpoint,
                                 const std::string& bucket, const std::string& key,
                                 const std::string& accessKey,
                                 const std::string& secretKey,
                                 const std::string& sessionToken,
                                 const std::string& payloadHash, std::string& url,
                                 std::map<std::string, std::string>& headers,
                                 std::string& error) {
    error.clear();
    url.clear();
    headers.clear();
    const size_t scheme = endpoint.find("://");
    if(scheme == std::string::npos) {
        error = "S3 endpoint 非法";
        return false;
    }
    const std::string protocol = endpoint.substr(0, scheme);
    const std::string rest = endpoint.substr(scheme + 3);
    const size_t slash = rest.find('/');
    const std::string host = slash == std::string::npos ? rest : rest.substr(0, slash);
    std::string basePath = slash == std::string::npos ? std::string() : rest.substr(slash);
    while(!basePath.empty() && basePath.back() == '/')
        basePath.pop_back();
    auto encodeSeg = [](const std::string& text) {
        static const char* kHex = "0123456789ABCDEF";
        std::string out;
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
    };
    std::string encodedKey;
    for(char c : key)
        encodedKey += (c == '/' ? std::string("/") : encodeSeg(std::string(1, c)));
    const std::string canonicalUri = basePath + "/" + bucket + "/" + encodedKey;
    url = protocol + "://" + host + canonicalUri;
    std::time_t now = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&now, &tm);
    char amzBuf[32], dateBuf[16];
    std::strftime(amzBuf, sizeof(amzBuf), "%Y%m%dT%H%M%SZ", &tm);
    std::strftime(dateBuf, sizeof(dateBuf), "%Y%m%d", &tm);
    const std::string amzDate = amzBuf;
    const std::string dateStamp = dateBuf;
    std::string canonicalHeaders = "host:" + host + "\n"
        + "x-amz-content-sha256:" + payloadHash + "\n"
        + "x-amz-date:" + amzDate + "\n";
    std::string signedHeaders = "host;x-amz-content-sha256;x-amz-date";
    if(!sessionToken.empty()) {
        canonicalHeaders += "x-amz-security-token:" + sessionToken + "\n";
        signedHeaders += ";x-amz-security-token";
    }
    const std::string canonicalRequest = "PUT\n" + canonicalUri + "\n\n"
        + canonicalHeaders + "\n" + signedHeaders + "\n" + payloadHash;
    const std::string scope = dateStamp + "/123pan/s3/aws4_request";
    const std::string stringToSign = "AWS4-HMAC-SHA256\n" + amzDate + "\n" + scope
        + "\n" + Sha256Hex(canonicalRequest);
    const std::string kDate = HmacSha256Raw("AWS4" + secretKey, dateStamp);
    const std::string kRegion = HmacSha256Raw(kDate, "123pan");
    const std::string kService = HmacSha256Raw(kRegion, "s3");
    const std::string kSigning = HmacSha256Raw(kService, "aws4_request");
    const std::string signature = HmacSha256Hex(kSigning, stringToSign);
    headers = {
        {"Authorization", "AWS4-HMAC-SHA256 Credential=" + accessKey + "/" + scope
                          + ", SignedHeaders=" + signedHeaders
                          + ", Signature=" + signature},
        {"x-amz-content-sha256", payloadHash},
        {"x-amz-date", amzDate},
        {"Content-Type", "application/octet-stream"}};
    if(!sessionToken.empty())
        headers["x-amz-security-token"] = sessionToken;
    return true;
}

void CPan123Driver::S3Put(const std::string& endpoint, const std::string& bucket,
                          const std::string& key, const std::string& accessKey,
                          const std::string& secretKey, const std::string& sessionToken,
                          const std::string& data, OpCb cb) {
    std::string url, error;
    std::map<std::string, std::string> headers;
    if(!PrepareS3Put(endpoint, bucket, key, accessKey, secretKey, sessionToken,
                     Sha256Hex(data), url, headers, error)) {
        cb(false, error);
        return;
    }
    m_http->Request("PUT", url, data, headers,
        [cb](bool ok, int status, const std::string&, const std::string& err) {
        cb(ok, ok ? "" : (err.empty() ? ("S3 upload HTTP " + std::to_string(status)) : err));
    });
}

void CPan123Driver::S3PutFile(const std::string& endpoint, const std::string& bucket,
                              const std::string& key, const std::string& accessKey,
                              const std::string& secretKey,
                              const std::string& sessionToken,
                              const std::string& filePath, uint64_t size,
                              const std::string& payloadHash, OpCb cb) {
    std::string url, error;
    std::map<std::string, std::string> headers;
    if(!PrepareS3Put(endpoint, bucket, key, accessKey, secretKey, sessionToken,
                     payloadHash, url, headers, error)) {
        cb(false, error);
        return;
    }
    m_http->RequestFile("PUT", url, filePath, size, headers,
        [cb](bool ok, int status, const std::string&, const std::string& err) {
        cb(ok, ok ? "" : (err.empty() ? ("S3 upload HTTP " + std::to_string(status)) : err));
    });
}

void CPan123Driver::Write(const std::string& path, const std::string& data, OpCb cb) {
    if(data.size() > 512ull * 1024 * 1024) {
        cb(false, "文件超过 512MB");
        return;
    }
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty() || norm == "/") {
        cb(false, "路径非法");
        return;
    }
    crypto::MD5 md5;
    md5.Compute(data.data(), static_cast<int>(data.size()));
    Upload(norm, data.size(), md5.HexDigest(), "", Sha256Hex(data), data, cb);
}

void CPan123Driver::WriteFile(const std::string& path, const std::string& filePath,
                              uint64_t size, OpCb cb) {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty() || norm == "/") {
        cb(false, "路径非法");
        return;
    }
    std::string etag, payloadHash, error;
    if(!Md5FileHex(filePath, etag, error) || !Sha256FileHex(filePath, payloadHash, error)) {
        cb(false, error);
        return;
    }
    Upload(norm, size, etag, filePath, payloadHash, std::string(), cb);
}

void CPan123Driver::Upload(const std::string& norm, uint64_t size,
                           const std::string& etag, const std::string& filePath,
                           const std::string& payloadHash, const std::string& data,
                           OpCb cb) {
    const std::string name = BaseOf(norm);
    Resolve(DirOf(norm),
            [this, cb, name, size, etag, filePath, payloadHash, data](
                bool ok, const Item& parent, const std::string& err) {
        if(!ok) {
            cb(false, err);
            return;
        }
        const std::string body = "{\"driveId\":0,\"duplicate\":2,\"etag\":\""
            + etag + "\",\"fileName\":\"" + JsonEscape(name)
            + "\",\"parentFileId\":\"" + JsonEscape(parent.fileId)
            + "\",\"size\":" + std::to_string(size) + ",\"type\":0}";
        Api("POST", "/file/upload_request", {}, body,
            [this, cb, size, filePath, payloadHash, data](bool good, int status,
                                                          const std::string& resp,
                                                          const std::string& e) {
            if(!good) {
                cb(false, e.empty() ? ("upload_request HTTP " + std::to_string(status)) : e);
                return;
            }
            cJSON* root = cJSON_Parse(resp.c_str());
            cJSON* d = root ? cJSON_GetObjectItemCaseSensitive(root, "data") : nullptr;
            std::string dataJson = "{}";
            if(cJSON_IsObject(d)) {
                char* t = cJSON_PrintUnformatted(d);
                if(t) {
                    dataJson = t;
                    cJSON_free(t);
                }
            }
            if(root)
                cJSON_Delete(root);
            const bool reuse = JsonStr(dataJson, "Reuse", "false") == "true"
                               || JsonInt(dataJson, "Reuse", 0) == 1;
            const std::string fileId = JsonStr(dataJson, "FileId");
            const std::string key = JsonStr(dataJson, "Key");
            if(reuse || key.empty()) {
                ClearCache();
                cb(true, "");
                return;
            }
            const std::string endpoint = JsonStr(dataJson, "EndPoint");
            const std::string bucket = JsonStr(dataJson, "Bucket");
            const std::string accessKey = JsonStr(dataJson, "AccessKeyId");
            const std::string secretKey = JsonStr(dataJson, "SecretAccessKey");
            const std::string session = JsonStr(dataJson, "SessionToken");
            if(endpoint.empty() || bucket.empty() || accessKey.empty()
               || secretKey.empty()) {
                cb(false, "123pan 未返回可用的 S3 上传凭证");
                return;
            }
            auto afterPut = [this, cb, fileId](bool putOk, const std::string& putErr) {
                if(!putOk) {
                    cb(false, putErr);
                    return;
                }
                const std::string doneBody = "{\"fileId\":\"" + JsonEscape(fileId)
                                             + "\"}";
                this->Api("POST", "/file/upload_complete", {}, doneBody,
                    [this, cb](bool doneOk, int st, const std::string&,
                               const std::string& de) {
                    if(doneOk)
                        ClearCache();
                    cb(doneOk, doneOk ? "" : (de.empty() ? ("upload_complete HTTP "
                                                            + std::to_string(st)) : de));
                });
            };
            if(filePath.empty())
                this->S3Put(endpoint, bucket, key, accessKey, secretKey, session,
                            data, afterPut);
            else
                this->S3PutFile(endpoint, bucket, key, accessKey, secretKey, session,
                                filePath, size, payloadHash, afterPut);
        });
    });
}

void CPan123Driver::Mkdir(const std::string& path, OpCb cb) {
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
        const std::string body = "{\"driveId\":0,\"etag\":\"\",\"fileName\":\""
            + JsonEscape(name) + "\",\"parentFileId\":\"" + JsonEscape(parent.fileId)
            + "\",\"size\":0,\"type\":1}";
        Api("POST", "/file/upload_request", {}, body,
            [this, cb](bool good, int status, const std::string&, const std::string& e) {
            if(good)
                ClearCache();
            cb(good, good ? "" : (e.empty() ? ("mkdir HTTP " + std::to_string(status)) : e));
        });
    });
}

void CPan123Driver::Remove(const std::string& path, OpCb cb) {
    Resolve(path, [this, cb](bool ok, const Item& item, const std::string& err) {
        if(!ok) {
            cb(false, err);
            return;
        }
        const std::string file = "{\"fileId\":\"" + JsonEscape(item.fileId)
            + "\",\"fileName\":\"" + JsonEscape(item.name) + "\",\"type\":"
            + std::to_string(item.type) + ",\"size\":" + std::to_string(item.size)
            + ",\"etag\":\"" + JsonEscape(item.etag) + "\",\"s3KeyFlag\":\""
            + JsonEscape(item.s3KeyFlag) + "\"}";
        const std::string body = "{\"driveId\":0,\"operation\":true,"
                                 "\"fileTrashInfoList\":[" + file + "]}";
        Api("POST", "/file/trash", {}, body,
            [this, cb](bool good, int status, const std::string&, const std::string& e) {
            if(good)
                ClearCache();
            cb(good, good ? "" : (e.empty() ? ("delete HTTP " + std::to_string(status)) : e));
        });
    });
}

void CPan123Driver::Rename(const std::string& from, const std::string& to, OpCb cb) {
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
            const std::string body = "{\"driveId\":0,\"fileId\":\""
                + JsonEscape(item.fileId) + "\",\"fileName\":\""
                + JsonEscape(BaseOf(dst)) + "\"}";
            Api("POST", "/file/rename", {}, body,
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
            const std::string body = "{\"fileIdList\":[{\"FileId\":\""
                + JsonEscape(item.fileId) + "\"}],\"parentFileId\":\""
                + JsonEscape(parent.fileId) + "\"}";
            Api("POST", "/file/mod_pid", {}, body,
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

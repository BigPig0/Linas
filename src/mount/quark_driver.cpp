#include "quark_driver.h"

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
#include "md5.h"
#include "uvnetplus.h"

namespace linas {

namespace {

const char kOssUserAgent[] =
    "aliyun-sdk-js/6.6.1 Chrome 98.0.4758.80 on Windows 10 64-bit";

std::string HttpDateNow() {
    char buf[64];
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&now, &tm);
    std::strftime(buf, sizeof(buf), "%a, %d %b %Y %H:%M:%S GMT", &tm);
    return buf;
}

std::string GuessMime(const std::string& name) {
    const size_t dot = name.rfind('.');
    std::string ext = dot == std::string::npos ? std::string() : name.substr(dot + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if(ext == "jpg" || ext == "jpeg") return "image/jpeg";
    if(ext == "png") return "image/png";
    if(ext == "gif") return "image/gif";
    if(ext == "webp") return "image/webp";
    if(ext == "mp4" || ext == "m4v") return "video/mp4";
    if(ext == "mkv") return "video/x-matroska";
    if(ext == "mp3") return "audio/mpeg";
    if(ext == "flac") return "audio/flac";
    if(ext == "txt" || ext == "log") return "text/plain";
    if(ext == "json") return "application/json";
    if(ext == "pdf") return "application/pdf";
    if(ext == "zip") return "application/zip";
    return "application/octet-stream";
}

std::string XmlEscape(const std::string& text) {
    std::string out;
    out.reserve(text.size() + 8);
    for(char c : text) {
        switch(c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        default: out.push_back(c);
        }
    }
    return out;
}

std::string Md5Base64(const std::string& data) {
    crypto::MD5 md5;
    md5.Compute(data.data(), static_cast<int>(data.size()));
    const std::string hex = md5.HexDigest();
    if(hex.size() != 32)
        return std::string();
    uint8_t raw[16];
    for(int i = 0; i < 16; ++i)
        raw[i] = static_cast<uint8_t>(std::stoi(hex.substr(i * 2, 2), nullptr, 16));
    return crypto::Base64::Encode(raw, sizeof(raw));
}

/** upload_url(如 https://oss-cn-x.aliyuncs.com) + bucket + objKey → 虚拟主机风格 URL；
 *  endpoint 是 IP/端口（测试桩）时退化为 path-style，避免 bucket.IP 无法解析。 */
std::string OssUrl(const std::string& uploadUrl, const std::string& bucket,
                   const std::string& objKey) {
    const size_t scheme = uploadUrl.find("://");
    std::string protocol = scheme == std::string::npos ? std::string("https")
                                                       : uploadUrl.substr(0, scheme);
    std::string rest = scheme == std::string::npos ? uploadUrl
                                                   : uploadUrl.substr(scheme + 3);
    while(!rest.empty() && rest.front() == '/')
        rest.erase(rest.begin());
    while(!rest.empty() && rest.back() == '/')
        rest.pop_back();
    const std::string hostPart = rest.substr(0, rest.find('/'));
    const bool ipLike = !hostPart.empty()
        && (hostPart.find(':') != std::string::npos || std::isdigit(hostPart[0]));
    if(ipLike)
        return protocol + "://" + rest + "/" + bucket + "/" + objKey;
    return protocol + "://" + bucket + "." + rest + "/" + objKey;
}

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

/** 夸克响应里 data 可能是对象也可能是数组；取出 data 的 JSON 文本。 */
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

std::string QueryJoin(const std::map<std::string, std::string>& params) {
    std::string out;
    for(const auto& kv : params) {
        out += out.empty() ? "?" : "&";
        out += kv.first + "=" + kv.second;
    }
    return out;
}

} // namespace

std::string CQuarkDriver::JsonEscape(const std::string& text) {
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
                                          "https://drive-pc.quark.cn/1/clouddrive");
    while(!driver->m_apiBase.empty() && driver->m_apiBase.back() == '/')
        driver->m_apiBase.pop_back();
    driver->m_cookie = DriverConfigValue(cfg, "cookie");
    driver->m_rootId = DriverConfigValue(cfg, "rootParentId", "0");
    if(driver->m_cookie.empty()) {
        error = "夸克网盘需要 cookie（浏览器登录后的完整 Cookie）";
        return nullptr;
    }
    driver->m_http = std::make_shared<CCloudHttp>(net->CreateHttpClient());
    return driver;
}

void CQuarkDriver::Api(const std::string& method, const std::string& path,
                       const std::map<std::string, std::string>& query,
                       const std::string& body, Cb cb) {
    std::map<std::string, std::string> q = {
        {"pr", "ucpro"}, {"fr", "pc"}, {"uc_param_str", ""}};
    for(const auto& kv : query)
        q[kv.first] = kv.second;
    const std::string url = m_apiBase + path + QueryJoin(q);
    std::map<std::string, std::string> headers = {
        {"Cookie", m_cookie},
        {"Referer", "https://pan.quark.cn/"},
        {"Origin", "https://pan.quark.cn"},
        {"User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                       "AppleWebKit/537.36 (KHTML, like Gecko) "
                       "Chrome/122.0.0.0 Safari/537.36"}};
    if(!body.empty())
        headers["Content-Type"] = "application/json";
    m_http->Request(method, url, body, headers, cb);
}

CQuarkDriver::Item CQuarkDriver::ParseItem(const std::string& json) {
    Item item;
    item.fid = JsonStr(json, "fid");
    item.name = JsonStr(json, "file_name");
    item.isDir = JsonBool(json, "dir", false);
    item.size = static_cast<uint64_t>(JsonInt(json, "size", 0));
    item.mtime = JsonInt(json, "updated_at", 0);
    if(item.mtime > 100000000000LL)
        item.mtime /= 1000;
    return item;
}

void CQuarkDriver::ListChildren(const std::string& parentId,
                                std::function<void(bool, const std::vector<Item>&,
                                                   const std::string&)> cb) {
    auto all = std::make_shared<std::vector<Item>>();
    auto self = shared_from_this();
    auto page = std::make_shared<int>(1);
    auto total = std::make_shared<int>(-1);
    auto step = std::make_shared<std::function<void()>>();
    *step = [self, all, page, total, parentId, cb, step]() {
        std::map<std::string, std::string> q = {
            {"pdir_fid", parentId},
            {"_page", std::to_string(*page)},
            {"_size", "100"},
            {"_fetch_total", "1"},
            {"_fetch_sub_dirs", "0"},
            {"_sort", "file_type:asc,updated_at:desc"}};
        self->Api("GET", "/file/sort", q, "",
            [self, all, page, total, cb, step](bool ok, int status,
                                               const std::string& resp,
                                               const std::string& err) {
            if(!ok) {
                cb(false, {}, err.empty() ? ("list HTTP " + std::to_string(status)) : err);
                return;
            }
            cJSON* root = cJSON_Parse(resp.c_str());
            cJSON* data = root ? cJSON_GetObjectItemCaseSensitive(root, "data") : nullptr;
            cJSON* meta = data ? cJSON_GetObjectItemCaseSensitive(data, "metadata")
                               : nullptr;
            if(cJSON_IsObject(meta)) {
                char* t = cJSON_PrintUnformatted(meta);
                if(t) {
                    *total = static_cast<int>(JsonInt(t, "_total", -1));
                    cJSON_free(t);
                }
            }
            cJSON* list = data ? cJSON_GetObjectItemCaseSensitive(data, "list") : nullptr;
            int count = 0;
            if(cJSON_IsArray(list)) {
                count = cJSON_GetArraySize(list);
                cJSON* item = nullptr;
                cJSON_ArrayForEach(item, list) {
                    char* text = cJSON_PrintUnformatted(item);
                    if(text != nullptr) {
                        all->push_back(CQuarkDriver::ParseItem(text));
                        cJSON_free(text);
                    }
                }
            }
            if(root)
                cJSON_Delete(root);
            if(count > 0
               && (*total < 0 || static_cast<int>(all->size()) < *total)
               && count >= 100) {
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

void CQuarkDriver::List(const std::string& path, ListCb cb) {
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

void CQuarkDriver::Stat(const std::string& path, StatCb cb) {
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

void CQuarkDriver::ReadRange(const std::string& path, uint64_t offset,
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
        const std::string body = "{\"fids\":[\"" + JsonEscape(item.fid) + "\"]}";
        Api("POST", "/file/download", {}, body,
            [this, cb, offset, length](bool good, int status, const std::string& resp,
                                       const std::string& e) {
            if(!good) {
                cb(false, {}, e.empty() ? ("download HTTP " + std::to_string(status)) : e);
                return;
            }
            const std::string dataJson = DataText(resp);
            cJSON* root = cJSON_Parse(dataJson.c_str());
            std::string url;
            if(cJSON_IsArray(root)) {
                cJSON* first = cJSON_GetArrayItem(root, 0);
                if(cJSON_IsObject(first)) {
                    char* t = cJSON_PrintUnformatted(first);
                    if(t) {
                        url = JsonStr(t, "download_url");
                        cJSON_free(t);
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
                {{"Range", range}, {"Referer", "https://pan.quark.cn/"},
                 {"User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                                "AppleWebKit/537.36 (KHTML, like Gecko) "
                                "Chrome/122.0.0.0 Safari/537.36"}},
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

void CQuarkDriver::Write(const std::string& path, const std::string& data, OpCb cb) {
    if(data.size() > 512ull * 1024 * 1024) {
        cb(false, "文件超过 512MB");
        return;
    }
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty() || norm == "/") {
        cb(false, "路径非法");
        return;
    }
    Upload(norm, data.size(), "", data, cb);
}

void CQuarkDriver::WriteFile(const std::string& path, const std::string& filePath,
                             uint64_t size, OpCb cb) {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty() || norm == "/") {
        cb(false, "路径非法");
        return;
    }
    Upload(norm, size, filePath, std::string(), cb);
}

void CQuarkDriver::Upload(const std::string& norm, uint64_t size,
                          const std::string& filePath, const std::string& data,
                          OpCb cb) {
    const std::string name = BaseOf(norm);
    Resolve(DirOf(norm),
            [this, cb, name, size, filePath, data](bool ok, const Item& parent,
                                                   const std::string& err) {
        if(!ok) {
            cb(false, err);
            return;
        }
        const int64_t now = static_cast<int64_t>(std::time(nullptr)) * 1000;
        const std::string body =
            "{\"ccp_hash_update\":true,\"dir_name\":\"\",\"file_name\":\""
            + JsonEscape(name) + "\",\"format_type\":\"" + GuessMime(name)
            + "\",\"l_created_at\":" + std::to_string(now)
            + ",\"l_updated_at\":" + std::to_string(now)
            + ",\"pdir_fid\":\"" + JsonEscape(parent.fid)
            + "\",\"size\":" + std::to_string(size) + "}";
        Api("POST", "/file/upload/pre", {}, body,
            [this, cb, name, size, filePath, data](bool good, int status,
                                                   const std::string& resp,
                                                   const std::string& e) {
            if(!good) {
                cb(false, e.empty() ? ("upload/pre HTTP " + std::to_string(status)) : e);
                return;
            }
            auto st = std::make_shared<UpState>();
            st->data = data;
            st->filePath = filePath;
            st->fileSize = size;
            st->contentType = GuessMime(name);
            const std::string dataJson = DataText(resp);
            st->taskId = JsonStr(dataJson, "task_id");
            st->uploadId = JsonStr(dataJson, "upload_id");
            st->objKey = JsonStr(dataJson, "obj_key");
            st->uploadUrl = JsonStr(dataJson, "upload_url");
            st->bucket = JsonStr(dataJson, "bucket");
            st->authInfo = JsonStr(dataJson, "auth_info");
            // metadata.part_size 与 data.callback 需要单独取
            cJSON* root = cJSON_Parse(resp.c_str());
            cJSON* meta = root
                ? cJSON_GetObjectItemCaseSensitive(root, "metadata") : nullptr;
            if(cJSON_IsObject(meta)) {
                char* t = cJSON_PrintUnformatted(meta);
                if(t) {
                    const long long part = JsonInt(t, "part_size", 0);
                    if(part > 0)
                        st->partSize = static_cast<size_t>(part);
                    cJSON_free(t);
                }
            }
            cJSON* preData = root
                ? cJSON_GetObjectItemCaseSensitive(root, "data") : nullptr;
            cJSON* callback = preData
                ? cJSON_GetObjectItemCaseSensitive(preData, "callback") : nullptr;
            if(cJSON_IsObject(callback)) {
                char* t = cJSON_PrintUnformatted(callback);
                if(t) {
                    st->callbackUrl = JsonStr(t, "callbackUrl");
                    st->callbackBody = JsonStr(t, "callbackBody");
                    cJSON_free(t);
                }
            }
            const bool finish = JsonBool(dataJson, "finish", false);
            if(root)
                cJSON_Delete(root);
            if(finish) {
                ClearCache();
                cb(true, "");
                return;
            }
            if(st->objKey.empty() || st->taskId.empty()) {
                cb(false, "upload/pre 缺少 obj_key 或 task_id");
                return;
            }
            if(st->partSize < 1024u * 1024u)
                st->partSize = 5u * 1024u * 1024u;
            const uint64_t total = st->filePath.empty() ? st->data.size() : st->fileSize;
            if(total == 0) {
                FinishUpload(st, cb);
                return;
            }
            if(st->bucket.empty() || st->uploadUrl.empty()) {
                cb(false, "upload/pre 缺少 bucket 或 upload_url");
                return;
            }
            UploadStep(st, cb);
        });
    });
}

void CQuarkDriver::UploadStep(std::shared_ptr<UpState> st, OpCb cb) {
    const uint64_t total = st->filePath.empty() ? st->data.size() : st->fileSize;
    if(st->offset >= total) {
        CommitUpload(st, cb);
        return;
    }
    const size_t take = static_cast<size_t>(
        std::min<uint64_t>(st->partSize, total - st->offset));
    const uint64_t partOffset = st->offset;
    const std::string part = st->filePath.empty()
        ? st->data.substr(static_cast<size_t>(st->offset), take) : std::string();
    const std::string timeStr = HttpDateNow();
    const int partNumber = st->partNumber;
    const std::string authMeta =
        "PUT\n\n" + st->contentType + "\n" + timeStr + "\n"
        + "x-oss-date:" + timeStr + "\n"
        + "x-oss-user-agent:" + std::string(kOssUserAgent) + "\n"
        + "/" + st->bucket + "/" + st->objKey
        + "?partNumber=" + std::to_string(partNumber)
        + "&uploadId=" + st->uploadId;
    const std::string body = "{\"auth_info\":\"" + JsonEscape(st->authInfo)
        + "\",\"auth_meta\":\"" + JsonEscape(authMeta)
        + "\",\"task_id\":\"" + JsonEscape(st->taskId) + "\"}";
    Api("POST", "/file/upload/auth", {}, body,
        [this, st, cb, part, take, partOffset, partNumber, timeStr](
                bool ok, int status, const std::string& resp, const std::string& err) {
        if(!ok) {
            cb(false, err.empty() ? ("upload/auth HTTP " + std::to_string(status)) : err);
            return;
        }
        const std::string authKey = JsonStr(DataText(resp), "auth_key");
        if(authKey.empty()) {
            cb(false, "上传授权缺少 auth_key");
            return;
        }
        auto etag = std::make_shared<std::string>();
        const std::string url = OssUrl(st->uploadUrl, st->bucket, st->objKey)
            + "?partNumber=" + std::to_string(partNumber)
            + "&uploadId=" + st->uploadId;
        std::map<std::string, std::string> headers = {
            {"Authorization", authKey},
            {"Content-Type", st->contentType},
            {"Referer", "https://pan.quark.cn/"},
            {"x-oss-date", timeStr},
            {"x-oss-user-agent", kOssUserAgent}};
        auto afterPart = [this, st, cb, take, etag](bool good, int stStatus,
                                                    const std::string&,
                                                    const std::string& e) {
            if(!good) {
                cb(false, e.empty() ? ("part HTTP " + std::to_string(stStatus)) : e);
                return;
            }
            st->parts.emplace_back(st->partNumber, *etag);
            st->offset += take;
            st->partNumber++;
            UploadStep(st, cb);
        };
        auto headerCb = [etag](const std::string& name, const std::string& value) {
            if(strcasecmp(name.c_str(), "etag") == 0)
                *etag = value;
        };
        if(st->filePath.empty())
            this->m_http->Request("PUT", url, part, headers, afterPart, headerCb);
        else
            this->m_http->RequestFile("PUT", url, st->filePath, st->fileSize, headers,
                                      afterPart, headerCb, partOffset, take);
    });
}

void CQuarkDriver::CommitUpload(std::shared_ptr<UpState> st, OpCb cb) {
    std::string xml = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                      "<CompleteMultipartUpload>\n";
    for(const auto& part : st->parts) {
        xml += "<Part>\n<PartNumber>" + std::to_string(part.first)
            + "</PartNumber>\n<ETag>" + part.second
            + "</ETag>\n</Part>\n";
    }
    xml += "</CompleteMultipartUpload>";
    const std::string contentMd5 = Md5Base64(xml);
    const std::string callbackJson = "{\"callbackUrl\":\""
        + JsonEscape(st->callbackUrl) + "\",\"callbackBody\":\""
        + JsonEscape(st->callbackBody) + "\"}";
    const std::string callbackB64 = crypto::Base64::Encode(callbackJson);
    const std::string timeStr = HttpDateNow();
    const std::string authMeta =
        "POST\n" + contentMd5 + "\napplication/xml\n" + timeStr + "\n"
        + "x-oss-callback:" + callbackB64 + "\n"
        + "x-oss-date:" + timeStr + "\n"
        + "x-oss-user-agent:" + std::string(kOssUserAgent) + "\n"
        + "/" + st->bucket + "/" + st->objKey
        + "?uploadId=" + st->uploadId;
    const std::string body = "{\"auth_info\":\"" + JsonEscape(st->authInfo)
        + "\",\"auth_meta\":\"" + JsonEscape(authMeta)
        + "\",\"task_id\":\"" + JsonEscape(st->taskId) + "\"}";
    Api("POST", "/file/upload/auth", {}, body,
        [this, st, cb, xml, contentMd5, callbackB64, timeStr](
                bool ok, int status, const std::string& resp, const std::string& err) {
        if(!ok) {
            cb(false, err.empty() ? ("commit auth HTTP " + std::to_string(status)) : err);
            return;
        }
        const std::string authKey = JsonStr(DataText(resp), "auth_key");
        if(authKey.empty()) {
            cb(false, "提交授权缺少 auth_key");
            return;
        }
        const std::string url = OssUrl(st->uploadUrl, st->bucket, st->objKey)
            + "?uploadId=" + st->uploadId;
        this->m_http->Request("POST", url, xml,
            {{"Authorization", authKey},
             {"Content-MD5", contentMd5},
             {"Content-Type", "application/xml"},
             {"Referer", "https://pan.quark.cn/"},
             {"x-oss-callback", callbackB64},
             {"x-oss-date", timeStr},
             {"x-oss-user-agent", kOssUserAgent}},
            [this, st, cb](bool good, int stStatus, const std::string&,
                           const std::string& e) {
            if(!good) {
                cb(false, e.empty() ? ("complete HTTP " + std::to_string(stStatus)) : e);
                return;
            }
            FinishUpload(st, cb);
        });
    });
}

void CQuarkDriver::FinishUpload(std::shared_ptr<UpState> st, OpCb cb) {
    const std::string body = "{\"obj_key\":\"" + JsonEscape(st->objKey)
        + "\",\"task_id\":\"" + JsonEscape(st->taskId) + "\"}";
    Api("POST", "/file/upload/finish", {}, body,
        [this, cb](bool ok, int status, const std::string&, const std::string& e) {
        if(ok)
            ClearCache();
        cb(ok, ok ? "" : (e.empty() ? ("upload/finish HTTP " + std::to_string(status)) : e));
    });
}

void CQuarkDriver::Mkdir(const std::string& path, OpCb cb) {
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
        const std::string body = "{\"pdir_fid\":\"" + JsonEscape(parent.fid)
            + "\",\"file_name\":\"" + JsonEscape(name)
            + "\",\"dir_path\":\"\",\"dir_init_lock\":false}";
        Api("POST", "/file", {}, body,
            [this, cb](bool good, int status, const std::string&, const std::string& e) {
            if(good)
                ClearCache();
            cb(good, good ? "" : (e.empty() ? ("mkdir HTTP " + std::to_string(status)) : e));
        });
    });
}

void CQuarkDriver::Remove(const std::string& path, OpCb cb) {
    Resolve(path, [this, cb](bool ok, const Item& item, const std::string& err) {
        if(!ok) {
            cb(false, err);
            return;
        }
        const std::string body = "{\"fids\":[\"" + JsonEscape(item.fid)
            + "\"],\"dir\":" + (item.isDir ? "true" : "false") + "}";
        Api("POST", "/file/delete", {}, body,
            [this, cb](bool good, int status, const std::string&, const std::string& e) {
            if(good)
                ClearCache();
            cb(good, good ? "" : (e.empty() ? ("delete HTTP " + std::to_string(status)) : e));
        });
    });
}

void CQuarkDriver::Rename(const std::string& from, const std::string& to, OpCb cb) {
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
            const std::string body = "{\"fid\":\"" + JsonEscape(item.fid)
                + "\",\"file_name\":\"" + JsonEscape(BaseOf(dst)) + "\"}";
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
            const std::string body = "{\"file_ids\":[\"" + JsonEscape(item.fid)
                + "\"],\"to_pdir_fid\":\"" + JsonEscape(parent.fid) + "\"}";
            Api("POST", "/file/move", {}, body,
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

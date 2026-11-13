#include "s3_driver.h"

#include <algorithm>
#include <cctype>
#include <ctime>
#include <vector>

#include "cJSON.h"
#include "cloud_http.h"
#include "i_http.h"
#include "log.h"
#include "mount_sha256.h"
#include "uvnetplus.h"

namespace linas {

namespace {

std::string ToLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string AmzDate() {
    std::time_t now = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&now, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y%m%dT%H%M%SZ", &tm);
    return buf;
}

std::string DateStamp(const std::string& amz) {
    return amz.substr(0, 8);
}

int64_t ParseHttpDate(const std::string& text) {
    if(text.empty())
        return 0;
    std::tm tm{};
    const char* end = strptime(text.c_str(), "%a, %d %b %Y %H:%M:%S", &tm);
    if(end == nullptr)
        return 0;
    return static_cast<int64_t>(timegm(&tm));
}

std::string QEnc(const std::string& value) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    for(unsigned char c : value) {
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

std::string SortedQuery(const std::map<std::string, std::string>& params) {
    std::string out;
    for(const auto& kv : params) {
        if(!out.empty())
            out += "&";
        out += QEnc(kv.first) + "=" + QEnc(kv.second);
    }
    return out;
}

std::string DirOf(const std::string& key) {
    const size_t slash = key.rfind('/');
    return slash == std::string::npos ? std::string() : key.substr(0, slash);
}

std::string BaseOf(const std::string& key) {
    const size_t slash = key.rfind('/');
    return slash == std::string::npos ? key : key.substr(slash + 1);
}

} // namespace

std::shared_ptr<CS3MountDriver> CS3MountDriver::Create(const std::string& config,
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
    auto driver = std::shared_ptr<CS3MountDriver>(new CS3MountDriver());
    const std::string endpoint = DriverConfigValue(cfg, "endpoint");
    const size_t scheme = endpoint.find("://");
    if(endpoint.empty() || scheme == std::string::npos) {
        error = "S3 需要 endpoint（http/https）";
        return nullptr;
    }
    driver->m_scheme = ToLower(endpoint.substr(0, scheme));
    const std::string rest = endpoint.substr(scheme + 3);
    const size_t slash = rest.find('/');
    driver->m_host = slash == std::string::npos ? rest : rest.substr(0, slash);
    driver->m_basePath = slash == std::string::npos ? std::string() : rest.substr(slash);
    while(!driver->m_basePath.empty() && driver->m_basePath.back() == '/')
        driver->m_basePath.pop_back();
    driver->m_region = DriverConfigValue(cfg, "region", "us-east-1");
    driver->m_bucket = DriverConfigValue(cfg, "bucket");
    driver->m_accessKey = DriverConfigValue(cfg, "accessKey");
    driver->m_secretKey = DriverConfigValue(cfg, "secretKey");
    if(driver->m_bucket.empty() || driver->m_accessKey.empty()
       || driver->m_secretKey.empty()) {
        error = "S3 需要 bucket/accessKey/secretKey";
        return nullptr;
    }
    std::string root = DriverConfigValue(cfg, "root");
    while(!root.empty() && root.front() == '/')
        root.erase(root.begin());
    while(!root.empty() && root.back() == '/')
        root.pop_back();
    driver->m_root = root;
    driver->m_pathStyle = DriverConfigValue(cfg, "pathStyle", "true") != "false";
    driver->m_http = std::make_shared<CCloudHttp>(net->CreateHttpClient());
    return driver;
}

std::string CS3MountDriver::EncodeValue(const std::string& value) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    for(unsigned char c : value) {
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

std::string CS3MountDriver::EncodeKey(const std::string& key) {
    std::string out;
    for(char c : key) {
        if(c == '/')
            out.push_back('/');
        else
            out += EncodeValue(std::string(1, c));
    }
    return out;
}

std::string CS3MountDriver::KeyOf(const std::string& path, bool dirMarker) const {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty())
        return std::string();
    if(norm == "/")
        return std::string();               // 根前缀为空
    std::string rel = norm.substr(1);
    std::string key = m_root;
    if(!key.empty() && !rel.empty())
        key += "/";
    key += rel;
    if(dirMarker && (key.empty() || key.back() != '/'))
        key += "/";
    return key;
}

std::string CS3MountDriver::ObjectUrl(const std::string& key) const {
    std::string path = m_basePath;
    if(m_pathStyle)
        path += "/" + m_bucket;
    if(!key.empty())
        path += "/" + EncodeKey(key);
    else if(m_pathStyle)
        path += "/";
    return m_scheme + "://" + m_host + path;
}

std::string CS3MountDriver::ListUrl(const std::string& query) const {
    std::string path = m_basePath;
    if(m_pathStyle)
        path += "/" + m_bucket;
    path += "/";
    return m_scheme + "://" + m_host + path + (query.empty() ? "" : "?" + query);
}

std::string CS3MountDriver::Sign(const std::string& method,
                                 const std::string& canonicalUri,
                                 const std::string& query, const Headers& headers,
                                 const std::string& payloadHash) {
    // 规范请求（签名头固定为 host;x-amz-content-sha256;x-amz-date）
    std::string canonicalHeaders;
    std::string signedHeaders = "host;x-amz-content-sha256;x-amz-date";
    canonicalHeaders += "host:" + m_host + "\n";
    canonicalHeaders += "x-amz-content-sha256:" + payloadHash + "\n";
    canonicalHeaders += "x-amz-date:" + headers.at("x-amz-date") + "\n";
    const std::string canonicalRequest = method + "\n" + canonicalUri + "\n" + query
        + "\n" + canonicalHeaders + "\n" + signedHeaders + "\n" + payloadHash;
    const std::string scope = DateStamp(headers.at("x-amz-date")) + "/" + m_region
                              + "/s3/aws4_request";
    const std::string stringToSign = "AWS4-HMAC-SHA256\n" + headers.at("x-amz-date")
        + "\n" + scope + "\n" + Sha256Hex(canonicalRequest);
    const std::string kDate = HmacSha256Raw("AWS4" + m_secretKey,
                                            DateStamp(headers.at("x-amz-date")));
    const std::string kRegion = HmacSha256Raw(kDate, m_region);
    const std::string kService = HmacSha256Raw(kRegion, "s3");
    const std::string kSigning = HmacSha256Raw(kService, "aws4_request");
    const std::string signature = HmacSha256Hex(kSigning, stringToSign);
    return "AWS4-HMAC-SHA256 Credential=" + m_accessKey + "/" + scope
           + ", SignedHeaders=" + signedHeaders + ", Signature=" + signature;
}

void CS3MountDriver::Request(const std::string& method, const std::string& key,
                             const std::string& query, const std::string& body,
                             const Headers& extraHeaders, Cb cb,
                             std::function<void(const std::string&,
                                                const std::string&)> headerCb) {
    const bool list = key.empty();
    const std::string canonicalUri = m_basePath + (m_pathStyle ? "/" + m_bucket : "")
        + "/" + EncodeKey(key);
    const std::string url = list ? ListUrl(query) : ObjectUrl(key);
    const std::string payloadHash = Sha256Hex(body);
    Headers headers = extraHeaders;
    headers["host"] = m_host;
    headers["x-amz-content-sha256"] = payloadHash;
    headers["x-amz-date"] = AmzDate();
    headers["Authorization"] = Sign(method, canonicalUri.empty() ? "/" : canonicalUri,
                                    query, headers, payloadHash);
    // 供 CCloudHttp 使用的头（去掉签名计算用的 host）
    headers.erase("host");
    m_http->Request(method, url, body, headers, cb,
        [headerCb](const std::string& name, const std::string& value) {
            if(headerCb)
                headerCb(name, value);
        });
}

std::string CS3MountDriver::XmlText(const std::string& xml, const std::string& tag) {
    const std::string open = "<" + tag + ">";
    const size_t b = xml.find(open);
    if(b == std::string::npos)
        return std::string();
    const size_t start = b + open.size();
    const size_t e = xml.find("</" + tag + ">", start);
    if(e == std::string::npos)
        return std::string();
    return XmlUnescape(xml.substr(start, e - start));
}

std::string CS3MountDriver::XmlUnescape(const std::string& text) {
    std::string out;
    for(size_t i = 0; i < text.size(); ++i) {
        if(text[i] == '&') {
            if(text.compare(i, 5, "&amp;") == 0) { out += '&'; i += 4; continue; }
            if(text.compare(i, 4, "&lt;") == 0) { out += '<'; i += 3; continue; }
            if(text.compare(i, 4, "&gt;") == 0) { out += '>'; i += 3; continue; }
            if(text.compare(i, 6, "&quot;") == 0) { out += '"'; i += 5; continue; }
            if(text.compare(i, 5, "&apos;") == 0) { out += '\''; i += 4; continue; }
        }
        out.push_back(text[i]);
    }
    return out;
}

void CS3MountDriver::List(const std::string& path, ListCb cb) {
    const std::string key = KeyOf(path, true);
    const std::string prefix = key;
    cJSON* unused = nullptr;
    (void)unused;
    auto all = std::make_shared<std::vector<MountEntry>>();
    auto self = shared_from_this();
    auto token = std::make_shared<std::string>();
    auto step = std::make_shared<std::function<void()>>();
    *step = [self, all, token, prefix, cb, step, path]() {
        std::map<std::string, std::string> params = {
            {"list-type", "2"}, {"delimiter", "/"}, {"prefix", prefix},
            {"max-keys", "1000"}};
        if(!token->empty())
            params["continuation-token"] = *token;
        const std::string query = SortedQuery(params);
        self->Request("GET", "", query, "", {}, [self, all, token, cb, step, prefix](
                bool ok, int status, const std::string& body, const std::string& err) {
            if(!ok) {
                cb(false, {}, err.empty() ? ("list HTTP " + std::to_string(status)) : err);
                return;
            }
            // CommonPrefixes
            size_t pos = 0;
            while(true) {
                const size_t b = body.find("<CommonPrefixes>", pos);
                if(b == std::string::npos)
                    break;
                const size_t e = body.find("</CommonPrefixes>", b);
                if(e == std::string::npos)
                    break;
                const std::string block = body.substr(b, e - b);
                std::string p = CS3MountDriver::XmlText(block, "Prefix");
                if(!p.empty() && p.back() == '/')
                    p.pop_back();
                const std::string name = BaseOf(p);
                if(!name.empty())
                    all->push_back(MountEntry{name, true, 0, 0});
                pos = e + 1;
            }
            // Contents
            pos = 0;
            while(true) {
                const size_t b = body.find("<Contents>", pos);
                if(b == std::string::npos)
                    break;
                const size_t e = body.find("</Contents>", b);
                if(e == std::string::npos)
                    break;
                const std::string block = body.substr(b, e - b);
                const std::string k = CS3MountDriver::XmlText(block, "Key");
                const std::string sizeText = CS3MountDriver::XmlText(block, "Size");
                const std::string mtimeText = CS3MountDriver::XmlText(block, "LastModified");
                pos = e + 1;
                if(k == prefix || k.empty())
                    continue;
                MountEntry entry;
                entry.name = BaseOf(k);
                entry.size = static_cast<uint64_t>(std::strtoull(sizeText.c_str(), nullptr, 10));
                entry.mtime = ParseHttpDate(mtimeText);
                if(!entry.name.empty())
                    all->push_back(entry);
            }
            const std::string next = CS3MountDriver::XmlText(body, "NextContinuationToken");
            if(!next.empty() && next != *token) {
                *token = next;
                (*step)();
                return;
            }
            std::sort(all->begin(), all->end(), [](const MountEntry& a, const MountEntry& b) {
                if(a.isDir != b.isDir)
                    return a.isDir;
                return a.name < b.name;
            });
            cb(true, *all, "");
        });
    };
    (*step)();
}

void CS3MountDriver::Stat(const std::string& path, StatCb cb) {
    const std::string norm = NormalizeDriverPath(path);
    if(norm == "/") {
        MountEntry e;
        e.name = "/";
        e.isDir = true;
        cb(true, e, "");
        return;
    }
    const std::string key = KeyOf(path);
    const std::string name = BaseOf(norm);
    auto self = shared_from_this();
    // 先用 list(prefix=key, max-keys=1) 判断文件并取大小/时间（避免 HEAD）
    Request("GET", "", SortedQuery({{"list-type", "2"}, {"prefix", key},
                                     {"max-keys", "1"}}), "", {},
        [self, cb, key, name](bool ok, int status, const std::string& body,
                              const std::string& err) {
        if(!ok) {
            cb(false, {}, err.empty() ? ("stat HTTP " + std::to_string(status)) : err);
            return;
        }
        const size_t b = body.find("<Contents>");
        const size_t e = body.find("</Contents>");
        if(b != std::string::npos && e != std::string::npos) {
            const std::string block = body.substr(b, e - b);
            if(CS3MountDriver::XmlText(block, "Key") == key) {
                MountEntry entry;
                entry.name = name;
                entry.size = static_cast<uint64_t>(std::strtoull(
                    CS3MountDriver::XmlText(block, "Size").c_str(), nullptr, 10));
                entry.mtime = ParseHttpDate(
                    CS3MountDriver::XmlText(block, "LastModified"));
                cb(true, entry, "");
                return;
            }
        }
        // 再按目录前缀判断
        self->Request("GET", "", SortedQuery({{"list-type", "2"}, {"delimiter", "/"},
                                              {"prefix", key + "/"},
                                              {"max-keys", "1"}}),
            "", {}, [cb, name](bool ok2, int st2, const std::string& body2,
                               const std::string& err2) {
            if(!ok2) {
                cb(false, {}, err2.empty() ? ("stat HTTP " + std::to_string(st2)) : err2);
                return;
            }
            if(body2.find("<Contents>") == std::string::npos
               && body2.find("<CommonPrefixes>") == std::string::npos) {
                cb(false, {}, "不存在");
                return;
            }
            MountEntry entry;
            entry.name = name;
            entry.isDir = true;
            cb(true, entry, "");
        });
    });
}

void CS3MountDriver::ReadRange(const std::string& path, uint64_t offset,
                               uint64_t length, DataCb cb) {
    if(length == 0) {
        cb(false, {}, "路径非法");
        return;
    }
    const std::string key = KeyOf(path);
    if(key.empty()) {
        cb(false, {}, "路径非法");
        return;
    }
    const std::string range = "bytes=" + std::to_string(offset) + "-"
                              + std::to_string(offset + length - 1);
    Request("GET", key, "", "", {{"Range", range}},
        [cb, offset](bool ok, int status, const std::string& data,
                     const std::string& err) {
        if(!ok) {
            cb(false, {}, err.empty() ? ("download HTTP " + std::to_string(status)) : err);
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
}

void CS3MountDriver::Write(const std::string& path, const std::string& data, OpCb cb) {
    const std::string key = KeyOf(path);
    if(key.empty()) {
        cb(false, "路径非法");
        return;
    }
    Request("PUT", key, "", data, {{"Content-Type", "application/octet-stream"}},
        [cb](bool ok, int status, const std::string&, const std::string& err) {
        cb(ok, ok ? "" : (err.empty() ? ("upload HTTP " + std::to_string(status)) : err));
    });
}

void CS3MountDriver::WriteFile(const std::string& path, const std::string& filePath,
                               uint64_t size, OpCb cb) {
    const std::string key = KeyOf(path);
    if(key.empty()) {
        cb(false, "路径非法");
        return;
    }
    std::string payloadHash, hashError;
    if(!Sha256FileHex(filePath, payloadHash, hashError)) {
        cb(false, hashError);
        return;
    }
    const std::string canonicalUri = m_basePath + (m_pathStyle ? "/" + m_bucket : "")
        + "/" + EncodeKey(key);
    Headers headers = {{"Content-Type", "application/octet-stream"}};
    headers["host"] = m_host;
    headers["x-amz-content-sha256"] = payloadHash;
    headers["x-amz-date"] = AmzDate();
    headers["Authorization"] = Sign("PUT", canonicalUri, "", headers, payloadHash);
    headers.erase("host");
    m_http->RequestFile("PUT", ObjectUrl(key), filePath, size, headers,
        [cb](bool ok, int status, const std::string&, const std::string& err) {
        cb(ok, ok ? "" : (err.empty() ? ("upload HTTP " + std::to_string(status)) : err));
    });
}

void CS3MountDriver::Mkdir(const std::string& path, OpCb cb) {
    const std::string key = KeyOf(path, true);
    if(key.empty()) {
        cb(false, "路径非法");
        return;
    }
    Request("PUT", key, "", "", {{"Content-Type", "application/x-directory"}},
        [cb](bool ok, int status, const std::string&, const std::string& err) {
        cb(ok, ok ? "" : (err.empty() ? ("mkdir HTTP " + std::to_string(status)) : err));
    });
}

void CS3MountDriver::Remove(const std::string& path, OpCb cb) {
    const std::string key = KeyOf(path);
    if(key.empty()) {
        cb(false, "路径非法");
        return;
    }
    auto self = shared_from_this();
    // 先按文件删除；若 404 再按目录前缀递归删除
    Request("DELETE", key, "", "", {}, [self, cb, key](bool ok, int status,
                                                       const std::string&,
                                                       const std::string& err) {
        if(ok) {
            cb(true, "");
            return;
        }
        if(status != 404) {
            cb(false, err.empty() ? ("delete HTTP " + std::to_string(status)) : err);
            return;
        }
        // 目录：列出全部 key 后逐个删除
        const std::string prefix = key + "/";
        auto deleteNext = std::make_shared<std::function<void(std::vector<std::string>)>>();
        *deleteNext = [self, cb, prefix, deleteNext](std::vector<std::string> keys) {
            if(keys.empty()) {
                cb(true, "");
                return;
            }
            const std::string k = keys.back();
            keys.pop_back();
            self->Request("DELETE", k, "", "", {},
                [cb, keys, deleteNext](bool good, int st, const std::string&,
                                       const std::string& e) {
                if(!good && st != 404) {
                    cb(false, e.empty() ? ("delete HTTP " + std::to_string(st)) : e);
                    return;
                }
                (*deleteNext)(keys);
            });
        };
        const std::string query = SortedQuery({{"list-type", "2"},
                                              {"prefix", prefix}, {"max-keys", "1000"}});
        self->Request("GET", "", query, "", {}, [cb, deleteNext](
                bool listOk, int listStatus, const std::string& body,
                const std::string& listErr) {
            if(!listOk) {
                cb(false, listErr.empty() ? ("list HTTP " + std::to_string(listStatus))
                                          : listErr);
                return;
            }
            std::vector<std::string> keys;
            size_t pos = 0;
            while(true) {
                const size_t b = body.find("<Contents>", pos);
                if(b == std::string::npos)
                    break;
                const size_t e = body.find("</Contents>", b);
                if(e == std::string::npos)
                    break;
                keys.push_back(CS3MountDriver::XmlText(body.substr(b, e - b), "Key"));
                pos = e + 1;
            }
            (*deleteNext)(keys);
        });
    });
}

void CS3MountDriver::Rename(const std::string& from, const std::string& to, OpCb cb) {
    const std::string src = KeyOf(from);
    const std::string dst = KeyOf(to);
    if(src.empty() || dst.empty()) {
        cb(false, "路径非法");
        return;
    }
    auto self = shared_from_this();
    Request("GET", src, "", "", {},
        [self, cb, src, dst](bool readOk, int, const std::string& data,
                             const std::string& readErr) {
        if(!readOk) {
            cb(false, readErr);
            return;
        }
        self->Request("PUT", dst, "", data,
            {{"Content-Type", "application/octet-stream"}},
            [self, cb, src](bool writeOk, int, const std::string&,
                            const std::string& writeErr) {
            if(!writeOk) {
                cb(false, writeErr);
                return;
            }
            self->Request("DELETE", src, "", "", {},
                [cb](bool delOk, int, const std::string&,
                     const std::string& delErr) {
                cb(delOk, delOk ? "" : delErr);
            });
        });
    });
}

} // namespace linas

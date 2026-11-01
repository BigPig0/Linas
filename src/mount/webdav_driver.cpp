#include "webdav_driver.h"

#include "cloud_http.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <ctime>
#include <map>

#include "base64.h"
#include "i_http.h"
#include "log.h"
#include "uvnetplus.h"

namespace linas {

namespace {

/** 百分号解码（href 用） */
std::string UrlDecode(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for(size_t i = 0; i < in.size(); ++i) {
        if(in[i] == '%' && i + 2 < in.size()
           && std::isxdigit(static_cast<unsigned char>(in[i + 1]))
           && std::isxdigit(static_cast<unsigned char>(in[i + 2]))) {
            const auto hex = [](char c) -> int {
                if(c >= '0' && c <= '9') return c - '0';
                if(c >= 'a' && c <= 'f') return c - 'a' + 10;
                return c - 'A' + 10;
            };
            out.push_back(static_cast<char>(hex(in[i + 1]) * 16 + hex(in[i + 2])));
            i += 2;
        } else {
            out.push_back(in[i]);
        }
    }
    return out;
}

/** 逐段百分号编码（保留 '/'） */
std::string EncodePath(const std::string& path) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    for(unsigned char c : path) {
        if(std::isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

/** 从 XML 片段中提取某局部名元素的文本（忽略命名空间前缀/属性） */
std::string XmlText(const std::string& xml, const std::string& localName, size_t from,
                    size_t to, bool* found = nullptr) {
    if(found) *found = false;
    size_t pos = from;
    while(pos < to) {
        const size_t lt = xml.find('<', pos);
        if(lt == std::string::npos || lt >= to)
            return std::string();
        size_t nameStart = lt + 1;
        if(nameStart >= xml.size())
            return std::string();
        if(xml[nameStart] == '/') {
            pos = nameStart + 1;
            continue;
        }
        size_t nameEnd = nameStart;
        while(nameEnd < xml.size() && xml[nameEnd] != '>' && xml[nameEnd] != ' '
              && xml[nameEnd] != '/' && xml[nameEnd] != '\r' && xml[nameEnd] != '\n')
            nameEnd++;
        std::string qualified = xml.substr(nameStart, nameEnd - nameStart);
        const size_t colon = qualified.find(':');
        const std::string local = colon == std::string::npos
                                      ? qualified : qualified.substr(colon + 1);
        const size_t openEnd = xml.find('>', nameEnd);
        if(openEnd == std::string::npos || openEnd >= to)
            return std::string();
        if(local != localName) {
            pos = openEnd + 1;
            continue;
        }
        // 自闭合元素（如 <D:collection/>）没有文本
        if(xml[openEnd - 1] == '/') {
            if(found) *found = true;
            return std::string();
        }
        // 找到同名的闭合标签（忽略命名空间前缀）
        size_t search = openEnd + 1;
        while(search < to) {
            const size_t closeLt = xml.find("</", search);
            if(closeLt == std::string::npos || closeLt >= to)
                return std::string();
            const size_t closeNameEnd = xml.find('>', closeLt);
            if(closeNameEnd == std::string::npos || closeNameEnd >= to)
                return std::string();
            std::string closeName = xml.substr(closeLt + 2, closeNameEnd - closeLt - 2);
            const size_t closeColon = closeName.find(':');
            const std::string closeLocal = closeColon == std::string::npos
                                               ? closeName : closeName.substr(closeColon + 1);
            if(closeLocal == localName) {
                if(found) *found = true;
                return xml.substr(openEnd + 1, closeLt - openEnd - 1);
            }
            search = closeNameEnd + 1;
        }
        return std::string();
    }
    return std::string();
}

std::string Trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while(b < e && std::isspace(static_cast<unsigned char>(s[b]))) b++;
    while(e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) e--;
    return s.substr(b, e - b);
}

int64_t ParseHttpDate(const std::string& text) {
    const std::string t = Trim(text);
    if(t.empty())
        return 0;
    std::tm tm{};
    const char* end = strptime(t.c_str(), "%a, %d %b %Y %H:%M:%S", &tm);
    if(end == nullptr)
        end = strptime(t.c_str(), "%d %b %Y %H:%M:%S", &tm);
    if(end == nullptr)
        return 0;
    return static_cast<int64_t>(timegm(&tm));
}

std::string BasenameOf(const std::string& path) {
    if(path.empty() || path == "/")
        return std::string();
    size_t end = path.size();
    while(end > 0 && path[end - 1] == '/')
        end--;
    const size_t slash = path.rfind('/', end == 0 ? 0 : end - 1);
    return path.substr(slash == std::string::npos ? 0 : slash + 1,
                       end - (slash == std::string::npos ? 0 : slash + 1));
}

} // namespace

std::shared_ptr<CWebDavMountDriver> CWebDavMountDriver::Create(const std::string& config,
                                                               uvNetPlus::CNet* net,
                                                               std::string& error) {
    error.clear();
    std::map<std::string, std::string> cfg;
    if(!ParseDriverConfig(config, cfg, error))
        return nullptr;
    const std::string url = DriverConfigValue(cfg, "url");
    if(url.empty()) {
        error = "WebDAV 缺少 url";
        return nullptr;
    }
    if(net == nullptr) {
        error = "网络环境不可用";
        return nullptr;
    }
    const size_t scheme = url.find("://");
    if(scheme == std::string::npos) {
        error = "url 需以 http:// 或 https:// 开头";
        return nullptr;
    }
    std::string schemeStr = url.substr(0, scheme);
    std::transform(schemeStr.begin(), schemeStr.end(), schemeStr.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if(schemeStr != "http" && schemeStr != "https") {
        error = "WebDAV 仅支持 http/https";
        return nullptr;
    }
    const std::string rest = url.substr(scheme + 3);
    const size_t slash = rest.find('/');
    const std::string authority = slash == std::string::npos ? rest : rest.substr(0, slash);
    std::string basePath = slash == std::string::npos ? std::string() : rest.substr(slash);
    while(!basePath.empty() && basePath.back() == '/')
        basePath.pop_back();
    // 可选子目录
    const std::string root = DriverConfigValue(cfg, "root");
    if(!root.empty() && root != "/") {
        const std::string norm = NormalizeDriverPath(root);
        if(norm.empty()) {
            error = "root 非法";
            return nullptr;
        }
        basePath += norm;
        while(!basePath.empty() && basePath.back() == '/')
            basePath.pop_back();
    }

    auto driver = std::shared_ptr<CWebDavMountDriver>(new CWebDavMountDriver());
    driver->m_client = net->CreateHttpClient();
    if(driver->m_client == nullptr) {
        error = "创建 HTTP 客户端失败";
        return nullptr;
    }
    driver->m_client->SetTimeout(20000);
    driver->m_client->SetFollowRedirects(true, 3);
    driver->m_baseUrl = schemeStr + "://" + authority;
    driver->m_basePath = basePath;
    driver->m_username = DriverConfigValue(cfg, "username");
    driver->m_password = DriverConfigValue(cfg, "password");
    return driver;
}

std::string CWebDavMountDriver::EncodedPath(const std::string& path) const {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty())
        return std::string();
    return EncodePath(norm);
}

std::string CWebDavMountDriver::FullUrl(const std::string& path) const {
    return m_baseUrl + m_basePath + EncodedPath(path);
}

void CWebDavMountDriver::Request(const std::string& method, const std::string& path,
                                 const std::string& body, bool hasBody,
                                 const std::map<std::string, std::string>& headers,
                                 RespFn cb) {
    const std::string url = FullUrl(path);
    if(url.empty()) {
        cb(false, 0, "", "路径非法");
        return;
    }
    const std::string auth = m_username.empty()
        ? std::string()
        : "Basic " + crypto::Base64::Encode(m_username + ":" + m_password);
    struct State {
        bool done = false;
        std::string body;
    };
    auto st = std::make_shared<State>();
    auto finish = [cb, st](bool ok, int status, const std::string& data,
                           const std::string& err) {
        if(st->done)
            return;
        st->done = true;
        cb(ok, status, data, err);
    };
    m_client->Request(url, std::any{},
        [this, method, body, hasBody, headers, auth, finish](
            uvNetPlus::Http::CHttpRequest& req, const std::any&, std::string_view err) {
            if(!err.empty()) {
                finish(false, 0, "", std::string(err));
                return;
            }
            req.keepAlive = true;
            req.method = method == "PROPFIND" ? uvNetPlus::Http::METHOD::PROPFIND
                       : method == "MKCOL"    ? uvNetPlus::Http::METHOD::MKCOL
                       : method == "PUT"      ? uvNetPlus::Http::METHOD::PUT
                       : method == "DELETE"   ? uvNetPlus::Http::METHOD::DEL
                       : method == "MOVE"     ? uvNetPlus::Http::METHOD::MOVE
                       : method == "COPY"     ? uvNetPlus::Http::METHOD::COPY
                       : uvNetPlus::Http::METHOD::GET;
            // Request(url) 已解析完整路径，不能再用驱动内路径覆盖 req.path
            if(!auth.empty())
                req.SetHeader("Authorization", auth);
            for(const auto& kv : headers)
                req.SetHeader(kv.first, kv.second);
            req.OnResponse = [finish](uvNetPlus::Http::CHttpRequest&,
                                      uvNetPlus::Http::CHttpMsg& res) {
                if(!res.complete)
                    return;
                const bool ok = res.statusCode >= 200 && res.statusCode < 300;
                finish(ok, res.statusCode, res.content, "");
            };
            req.OnError = [finish](uvNetPlus::Http::CHttpRequest&,
                                   uvNetPlus::ErrorCode, std::string_view e) {
                finish(false, 0, "", std::string(e));
            };
            if(hasBody)
                req.End(body);
            else
                req.End();
        });
}

void CWebDavMountDriver::List(const std::string& path, ListCb cb) {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty()) {
        cb(false, {}, "路径非法");
        return;
    }
    Request("PROPFIND", norm, "", false,
            {{"Depth", "1"}, {"Content-Type", "application/xml"}},
            [this, norm, cb](bool ok, int status, const std::string& body,
                             const std::string& err) {
        if(!ok) {
            cb(false, {}, err.empty() ? ("HTTP " + std::to_string(status)) : err);
            return;
        }
        std::vector<MountEntry> entries;
        size_t pos = 0;
        while(true) {
            const size_t start = body.find("response", pos);
            if(start == std::string::npos)
                break;
            const size_t open = body.rfind('<', start);
            if(open == std::string::npos) {
                pos = start + 8;
                continue;
            }
            // 找到该 response 的结束标签（允许命名空间前缀）
            size_t nameEnd = body.find_first_of(" \t\r\n/>", start);
            if(nameEnd == std::string::npos)
                break;
            const std::string qualified = body.substr(open + 1, nameEnd - open - 1);
            const size_t colon = qualified.find(':');
            const std::string prefix = colon == std::string::npos
                                           ? std::string() : qualified.substr(0, colon);
            const std::string closeTag = "</" + (prefix.empty() ? "" : prefix + ":") + "response>";
            const size_t close = body.find(closeTag, nameEnd);
            if(close == std::string::npos)
                break;
            const std::string block = body.substr(open, close + closeTag.size() - open);
            pos = close + closeTag.size();
            bool found = false;
            const std::string hrefText = Trim(XmlText(block, "href", 0, block.size(), &found));
            if(!found || hrefText.empty())
                continue;
            std::string href = hrefText;
            const size_t scheme = href.find("://");
            if(scheme != std::string::npos) {
                const size_t pathStart = href.find('/', scheme + 3);
                href = pathStart == std::string::npos ? "/" : href.substr(pathStart);
            }
            href = UrlDecode(href);
            while(href.size() > 1 && href.back() == '/')
                href.pop_back();
            const std::string baseFull = m_basePath;
            std::string rel = href;
            if(!baseFull.empty() && rel.rfind(baseFull, 0) == 0)
                rel = rel.substr(baseFull.size());
            if(rel.empty())
                rel = "/";
            if(rel.size() > 1 && rel.front() != '/')
                rel = "/" + rel;
            if(rel == norm)
                continue;                       // 自身
            MountEntry e;
            e.name = BasenameOf(rel);
            if(e.name.empty())
                continue;
            bool dirFound = false;
            XmlText(block, "collection", 0, block.size(), &dirFound);
            e.isDir = dirFound;
            bool sizeFound = false;
            const std::string sizeText = Trim(XmlText(block, "getcontentlength", 0,
                                                      block.size(), &sizeFound));
            if(sizeFound && !sizeText.empty())
                e.size = static_cast<uint64_t>(std::strtoull(sizeText.c_str(), nullptr, 10));
            bool mtimeFound = false;
            const std::string mtimeText = Trim(XmlText(block, "getlastmodified", 0,
                                                       block.size(), &mtimeFound));
            if(mtimeFound)
                e.mtime = ParseHttpDate(mtimeText);
            entries.push_back(std::move(e));
        }
        std::sort(entries.begin(), entries.end(), [](const MountEntry& a, const MountEntry& b) {
            if(a.isDir != b.isDir)
                return a.isDir;
            return a.name < b.name;
        });
        cb(true, entries, "");
    });
}

void CWebDavMountDriver::Stat(const std::string& path, StatCb cb) {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty()) {
        cb(false, {}, "路径非法");
        return;
    }
    Request("PROPFIND", norm, "", false,
            {{"Depth", "0"}, {"Content-Type", "application/xml"}},
            [norm, cb](bool ok, int status, const std::string& body,
                       const std::string& err) {
        if(!ok) {
            cb(false, {}, err.empty() ? ("HTTP " + std::to_string(status)) : err);
            return;
        }
        MountEntry e;
        e.name = BasenameOf(norm);
        bool dirFound = false;
        XmlText(body, "collection", 0, body.size(), &dirFound);
        e.isDir = dirFound;
        bool sizeFound = false;
        const std::string sizeText = Trim(XmlText(body, "getcontentlength", 0,
                                                  body.size(), &sizeFound));
        if(sizeFound && !sizeText.empty())
            e.size = static_cast<uint64_t>(std::strtoull(sizeText.c_str(), nullptr, 10));
        bool mtimeFound = false;
        const std::string mtimeText = Trim(XmlText(body, "getlastmodified", 0,
                                                   body.size(), &mtimeFound));
        if(mtimeFound)
            e.mtime = ParseHttpDate(mtimeText);
        cb(true, e, "");
    });
}

void CWebDavMountDriver::ReadRange(const std::string& path, uint64_t offset,
                                   uint64_t length, DataCb cb) {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty() || length == 0) {
        cb(false, {}, "路径非法");
        return;
    }
    const std::string range = "bytes=" + std::to_string(offset) + "-"
                              + std::to_string(offset + length - 1);
    Request("GET", norm, "", false, {{"Range", range}},
            [offset, cb](bool ok, int status, const std::string& body,
                         const std::string& err) {
        if(!ok) {
            cb(false, {}, err.empty() ? ("HTTP " + std::to_string(status)) : err);
            return;
        }
        std::string data = body;
        if(status == 200 && offset > 0) {       // 服务端忽略 Range：本地切片
            if(data.size() <= offset) {
                cb(true, std::string(), "");
                return;
            }
            data = data.substr(static_cast<size_t>(offset));
        }
        cb(true, data, "");
    });
}

void CWebDavMountDriver::Write(const std::string& path, const std::string& data, OpCb cb) {
    Request("PUT", path, data, true,
            {{"Content-Type", "application/octet-stream"}},
            [cb](bool ok, int status, const std::string&, const std::string& err) {
        if(!ok)
            cb(false, err.empty() ? ("HTTP " + std::to_string(status)) : err);
        else
            cb(true, "");
    });
}

void CWebDavMountDriver::WriteFile(const std::string& path,
                                   const std::string& filePath, uint64_t size,
                                   OpCb cb) {
    const std::string url = FullUrl(path);
    if(url.empty()) {
        cb(false, "路径非法");
        return;
    }
    std::map<std::string, std::string> headers = {
        {"Content-Type", "application/octet-stream"}};
    if(!m_username.empty())
        headers["Authorization"] = "Basic "
            + crypto::Base64::Encode(m_username + ":" + m_password);
    CCloudHttp http(m_client);
    http.RequestFile("PUT", url, filePath, size, headers,
        [cb](bool ok, int status, const std::string&, const std::string& err) {
        if(!ok)
            cb(false, err.empty() ? ("HTTP " + std::to_string(status)) : err);
        else
            cb(true, "");
    });
}

void CWebDavMountDriver::Mkdir(const std::string& path, OpCb cb) {
    Request("MKCOL", path, "", false, {},
            [cb](bool ok, int status, const std::string&, const std::string& err) {
        if(ok || status == 405)                 // 405 = 已存在，视为成功
            cb(true, "");
        else
            cb(false, err.empty() ? ("HTTP " + std::to_string(status)) : err);
    });
}

void CWebDavMountDriver::Remove(const std::string& path, OpCb cb) {
    Request("DELETE", path, "", false, {},
            [cb](bool ok, int status, const std::string&, const std::string& err) {
        if(ok || status == 404)
            cb(true, "");
        else
            cb(false, err.empty() ? ("HTTP " + std::to_string(status)) : err);
    });
}

void CWebDavMountDriver::Rename(const std::string& from, const std::string& to, OpCb cb) {
    const std::string dst = FullUrl(to);
    if(dst.empty()) {
        cb(false, "目标路径非法");
        return;
    }
    Request("MOVE", from, "", false,
            {{"Destination", dst}, {"Overwrite", "F"}},
            [cb](bool ok, int status, const std::string&, const std::string& err) {
        if(ok)
            cb(true, "");
        else
            cb(false, err.empty() ? ("HTTP " + std::to_string(status)) : err);
    });
}

} // namespace linas

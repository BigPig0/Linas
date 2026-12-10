#include "rdcore/http_client.h"

#include <cstdio>
#include <cstring>
#include <ctime>

#include "rdcore/log.h"
#include "rdcore/net.h"
#include "rdcore/path_util.h"

namespace lrd {

namespace {

constexpr int kConnectTimeoutMs = 5000;
constexpr int kIoTimeoutMs = 10000;

std::string Trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

std::string ToLower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool SendAllRaw(socket_t fd, const std::string& data) {
    size_t sent = 0;
    while (sent < data.size()) {
        const int n = ::send(fd, data.data() + sent,
                             static_cast<int>(data.size() - sent), 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

// 大小写不敏感地取头部值；找不到返回 false
bool GetHeader(const std::string& headers, const std::string& name, std::string& valueOut) {
    size_t pos = 0;
    while (pos < headers.size()) {
        size_t eol = headers.find("\r\n", pos);
        if (eol == std::string::npos) eol = headers.size();
        const std::string line = headers.substr(pos, eol - pos);
        const size_t colon = line.find(':');
        if (colon != std::string::npos && ToLower(Trim(line.substr(0, colon))) == ToLower(name)) {
            valueOut = Trim(line.substr(colon + 1));
            return true;
        }
        pos = eol + 2;
    }
    return false;
}

// 简单 chunked 解码
std::string Dechunk(const std::string& in) {
    std::string out;
    size_t pos = 0;
    while (pos < in.size()) {
        const size_t eol = in.find("\r\n", pos);
        if (eol == std::string::npos) break;
        size_t n = std::strtoul(in.substr(pos, eol - pos).c_str(), nullptr, 16);
        pos = eol + 2;
        if (n == 0) break;
        if (pos + n > in.size()) break;
        out.append(in, pos, n);
        pos += n + 2;   // 跳过块尾 CRLF
    }
    return out;
}

} // namespace

UrlParts ParseUrl(const std::string& url) {
    UrlParts u;
    const size_t schemeEnd = url.find("://");
    if (schemeEnd == std::string::npos) return u;
    u.scheme = ToLower(url.substr(0, schemeEnd));
    u.tls = (u.scheme == "https");
    if (u.scheme != "http" && u.scheme != "https") return u;
    u.port = u.tls ? 443 : 80;

    std::string rest = url.substr(schemeEnd + 3);
    const size_t slash = rest.find('/');
    std::string hostPort = slash == std::string::npos ? rest : rest.substr(0, slash);
    u.path = slash == std::string::npos ? "/" : rest.substr(slash);
    if (u.path.empty()) u.path = "/";

    if (!hostPort.empty() && hostPort.front() == '[') {
        // [IPv6]:port
        const size_t rb = hostPort.find(']');
        if (rb == std::string::npos) return u;
        u.host = hostPort.substr(1, rb - 1);
        if (rb + 1 < hostPort.size() && hostPort[rb + 1] == ':')
            u.port = static_cast<uint16_t>(std::stoi(hostPort.substr(rb + 2)));
    } else {
        const size_t colon = hostPort.rfind(':');
        if (colon != std::string::npos) {
            u.host = hostPort.substr(0, colon);
            u.port = static_cast<uint16_t>(std::stoi(hostPort.substr(colon + 1)));
        } else {
            u.host = hostPort;
        }
    }
    u.ok = !u.host.empty();
    return u;
}

HttpClient::HttpClient(std::string baseUrl) : m_baseUrl(std::move(baseUrl)) {}

HttpResponse HttpClient::request(const std::string& method, const std::string& path,
                                 const std::string& body) {
    HttpResponse resp;

    const UrlParts base = ParseUrl(m_baseUrl);
    if (!base.ok) {
        resp.error = "服务器地址无效: " + m_baseUrl;
        return resp;
    }
    if (base.tls) {
        resp.error = "HTTPS 暂不支持（M1），请使用 http:// 地址（局域网直连）";
        return resp;
    }

    socket_t fd = kInvalidSocket;
    std::string connErr;
    if (!TcpConnect(base.host, base.port, kConnectTimeoutMs, fd, connErr)) {
        resp.error = connErr.empty() ? ("连接服务器失败: " + base.host) : connErr;
        return resp;
    }
    SetSocketTimeout(fd, kIoTimeoutMs);

    // 目标路径 = 基地址路径 + 请求路径
    std::string target = base.path;
    if (!target.empty() && target.back() == '/') target.pop_back();
    target += path.empty() ? "/" : path;

    std::string req = method + " " + target + " HTTP/1.1\r\n";
    req += "Host: " + base.host + (base.port == (base.tls ? 443 : 80)
                                       ? ""
                                       : ":" + std::to_string(base.port)) + "\r\n";
    req += "Accept: application/json\r\n";
    if (!body.empty()) req += "Content-Type: application/json\r\n";
    if (!m_token.empty()) req += "Authorization: Bearer " + m_token + "\r\n";
    req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    req += "Connection: close\r\n\r\n";
    req += body;

    size_t sent = 0;
    while (sent < req.size()) {
        const int n = ::send(fd, req.data() + sent,
                             static_cast<int>(req.size() - sent), 0);
        if (n <= 0) {
            CloseSocket(fd);
            resp.error = "发送请求失败";
            return resp;
        }
        sent += static_cast<size_t>(n);
    }

    std::string raw;
    char rbuf[16384];
    // 响应完整性判断：服务端可能不主动关闭连接（keep-alive 池），
    // 等 EOF 会白白耗尽 IO 超时（每个请求 +10s）。头部一到就按
    // Content-Length / chunked 终结块判断是否收尾。
    size_t headEnd = std::string::npos;
    size_t wantBody = std::string::npos;   // npos = 无 Content-Length
    bool chunked = false;
    while (true) {
        if (headEnd == std::string::npos) {
            headEnd = raw.find("\r\n\r\n");
            if (headEnd != std::string::npos) {
                const std::string head = raw.substr(0, headEnd);
                std::string te, cl;
                chunked = GetHeader(head, "Transfer-Encoding", te)
                          && ToLower(te).find("chunked") != std::string::npos;
                if (!chunked && GetHeader(head, "Content-Length", cl))
                    wantBody = static_cast<size_t>(std::strtoul(cl.c_str(), nullptr, 10));
            }
        }
        if (headEnd != std::string::npos) {
            const size_t bodyGot = raw.size() - (headEnd + 4);
            if (chunked) {
                if (bodyGot >= 5 && raw.compare(raw.size() - 5, 5, "0\r\n\r\n") == 0)
                    break;                       // chunked 终结块已到
            } else if (wantBody != std::string::npos && bodyGot >= wantBody) {
                break;                           // 已满足 Content-Length
            }
        }
        const int n = ::recv(fd, rbuf, static_cast<int>(sizeof(rbuf)), 0);
        if (n <= 0) break;
        raw.append(rbuf, static_cast<size_t>(n));
        if (raw.size() > 32u * 1024 * 1024) break;   // 防御上限
    }
    CloseSocket(fd);

    if (headEnd == std::string::npos) {
        resp.error = "响应格式错误";
        return resp;
    }
    const std::string head = raw.substr(0, headEnd);
    std::string bodyData = raw.substr(headEnd + 4);

    const size_t sp1 = head.find(' ');
    const size_t sp2 = head.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) {
        resp.error = "响应状态行错误";
        return resp;
    }
    resp.status = std::atoi(head.substr(sp1 + 1, sp2 - sp1 - 1).c_str());

    std::string te, cl;
    if (GetHeader(head, "Transfer-Encoding", te) && ToLower(te).find("chunked") != std::string::npos)
        bodyData = Dechunk(bodyData);
    else if (GetHeader(head, "Content-Length", cl)) {
        const size_t n = static_cast<size_t>(std::strtoul(cl.c_str(), nullptr, 10));
        if (n < bodyData.size()) bodyData.resize(n);
    }
    resp.body = std::move(bodyData);
    return resp;
}

bool HttpClient::downloadToFile(const std::string& path, const std::string& savePath,
                                int* statusOut, size_t* sizeOut, std::string& err) {
    if (statusOut) *statusOut = 0;
    if (sizeOut) *sizeOut = 0;

    const UrlParts base = ParseUrl(m_baseUrl);
    if (!base.ok || base.tls) {
        err = base.tls ? "HTTPS 暂不支持（M1）" : "服务器地址无效: " + m_baseUrl;
        return false;
    }
    socket_t fd = kInvalidSocket;
    std::string connErr;
    if (!TcpConnect(base.host, base.port, kConnectTimeoutMs, fd, connErr)) {
        err = connErr.empty() ? ("连接服务器失败: " + base.host) : connErr;
        return false;
    }
    SetSocketTimeout(fd, kIoTimeoutMs);

    std::string target = base.path;
    if (!target.empty() && target.back() == '/') target.pop_back();
    target += path;
    std::string req = "GET " + target + " HTTP/1.1\r\nHost: " + base.host +
                      (base.port == 80 ? "" : ":" + std::to_string(base.port)) + "\r\n";
    if (!m_token.empty()) req += "Authorization: Bearer " + m_token + "\r\n";
    req += "Connection: close\r\n\r\n";
    if (!SendAllRaw(fd, req)) {
        CloseSocket(fd);
        err = "发送请求失败";
        return false;
    }

    // 读头部
    std::string raw, headers, body;
    char buf[65536];
    while (raw.find("\r\n\r\n") == std::string::npos) {
        const int n = ::recv(fd, buf, static_cast<int>(sizeof(buf)), 0);
        if (n <= 0) {
            CloseSocket(fd);
            err = "读取响应失败/超时";
            return false;
        }
        raw.append(buf, static_cast<size_t>(n));
        if (raw.size() > 65536) break;
    }
    const size_t headEnd = raw.find("\r\n\r\n");
    headers = raw.substr(0, headEnd);
    body = raw.substr(headEnd + 4);

    const size_t sp1 = headers.find(' ');
    const size_t sp2 = headers.find(' ', sp1 + 1);
    const int status = std::atoi(headers.substr(sp1 + 1, sp2 - sp1 - 1).c_str());
    if (statusOut) *statusOut = status;
    if (status < 200 || status >= 300) {
        std::string msg = body.substr(0, body.find('\n'));
        if (msg.size() > 200) msg.resize(200);
        CloseSocket(fd);
        err = msg.empty() ? ("HTTP " + std::to_string(status)) : msg;
        return false;
    }

    std::FILE* out = OpenFileUtf8(savePath, "wb");
    if (!out) {
        CloseSocket(fd);
        err = "无法创建本地文件: " + savePath;
        return false;
    }
    size_t total = body.size();
    if (!body.empty()) {
        if (std::fwrite(body.data(), 1, body.size(), out) != body.size()) {
            CloseSocket(fd);
            std::fclose(out);
            err = "本地写入失败";
            return false;
        }
    }
    while (true) {
        const int n = ::recv(fd, buf, static_cast<int>(sizeof(buf)), 0);
        if (n <= 0) break;
        if (std::fwrite(buf, 1, static_cast<size_t>(n), out) != static_cast<size_t>(n)) {
            CloseSocket(fd);
            std::fclose(out);
            err = "本地写入失败";
            return false;
        }
        total += static_cast<size_t>(n);
        if (sizeOut) *sizeOut = total;
    }
    CloseSocket(fd);
    std::fclose(out);
    if (sizeOut) *sizeOut = total;
    return true;
}

bool HttpClient::putFile(const std::string& path, const std::string& localPath,
                         int* statusOut, size_t* sizeOut, std::string& err) {
    if (statusOut) *statusOut = 0;
    if (sizeOut) *sizeOut = 0;

    std::FILE* in = OpenFileUtf8(localPath, "rb");
    if (!in) {
        err = "无法打开本地文件: " + localPath;
        return false;
    }
    long long fsize = 0;
#if defined(_WIN32)
    _fseeki64(in, 0, SEEK_END);
    fsize = _ftelli64(in);
    _fseeki64(in, 0, SEEK_SET);
#else
    ::fseeko(in, 0, SEEK_END);
    fsize = static_cast<long long>(::ftello(in));
    ::fseeko(in, 0, SEEK_SET);
#endif
    if (fsize < 0) {
        std::fclose(in);
        err = "无法读取本地文件大小: " + localPath;
        return false;
    }
    const UrlParts base = ParseUrl(m_baseUrl);
    if (!base.ok || base.tls) {
        std::fclose(in);
        err = base.tls ? "HTTPS 暂不支持（M1）" : "服务器地址无效";
        return false;
    }
    socket_t fd = kInvalidSocket;
    std::string connErr;
    if (!TcpConnect(base.host, base.port, kConnectTimeoutMs, fd, connErr)) {
        std::fclose(in);
        err = connErr.empty() ? ("连接服务器失败: " + base.host) : connErr;
        return false;
    }
    SetSocketTimeout(fd, kIoTimeoutMs);

    std::string target = base.path;
    if (!target.empty() && target.back() == '/') target.pop_back();
    target += path;
    std::string req = "PUT " + target + " HTTP/1.1\r\nHost: " + base.host +
                      (base.port == 80 ? "" : ":" + std::to_string(base.port)) + "\r\n";
    if (!m_token.empty()) req += "Authorization: Bearer " + m_token + "\r\n";
    req += "Content-Type: application/octet-stream\r\n";
    req += "Content-Length: " + std::to_string(fsize) + "\r\n";
    req += "Connection: close\r\n\r\n";
    if (!SendAllRaw(fd, req)) {
        CloseSocket(fd);
        std::fclose(in);
        err = "发送请求头失败";
        return false;
    }
    char fbuf[65536];
    size_t sent = 0;
    size_t rn;
    while ((rn = std::fread(fbuf, 1, sizeof(fbuf), in)) > 0) {
        if (!SendAllRaw(fd, std::string(fbuf, rn))) {
            CloseSocket(fd);
            std::fclose(in);
            err = "发送文件内容失败";
            return false;
        }
        sent += rn;
    }
    std::fclose(in);

    std::string respRaw;
    char rbuf[16384];
    while (true) {
        const int n = ::recv(fd, rbuf, static_cast<int>(sizeof(rbuf)), 0);
        if (n <= 0) break;
        respRaw.append(rbuf, static_cast<size_t>(n));
        if (respRaw.size() > 65536) break;
    }
    CloseSocket(fd);

    const size_t sp1 = respRaw.find(' ');
    const size_t sp2 = respRaw.find(' ', sp1 + 1);
    const int status = (sp1 == std::string::npos || sp2 == std::string::npos)
                           ? 0
                           : std::atoi(respRaw.substr(sp1 + 1, sp2 - sp1 - 1).c_str());
    if (statusOut) *statusOut = status;
    if (sizeOut) *sizeOut = sent;
    if (status < 200 || status >= 300) {
        err = "上传失败（HTTP " + std::to_string(status) + "）";
        return false;
    }
    return true;
}

} // namespace lrd

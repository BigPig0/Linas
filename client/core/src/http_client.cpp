#include "rdcore/http_client.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <ctime>

#include "rdcore/log.h"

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

bool SendAllRaw(int fd, const std::string& data) {
    size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, 0);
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

    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(base.host.c_str(), std::to_string(base.port).c_str(), &hints, &res) != 0 ||
        !res) {
        resp.error = "无法解析服务器地址: " + base.host;
        return resp;
    }
    const int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        resp.error = "socket() 失败";
        return resp;
    }
    // 非阻塞连接 + poll 超时
    const int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    const int rc = connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (rc != 0) {
        pollfd pfd{fd, POLLOUT, 0};
        if (errno != EINPROGRESS ||
            poll(&pfd, 1, kConnectTimeoutMs) <= 0) {
            ::close(fd);
            resp.error = "连接服务器失败/超时: " + base.host;
            return resp;
        }
        int soErr = 0;
        socklen_t len = sizeof(soErr);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &len);
        if (soErr != 0) {
            ::close(fd);
            resp.error = "连接服务器失败: " + std::string(strerror(soErr));
            return resp;
        }
    }
    fcntl(fd, F_SETFL, flags);   // 恢复阻塞式读写（带超时）
    timeval tv{};
    tv.tv_sec = kIoTimeoutMs / 1000;
    tv.tv_usec = (kIoTimeoutMs % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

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
        const ssize_t n = ::send(fd, req.data() + sent, req.size() - sent, 0);
        if (n <= 0) {
            ::close(fd);
            resp.error = "发送请求失败";
            return resp;
        }
        sent += static_cast<size_t>(n);
    }

    std::string raw;
    char rbuf[16384];
    while (true) {
        const ssize_t n = ::recv(fd, rbuf, sizeof(rbuf), 0);
        if (n <= 0) break;
        raw.append(rbuf, static_cast<size_t>(n));
        if (raw.size() > 32u * 1024 * 1024) break;   // 防御上限
    }
    ::close(fd);

    const size_t headEnd = raw.find("\r\n\r\n");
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
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(base.host.c_str(), std::to_string(base.port).c_str(), &hints, &res) != 0 ||
        !res) {
        err = "无法解析服务器地址";
        return false;
    }
    const int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        err = "socket() 失败";
        return false;
    }
    timeval tv{};
    tv.tv_sec = kIoTimeoutMs / 1000;
    tv.tv_usec = (kIoTimeoutMs % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
        freeaddrinfo(res);
        ::close(fd);
        err = "连接服务器失败: " + base.host;
        return false;
    }
    freeaddrinfo(res);

    std::string target = base.path;
    if (!target.empty() && target.back() == '/') target.pop_back();
    target += path;
    std::string req = "GET " + target + " HTTP/1.1\r\nHost: " + base.host +
                      (base.port == 80 ? "" : ":" + std::to_string(base.port)) + "\r\n";
    if (!m_token.empty()) req += "Authorization: Bearer " + m_token + "\r\n";
    req += "Connection: close\r\n\r\n";
    if (!SendAllRaw(fd, req)) {
        ::close(fd);
        err = "发送请求失败";
        return false;
    }

    // 读头部
    std::string raw, headers, body;
    char buf[65536];
    while (raw.find("\r\n\r\n") == std::string::npos) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) {
            ::close(fd);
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
        ::close(fd);
        err = msg.empty() ? ("HTTP " + std::to_string(status)) : msg;
        return false;
    }

    std::FILE* out = std::fopen(savePath.c_str(), "wb");
    if (!out) {
        ::close(fd);
        err = "无法创建本地文件: " + savePath;
        return false;
    }
    size_t total = body.size();
    if (total) total += std::fwrite(body.data(), 1, body.size(), out) == body.size() ? 0 : 1;
    while (true) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        if (std::fwrite(buf, 1, static_cast<size_t>(n), out) != static_cast<size_t>(n)) {
            ::close(fd);
            std::fclose(out);
            err = "本地写入失败";
            return false;
        }
        total += static_cast<size_t>(n);
        if (sizeOut) *sizeOut = total;
    }
    ::close(fd);
    std::fclose(out);
    if (sizeOut) *sizeOut = total;
    return true;
}

bool HttpClient::putFile(const std::string& path, const std::string& localPath,
                         int* statusOut, size_t* sizeOut, std::string& err) {
    if (statusOut) *statusOut = 0;
    if (sizeOut) *sizeOut = 0;

    std::FILE* in = std::fopen(localPath.c_str(), "rb");
    if (!in) {
        err = "无法打开本地文件: " + localPath;
        return false;
    }
    std::fseek(in, 0, SEEK_END);
    const long fsize = std::ftell(in);
    std::fseek(in, 0, SEEK_SET);

    const UrlParts base = ParseUrl(m_baseUrl);
    if (!base.ok || base.tls) {
        std::fclose(in);
        err = base.tls ? "HTTPS 暂不支持（M1）" : "服务器地址无效";
        return false;
    }
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(base.host.c_str(), std::to_string(base.port).c_str(), &hints, &res) != 0 ||
        !res) {
        std::fclose(in);
        err = "无法解析服务器地址";
        return false;
    }
    const int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        std::fclose(in);
        err = "socket() 失败";
        return false;
    }
    timeval tv{};
    tv.tv_sec = kIoTimeoutMs / 1000;
    tv.tv_usec = (kIoTimeoutMs % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
        freeaddrinfo(res);
        ::close(fd);
        std::fclose(in);
        err = "连接服务器失败: " + base.host;
        return false;
    }
    freeaddrinfo(res);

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
        ::close(fd);
        std::fclose(in);
        err = "发送请求头失败";
        return false;
    }
    char fbuf[65536];
    size_t sent = 0;
    size_t rn;
    while ((rn = std::fread(fbuf, 1, sizeof(fbuf), in)) > 0) {
        if (!SendAllRaw(fd, std::string(fbuf, rn))) {
            ::close(fd);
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
        const ssize_t n = ::recv(fd, rbuf, sizeof(rbuf), 0);
        if (n <= 0) break;
        respRaw.append(rbuf, static_cast<size_t>(n));
        if (respRaw.size() > 65536) break;
    }
    ::close(fd);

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

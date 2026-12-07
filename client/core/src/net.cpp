#include "rdcore/net.h"

#include <cerrno>
#include <cstring>
#include <mutex>

#ifndef _WIN32
#include <fcntl.h>
#endif

namespace lrd {

#ifdef _WIN32
void EnsureNetInit() {
    static std::once_flag once;
    std::call_once(once, [] {
        WSADATA wsa{};
        WSAStartup(MAKEWORD(2, 2), &wsa);
    });
}
#else
void EnsureNetInit() {}
#endif

int CloseSocket(socket_t s) {
    if (s == kInvalidSocket) return 0;
#ifdef _WIN32
    return ::closesocket(s);
#else
    return ::close(s);
#endif
}

void SetSocketTimeout(socket_t s, int timeoutMs) {
#ifdef _WIN32
    const DWORD tv = static_cast<DWORD>(timeoutMs);
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
    ::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
    timeval tv{};
    tv.tv_sec = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

int WaitSocket(socket_t s, bool forWrite, int timeoutMs) {
    fd_set set;
    FD_ZERO(&set);
    FD_SET(s, &set);
    timeval tv{};
    tv.tv_sec = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
#ifdef _WIN32
    const int n = ::select(0, forWrite ? nullptr : &set, forWrite ? &set : nullptr, nullptr, &tv);
#else
    const int n = ::select(static_cast<int>(s) + 1, forWrite ? nullptr : &set,
                           forWrite ? &set : nullptr, nullptr, &tv);
#endif
    return n;
}

bool TcpConnect(const std::string& host, uint16_t port, int timeoutMs,
                socket_t& out, std::string& err) {
    EnsureNetInit();

    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    const std::string portText = std::to_string(port);
    if (getaddrinfo(host.c_str(), portText.c_str(), &hints, &res) != 0 || !res) {
        err = "无法解析地址: " + host;
        return false;
    }

    socket_t fd = ::socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd == kInvalidSocket) {
        freeaddrinfo(res);
        err = "socket() 失败";
        return false;
    }

#ifdef _WIN32
    u_long nonBlocking = 1;
    ::ioctlsocket(fd, FIONBIO, &nonBlocking);
#else
    const int flags = ::fcntl(fd, F_GETFL, 0);
    ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
#endif

    const int rc = ::connect(fd, res->ai_addr, static_cast<int>(res->ai_addrlen));
    bool ok = (rc == 0);
    if (!ok) {
#ifdef _WIN32
        const bool inProgress = (::WSAGetLastError() == WSAEWOULDBLOCK);
#else
        const bool inProgress = (errno == EINPROGRESS);
#endif
        if (inProgress && WaitSocket(fd, true, timeoutMs) > 0) {
            int soErr = 0;
#ifdef _WIN32
            int len = static_cast<int>(sizeof(soErr));
            ::getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&soErr), &len);
#else
            socklen_t len = sizeof(soErr);
            ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &len);
#endif
            ok = (soErr == 0);
        }
    }

#ifdef _WIN32
    nonBlocking = 0;
    ::ioctlsocket(fd, FIONBIO, &nonBlocking);
#else
    ::fcntl(fd, F_SETFL, flags);
#endif
    freeaddrinfo(res);

    if (!ok) {
        CloseSocket(fd);
        err = "连接失败: " + host + ":" + portText;
        return false;
    }
    out = fd;
    return true;
}

} // namespace lrd

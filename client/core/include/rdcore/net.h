#pragma once

#include <cstdint>
#include <string>

/**
 * 跨平台 socket 兼容层。
 *
 * POSIX：直接使用 BSD socket；Windows：Winsock2（SOCKET 句柄、closesocket、
 * WSAStartup、毫秒级超时）。上层代码只使用本文件的 socket_t / kInvalidSocket /
 * CloseSocket / SetSocketTimeout / TcpConnect / WaitSocket，避免到处写 #ifdef。
 */

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace lrd {

#ifdef _WIN32
using socket_t = SOCKET;
constexpr socket_t kInvalidSocket = INVALID_SOCKET;
#else
using socket_t = int;
constexpr socket_t kInvalidSocket = -1;
#endif

/** 进程内网络初始化（Windows 上调用一次 WSAStartup；POSIX 为空操作）。 */
void EnsureNetInit();

/** 关闭 socket（Windows closesocket / POSIX close）。 */
int CloseSocket(socket_t s);

/** 设置收发超时（毫秒；0 表示不超时）。 */
void SetSocketTimeout(socket_t s, int timeoutMs);

/**
 * 等待 socket 就绪。
 * @return >0 就绪，0 超时，<0 错误。
 */
int WaitSocket(socket_t s, bool forWrite, int timeoutMs);

/**
 * 带超时的 TCP 连接（阻塞式 DNS 解析 + 非阻塞 connect + select 等待）。
 * 成功后 out 为已连接 socket，调用方负责 CloseSocket。
 */
bool TcpConnect(const std::string& host, uint16_t port, int timeoutMs,
                socket_t& out, std::string& err);

} // namespace lrd

#include "rdcore/ws_client.h"

#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstring>
#include <ctime>
#include <random>
#include <vector>

#include "rdcore/base64.h"
#include "rdcore/log.h"

#include <cctype>

namespace lrd {

namespace {

std::string RandomBytes(size_t n) {
    std::string s(n, '\0');
    FILE* f = std::fopen("/dev/urandom", "rb");
    if (f) {
        if (std::fread(s.data(), 1, n, f) != n) s.clear();
        std::fclose(f);
    }
    if (s.empty()) {
        std::mt19937 gen(static_cast<unsigned>(std::time(nullptr)));
        for (auto& c : s) c = static_cast<char>(gen());
    }
    return s;
}

std::string Lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

} // namespace

WsClient::~WsClient() { Close(); }

bool WsClient::Connect(const std::string& host, uint16_t port, const std::string& path,
                       int timeoutSec, std::string& err) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res) {
        err = "无法解析地址: " + host;
        return false;
    }
    m_fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (m_fd < 0) {
        freeaddrinfo(res);
        err = "socket() 失败";
        return false;
    }
    timeval tv{};
    tv.tv_sec = timeoutSec;
    setsockopt(m_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(m_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(m_fd, res->ai_addr, res->ai_addrlen) != 0) {
        freeaddrinfo(res);
        ::close(m_fd);
        m_fd = -1;
        err = "连接失败: " + host + ":" + std::to_string(port);
        return false;
    }
    freeaddrinfo(res);

    const std::string key = Base64Encode(
        reinterpret_cast<const uint8_t*>(RandomBytes(16).data()), 16);
    std::string req = "GET " + (path.empty() ? "/" : path) + " HTTP/1.1\r\n"
                      "Host: " + host + ":" + std::to_string(port) + "\r\n"
                      "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                      "Sec-WebSocket-Key: " + key + "\r\n"
                      "Sec-WebSocket-Version: 13\r\n\r\n";
    if (!SendAll(req)) {
        err = "发送升级请求失败";
        Close();
        return false;
    }

    // 读到 \r\n\r\n
    std::string resp;
    char buf[1024];
    while (resp.find("\r\n\r\n") == std::string::npos) {
        const ssize_t n = ::recv(m_fd, buf, sizeof(buf), 0);
        if (n <= 0) {
            err = "升级应答读取失败/超时";
            Close();
            return false;
        }
        resp.append(buf, static_cast<size_t>(n));
        if (resp.size() > 16384) break;
    }
    if (resp.rfind("HTTP/1.1 101", 0) != 0 && resp.rfind("HTTP/1.0 101", 0) != 0) {
        err = "升级被拒绝: " + resp.substr(0, resp.find("\r\n"));
        Close();
        return false;
    }
    LRI("WS 握手完成: %s:%u%s", host.c_str(), port, path.c_str());
    return true;
}

void WsClient::Close() {
    if (m_fd >= 0) {
        ::close(m_fd);
        m_fd = -1;
        if (m_closeCb) m_closeCb();
    }
}

bool WsClient::SendAll(const std::string& data) {
    size_t sent = 0;
    while (sent < data.size()) {
        const ssize_t n = ::send(m_fd, data.data() + sent, data.size() - sent, 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool WsClient::SendFrame(uint8_t opcode, const std::string& payload) {
    if (m_fd < 0) return false;
    const std::string mask = RandomBytes(4);
    std::string frame;
    frame.push_back(static_cast<char>(0x80 | opcode));   // FIN + opcode
    const size_t len = payload.size();
    if (len < 126) {
        frame.push_back(static_cast<char>(0x80 | len));   // 掩码位 + 长度
    } else if (len <= 0xFFFF) {
        frame.push_back(static_cast<char>(0x80 | 126));
        frame.push_back(static_cast<char>((len >> 8) & 0xFF));
        frame.push_back(static_cast<char>(len & 0xFF));
    } else {
        frame.push_back(static_cast<char>(0x80 | 127));
        for (int i = 7; i >= 0; --i)
            frame.push_back(static_cast<char>((static_cast<uint64_t>(len) >> (8 * i)) & 0xFF));
    }
    frame += mask;
    for (size_t i = 0; i < len; ++i)
        frame.push_back(payload[i] ^ mask[i % 4]);
    return SendAll(frame);
}

bool WsClient::SendBinary(const std::string& data) { return SendFrame(0x2, data); }

bool WsClient::SendPong(const std::string& echoPayload) { return SendFrame(0xA, echoPayload); }

void WsClient::Pump(int timeoutMs) {
    if (m_fd < 0) return;
    fd_set rset;
    FD_ZERO(&rset);
    FD_SET(m_fd, &rset);
    timeval tv{timeoutMs / 1000, (timeoutMs % 1000) * 1000};
    if (select(m_fd + 1, &rset, nullptr, nullptr, &tv) <= 0) return;

    char buf[16384];
    const ssize_t n = ::recv(m_fd, buf, sizeof(buf), 0);
    if (n <= 0) {
        Close();
        return;
    }
    m_rx.append(buf, static_cast<size_t>(n));

    // 逐帧解析（最小实现：不处理跨 TCP 包的半帧时丢弃，靠下一 Pump 继续）
    while (true) {
        if (m_rx.size() < 2) break;
        const uint8_t b0 = static_cast<uint8_t>(m_rx[0]);
        const uint8_t b1 = static_cast<uint8_t>(m_rx[1]);
        const bool masked = (b1 & 0x80) != 0;
        uint64_t len = b1 & 0x7F;
        size_t pos = 2;
        if (len == 126) {
            if (m_rx.size() < pos + 2) break;
            len = (static_cast<uint8_t>(m_rx[pos]) << 8) | static_cast<uint8_t>(m_rx[pos + 1]);
            pos += 2;
        } else if (len == 127) {
            if (m_rx.size() < pos + 8) break;
            len = 0;
            for (int i = 0; i < 8; ++i)
                len = (len << 8) | static_cast<uint8_t>(m_rx[pos + i]);
            pos += 8;
        }
        size_t maskLen = masked ? 4 : 0;
        if (m_rx.size() < pos + maskLen + len) break;   // 帧未收全
        std::string payload = m_rx.substr(pos + maskLen, len);
        if (masked) {
            const std::string mask = m_rx.substr(pos, 4);
            for (size_t i = 0; i < payload.size(); ++i)
                payload[i] ^= mask[i % 4];
        }
        m_rx.erase(0, pos + maskLen + static_cast<size_t>(len));

        const uint8_t opcode = b0 & 0x0F;
        if (opcode == 0x9) {          // ping → pong
            SendPong(payload);
            continue;
        }
        if (opcode == 0x8) {          // close
            Close();
            return;
        }
        if (opcode == 0x1 || opcode == 0x2) {
            if (m_messageCb) m_messageCb(payload, opcode == 0x2);
        }
        // 0xA pong / 分片续帧：忽略
    }
}

} // namespace lrd

#include "rdcore/ws_client.h"

#include <cctype>
#include <vector>

#ifdef RDCORE_TLS
#include <openssl/err.h>
#include <openssl/ssl.h>
#endif

#include "rdcore/base64.h"
#include "rdcore/log.h"
#include "rdcore/net.h"
#include "rdcore/random.h"

namespace lrd {

namespace {

std::string Lower(std::string s) {
    for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

} // namespace

WsClient::~WsClient() { Close(); }

bool WsClient::Connect(const std::string& host, uint16_t port, const std::string& path,
                       int timeoutSec, std::string& err, bool tls) {
    socket_t fd = kInvalidSocket;
    if (!TcpConnect(host, port, timeoutSec * 1000, fd, err)) return false;
    m_fd = fd;
    SetSocketTimeout(m_fd, timeoutSec * 1000);

    if (tls) {
#ifdef RDCORE_TLS
        SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
        if (ctx == nullptr) {
            err = "wss 上下文初始化失败";
            Close();
            return false;
        }
        SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, nullptr);
        SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
        SSL* ssl = SSL_new(ctx);
        if (ssl == nullptr) {
            SSL_CTX_free(ctx);
            err = "wss 会话初始化失败";
            Close();
            return false;
        }
        SSL_set_tlsext_host_name(ssl, host.c_str());
        SSL_set_fd(ssl, static_cast<int>(m_fd));
        if (SSL_connect(ssl) != 1) {
            unsigned long e = ERR_get_error();
            char ebuf[128] = {};
            if (e != 0) ERR_error_string_n(e, ebuf, sizeof(ebuf));
            err = std::string("wss 握手失败") + (ebuf[0] ? std::string("：") + ebuf : "");
            ERR_clear_error();
            SSL_free(ssl);
            SSL_CTX_free(ctx);
            Close();
            return false;
        }
        m_ssl = ssl;
        m_sslCtx = ctx;
#else
        err = "此构建未启用 wss（需 RDCORE_TLS=ON）";
        Close();
        return false;
#endif
    }

    const std::vector<uint8_t> nonce = RandomBytes(16);
    const std::string key = Base64Encode(nonce.data(), nonce.size());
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
        const int n = RecvSome(buf, static_cast<int>(sizeof(buf)));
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
#ifdef RDCORE_TLS
    if (m_ssl != nullptr) {
        SSL_shutdown(m_ssl);
        SSL_free(m_ssl);
        m_ssl = nullptr;
    }
    if (m_sslCtx != nullptr) {
        SSL_CTX_free(m_sslCtx);
        m_sslCtx = nullptr;
    }
#endif
    if (m_fd != kInvalidSocket) {
        CloseSocket(m_fd);
        m_fd = kInvalidSocket;
        if (m_closeCb) m_closeCb();
    }
}

bool WsClient::SendAll(const std::string& data) {
    size_t sent = 0;
    while (sent < data.size()) {
        int n = 0;
#ifdef RDCORE_TLS
        if (m_ssl != nullptr) {
            n = SSL_write(m_ssl, data.data() + sent,
                          static_cast<int>(data.size() - sent));
        } else
#endif
        {
            n = ::send(m_fd, data.data() + sent,
                       static_cast<int>(data.size() - sent), 0);
        }
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

int WsClient::RecvSome(char* buf, int len) {
#ifdef RDCORE_TLS
    if (m_ssl != nullptr) return SSL_read(m_ssl, buf, len);
#endif
    return ::recv(m_fd, buf, len, 0);
}

bool WsClient::SendFrame(uint8_t opcode, const std::string& payload) {
    if (m_fd == kInvalidSocket) return false;
    const std::vector<uint8_t> mask = RandomBytes(4);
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
    frame += std::string(mask.begin(), mask.end());
    for (size_t i = 0; i < len; ++i)
        frame.push_back(static_cast<char>(payload[i] ^ static_cast<char>(mask[i % 4])));
    return SendAll(frame);
}

bool WsClient::SendBinary(const std::string& data) { return SendFrame(0x2, data); }

bool WsClient::SendPong(const std::string& echoPayload) { return SendFrame(0xA, echoPayload); }

void WsClient::Pump(int timeoutMs) {
    if (m_fd == kInvalidSocket) return;
    if (WaitSocket(m_fd, false, timeoutMs) <= 0) {
        // TLS 可能已有解密后数据待读：WANT_READ 时 ssl_read 仍可返回数据，
        // 但 wait 超时说明无新数据，直接返回即可
        return;
    }

    char buf[16384];
    const int n = RecvSome(buf, static_cast<int>(sizeof(buf)));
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

#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "rdcore/net.h"

struct ssl_st;
struct ssl_ctx_st;

namespace lrd {

/**
 * 极简 WebSocket 客户端（RFC6455）：文本/二进制帧、客户端掩码、ping/pong。
 * 阻塞模型：Connect 后由调用方循环 Pump(timeoutMs) 收帧；Send 从任意线程可用
 * （M1/M2 单后台线程使用，不加锁）。
 */
class WsClient {
public:
    using MessageCb = std::function<void(const std::string& data, bool binary)>;
    using CloseCb = std::function<void()>;

    ~WsClient();

    /** 连接 ws(s)://host:port<path>；tls=true 走 OpenSSL（wss） */
    bool Connect(const std::string& host, uint16_t port, const std::string& path,
                 int timeoutSec, std::string& err, bool tls = false);
    void Close();

    bool IsOpen() const { return m_fd != kInvalidSocket; }

    /** 收帧泵：阻塞至多 timeoutMs，处理到的帧经回调交付；连接关闭时触发 onClosed */
    void Pump(int timeoutMs);

    bool SendBinary(const std::string& data);
    bool SendPong(const std::string& echoPayload);

    void OnMessage(MessageCb cb) { m_messageCb = std::move(cb); }
    void OnClosed(CloseCb cb) { m_closeCb = std::move(cb); }

private:
    bool SendFrame(uint8_t opcode, const std::string& payload);
    bool SendAll(const std::string& data);
    bool ReadAll(std::string& out, size_t n);
    int RecvSome(char* buf, int len);

    socket_t m_fd = kInvalidSocket;
    ssl_st* m_ssl = nullptr;
    ssl_ctx_st* m_sslCtx = nullptr;
    std::string m_rx;            // 未解析完的接收缓冲
    MessageCb m_messageCb;
    CloseCb m_closeCb;
};

} // namespace lrd

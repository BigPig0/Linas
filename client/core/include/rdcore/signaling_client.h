#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "rdcore/net.h"

namespace lrd {

struct SignalingConfig {
    std::string serverHost = "127.0.0.1";
    uint16_t serverPort = 21116;
    std::string id;                 // 持久化的设备 ID（非空，长度 6..253）
    std::vector<uint8_t> uuid;      // 16 字节设备标识
    std::vector<uint8_t> pk;        // 32 字节公钥（M0 占位）
};

enum class SignalingState {
    Idle,          // 未启动
    Registering,   // RegisterPeer 已发出，等待应答 / key 未确认
    RegisterPk,    // 服务端要求补发 RegisterPk（已发出，等待 OK）
    KeyConfirmed,  // key 已确认，进入周期心跳（管理页「发现」可见）
    Error,         // 不可恢复错误（uuid 不匹配等）
};

/**
 * rendezvous UDP 信令客户端（对齐 Linas 服务端 rendezvous_udp.cpp 的语义）：
 *
 *   RegisterPeer ──► 应答 request_pk=true ──► RegisterPk ──► OK = key 已确认
 *        ▲                                        │
 *        └────────── 确认后 30s 周期心跳 ◄────────┘（未确认期间 10s 重试 RegisterPk）
 *
 * 心跳会刷新服务端 rdesk_peer.last_seen（管理页「发现」标签的在线判据）。
 */
class SignalingClient {
public:
    using StateCb = std::function<void(SignalingState state, const std::string& info)>;

    ~SignalingClient();

    bool Start(const SignalingConfig& cfg, std::string& err);
    void Stop();
    bool Running() const { return m_running; }

    void SetStateCallback(StateCb cb) { m_stateCb = std::move(cb); }

private:
    void RunLoop();
    bool SendRegisterPeer(std::string& err);
    bool SendRegisterPk(std::string& err);
    void SetState(SignalingState st, const std::string& info = {});

    SignalingConfig m_cfg;
    socket_t m_fd = kInvalidSocket;
    sockaddr_in m_addr{};
    std::atomic<bool> m_running{false};
    std::thread m_thread;
    StateCb m_stateCb;
};

} // namespace lrd

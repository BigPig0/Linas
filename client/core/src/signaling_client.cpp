#include "rdcore/signaling_client.h"

#include <cstring>
#include <ctime>

#include <pb_decode.h>
#include <pb_encode.h>

#include "rdcore/log.h"
#include "rdcore/net.h"
#include "rendezvous.pb.h"

namespace lrd {

namespace {

constexpr int kRecvTimeoutMs = 500;
constexpr int kRegPeerIntervalSec = 30;   // key 确认后的心跳间隔
constexpr int kRegPkRetrySec = 10;        // key 未确认时的 RegisterPk 重试间隔
                                          // （服务端频控：6s 窗口 >2 次拒绝，10s 安全）
constexpr size_t kMaxDatagram = 2048;

bool EncodeRegisterPeer(const std::string& id, std::string& out, std::string& err) {
    hbb_RendezvousMessage msg = hbb_RendezvousMessage_init_default;
    msg.which_payload = hbb_RendezvousMessage_register_peer_tag;
    std::snprintf(msg.payload.register_peer.id, sizeof(msg.payload.register_peer.id), "%s",
                  id.c_str());
    uint8_t buf[512];
    pb_ostream_t os = pb_ostream_from_buffer(buf, sizeof(buf));
    if (!pb_encode(&os, hbb_RendezvousMessage_fields, &msg)) {
        err = "pb_encode(RegisterPeer) 失败";
        return false;
    }
    out.assign(reinterpret_cast<char*>(buf), os.bytes_written);
    return true;
}

bool EncodeRegisterPk(const SignalingConfig& cfg, std::string& out, std::string& err) {
    hbb_RendezvousMessage msg = hbb_RendezvousMessage_init_default;
    msg.which_payload = hbb_RendezvousMessage_register_pk_tag;
    auto& rp = msg.payload.register_pk;
    std::snprintf(rp.id, sizeof(rp.id), "%s", cfg.id.c_str());
    rp.uuid.size = static_cast<pb_size_t>(cfg.uuid.size() < sizeof(rp.uuid.bytes)
                                             ? cfg.uuid.size()
                                             : sizeof(rp.uuid.bytes));
    std::memcpy(rp.uuid.bytes, cfg.uuid.data(), rp.uuid.size);
    rp.pk.size = static_cast<pb_size_t>(cfg.pk.size() < sizeof(rp.pk.bytes)
                                            ? cfg.pk.size()
                                            : sizeof(rp.pk.bytes));
    std::memcpy(rp.pk.bytes, cfg.pk.data(), rp.pk.size);
    uint8_t buf[512];
    pb_ostream_t os = pb_ostream_from_buffer(buf, sizeof(buf));
    if (!pb_encode(&os, hbb_RendezvousMessage_fields, &msg)) {
        err = "pb_encode(RegisterPk) 失败";
        return false;
    }
    out.assign(reinterpret_cast<char*>(buf), os.bytes_written);
    return true;
}

// 应答分类：0=无法识别 1=RegisterPeerResponse 2=RegisterPkResponse
int DecodeReply(const uint8_t* data, size_t len, bool& requestPk, int& result) {
    hbb_RendezvousMessage msg = hbb_RendezvousMessage_init_default;
    pb_istream_t in = pb_istream_from_buffer(data, len);
    if (!pb_decode(&in, hbb_RendezvousMessage_fields, &msg)) return 0;
    if (msg.which_payload == hbb_RendezvousMessage_register_peer_response_tag) {
        requestPk = msg.payload.register_peer_response.request_pk;
        return 1;
    }
    if (msg.which_payload == hbb_RendezvousMessage_register_pk_response_tag) {
        result = static_cast<int>(msg.payload.register_pk_response.result);
        return 2;
    }
    return 0;
}

} // namespace

SignalingClient::~SignalingClient() { Stop(); }

bool SignalingClient::Start(const SignalingConfig& cfg, std::string& err) {
    if (m_running) {
        err = "已在运行";
        return false;
    }
    if (cfg.id.empty() || cfg.uuid.size() != 16 || cfg.pk.size() != 32) {
        err = "配置不完整（id/uuid/pk）";
        return false;
    }
    m_cfg = cfg;

    EnsureNetInit();
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    const std::string port = std::to_string(cfg.serverPort);
    if (getaddrinfo(cfg.serverHost.c_str(), port.c_str(), &hints, &res) != 0 || !res) {
        err = "解析服务器地址失败: " + cfg.serverHost;
        return false;
    }
    m_fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (m_fd == kInvalidSocket) {
        freeaddrinfo(res);
        err = "socket() 失败";
        return false;
    }
    std::memcpy(&m_addr, res->ai_addr, sizeof(sockaddr_in));
    freeaddrinfo(res);

    SetSocketTimeout(m_fd, kRecvTimeoutMs);

    m_running = true;
    m_thread = std::thread([this] { RunLoop(); });
    return true;
}

void SignalingClient::Stop() {
    if (!m_running) return;
    m_running = false;
    if (m_thread.joinable()) m_thread.join();
    if (m_fd != kInvalidSocket) {
        CloseSocket(m_fd);
        m_fd = kInvalidSocket;
    }
    SetState(SignalingState::Idle);
}

void SignalingClient::SetState(SignalingState st, const std::string& info) {
    if (m_stateCb) m_stateCb(st, info);
}

bool SignalingClient::SendRegisterPeer(std::string& err) {
    std::string data;
    if (!EncodeRegisterPeer(m_cfg.id, data, err)) return false;
    const int n = sendto(m_fd, data.data(), static_cast<int>(data.size()), 0,
                         reinterpret_cast<const sockaddr*>(&m_addr),
                         static_cast<int>(sizeof(m_addr)));
    return n >= 0;
}

bool SignalingClient::SendRegisterPk(std::string& err) {
    std::string data;
    if (!EncodeRegisterPk(m_cfg, data, err)) return false;
    const int n = sendto(m_fd, data.data(), static_cast<int>(data.size()), 0,
                         reinterpret_cast<const sockaddr*>(&m_addr),
                         static_cast<int>(sizeof(m_addr)));
    return n >= 0;
}

void SignalingClient::RunLoop() {
    bool confirmed = false;
    std::time_t nextRegPeer = 0;
    std::time_t nextRegPk = 0;
    std::string err;
    SetState(SignalingState::Registering);

    while (m_running) {
        const std::time_t now = std::time(nullptr);
        if (!confirmed) {
            if (now >= nextRegPeer) {
                if (SendRegisterPeer(err)) {
                    SetState(SignalingState::Registering, "RegisterPeer 已发送");
                } else {
                    LRW("发送 RegisterPeer 失败: %s", err.c_str());
                }
                nextRegPeer = now + 5;
            }
            if (now >= nextRegPk) {
                if (SendRegisterPk(err)) {
                    SetState(SignalingState::RegisterPk, "RegisterPk 已发送（等待 OK）");
                } else {
                    LRW("发送 RegisterPk 失败: %s", err.c_str());
                }
                nextRegPk = now + kRegPkRetrySec;
            }
        } else if (now >= nextRegPeer) {
            SendRegisterPeer(err);   // 周期心跳：刷新 last_seen（管理页「发现」）
            nextRegPeer = now + kRegPeerIntervalSec;
        }

        uint8_t buf[kMaxDatagram];
        for (;;) {
            sockaddr_in from{};
            int flen = static_cast<int>(sizeof(from));
            const int n = recvfrom(m_fd, reinterpret_cast<char*>(buf),
                                   static_cast<int>(sizeof(buf)), 0,
                                   reinterpret_cast<sockaddr*>(&from), &flen);
            if (n <= 0) break;   // 超时 / 错误：回到外层推进定时器

            bool requestPk = false;
            int result = 0;
            const int kind = DecodeReply(buf, static_cast<size_t>(n), requestPk, result);
            if (kind == 1) {
                if (requestPk) {
                    // 服务端要求补发 RegisterPk（首次注册 / 服务端内存缺失）
                    nextRegPk = now;
                } else if (!confirmed) {
                    confirmed = true;
                    nextRegPeer = now;
                    SetState(SignalingState::KeyConfirmed, "key 已确认，进入周期心跳");
                }
            } else if (kind == 2) {
                if (result == static_cast<int>(hbb_RegisterPkResponse_Result_OK)) {
                    if (!confirmed) {
                        confirmed = true;
                        nextRegPeer = now;
                        SetState(SignalingState::KeyConfirmed, "key 已确认，进入周期心跳");
                    }
                } else if (result ==
                           static_cast<int>(hbb_RegisterPkResponse_Result_TOO_FREQUENT)) {
                    LRW("RegisterPk 频控（TOO_FREQUENT），放宽重试间隔");
                    nextRegPk = now + kRegPkRetrySec * 2;
                } else if (result ==
                           static_cast<int>(hbb_RegisterPkResponse_Result_UUID_MISMATCH)) {
                    LRE("uuid 不匹配（本地配置与服务器记录不一致），停止信令");
                    SetState(SignalingState::Error, "uuid 不匹配：删除配置文件重试会生成新身份");
                    return;
                } else {
                    LRW("RegisterPk 失败: result=%d", result);
                    nextRegPk = now + kRegPkRetrySec;
                }
            }
            if (!m_running) break;
        }
    }
}

} // namespace lrd

#include "rdcore/rdesk_link.h"

#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstring>
#include <ctime>
#include <random>

#include <pb_decode.h>
#include <pb_encode.h>

#include "rdcore/log.h"
#include "rdcore/random.h"
#include "rdcore/ws_client.h"
#include "rendezvous.pb.h"

namespace lrd {

namespace {

constexpr size_t kMaxDatagram = 2048;

hbb_RendezvousMessage NewMsg() {
    hbb_RendezvousMessage m;
    std::memset(&m, 0, sizeof(m));
    return m;
}

/** BytesCodec 变长头分帧（hbb_common bytes_codec 移植，与服务端 proto_wire.h 一致） */
std::string FrameEncode(const std::string& payload) {
    std::string out;
    const size_t len = payload.size();
    if (len <= 0x3F) {
        out.push_back(static_cast<char>(static_cast<uint8_t>(len << 2)));
    } else if (len <= 0x3FFF) {
        const uint16_t h = static_cast<uint16_t>((len << 2) | 0x1);
        out.push_back(static_cast<char>(h & 0xFF));
        out.push_back(static_cast<char>((h >> 8) & 0xFF));
    } else if (len <= 0x3FFFFF) {
        const uint32_t h = static_cast<uint32_t>(len << 2) | 0x2;
        out.push_back(static_cast<char>(h & 0xFF));
        out.push_back(static_cast<char>((h >> 8) & 0xFF));
        out.push_back(static_cast<char>((h >> 16) & 0xFF));
    } else {
        return {};
    }
    out += payload;
    return out;
}

/** RFC4122 v4 字符串 uuid（36 字符），与服务端 ws_signaling 的 MakeUuid 一致 */
std::string MakeUuid36() {
    static const char* kHex = "0123456789abcdef";
    const std::vector<uint8_t> raw = RandomBytes(16);
    if (raw.size() != 16) return {};
    std::string s;
    for (int i = 0; i < 16; ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) s.push_back('-');
        uint8_t c = raw[i];
        if (i == 6) c = static_cast<uint8_t>((c & 0x0F) | 0x40);   // version 4
        if (i == 8) c = static_cast<uint8_t>((c & 0x3F) | 0x80);   // variant
        s.push_back(kHex[(c >> 4) & 0xF]);
        s.push_back(kHex[c & 0xF]);
    }
    return s;
}

bool EncodeRequestRelay(const std::string& id, const std::string& uuid,
                        const std::string& licenceKey, std::string& out) {
    hbb_RendezvousMessage msg = NewMsg();
    msg.which_payload = hbb_RendezvousMessage_request_relay_tag;
    auto& rf = msg.payload.request_relay;
    std::snprintf(rf.id, sizeof(rf.id), "%s", id.c_str());
    std::snprintf(rf.uuid, sizeof(rf.uuid), "%s", uuid.c_str());
    if (!licenceKey.empty())
        std::snprintf(rf.licence_key, sizeof(rf.licence_key), "%s", licenceKey.c_str());
    uint8_t buf[1024];
    pb_ostream_t os = pb_ostream_from_buffer(buf, sizeof(buf));
    if (!pb_encode(&os, hbb_RendezvousMessage_fields, &msg)) return false;
    out.assign(reinterpret_cast<const char*>(buf), os.bytes_written);
    return true;
}

bool TcpConnect(const std::string& host, uint16_t port, int timeoutSec, int& fdOut,
                std::string& err) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res) {
        err = "无法解析中继地址: " + host;
        return false;
    }
    const int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        err = "socket() 失败";
        return false;
    }
    timeval tv{};
    tv.tv_sec = timeoutSec;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    if (connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
        freeaddrinfo(res);
        ::close(fd);
        err = "连接中继失败: " + host + ":" + std::to_string(port);
        return false;
    }
    freeaddrinfo(res);
    fdOut = fd;
    return true;
}

} // namespace

bool RdeskLink::ConnectRelay(const std::string& signalingHost, uint16_t signalingPort,
                             const std::string& peerId, const std::string& serverKey,
                             int timeoutSec, RdeskRelayResult& out) {
    m_licenceKey = serverKey;

    // ---- 1) WS 信令（21118 直连；无 Origin ⇒ RelayResponse 给 native 中继地址）----
    WsClient ws;
    std::string err;
    if (!ws.Connect(signalingHost, signalingPort, "/ws/id", timeoutSec, err)) {
        out.error = "信令 WS 连接失败: " + err;
        return false;
    }

    const std::string uuid = MakeUuid36();
    std::string payload;
    if (!EncodeRequestRelay(peerId, uuid, serverKey, payload)) {
        out.error = "编码 RequestRelay 失败";
        return false;
    }
    if (!ws.SendBinary(payload)) {
        out.error = "发送 RequestRelay 失败";
        return false;
    }
    LRI("[rdesk] 已发送 RequestRelay: 目标 %s uuid=%s", peerId.c_str(), uuid.c_str());

    // ---- 2) 等 RelayResponse（或失败应答）----
    bool got = false;
    ws.OnMessage([&](const std::string& data, bool binary) {
        if (!binary || got) return;
        hbb_RendezvousMessage msg = NewMsg();
        pb_istream_t in = pb_istream_from_buffer(
            reinterpret_cast<const uint8_t*>(data.data()), data.size());
        if (!pb_decode(&in, hbb_RendezvousMessage_fields, &msg)) return;
        if (msg.which_payload == hbb_RendezvousMessage_relay_response_tag) {
            const auto& rr = msg.payload.relay_response;
            out.uuid = rr.uuid;
            out.relayHost = rr.relay_server;
            out.version = rr.version;
            if (rr.which_payload == hbb_RelayResponse_pk_tag)
                out.signedPk.assign(rr.payload.pk.bytes, rr.payload.pk.bytes + rr.payload.pk.size);
            // relay_server 形如 "host:port" 或 "host"（默认 21117）
            const std::string rs = rr.relay_server;
            const size_t colon = rs.rfind(':');
            if (colon != std::string::npos) {
                out.relayHost = rs.substr(0, colon);
                out.relayPort = static_cast<uint16_t>(std::stoi(rs.substr(colon + 1)));
            } else {
                out.relayHost = rs;
                out.relayPort = 21117;
            }
            got = true;
        } else if (msg.which_payload == hbb_RendezvousMessage_punch_hole_response_tag) {
            out.error = "连接被拒（failure=" +
                        std::to_string(msg.payload.punch_hole_response.failure) + "）";
            got = true;
        }
    });
    const std::time_t deadline = std::time(nullptr) + timeoutSec;
    while (!got && ws.IsOpen() && std::time(nullptr) < deadline) ws.Pump(300);
    if (!got) {
        out.error = out.error.empty() ? "等待 RelayResponse 超时" : out.error;
        return false;
    }
    if (out.relayHost.empty() || out.relayPort == 0) {
        out.error = "RelayResponse 缺少中继地址";
        return false;
    }
    ws.Close();
    LRI("[rdesk] RelayResponse: relay=%s:%u version=%s pk=%zu 字节", out.relayHost.c_str(),
        out.relayPort, out.version.c_str(), out.signedPk.size());

    // ---- 3) 挂中继（首帧 RequestRelay，id 留空 = 请求方侧）----
    m_relayHost = out.relayHost;
    m_relayPort = out.relayPort;
    if (!TcpConnect(m_relayHost, m_relayPort, timeoutSec, m_relayFd, err)) {
        out.error = err;
        return false;
    }
    std::string attach;
    if (!EncodeRequestRelay("", uuid, m_licenceKey, attach)) {
        out.error = "编码中继首帧失败";
        CloseRelay();
        return false;
    }
    if (!SendFrame(FrameEncode(attach))) {
        out.error = "发送中继首帧失败";
        CloseRelay();
        return false;
    }
    out.ok = true;
    LRI("[rdesk] 中继已挂载: %s:%u uuid=%s（等待被控端配对…）", m_relayHost.c_str(),
        m_relayPort, uuid.c_str());
    return true;
}

bool RdeskLink::SendFrame(const std::string& frame) {
    if (m_relayFd < 0) return false;
    size_t sent = 0;
    while (sent < frame.size()) {
        const ssize_t n = ::send(m_relayFd, frame.data() + sent, frame.size() - sent, 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool RdeskLink::PumpSession(int timeoutMs) {
    if (m_relayFd < 0) return false;
    fd_set rset;
    FD_ZERO(&rset);
    FD_SET(m_relayFd, &rset);
    timeval tv{timeoutMs / 1000, (timeoutMs % 1000) * 1000};
    if (select(m_relayFd + 1, &rset, nullptr, nullptr, &tv) <= 0) return true;

    char buf[16384];
    const ssize_t n = ::recv(m_relayFd, buf, sizeof(buf), 0);
    if (n <= 0) {
        LRI("[rdesk] 会话通道关闭");
        CloseRelay();
        if (m_frameCb) m_frameCb({});
        return false;
    }
    m_relayBuf.append(buf, static_cast<size_t>(n));

    // BytesCodec 逐帧提取（与服务端 proto_wire.h FrameParser 一致）
    while (!m_relayBuf.empty()) {
        const uint8_t b0 = static_cast<uint8_t>(m_relayBuf[0]);
        const size_t headLen = (b0 & 0x3) + 1;
        if (m_relayBuf.size() < headLen) break;
        size_t len = 0;
        for (size_t i = 0; i < headLen; ++i)
            len |= static_cast<size_t>(static_cast<uint8_t>(m_relayBuf[i])) << (8 * i);
        len >>= 2;
        if (len > 0x3FFFFFFFu) {
            LRW("[rdesk] 会话帧长度非法（%zu），清空缓冲", len);
            m_relayBuf.clear();
            break;
        }
        if (m_relayBuf.size() < headLen + len) break;   // 未收全
        const std::string frame = m_relayBuf.substr(headLen, len);
        m_relayBuf.erase(0, headLen + len);
        if (m_frameCb && !frame.empty()) m_frameCb(frame);
    }
    return true;
}

void RdeskLink::CloseRelay() {
    if (m_relayFd >= 0) {
        ::close(m_relayFd);
        m_relayFd = -1;
    }
    m_relayBuf.clear();
}

void RdeskLink::Close() { CloseRelay(); }

} // namespace lrd

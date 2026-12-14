#include "rdcore/rdesk_link.h"

#include <cctype>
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

namespace {

constexpr size_t kMaxDatagram = 2048;

hbb_RendezvousMessage NewMsg() {
    hbb_RendezvousMessage m;
    std::memset(&m, 0, sizeof(m));
    return m;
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

bool EncodeRequestRelay(const std::string& id, const std::string& uuid, std::string& out) {
    hbb_RendezvousMessage msg = NewMsg();
    msg.which_payload = hbb_RendezvousMessage_request_relay_tag;
    auto& rf = msg.payload.request_relay;
    std::snprintf(rf.id, sizeof(rf.id), "%s", id.c_str());
    std::snprintf(rf.uuid, sizeof(rf.uuid), "%s", uuid.c_str());
    uint8_t buf[1024];
    pb_ostream_t os = pb_ostream_from_buffer(buf, sizeof(buf));
    if (!pb_encode(&os, hbb_RendezvousMessage_fields, &msg)) return false;
    out.assign(reinterpret_cast<const char*>(buf), os.bytes_written);
    return true;
}


} // namespace

bool RdeskLink::ConnectRelay(const std::string& signalingHost, uint16_t signalingPort,
                             const std::string& signalingPrefix,
                             const std::string& peerId, const std::string& linasToken,
                             int timeoutSec, bool tls, RdeskRelayResult& out) {
    // token 做 URL 百分号编码（保守集合：仅字母数字与 -_. 保留）
    auto urlEnc = [](const std::string& v) {
        static const char* hex = "0123456789ABCDEF";
        std::string o;
        for (char c : v) {
            if (std::isalnum(static_cast<unsigned char>(c)) ||
                c == '-' || c == '_' || c == '.' )
                o.push_back(c);
            else {
                o.push_back('%');
                o.push_back(hex[(static_cast<unsigned char>(c) >> 4) & 0xF]);
                o.push_back(hex[static_cast<unsigned char>(c) & 0xF]);
            }
        }
        return o;
    };
    const std::string prefix = (!signalingPrefix.empty() && signalingPrefix.front() == '/')
                                   ? signalingPrefix : "/" + signalingPrefix;

    // ---- 1) WS 信令（主 HTTP 端口，Linas 令牌鉴权）----
    WsClient ws;
    std::string err;
    if (!ws.Connect(signalingHost, signalingPort,
                    prefix + "/ws/id?token=" + urlEnc(linasToken), timeoutSec, err, tls)) {
        out.error = "信令 WS 连接失败: " + err;
        return false;
    }

    const std::string uuid = MakeUuid36();
    std::string payload;
    if (!EncodeRequestRelay(peerId, uuid, payload)) {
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
            out.version = rr.version;
            if (rr.which_payload == hbb_RelayResponse_pk_tag)
                out.signedPk.assign(rr.payload.pk.bytes, rr.payload.pk.bytes + rr.payload.pk.size);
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
    ws.Close();
    LRI("[rdesk] RelayResponse: uuid=%s version=%s pk=%zu 字节（中继走 WS 桥）",
        out.uuid.c_str(), out.version.c_str(), out.signedPk.size());

    // ---- 3) 挂中继：WS 桥（同端点 /ws/relay），首条二进制消息 = RequestRelay
    //          （id 留空 = 请求方侧；uuid 即能力令牌，无 licence_key）----
    m_relayClosed = false;
    if (!m_relayWs.Connect(signalingHost, signalingPort,
                           prefix + "/ws/relay?token=" + urlEnc(linasToken),
                           timeoutSec, err, tls)) {
        out.error = "中继 WS 连接失败: " + err;
        return false;
    }
    std::string attach;
    if (!EncodeRequestRelay("", uuid, attach)) {
        out.error = "编码中继首帧失败";
        CloseRelay();
        return false;
    }
    if (!m_relayWs.SendBinary(attach)) {
        out.error = "发送中继首帧失败";
        CloseRelay();
        return false;
    }
    // 桥按块转发会话字节流 → 喂给帧解析器，逐帧回调会话层
    m_relayWs.OnMessage([this](const std::string& data, bool binary) {
        if (!binary) return;
        m_relayBuf.append(data);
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
    });
    m_relayWs.OnClosed([this]() {
        LRI("[rdesk] 会话通道关闭");
        m_relayClosed = true;
        if (m_frameCb) m_frameCb({});
    });
    out.ok = true;
    LRI("[rdesk] 中继已挂载（WS 桥） uuid=%s（等待被控端配对…）", uuid.c_str());
    return true;
}

bool RdeskLink::SendFrame(const std::string& frame) {
    if (!m_relayWs.IsOpen()) return false;
    std::lock_guard<std::mutex> lk(m_txLock);
    return m_relayWs.SendBinary(FrameEncode(frame));
}

bool RdeskLink::PumpSession(int timeoutMs) {
    if (!m_relayWs.IsOpen()) return false;
    m_relayWs.Pump(timeoutMs);
    return !m_relayClosed;
}

void RdeskLink::CloseRelay() {
    m_relayWs.Close();
    m_relayBuf.clear();
}

void RdeskLink::Close() { CloseRelay(); }

} // namespace lrd

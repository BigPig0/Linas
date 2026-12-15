#include "rdcore/rdesk_session.h"

#include <cstring>
#include <ctime>

#include <pb_decode.h>
#include <pb_encode.h>

#include "rdcore/log.h"
#include "rdcore/sha256.h"
#include "message.pb.h"

namespace lrd {

namespace {

constexpr size_t kMaxMsg = 4096;

hbb_Message NewMsg() {
    hbb_Message m;
    std::memset(&m, 0, sizeof(m));
    return m;
}

// LoginRequest.password 是 pb_callback_t：编码回调（单次 pb_encode_string）
bool EncodePasswordCallback(pb_ostream_t* stream, const pb_field_t* field, void* const* arg) {
    const auto* bytes = static_cast<const std::vector<uint8_t>*>(*arg);
    if (!pb_encode_tag_for_field(stream, field)) return false;
    return pb_encode_string(stream, bytes->data(), bytes->size());
}

/** 网页引擎 Yu(parts)：sha256(concat)；字符串按 UTF-8 字节 */
std::vector<uint8_t> Yu(const std::vector<std::vector<uint8_t>>& parts) {
    Sha256 h;
    for (const auto& p : parts) h.update(p);
    return h.digest();
}

// ---- 视频帧手工解析（只走 Message.video_frame 这一支）----
// nanopb 生成的 EncodedVideoFrame.data / EncodedVideoFrames.frames 是回调字段，
// 默认解码会整段跳过；这里直接按 protobuf 线格式定位 vp8s.frames，避免改 proto。

struct PbField {
    uint32_t number = 0;
    uint32_t wire = 0;
    const uint8_t* sub = nullptr;   // wire==2 时的负载
    size_t subLen = 0;
    uint64_t value = 0;             // wire==0 时的整数
};

bool ReadVarint(const uint8_t*& p, const uint8_t* end, uint64_t& out) {
    uint64_t v = 0;
    int shift = 0;
    while (p < end && shift < 64) {
        const uint8_t b = *p++;
        v |= static_cast<uint64_t>(b & 0x7F) << shift;
        if ((b & 0x80) == 0) {
            out = v;
            return true;
        }
        shift += 7;
    }
    return false;
}

bool NextField(const uint8_t*& p, const uint8_t* end, PbField& f) {
    uint64_t key = 0;
    if (!ReadVarint(p, end, key)) return false;
    f = PbField{};
    f.number = static_cast<uint32_t>(key >> 3);
    f.wire = static_cast<uint32_t>(key & 7);
    switch (f.wire) {
    case 0: return ReadVarint(p, end, f.value);
    case 1:
        if (end - p < 8) return false;
        p += 8;
        return true;
    case 2: {
        uint64_t len = 0;
        if (!ReadVarint(p, end, len)) return false;
        if (len > static_cast<uint64_t>(end - p)) return false;
        f.sub = p;
        f.subLen = static_cast<size_t>(len);
        p += len;
        return true;
    }
    case 5:
        if (end - p < 4) return false;
        p += 4;
        return true;
    default:
        return false;   // 3/4 组已废弃，直接放弃这条消息
    }
}

constexpr size_t kMaxPacketBytes = 8u << 20;   // 单个编码帧上限（防异常长度）
constexpr size_t kMaxPacketsPerMsg = 256;

struct RawVideoPacket {
    std::vector<uint8_t> data;
    bool key = false;
    int64_t pts = 0;
};

void ParseEncodedFrame(const uint8_t* p, const uint8_t* end,
                       std::vector<RawVideoPacket>& out) {
    RawVideoPacket pkt;
    PbField f;
    while (p < end && NextField(p, end, f)) {
        if (f.number == hbb_EncodedVideoFrame_data_tag && f.wire == 2) {
            if (f.subLen > kMaxPacketBytes) return;
            pkt.data.assign(f.sub, f.sub + f.subLen);
        } else if (f.number == hbb_EncodedVideoFrame_key_tag && f.wire == 0) {
            pkt.key = f.value != 0;
        } else if (f.number == hbb_EncodedVideoFrame_pts_tag && f.wire == 0) {
            pkt.pts = static_cast<int64_t>(f.value);
        }
    }
    if (!pkt.data.empty() && out.size() < kMaxPacketsPerMsg) out.push_back(std::move(pkt));
}

/** 解析 Message(6=video_frame) → VideoFrame(12=vp8s) → EncodedVideoFrames(1=frames[])，
 *  返回 display 序号。 */
int ParseVp8Frames(const std::string& payload, std::vector<RawVideoPacket>& out) {
    int display = 0;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(payload.data());
    const uint8_t* end = p + payload.size();
    PbField f;
    while (p < end && NextField(p, end, f)) {
        if (f.number != hbb_Message_video_frame_tag || f.wire != 2) continue;
        const uint8_t* v = f.sub;
        const uint8_t* vend = f.sub + f.subLen;
        PbField vf;
        while (v < vend && NextField(v, vend, vf)) {
            if (vf.number == hbb_VideoFrame_display_tag && vf.wire == 0) {
                display = static_cast<int>(vf.value);
            } else if (vf.number == hbb_VideoFrame_vp8s_tag && vf.wire == 2) {
                const uint8_t* q = vf.sub;
                const uint8_t* qend = vf.sub + vf.subLen;
                PbField ff;
                while (q < qend && NextField(q, qend, ff)) {
                    if (ff.number == 1 && ff.wire == 2)   // EncodedVideoFrames.frames[]
                        ParseEncodedFrame(ff.sub, ff.sub + ff.subLen, out);
                }
            }
        }
    }
    return display;
}

} // namespace

bool RdeskSession::Start(RdeskLink& link, const std::string& peerId,
                         const std::string& credHashB64, const std::string& typedPassword,
                         const std::string& myId, std::string& err) {
    m_link = &link;
    m_peerId = peerId;
    m_myId = myId;

    if (!credHashB64.empty()) {
        // e0 = sodium from_base64(ORIGINAL)
        static const char* table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        int8_t rev[256];
        std::memset(rev, -1, sizeof(rev));
        for (int i = 0; i < 64; ++i) rev[static_cast<uint8_t>(table[i])] = static_cast<int8_t>(i);
        rev[static_cast<uint8_t>('-')] = 62;
        rev[static_cast<uint8_t>('_')] = 63;
        std::string b64;
        for (char c : credHashB64)
            if (c != '=') b64.push_back(c);
        uint32_t acc = 0;
        int bits = 0;
        for (char c : b64) {
            if (rev[static_cast<uint8_t>(c)] < 0) continue;
            acc = (acc << 6) | rev[static_cast<uint8_t>(c)];
            bits += 6;
            if (bits >= 8) {
                bits -= 8;
                m_credBytes.push_back(static_cast<uint8_t>((acc >> bits) & 0xFF));
            }
        }
        if (m_credBytes.empty()) {
            err = "免密凭据解码失败";
            return false;
        }
        m_hasCred = true;
    }
    m_typedPassword = typedPassword;

    link.OnFrame([this](const std::string& frame) {
        if (frame.empty()) {
            SetStage(Stage::Failed, "会话通道关闭");
            return;
        }
        HandleMessage(frame);
    });

    SetStage(Stage::WaitHash, "等待被控端登录质询");
    // 首帧由被控端主动发（Hash 质询），Pump 后到达
    return true;
}

void RdeskSession::SetStage(Stage st, const std::string& info) {
    m_stage = st;
    if (m_stageCb) m_stageCb(st, info);
}

bool RdeskSession::Pump(int timeoutMs) {
    if (!m_link) return false;
    // 登录后周期 test_delay（官方主控端 1s/次，被控回应后计算延迟）
    if (m_stage == Stage::LoggedIn && std::time(nullptr) >= m_nextPingSec) {
        hbb_Message ping = NewMsg();
        ping.which_payload = hbb_Message_test_delay_tag;
        ping.payload.test_delay.time = static_cast<int64_t>(std::time(nullptr)) * 1000;
        ping.payload.test_delay.from_client = true;
        uint8_t buf[128];
        pb_ostream_t os = pb_ostream_from_buffer(buf, sizeof(buf));
        if (pb_encode(&os, hbb_Message_fields, &ping))
            m_link->SendFrame(std::string(reinterpret_cast<const char*>(buf), os.bytes_written));
        m_nextPingSec = std::time(nullptr) + 1;
    }
    return m_link->PumpSession(timeoutMs);
}

void RdeskSession::Close() {
    if (m_link) m_link->Close();
}

void RdeskSession::HandleMessage(const std::string& payload) {
    hbb_Message msg = NewMsg();
    pb_istream_t in = pb_istream_from_buffer(
        reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
    if (!pb_decode(&in, hbb_Message_fields, &msg)) {
        LRDI("[session] Message 解析失败（%zu 字节，字段未注册或格式变化）", payload.size());
        return;
    }

    switch (msg.which_payload) {
    case hbb_Message_hash_tag: {
        m_hashChallenge.assign(msg.payload.hash.challenge,
                               msg.payload.hash.challenge + std::strlen(msg.payload.hash.challenge));
        // _password = sha256(utf8(password) ‖ salt)；免密 = from_base64(cred)
        if (m_hasCred) {
            m_passwordPart = m_credBytes;
            m_hasPasswordPart = true;
        } else if (!m_typedPassword.empty()) {
            Sha256 h;
            h.update(m_typedPassword);            // utf8 字节
            h.update(msg.payload.hash.salt);      // salt 字符串原样（ASCII）
            m_passwordPart = h.digest();
            m_hasPasswordPart = true;
        }
        SetStage(Stage::LoggingIn, "收到登录质询");
        SendLoginRequest();
        break;
    }
    case hbb_Message_login_response_tag: {
        const auto& lr = msg.payload.login_response;
        if (lr.which_payload == hbb_LoginResponse_error_tag) {
            SetStage(Stage::Failed, std::string("登录失败: ") + lr.payload.error);
        } else {
            const auto& pi = lr.payload.peer_info;
            m_peer.username = pi.username;
            m_peer.hostname = pi.hostname;
            m_peer.platform = pi.platform;
            m_peer.version = pi.version;
            m_peer.hasEncoding = pi.has_encoding;
            m_peer.encH264 = pi.encoding.h264;
            m_peer.encH265 = pi.encoding.h265;
            m_peer.encVp8 = pi.encoding.vp8;
            m_peer.encAv1 = pi.encoding.av1;
            // displays 是 repeated 子消息（nanopb 回调字段），手工按线格式解析
            proto::ParsePeerInfoDisplays(payload, m_peer.displays, m_peer.currentDisplay);
            if (m_displaysCb) m_displaysCb(m_peer.displays, m_peer.currentDisplay);
            m_negotiated = SendCodecPreference() ? m_negotiated : Codec::Auto;
            SetStage(Stage::LoggedIn,
                     std::string(pi.hostname) + " / " + pi.platform + " / " + pi.version
                         + " · 编码 " + CodecName(m_negotiated));
        }
        break;
    }
    case hbb_Message_test_delay_tag: {
        // 回应被控端探测：原样回带，from_client=false
        hbb_Message pong = NewMsg();
        pong.which_payload = hbb_Message_test_delay_tag;
        pong.payload.test_delay.time = msg.payload.test_delay.time;
        pong.payload.test_delay.from_client = false;
        uint8_t buf[64];
        pb_ostream_t os = pb_ostream_from_buffer(buf, sizeof(buf));
        if (pb_encode(&os, hbb_Message_fields, &pong) && m_link)
            m_link->SendFrame(std::string(reinterpret_cast<const char*>(buf), os.bytes_written));
        break;
    }
    case hbb_Message_video_frame_tag: {
        // video_frame 的具体负载（vp8s.frames / *.data）在 nanopb 里是回调字段，
        // 上面那次 pb_decode 只填了 oneof 标记与 display；真正的帧要对原始字节
        // 再走一遍手工线格式解析（ParseVp8Frames）。
        const auto& vf = msg.payload.video_frame;
        ++m_videoCount;
        if (m_videoCb)
            m_videoCb(std::string(), vf.which_payload == hbb_VideoFrame_vp8s_tag);
        if (m_packetCb && vf.which_payload == hbb_VideoFrame_vp8s_tag) {
            std::vector<RawVideoPacket> packets;
            ParseVp8Frames(payload, packets);
            if (!packets.empty()) {
                for (auto& raw : packets) {
                    VideoPacket pkt;
                    pkt.codec = Codec::VP8;
                    pkt.data = std::move(raw.data);
                    pkt.key = raw.key;
                    pkt.pts = raw.pts;
                    pkt.display = vf.display;
                    m_packetCb(pkt);
                }
            }
            // 被控端等这个应答才会继续推帧（官方引擎每批回一次）
            SendVideoReceived();
        }
        if (m_videoCount <= 3 || m_videoCount % 100 == 0)
            LRDI("[session] 视频帧 #%d（payload=%u display=%d）", m_videoCount,
                static_cast<unsigned>(vf.which_payload), vf.display);
        break;
    }
    case hbb_Message_misc_tag: {
        const auto& misc = msg.payload.misc;
        if (misc.which_payload == hbb_Misc_audio_format_tag) {
            const auto& af = misc.payload.audio_format;
            if (m_audioFormatCb && af.sample_rate > 0 && af.channels > 0)
                m_audioFormatCb(af.sample_rate, af.channels);
        } else if (misc.which_payload == hbb_Misc_switch_display_tag) {
            const auto& sd = misc.payload.switch_display;
            if (m_displayChangedCb)
                m_displayChangedCb(sd.display, sd.width, sd.height);
        }
        break;
    }
    case hbb_Message_clipboard_tag:
    case hbb_Message_multi_clipboards_tag: {
        // content / clipboards 都是回调字段，pb_decode 已跳过 → 手工解析 + zstd 解压
        std::string text;
        if (proto::ParseClipboardText(payload, text) && m_clipboardCb && !text.empty())
            m_clipboardCb(text);
        break;
    }
    case hbb_Message_audio_frame_tag: {
        std::string packet;
        if (proto::ParseAudioFrameData(payload, packet) && m_audioFrameCb && !packet.empty())
            m_audioFrameCb(packet);
        break;
    }
    default:
        break;
    }
}

void RdeskSession::SendLoginRequest() {
    // login.password = sha256(_password ‖ challenge)
    std::vector<uint8_t> passwordBytes;
    if (m_hasPasswordPart) {
        Sha256 h;
        h.update(m_passwordPart);
        h.update(m_hashChallenge);
        passwordBytes = h.digest();
    }

    hbb_Message msg = NewMsg();
    msg.which_payload = hbb_Message_login_request_tag;
    auto& lr = msg.payload.login_request;
    // 官方被控端校验：username 必须等于被控端自身 ID（否则回 LOGIN_MSG_OFFLINE）
    std::snprintf(lr.username, sizeof(lr.username), "%s", m_peerId.c_str());
    lr.password.funcs.encode = &EncodePasswordCallback;
    m_loginPasswordBytes = passwordBytes;
    lr.password.arg = &m_loginPasswordBytes;
    std::snprintf(lr.my_id, sizeof(lr.my_id), "%s", m_myId.c_str());
    std::snprintf(lr.my_name, sizeof(lr.my_name), "%s", "linas-desktop");
    std::snprintf(lr.version, sizeof(lr.version), "%s", "1.4.1");
    std::snprintf(lr.my_platform, sizeof(lr.my_platform), "%s", "linux");

    uint8_t buf[1024];
    pb_ostream_t os = pb_ostream_from_buffer(buf, sizeof(buf));
    if (!pb_encode(&os, hbb_Message_fields, &msg) || !m_link) {
        SetStage(Stage::Failed, "编码 LoginRequest 失败");
        return;
    }
    if (!m_link->SendFrame(std::string(reinterpret_cast<const char*>(buf), os.bytes_written))) {
        SetStage(Stage::Failed, "发送 LoginRequest 失败");
        return;
    }
    LRI("[session] LoginRequest 已发送（password %zu 字节）", passwordBytes.size());
}

// ===== 主控端输入 / 剪贴板 / 编码偏好 =====

bool RdeskSession::SendMouse(int mask, int x, int y) {
    if (m_stage != Stage::LoggedIn || !m_link) return false;
    hbb_Message msg = NewMsg();
    msg.which_payload = hbb_Message_mouse_event_tag;
    msg.payload.mouse_event.mask = mask;
    msg.payload.mouse_event.x = x;
    msg.payload.mouse_event.y = y;
    uint8_t buf[128];
    pb_ostream_t os = pb_ostream_from_buffer(buf, sizeof(buf));
    if (!pb_encode(&os, hbb_Message_fields, &msg)) return false;
    return m_link->SendFrame(std::string(reinterpret_cast<const char*>(buf), os.bytes_written));
}

bool RdeskSession::SendKeyCtrl(bool down, bool press, int controlKey) {
    if (m_stage != Stage::LoggedIn || !m_link) return false;
    hbb_Message msg = NewMsg();
    msg.which_payload = hbb_Message_key_event_tag;
    msg.payload.key_event.down = down;
    msg.payload.key_event.press = press;
    msg.payload.key_event.payload.control_key = static_cast<hbb_ControlKey>(controlKey);
    uint8_t buf[128];
    pb_ostream_t os = pb_ostream_from_buffer(buf, sizeof(buf));
    if (!pb_encode(&os, hbb_Message_fields, &msg)) return false;
    return m_link->SendFrame(std::string(reinterpret_cast<const char*>(buf), os.bytes_written));
}

bool RdeskSession::SendKeyChar(bool down, bool press, uint32_t chr) {
    if (m_stage != Stage::LoggedIn || !m_link) return false;
    hbb_Message msg = NewMsg();
    msg.which_payload = hbb_Message_key_event_tag;
    msg.payload.key_event.down = down;
    msg.payload.key_event.press = press;
    msg.payload.key_event.payload.chr = chr;
    uint8_t buf[128];
    pb_ostream_t os = pb_ostream_from_buffer(buf, sizeof(buf));
    if (!pb_encode(&os, hbb_Message_fields, &msg)) return false;
    return m_link->SendFrame(std::string(reinterpret_cast<const char*>(buf), os.bytes_written));
}

bool RdeskSession::SendKeyText(const std::string& text) {
    // 官方 inputString：seq 逐串 down（被控端自行补 up/去重）
    for (unsigned char c : text) {
        if (!SendKeyChar(true, true, c)) return false;
    }
    return true;
}

bool RdeskSession::SendClipboard(const std::string& text) {
    if (m_stage != Stage::LoggedIn || !m_link) return false;
    // content 已改为回调字段：文本长度不再受 16KB 限制
    std::string payload;
    if (!proto::EncodeClipboardMessage(text, payload)) return false;
    return m_link->SendFrame(payload);
}

bool RdeskSession::SendSwitchDisplay(int display) {
    if (m_stage != Stage::LoggedIn || !m_link) return false;
    hbb_Message msg = NewMsg();
    msg.which_payload = hbb_Message_misc_tag;
    msg.payload.misc.which_payload = hbb_Misc_switch_display_tag;
    msg.payload.misc.payload.switch_display.display = display;
    // width/height 留 0：不让被控端改分辨率（对齐官方控制器未设自定义分辨率的情形）
    uint8_t buf[128];
    pb_ostream_t os = pb_ostream_from_buffer(buf, sizeof(buf));
    if (!pb_encode(&os, hbb_Message_fields, &msg)) return false;
    return m_link->SendFrame(std::string(reinterpret_cast<const char*>(buf), os.bytes_written));
}

bool RdeskSession::SendOptionBool(bool audio, bool enabled) {
    if (m_stage != Stage::LoggedIn || !m_link) return false;
    hbb_Message msg = NewMsg();
    msg.which_payload = hbb_Message_misc_tag;
    msg.payload.misc.which_payload = hbb_Misc_option_tag;
    auto& opt = msg.payload.misc.payload.option;
    const auto value = enabled ? hbb_OptionMessage_BoolOption_No
                               : hbb_OptionMessage_BoolOption_Yes;
    if (audio)
        opt.disable_audio = value;
    else
        opt.disable_clipboard = value;
    uint8_t buf[128];
    pb_ostream_t os = pb_ostream_from_buffer(buf, sizeof(buf));
    if (!pb_encode(&os, hbb_Message_fields, &msg)) return false;
    return m_link->SendFrame(std::string(reinterpret_cast<const char*>(buf), os.bytes_written));
}

bool RdeskSession::SendAudioEnabled(bool enabled) { return SendOptionBool(true, enabled); }
bool RdeskSession::SendClipboardEnabled(bool enabled) { return SendOptionBool(false, enabled); }

bool RdeskSession::SendVideoReceived() {
    if (!m_link) return false;
    hbb_Message msg = NewMsg();
    msg.which_payload = hbb_Message_misc_tag;
    msg.payload.misc.which_payload = hbb_Misc_video_received_tag;
    msg.payload.misc.payload.video_received = true;
    uint8_t buf[64];
    pb_ostream_t os = pb_ostream_from_buffer(buf, sizeof(buf));
    if (!pb_encode(&os, hbb_Message_fields, &msg)) return false;
    return m_link->SendFrame(std::string(reinterpret_cast<const char*>(buf), os.bytes_written));
}

// ===== §5 编解码协商（client_proto.md）=====
RdeskSession::Codec RdeskSession::ChooseCodec(const PeerInfo& peer, const DecoderCaps& local) {
    // 候选 = 被控端能编 ∩ 本端能解；优先级 H265 > H264 > VP9 > VP8。
    // 本仓 proto 的 PeerInfo.encoding 无 vp9 位（仅 h264/h265/vp8/av1），
    // §5 的硬/软细分待 Windows 解码器落地后按 hwaccel 探测恢复。
    if (peer.encH265 && local.h265) return Codec::H265;
    if (peer.encH264 && local.h264) return Codec::H264;
    if (peer.encVp8 && local.vp8) return Codec::VP8;   // 兜底（local.vp8 默认 true）
    return Codec::VP8;                                 // 协商失败仍回退 VP8 软编软解
}

const char* RdeskSession::CodecName(Codec c) {
    switch (c) {
    case Codec::H265: return "H265";
    case Codec::H264: return "H264";
    case Codec::VP9: return "VP9";
    case Codec::AV1: return "AV1";
    case Codec::Auto: return "auto";
    case Codec::VP8: break;
    }
    return "VP8";
}

static hbb_SupportedDecoding_PreferCodec ToPbPrefer(RdeskSession::Codec c) {
    switch (c) {
    case RdeskSession::Codec::VP9: return hbb_SupportedDecoding_PreferCodec_VP9;
    case RdeskSession::Codec::H264: return hbb_SupportedDecoding_PreferCodec_H264;
    case RdeskSession::Codec::H265: return hbb_SupportedDecoding_PreferCodec_H265;
    case RdeskSession::Codec::AV1: return hbb_SupportedDecoding_PreferCodec_AV1;
    case RdeskSession::Codec::Auto:
    case RdeskSession::Codec::VP8: break;
    }
    return hbb_SupportedDecoding_PreferCodec_VP8;
}

bool RdeskSession::SendCodecPreference() {
    if (!m_link) return false;
    // §5：候选交集选优；宣布 = 仅选中项 ability=1（严格钉死，防止被控端自选）
    const Codec chosen = ChooseCodec(m_peer, m_caps);
    hbb_Message msg = NewMsg();
    msg.which_payload = hbb_Message_misc_tag;
    msg.payload.misc.which_payload = hbb_Misc_option_tag;   // oneof 必须显式选中
    auto& opt = msg.payload.misc.payload.option;
    opt.has_supported_decoding = true;
    auto& sd = opt.supported_decoding;
    sd.ability_vp9 = chosen == Codec::VP9 ? 1 : 0;
    sd.ability_h264 = chosen == Codec::H264 ? 1 : 0;
    sd.ability_h265 = chosen == Codec::H265 ? 1 : 0;
    sd.ability_av1 = chosen == Codec::AV1 ? 1 : 0;
    sd.ability_vp8 = chosen == Codec::VP8 ? 1 : 0;
    sd.prefer = ToPbPrefer(chosen);
    uint8_t buf[256];
    pb_ostream_t os = pb_ostream_from_buffer(buf, sizeof(buf));
    if (!pb_encode(&os, hbb_Message_fields, &msg)) return false;
    if (!m_link->SendFrame(std::string(reinterpret_cast<const char*>(buf), os.bytes_written)))
        return false;
    m_negotiated = chosen;
    LRI("[session] 编码协商：被控端可编(h265=%d h264=%d vp8=%d av1=%d) → %s",
        m_peer.encH265, m_peer.encH264, m_peer.encVp8, m_peer.encAv1,
        CodecName(chosen));
    return true;
}

} // namespace lrd

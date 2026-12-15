#include "rdcore/rdesk_proto.h"

#include <cstring>

#include <pb_encode.h>

#include "message.pb.h"
#include "rdcore/compress.h"

namespace lrd {
namespace proto {

namespace {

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
        return false;
    }
}

int32_t Unzigzag(uint64_t v) {
    return static_cast<int32_t>((v >> 1) ^ (~(v & 1) + 1));
}

double ReadDoubleLE(const uint8_t* p) {
    uint64_t bits = 0;
    for (int i = 7; i >= 0; --i) bits = (bits << 8) | p[i];
    double d = 0.0;
    std::memcpy(&d, &bits, sizeof(d));
    return d;
}

bool ParseDisplayInfo(const uint8_t* p, const uint8_t* end, DisplayInfo& out) {
    PbField f;
    while (p < end && NextField(p, end, f)) {
        if (f.number == hbb_DisplayInfo_x_tag && f.wire == 0) {
            out.x = Unzigzag(f.value);
        } else if (f.number == hbb_DisplayInfo_y_tag && f.wire == 0) {
            out.y = Unzigzag(f.value);
        } else if (f.number == hbb_DisplayInfo_width_tag && f.wire == 0) {
            out.width = static_cast<int>(f.value);
        } else if (f.number == hbb_DisplayInfo_height_tag && f.wire == 0) {
            out.height = static_cast<int>(f.value);
        } else if (f.number == hbb_DisplayInfo_name_tag && f.wire == 2) {
            out.name.assign(reinterpret_cast<const char*>(f.sub), f.subLen);
        } else if (f.number == hbb_DisplayInfo_online_tag && f.wire == 0) {
            out.online = f.value != 0;
        } else if (f.number == hbb_DisplayInfo_scale_tag && f.wire == 1) {
            out.scale = ReadDoubleLE(p - 8);
        }
    }
    return true;
}

bool ParsePeerInfo(const uint8_t* p, const uint8_t* end, std::vector<DisplayInfo>& displays,
                   int& currentDisplay) {
    PbField f;
    while (p < end && NextField(p, end, f)) {
        if (f.number == hbb_PeerInfo_displays_tag && f.wire == 2) {
            DisplayInfo d;
            ParseDisplayInfo(f.sub, f.sub + f.subLen, d);
            displays.push_back(std::move(d));
        } else if (f.number == hbb_PeerInfo_current_display_tag && f.wire == 0) {
            currentDisplay = static_cast<int>(f.value);
        }
    }
    return true;
}

bool ParseClipboardProto(const uint8_t* p, const uint8_t* end, std::string& text) {
    bool compress = false;
    const uint8_t* content = nullptr;
    size_t contentLen = 0;
    int format = hbb_ClipboardFormat_Text;
    PbField f;
    while (p < end && NextField(p, end, f)) {
        if (f.number == hbb_Clipboard_compress_tag && f.wire == 0) {
            compress = f.value != 0;
        } else if (f.number == hbb_Clipboard_content_tag && f.wire == 2) {
            content = f.sub;
            contentLen = f.subLen;
        } else if (f.number == hbb_Clipboard_format_tag && f.wire == 0) {
            format = static_cast<int>(f.value);
        }
    }
    if (format != hbb_ClipboardFormat_Text || content == nullptr || contentLen == 0) return false;
    std::string raw(reinterpret_cast<const char*>(content), contentLen);
    if (compress) {
        return ZstdDecompress(raw, text) && !text.empty();
    }
    text = std::move(raw);
    return true;
}

bool EncodeBytesCb(pb_ostream_t* stream, const pb_field_t* field, void* const* arg) {
    const auto* data = static_cast<const std::string*>(*arg);
    if (!pb_encode_tag_for_field(stream, field)) return false;
    if (data->empty()) return pb_encode_string(stream, nullptr, 0);
    return pb_encode_string(stream, reinterpret_cast<const uint8_t*>(data->data()),
                            data->size());
}

} // namespace

bool ParsePeerInfoDisplays(const std::string& payload, std::vector<DisplayInfo>& displays,
                           int& currentDisplay) {
    displays.clear();
    currentDisplay = 0;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(payload.data());
    const uint8_t* end = p + payload.size();
    PbField f;
    bool found = false;
    while (p < end && NextField(p, end, f)) {
        if (f.number != hbb_Message_login_response_tag || f.wire != 2) continue;
        const uint8_t* q = f.sub;
        const uint8_t* qend = f.sub + f.subLen;
        PbField lf;
        while (q < qend && NextField(q, qend, lf)) {
            if (lf.number != hbb_LoginResponse_peer_info_tag || lf.wire != 2) continue;
            found = ParsePeerInfo(lf.sub, lf.sub + lf.subLen, displays, currentDisplay);
        }
    }
    return found;
}

bool ParseClipboardText(const std::string& payload, std::string& text) {
    text.clear();
    const uint8_t* p = reinterpret_cast<const uint8_t*>(payload.data());
    const uint8_t* end = p + payload.size();
    PbField f;
    while (p < end && NextField(p, end, f)) {
        if (f.wire != 2) continue;
        if (f.number == hbb_Message_clipboard_tag) {
            if (ParseClipboardProto(f.sub, f.sub + f.subLen, text)) return true;
        } else if (f.number == hbb_Message_multi_clipboards_tag) {
            const uint8_t* q = f.sub;
            const uint8_t* qend = f.sub + f.subLen;
            PbField cf;
            while (q < qend && NextField(q, qend, cf)) {
                if (cf.number == hbb_MultiClipboards_clipboards_tag && cf.wire == 2) {
                    if (ParseClipboardProto(cf.sub, cf.sub + cf.subLen, text)) return true;
                }
            }
        }
    }
    return false;
}

bool ParseAudioFrameData(const std::string& payload, std::string& data) {
    data.clear();
    const uint8_t* p = reinterpret_cast<const uint8_t*>(payload.data());
    const uint8_t* end = p + payload.size();
    PbField f;
    while (p < end && NextField(p, end, f)) {
        if (f.number != hbb_Message_audio_frame_tag || f.wire != 2) continue;
        const uint8_t* q = f.sub;
        const uint8_t* qend = f.sub + f.subLen;
        PbField af;
        while (q < qend && NextField(q, qend, af)) {
            if (af.number == hbb_AudioFrame_data_tag && af.wire == 2) {
                data.assign(reinterpret_cast<const char*>(af.sub), af.subLen);
                return !data.empty();
            }
        }
    }
    return false;
}

bool EncodeClipboardMessage(const std::string& text, std::string& out) {
    out.clear();
    hbb_Message msg{};
    msg.which_payload = hbb_Message_clipboard_tag;
    msg.payload.clipboard.compress = false;
    msg.payload.clipboard.format = hbb_ClipboardFormat_Text;
    msg.payload.clipboard.content.funcs.encode = &EncodeBytesCb;
    msg.payload.clipboard.content.arg = const_cast<std::string*>(&text);
    // Message 外层只有几个 tag，冗余量给足；text 本身不复制
    std::vector<uint8_t> buf(text.size() + 256);
    pb_ostream_t os = pb_ostream_from_buffer(buf.data(), buf.size());
    if (!pb_encode(&os, hbb_Message_fields, &msg)) return false;
    out.assign(reinterpret_cast<const char*>(buf.data()), os.bytes_written);
    return true;
}

} // namespace proto
} // namespace lrd

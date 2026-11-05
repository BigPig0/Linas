#pragma once

#include <cstdint>
#include <string>

namespace linas::rdesk {

/**
 * RustDesk TCP 分帧编解码（hbb_common bytes_codec 移植）。
 *
 * 可变长头部：payload 长度 len 左移 2 位，低 2 位 = 头部长度字节数 - 1：
 *   len ≤ 0x3F      → 1 字节
 *   len ≤ 0x3FFF    → 2 字节（LE）
 *   len ≤ 0x3FFFFF  → 3 字节（LE）
 *   len ≤ 0x3FFFFFFF → 4 字节（LE）
 */
inline std::string FrameEncode(const std::string& payload) {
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
    } else if (len <= 0x3FFFFFFFu) {
        const uint32_t h = static_cast<uint32_t>(len << 2) | 0x3;
        for (int i = 0; i < 4; ++i) out.push_back(static_cast<char>((h >> (8 * i)) & 0xFF));
    } else {
        return {};   // 超过协议上限
    }
    out += payload;
    return out;
}

/**
 * 增量帧解析器：Append 追加字节流，Next 逐帧提取完整 payload。
 * 协议错误（长度超上限）时清空缓冲，调用方表现为"无帧"。
 */
class FrameParser {
public:
    void Append(const char* data, size_t len) { m_buf.append(data, len); }

    /** 提取下一帧 payload；无完整帧时返回 false。 */
    bool Next(std::string& payloadOut) {
        while (true) {
            if (m_buf.empty()) return false;
            const uint8_t b0 = static_cast<uint8_t>(m_buf[0]);
            const size_t headLen = (b0 & 0x3) + 1;
            if (m_buf.size() < headLen) return false;

            size_t n = b0;
            for (size_t i = 1; i < headLen; ++i)
                n |= static_cast<size_t>(static_cast<uint8_t>(m_buf[i])) << (8 * i);
            n >>= 2;
            if (n > 0x3FFFFFFFu) {   // 协议上限，防恶意长度
                m_buf.clear();
                return false;
            }
            if (m_buf.size() < headLen + n) return false;

            payloadOut.assign(m_buf, headLen, n);
            m_buf.erase(0, headLen + n);
            return true;
        }
    }

private:
    std::string m_buf;
};

} // namespace linas::rdesk

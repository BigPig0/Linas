#pragma once

#include <string>

namespace linas::rdesk {

inline bool IsLoopbackIp(const std::string& ip) {
    return ip.rfind("127.", 0) == 0 || ip == "::1";
}

/** RFC1918 私网 + 环回（用于"同内网"判定，语义对齐 rustdesk-server is_lan） */
inline bool IsLanIp(const std::string& ip) {
    if (ip.rfind("10.", 0) == 0) return true;
    if (ip.rfind("192.168.", 0) == 0) return true;
    if (ip.rfind("172.", 0) == 0) {
        // 172.16.0.0 - 172.31.255.255
        const size_t p1 = ip.find('.', 4);
        if (p1 != std::string::npos) {
            const int second = std::atoi(ip.substr(4, p1 - 4).c_str());
            if (second >= 16 && second <= 31) return true;
        }
        return false;
    }
    return IsLoopbackIp(ip);
}

} // namespace linas::rdesk

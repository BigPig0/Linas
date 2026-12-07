#include "addr_mangle.h"

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#endif

#include <chrono>
#include <cstring>

namespace linas::rdesk {

namespace {

uint64_t NowMicros() {
    auto now = std::chrono::system_clock::now().time_since_epoch();
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(now).count());
}

} // namespace

bool ParseIpv4Host(const std::string& ip, uint32_t& out) {
    in_addr a{};
    if (inet_pton(AF_INET, ip.c_str(), &a) != 1) return false;
    // Rust: u32::from_le_bytes(octets) —— octets 为网络序字节，按小端组合
    std::memcpy(&out, &a, sizeof(out));
    return true;
}

std::vector<uint8_t> AddrMangleEncode(const std::string& ip, uint16_t port) {
    // IPv6：16B 地址 + 2B 小端端口，共 18B，无混淆
    in6_addr a6{};
    if (inet_pton(AF_INET6, ip.c_str(), &a6) == 1) {
        std::vector<uint8_t> v(std::begin(a6.s6_addr), std::end(a6.s6_addr));
        v.push_back(static_cast<uint8_t>(port & 0xFF));
        v.push_back(static_cast<uint8_t>((port >> 8) & 0xFF));
        return v;
    }

    uint32_t ipHost = 0;
    if (!ParseIpv4Host(ip, ipHost)) {
        in_addr fallback{};
        inet_pton(AF_INET, "0.0.0.0", &fallback);
        std::memcpy(&ipHost, &fallback, sizeof(ipHost));
    }

    // v = ((ipV + tm) << 49) | (tm << 17) | (p + (tm & 0xFFFF))
    // 用两个 64 位分片表示 128 位结果（原实现是 unsigned __int128，MSVC 不支持）。
    const uint64_t tm = static_cast<uint32_t>(NowMicros());
    const uint64_t a = static_cast<uint64_t>(ipHost) + tm;
    const uint64_t lo = ((a & 0x7FFFull) << 49)
                        | (tm << 17)
                        | ((port + (tm & 0xFFFFull)) & 0x1FFFFull);
    const uint64_t hi = a >> 15;

    std::vector<uint8_t> out(16, 0);
    std::memcpy(out.data(), &lo, sizeof(lo));
    std::memcpy(out.data() + 8, &hi, sizeof(hi));
    while (out.size() > 1 && out.back() == 0) out.pop_back();   // 裁掉末尾 0 字节
    return out;
}

bool AddrMangleDecode(const uint8_t* data, size_t len, std::string& ipOut, uint16_t& portOut) {
    if (len > 16) {
        if (len != 18) return false;
        in6_addr a6{};
        std::memcpy(&a6, data, 16);
        char buf[INET6_ADDRSTRLEN] = {0};
        inet_ntop(AF_INET6, &a6, buf, sizeof(buf));
        ipOut = buf;
        portOut = static_cast<uint16_t>(data[16]) |
                  static_cast<uint16_t>(static_cast<unsigned>(data[17]) << 8);
        return true;
    }

    uint8_t padded[16] = {0};
    std::memcpy(padded, data, len);
    uint64_t lo = 0, hi = 0;
    std::memcpy(&lo, padded, sizeof(lo));
    std::memcpy(&hi, padded + 8, sizeof(hi));

    const uint64_t tm = (lo >> 17) & 0xFFFFFFFFull;
    const uint64_t a = (hi << 15) | (lo >> 49);
    const uint32_t ip32 = static_cast<uint32_t>(a - tm);
    const uint32_t port32 = static_cast<uint32_t>((lo & 0xFFFFFFull) - (tm & 0xFFFFull));

    uint8_t octets[4];
    std::memcpy(octets, &ip32, sizeof(octets));   // to_le_bytes
    char buf[INET_ADDRSTRLEN] = {0};
    inet_ntop(AF_INET, octets, buf, sizeof(buf));
    ipOut = buf;
    portOut = static_cast<uint16_t>(port32 & 0xFFFF);
    return true;
}

} // namespace linas::rdesk

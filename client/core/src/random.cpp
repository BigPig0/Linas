#include "rdcore/random.h"

#include <cstdio>
#include <cstring>
#include <ctime>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#endif

namespace lrd {

std::vector<uint8_t> RandomBytes(size_t n) {
    std::vector<uint8_t> out(n, 0);
#ifdef _WIN32
    if (n > 0 &&
        BCryptGenRandom(nullptr, out.data(), static_cast<ULONG>(n),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0)
        return out;
#else
    FILE* f = std::fopen("/dev/urandom", "rb");
    if (f != nullptr) {
        size_t got = std::fread(out.data(), 1, n, f);
        std::fclose(f);
        if (got == n) return out;
    }
#endif
    // 兜底：时间 + 地址混合（仅极端情况；正确性弱于系统随机源）
    std::uint64_t x = static_cast<std::uint64_t>(std::time(nullptr)) * 88172645463325252ull
                      ^ reinterpret_cast<uintptr_t>(&out);
    for (auto& b : out) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        b = static_cast<uint8_t>(x >> 24);
    }
    return out;
}

std::string ToHex(const std::vector<uint8_t>& bytes) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (auto b : bytes) {
        out.push_back(digits[b >> 4]);
        out.push_back(digits[b & 0xF]);
    }
    return out;
}

std::vector<uint8_t> FromHex(const std::string& hex) {
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    if (hex.size() % 2 != 0) return {};
    std::vector<uint8_t> out(hex.size() / 2, 0);
    for (size_t i = 0; i < out.size(); ++i) {
        const int hi = nibble(hex[i * 2]), lo = nibble(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return {};
        out[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    return out;
}

} // namespace lrd

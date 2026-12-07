#pragma once

#include <cstdint>
#include <fstream>
#include <random>
#include <string>

namespace linas {

/**
 * 密码学安全随机字节。
 *
 * 优先读 /dev/urandom（内核 CSPRNG）；不可用时退回 std::random_device 逐字节采样。
 * 用途：会话令牌、API Token、2FA 密钥与恢复码、分享链接 token、Cookie 值等
 * —— 这些值一旦可预测即等同于凭据泄露，因此**不要**用 time()/rand()/mt19937 播种。
 */
inline std::string CryptoRandomBytes(int bytes) {
    if(bytes <= 0)
        return std::string();
    std::string raw;
    raw.resize(static_cast<size_t>(bytes));
    std::ifstream urandom("/dev/urandom", std::ios::binary);
    if(urandom.is_open()) {
        urandom.read(raw.data(), bytes);
        if(urandom.gcount() == bytes) {
            urandom.close();
            return raw;                   // 内核 CSPRNG 成功
        }
        urandom.close();
    }
    // 不能用 raw.empty() 判断失败：resize() 已经把串填成非空。平台没有
    // /dev/urandom（如 Windows）时若不显式回退，返回值是全 0 —— 所有
    // token/会话都退化为常量，等同于凭据裸奔。
    std::random_device rd;
    for(int i = 0; i < bytes; ++i)
        raw[static_cast<size_t>(i)] = static_cast<char>(rd() & 0xFF);
    return raw;
}

/** 密码学安全随机十六进制（bytes 字节 → 2*bytes 个十六进制字符） */
inline std::string CryptoRandomHex(int bytes) {
    static const char* kHex = "0123456789abcdef";
    const std::string raw = CryptoRandomBytes(bytes);
    std::string out;
    out.reserve(raw.size() * 2);
    for(unsigned char c : raw) {
        out.push_back(kHex[c >> 4]);
        out.push_back(kHex[c & 0x0F]);
    }
    return out;
}

} // namespace linas

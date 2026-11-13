#include "mount_sha256.h"

#include <algorithm>
#include <cstring>
#include <vector>

namespace linas {

namespace {

constexpr uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

inline uint32_t Rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

void Transform(uint32_t h[8], const uint8_t block[64]) {
    uint32_t w[64];
    for(int i = 0; i < 16; ++i) {
        w[i] = (static_cast<uint32_t>(block[i * 4]) << 24)
               | (static_cast<uint32_t>(block[i * 4 + 1]) << 16)
               | (static_cast<uint32_t>(block[i * 4 + 2]) << 8)
               | static_cast<uint32_t>(block[i * 4 + 3]);
    }
    for(int i = 16; i < 64; ++i) {
        const uint32_t s0 = Rotr(w[i - 15], 7) ^ Rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = Rotr(w[i - 2], 17) ^ Rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
    for(int i = 0; i < 64; ++i) {
        const uint32_t S1 = Rotr(e, 6) ^ Rotr(e, 11) ^ Rotr(e, 25);
        const uint32_t ch = (e & f) ^ ((~e) & g);
        const uint32_t t1 = hh + S1 + ch + K[i] + w[i];
        const uint32_t S0 = Rotr(a, 2) ^ Rotr(a, 13) ^ Rotr(a, 22);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2 = S0 + maj;
        hh = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

} // namespace

std::string Sha256Raw(const std::string& data) {
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                     0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::vector<uint8_t> buf(data.begin(), data.end());
    const uint64_t bitLen = static_cast<uint64_t>(buf.size()) * 8;
    buf.push_back(0x80);
    while(buf.size() % 64 != 56)
        buf.push_back(0);
    for(int i = 7; i >= 0; --i)
        buf.push_back(static_cast<uint8_t>((bitLen >> (i * 8)) & 0xFF));
    for(size_t off = 0; off < buf.size(); off += 64)
        Transform(h, buf.data() + off);
    std::string out(32, '\0');
    for(int i = 0; i < 8; ++i) {
        out[i * 4] = static_cast<char>((h[i] >> 24) & 0xFF);
        out[i * 4 + 1] = static_cast<char>((h[i] >> 16) & 0xFF);
        out[i * 4 + 2] = static_cast<char>((h[i] >> 8) & 0xFF);
        out[i * 4 + 3] = static_cast<char>(h[i] & 0xFF);
    }
    return out;
}

std::string Sha256Hex(const std::string& data) {
    static const char* kHex = "0123456789abcdef";
    const std::string raw = Sha256Raw(data);
    std::string out;
    out.reserve(raw.size() * 2);
    for(unsigned char c : raw) {
        out.push_back(kHex[c >> 4]);
        out.push_back(kHex[c & 0x0F]);
    }
    return out;
}

Sha256Ctx::Sha256Ctx() {
    const uint32_t init[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                              0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    std::memcpy(h_, init, sizeof(h_));
}

void Sha256Ctx::Update(const void* data, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    total_ += len;
    if(bufLen_ > 0) {
        const size_t take = std::min(len, 64 - bufLen_);
        std::memcpy(buf_ + bufLen_, p, take);
        bufLen_ += take;
        p += take;
        len -= take;
        if(bufLen_ == 64) {
            Transform(h_, buf_);
            bufLen_ = 0;
        }
    }
    while(len >= 64) {
        Transform(h_, p);
        p += 64;
        len -= 64;
    }
    if(len > 0) {
        std::memcpy(buf_, p, len);
        bufLen_ = len;
    }
}

std::string Sha256Ctx::FinalRaw() {
    const uint64_t bitLen = total_ * 8;
    uint8_t pad[72];
    size_t padLen = 0;
    pad[padLen++] = 0x80;
    while((bufLen_ + padLen) % 64 != 56)
        pad[padLen++] = 0;
    uint8_t lenBuf[8];
    for(int i = 0; i < 8; ++i)
        lenBuf[i] = static_cast<uint8_t>((bitLen >> ((7 - i) * 8)) & 0xFF);
    Update(pad, padLen);
    Update(lenBuf, sizeof(lenBuf));
    std::string out(32, '\0');
    for(int i = 0; i < 8; ++i) {
        out[i * 4] = static_cast<char>((h_[i] >> 24) & 0xFF);
        out[i * 4 + 1] = static_cast<char>((h_[i] >> 16) & 0xFF);
        out[i * 4 + 2] = static_cast<char>((h_[i] >> 8) & 0xFF);
        out[i * 4 + 3] = static_cast<char>(h_[i] & 0xFF);
    }
    return out;
}

std::string Sha256Ctx::FinalHex() {
    static const char* kHex = "0123456789abcdef";
    const std::string raw = FinalRaw();
    std::string out;
    out.reserve(64);
    for(unsigned char c : raw) {
        out.push_back(kHex[c >> 4]);
        out.push_back(kHex[c & 0x0F]);
    }
    return out;
}

std::string HmacSha256Raw(const std::string& key, const std::string& data) {
    std::string k = key;
    if(k.size() > 64)
        k = Sha256Raw(k);
    k.resize(64, '\0');
    std::string ipad(64, '\0'), opad(64, '\0');
    for(size_t i = 0; i < 64; ++i) {
        ipad[i] = static_cast<char>(k[i] ^ 0x36);
        opad[i] = static_cast<char>(k[i] ^ 0x5c);
    }
    return Sha256Raw(opad + Sha256Raw(ipad + data));
}

std::string HmacSha256Hex(const std::string& key, const std::string& data) {
    static const char* kHex = "0123456789abcdef";
    const std::string raw = HmacSha256Raw(key, data);
    std::string out;
    out.reserve(raw.size() * 2);
    for(unsigned char c : raw) {
        out.push_back(kHex[c >> 4]);
        out.push_back(kHex[c & 0x0F]);
    }
    return out;
}

} // namespace linas

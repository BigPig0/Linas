#pragma once

#include <cstdint>
#include <string>

namespace linas {

/** SHA-256 原始摘要（32 字节） */
std::string Sha256Raw(const std::string& data);
/** SHA-256 小写十六进制（64 字符） */
std::string Sha256Hex(const std::string& data);
/** HMAC-SHA256 原始摘要（32 字节） */
std::string HmacSha256Raw(const std::string& key, const std::string& data);
/** HMAC-SHA256 小写十六进制 */
std::string HmacSha256Hex(const std::string& key, const std::string& data);

/** 流式 SHA-256（大文件签名用） */
class Sha256Ctx {
public:
    Sha256Ctx();
    void Update(const void* data, size_t len);
    /** 结束并返回 32 字节原始摘要 */
    std::string FinalRaw();
    /** 结束并返回 64 字符小写十六进制 */
    std::string FinalHex();

private:
    uint32_t h_[8];
    uint8_t  buf_[64];
    size_t   bufLen_ = 0;
    uint64_t total_ = 0;
};

} // namespace linas

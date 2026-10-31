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

} // namespace linas

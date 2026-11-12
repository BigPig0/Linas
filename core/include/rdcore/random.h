#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace lrd {

/** /dev/urandom 随机字节（M0：uuid/pk 占位生成；M1 换真 Ed25519 密钥对） */
std::vector<uint8_t> RandomBytes(size_t n);

/** 字节 → 小写 hex */
std::string ToHex(const std::vector<uint8_t>& bytes);

/** hex → 字节（长度须为偶数；非法字符返回空） */
std::vector<uint8_t> FromHex(const std::string& hex);

} // namespace lrd

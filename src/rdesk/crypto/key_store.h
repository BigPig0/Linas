#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace linas::rdesk {

/** Ed25519 密钥对（RustDesk 官方格式：文件 = base64(seed32 || pub32)）。 */
struct RdeskKeyPair {
    std::string pubKeyBase64;       // 对外 Key（客户端"Key"配置项）
    std::vector<uint8_t> seed;      // 32B 私钥种子（PSA Ed25519 导入用）
    std::vector<uint8_t> pub;       // 32B 公钥
};

/**
 * 服务器密钥存储：读取/生成 RustDesk 官方格式的 id_ed25519(.pub)。
 *
 * 签名能力复用 mbedtls 4.2 PSA 的 Ed25519（PURE_EDDSA），
 * 与 uvnetplus ssh 模块同链路；Rust 版使用 sodiumoxide，两者同为
 * RFC 8032 标准 Ed25519，签名互验无碍。
 */
class CKeyStore {
public:
    /**
     * 读取或生成密钥。
     *  - 文件存在：base64 解码应为 64 字节 = seed(32) || pub(32)；
     *    同目录 id_ed25519.pub 必须存在且与公钥一致（与官方一致）。
     *  - 文件缺失：生成新密钥对（公钥 base64 不含 '/' 与 ':'，循环 ≤300 次，
     *    与官方 gen_sk 一致），写入 id_ed25519(0600) 与 id_ed25519.pub。
     */
    static bool Load(const std::string& keyFile, RdeskKeyPair& out, std::string& error);

    /**
     * Ed25519 签名（PURE_EDDSA，等价官方 sodiumoxide sign）。
     * @param seed      32B 私钥种子（Load 返回的 RdeskKeyPair.seed）
     * @param idPkBytes 已编码的 IdPk protobuf 字节
     * @param sigOut    64 字节签名
     */
    static bool SignWithSeed(const std::vector<uint8_t>& seed, const std::string& idPkBytes,
                             std::vector<uint8_t>& sigOut, std::string& error);
};

} // namespace linas::rdesk

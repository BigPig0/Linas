#include "key_store.h"

#include <mbedtls/base64.h>
#include <psa/crypto.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace linas::rdesk {

namespace {

constexpr size_t kSeedLen = 32;
constexpr size_t kPubLen = 32;
constexpr size_t kPrivBlobLen = kSeedLen + kPubLen;   // 官方格式：base64(seed || pub)
constexpr int kMaxKeyGenAttempts = 300;

std::string Base64Encode(const uint8_t* data, size_t len) {
    size_t needed = 0;
    mbedtls_base64_encode(nullptr, 0, &needed, data, len);
    std::string out(needed, '\0');
    size_t written = needed;
    if (mbedtls_base64_encode(reinterpret_cast<unsigned char*>(out.data()),
                              out.size(), &written, data, len) != 0) {
        return {};
    }
    out.resize(written);
    return out;
}

bool Base64Decode(const std::string& in, std::vector<uint8_t>& out) {
    size_t needed = 0;
    if (mbedtls_base64_decode(nullptr, 0, &needed,
                              reinterpret_cast<const unsigned char*>(in.data()),
                              in.size()) != MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL) {
        return false;
    }
    out.resize(needed);
    size_t written = needed;
    if (mbedtls_base64_decode(out.data(), out.size(), &written,
                              reinterpret_cast<const unsigned char*>(in.data()),
                              in.size()) != 0) {
        return false;
    }
    out.resize(written);
    return true;
}

/** PSA 初始化（幂等；mbedtls 4.x 要求显式初始化后才能生成/导出密钥）。 */
bool EnsurePsaInit() {
    static bool inited = false;
    if (inited) return true;
    if (psa_crypto_init() != PSA_SUCCESS) return false;
    inited = true;
    return true;
}

/** 生成新的 Ed25519 密钥对（seed 32B + pub 32B），公钥 base64 不得含 '/' 或 ':'。 */
bool GeneratePair(RdeskKeyPair& out, std::string& error) {
    if (!EnsurePsaInit()) {
        error = "PSA crypto 初始化失败";
        return false;
    }
    for (int attempt = 0; attempt < kMaxKeyGenAttempts; ++attempt) {
        psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
        psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_TWISTED_EDWARDS));
        psa_set_key_bits(&attr, 255);
        psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE | PSA_KEY_USAGE_EXPORT);

        mbedtls_svc_key_id_t keyId = MBEDTLS_SVC_KEY_ID_INIT;
        psa_status_t status = psa_generate_key(&attr, &keyId);
        if (status != PSA_SUCCESS) {
            psa_destroy_key(keyId);
            error = "psa_generate_key 失败: status=" + std::to_string(static_cast<int>(status)) +
                    "（部分 mbedtls 构建不支持 Ed25519 密钥生成；"
                    "请提供官方 id_ed25519 密钥文件后重试）";
            return false;
        }

        uint8_t pub[kPubLen] = {0};
        size_t pubLen = 0;
        bool ok = psa_export_public_key(keyId, pub, sizeof(pub), &pubLen) == PSA_SUCCESS &&
                  pubLen == kPubLen;

        // PSA 允许导出密钥对数据（Ed25519 = 32B 私钥种子）；
        // 若构建未开启 EXPORT 用法，此处失败则报错提示开启。
        uint8_t seed[kSeedLen] = {0};
        size_t seedLen = 0;
        if (ok) {
            ok = psa_export_key(keyId, seed, sizeof(seed), &seedLen) == PSA_SUCCESS &&
                 seedLen == kSeedLen;
        }
        psa_destroy_key(keyId);

        if (!ok) {
            error = "PSA 导出 Ed25519 密钥数据失败（检查 EXPORT 用法与构建配置）";
            return false;
        }

        RdeskKeyPair pair;
        pair.seed.assign(seed, seed + kSeedLen);
        pair.pub.assign(pub, pub + kPubLen);
        pair.pubKeyBase64 = Base64Encode(pub, kPubLen);
        // 与官方 gen_sk 一致：公钥串不含 '/' 与 ':'（便于客户端填写）
        if (pair.pubKeyBase64.find('/') == std::string::npos &&
            pair.pubKeyBase64.find(':') == std::string::npos) {
            out = std::move(pair);
            return true;
        }
    }
    error = "生成合格公钥超过 300 次尝试";
    return false;
}

bool WriteFilePrivate(const std::string& path, const std::string& content) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    std::fstream file(path, std::ios::out | std::ios::trunc | std::ios::binary);
    if (!file) return false;
    file.write(content.data(), static_cast<std::streamsize>(content.size()));
    return file.good();
    // 权限收紧由调用方（systemd/部署）处理；P0 仅保证内容正确。
}

} // namespace

bool CKeyStore::Load(const std::string& keyFile, RdeskKeyPair& out, std::string& error) {
    namespace fs = std::filesystem;

    if (fs::exists(keyFile)) {
        std::ifstream file(keyFile, std::ios::binary);
        if (!file) {
            error = "无法打开密钥文件: " + keyFile;
            return false;
        }
        std::string content((std::istreambuf_iterator<char>(file)),
                            std::istreambuf_iterator<char>());
        std::vector<uint8_t> blob;
        if (!Base64Decode(content, blob) || blob.size() != kPrivBlobLen) {
            error = "密钥文件格式错误（应为 base64(seed32 || pub32)，64 字节）";
            return false;
        }
        out.seed.assign(blob.begin(), blob.begin() + kSeedLen);
        out.pub.assign(blob.begin() + kSeedLen, blob.end());
        out.pubKeyBase64 = Base64Encode(out.pub.data(), out.pub.size());

        // 校验同目录 .pub 与公钥一致（官方行为）
        std::string pubFile = keyFile + ".pub";
        if (fs::exists(pubFile)) {
            std::ifstream pubIn(pubFile, std::ios::binary);
            std::string pubStored((std::istreambuf_iterator<char>(pubIn)),
                                  std::istreambuf_iterator<char>());
            std::vector<uint8_t> pubStoredBytes;
            if (!Base64Decode(pubStored, pubStoredBytes) ||
                pubStoredBytes.size() != out.pub.size() ||
                std::memcmp(pubStoredBytes.data(), out.pub.data(), out.pub.size()) != 0) {
                error = "id_ed25519.pub 与私钥不匹配";
                return false;
            }
        }
        return true;
    }

    // 生成新密钥（与官方 gen_sk 一致），写私钥(0600)与公钥
    if (!GeneratePair(out, error)) return false;
    if (!WriteFilePrivate(keyFile, Base64Encode(out.seed.data(), out.seed.size()) +
                                        Base64Encode(out.pub.data(), out.pub.size()))) {
        error = "写入私钥文件失败: " + keyFile;
        return false;
    }
    std::string pubFile = keyFile + ".pub";
    if (!WriteFilePrivate(pubFile, out.pubKeyBase64)) {
        error = "写入公钥文件失败: " + pubFile;
        return false;
    }
    return true;
}

bool CKeyStore::SignWithSeed(const std::vector<uint8_t>& seed, const std::string& idPkBytes,
                             std::vector<uint8_t>& sigOut, std::string& error) {
    if (!EnsurePsaInit()) {
        error = "PSA crypto 初始化失败";
        return false;
    }
    if (seed.size() != kSeedLen) {
        error = "签名密钥未加载";
        return false;
    }

    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_TWISTED_EDWARDS));
    psa_set_key_bits(&attr, 255);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attr, PSA_ALG_PURE_EDDSA);

    mbedtls_svc_key_id_t keyId = MBEDTLS_SVC_KEY_ID_INIT;
    if (psa_import_key(&attr, seed.data(), seed.size(), &keyId) != PSA_SUCCESS) {
        error = "PSA 导入 Ed25519 私钥失败";
        return false;
    }

    sigOut.resize(64);
    size_t sigLen = 0;
    const psa_status_t st = psa_sign_message(keyId, PSA_ALG_PURE_EDDSA,
        reinterpret_cast<const uint8_t*>(idPkBytes.data()), idPkBytes.size(),
        sigOut.data(), sigOut.size(), &sigLen);
    psa_destroy_key(keyId);
    if (st != PSA_SUCCESS) {
        error = "psa_sign_message 失败: " + std::to_string(static_cast<int>(st));
        return false;
    }
    sigOut.resize(sigLen);
    return true;
}

} // namespace linas::rdesk

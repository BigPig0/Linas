#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace lrd {

/**
 * 客户端配置（key = value 行式格式，M0 手写持久化）。
 *
 *   server_host = 127.0.0.1
 *   server_port = 21116
 *   id          = 1855444069          （首次启动自动生成 10 位数字并持久化）
 *   uuid        = <32 位 hex>          （16 字节设备标识）
 *   pk          = <64 位 hex>          （32 字节公钥，M0 为占位，M1 换 Ed25519）
 */
struct ClientConfig {
    std::string serverHost = "127.0.0.1";
    uint16_t serverPort = 21116;
    std::string id;
    std::vector<uint8_t> uuid;
    std::vector<uint8_t> pk;

    /** 读取配置文件；id/uuid/pk 缺失时自动生成（并回写）。返回 false = 读/写失败。 */
    bool LoadOrCreate(const std::string& path);

    bool Save(const std::string& path) const;
};

} // namespace lrd

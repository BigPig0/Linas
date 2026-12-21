#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace lrd {

/**
 * 客户端配置（key = value 行式格式，M0 手写持久化）。
 *
 *   server_url  = http://192.0.2.10:8001/linas   （M1：全功能客户端入口）
 *   server_host = 192.0.2.10                      （linas-host 信令用）
 *   server_port = 21116
 *   id          = 1855444069                        （首次启动自动生成并持久化）
 *   uuid        = <32 位 hex>
 *   pk          = <64 位 hex>
 *   token       = <Bearer token>                    （M1：登录态持久化）
 *   username    = admin
 */
struct ClientConfig {
    std::string serverUrl = "http://127.0.0.1:8090";   // REST 入口（含部署前缀）
    std::string serverHost = "127.0.0.1";
    uint16_t serverPort = 21116;
    std::string id;
    std::vector<uint8_t> uuid;
    std::vector<uint8_t> pk;
    std::string token;
    std::string username;
    std::string role;
    std::string password;                 // 「记住密码」勾选时保存
    std::vector<std::string> serverHistory;  // 登录过的服务器地址（最新在前）
    std::vector<std::string> userHistory;    // 登录过的用户名（最新在前）
    bool navCollapsed = false;            // 左侧导航收起状态（记忆）
    bool rememberPassword = false;
    bool autoLogin = false;               // 启动时自动登录（token 失效则用记住的密码）

    /** 固定配置路径：Windows 为 %APPDATA%\Linas\linas-client.conf（跨工作目录稳定） */
    static std::string DefaultPath();

    /** 读取配置文件；id/uuid/pk 缺失时自动生成（并回写）。返回 false = 读/写失败。 */
    bool LoadOrCreate(const std::string& path);

    bool Save(const std::string& path) const;
};

} // namespace lrd

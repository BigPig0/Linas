#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "database.h"
#include "module.h"

namespace linas {

class CApplication;

/** 用户信息（不含密码）。 */
struct User {
    int         id = 0;
    std::string name;
    std::string role;   // admin / user
};

/**
 * 用户与认证模块。
 *
 * 用户数据存放于 sqlite；密码使用 SHA1(salt + password) 摘要后存储。
 * 另存 NT 哈希 ntHash = MD4(UTF-16LE(口令))（hex），供 SMB/NTLM 认证使用：
 * 创建/重置口令时写入；存量用户在该用户首次口令验证成功后自动回填。
 *
 * 配置（linas.conf）：
 *   [Database] file = ./data/linas.db
 *   [Auth]     adminUser = admin
 *   [Auth]     adminPassword = admin   # 首次运行用于创建管理员
 */
class CAuthManager : public IModule {
public:
    const char* Name() const override { return "auth"; }

    bool Init(CApplication& app) override;
    void Stop() override;

    bool CreateUser(const std::string& name, const std::string& password,
                    const std::string& role = "user");
    bool RemoveUser(const std::string& name);
    bool Verify(const std::string& name, const std::string& password);
    bool GetUser(const std::string& name, User& out);
    std::vector<User> ListUsers();

    /**
     * 取用户的 NT 哈希（16 字节；SMB/NTLM 认证用）。
     * 用户不存在或未存 NT 哈希（存量用户尚未回填）时返回 false。
     */
    bool GetNtHash(const std::string& name, std::string& hash);

    /**
     * 登录：校验口令并签发会话令牌（内存会话，进程内有效）。
     * @return 成功返回令牌；失败返回空串
     */
    std::string Login(const std::string& name, const std::string& password,
                      int ttlSeconds = 86400);

    /** 校验令牌；有效时输出对应用户（会话持久化于 sqlite，重启不掉线）。 */
    bool Validate(const std::string& token, User& out);

    /** 续期令牌；成功返回新的过期时间（unix 秒），失败返回 0。 */
    int64_t Refresh(const std::string& token, int ttlSeconds);

    /** 注销会话。 */
    void Logout(const std::string& token);

private:
    bool InitSchema();

    struct Session {
        int         userId = 0;
        std::string name;
        std::string role;
        int64_t     expireAt = 0;
    };

    CDatabase                                 m_db;
    std::mutex                                m_sessionMutex;
    std::unordered_map<std::string, Session>  m_sessions;
};

} // namespace linas

#pragma once

#include <string>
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
    std::vector<User> ListUsers();

private:
    bool InitSchema();

    CDatabase m_db;
};

} // namespace linas

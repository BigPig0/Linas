#pragma once

#include "auth_manager.h"
#include "fs_notify.h"

namespace linas {

class CApplication;

/**
 * Web API 的根解析/权限策略（IRootPolicy 实现）。
 *
 * 把网盘的 `@public` / `@private` / `share:<名称>` 映射到绝对目录，并复用
 * 现有的共享 ACL（`ShareAllows` / `ShareAllowsWrite`）。当前请求的用户通过
 * `CFsUserScope` 写入 thread_local，因此策略实例可以全局共享、无需每请求重建。
 */
class CWebFsPolicy : public IRootPolicy {
public:
    explicit CWebFsPolicy(CApplication* app) : m_app(app) {}

    bool ResolveRoot(const std::string& rootKey, const std::string& owner,
                     std::string& absPath, std::string& error) override;
    bool CanRead(const std::string& rootKey, const std::string& owner,
                 const std::string& relPath) override;
    bool CanWrite(const std::string& rootKey, const std::string& owner,
                  const std::string& relPath) override;

    /** 当前请求用户（无请求上下文时返回 nullptr）。 */
    static const User* CurrentUser();

private:
    CApplication* m_app = nullptr;
};

/**
 * 请求级用户上下文（RAII）：进入文件写接口前构造，离开时自动恢复。
 * thread_local 让并发请求互不干扰。
 */
class CFsUserScope {
public:
    explicit CFsUserScope(const User& user);
    ~CFsUserScope();
    CFsUserScope(const CFsUserScope&) = delete;
    CFsUserScope& operator=(const CFsUserScope&) = delete;

private:
    const User* m_previous = nullptr;
};

} // namespace linas

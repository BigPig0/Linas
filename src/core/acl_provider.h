#pragma once

#include <string>

namespace linas {

/** 细粒度权限位（与前端 ACL 树的列一一对应）。 */
enum AclPermission : int {
    kAclView     = 1 << 0,
    kAclUpload   = 1 << 1,
    kAclDelete   = 1 << 2,
    kAclDownload = 1 << 3,
    kAclShare    = 1 << 4,
    kAclAll      = kAclView | kAclUpload | kAclDelete | kAclDownload | kAclShare,
};

/**
 * 全局 ACL 判定入口。
 *
 * auth 模块在 linas-web / linas-share 中都会加载，负责实现并注册；
 * share/mount/media/video 等模块通过这里判定，避免各自持有 auth 指针。
 * 未配置（没有 acl_resources 行）时由各模块回退到旧的读/写规则。
 */
class IAclProvider {
public:
    virtual ~IAclProvider() = default;
    virtual bool AclConfigured(const std::string& scope,
                               const std::string& resource) const = 0;
    virtual bool AclAllowed(const std::string& scope, const std::string& resource,
                            const std::string& user, const std::string& group,
                            int permission) const = 0;
};

void SetAclProvider(IAclProvider* provider);
IAclProvider* GetAclProvider();

} // namespace linas

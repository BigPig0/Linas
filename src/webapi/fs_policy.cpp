#include "fs_policy.h"

#include <filesystem>
#include <system_error>

#include "api_server_util.h"
#include "application.h"
#include "config.h"
#include "mount_manager.h"
#include "share.h"
#include "share_access.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

thread_local const User* t_user = nullptr;

bool MountIdFromRoot(const std::string& rootKey, int& id) {
    if(rootKey.rfind("mount:", 0) != 0)
        return false;
    const std::string text = rootKey.substr(6);
    if(text.empty() || text.find_first_not_of("0123456789") != std::string::npos)
        return false;
    try {
        id = std::stoi(text);
    } catch(...) {
        return false;
    }
    return id > 0;
}

bool FindShare(const std::string& name, ShareDef& out) {
    // 文件 API 的 share:<名称> 走 WebDAV 协议；跨协议同名时只取 WebDAV 那个
    const ShareDef* share = FindShareByName(name, "webdav");
    if(share == nullptr)
        return false;
    out = *share;
    return true;
}

} // namespace

const User* CWebFsPolicy::CurrentUser() {
    return t_user;
}

CFsUserScope::CFsUserScope(const User& user) : m_previous(t_user) {
    t_user = &user;
}

CFsUserScope::~CFsUserScope() {
    t_user = m_previous;
}

bool CWebFsPolicy::ResolveRoot(const std::string& rootKey, const std::string& owner,
                               std::string& absPath, std::string& error) {
    error.clear();
    absPath.clear();

    if(rootKey == "@private") {
        if(owner.empty()) {
            error = "私人空间缺少用户名";
            return false;
        }
        absPath = (fs::path(FilesRoot()) / ".users" / owner).string();
    } else if(rootKey.rfind("mount:", 0) == 0) {
        int id = 0;
        if(!MountIdFromRoot(rootKey, id)) {
            error = "本地文件夹根键非法";
            return false;
        }
        auto* mounts = m_app == nullptr
                           ? nullptr
                           : dynamic_cast<CMountManager*>(m_app->FindModule("mount"));
        if(mounts == nullptr) {
            error = "本地文件夹模块未加载";
            return false;
        }
        if(!mounts->LocalRootPath(id, absPath, error))
            return false;
    } else if(rootKey.rfind("share:", 0) == 0) {
        const std::string name = rootKey.substr(6);
        ShareDef share;
        if(name.empty() || !FindShare(name, share) || share.path.empty()) {
            error = "共享不存在: " + name;
            return false;
        }
        absPath = share.path;
    } else {
        error = "未知的根: " + rootKey;
        return false;
    }

    absPath = fs::absolute(fs::path(absPath)).lexically_normal().string();
    return true;
}

bool CWebFsPolicy::CanRead(const std::string& rootKey, const std::string& owner,
                           const std::string& relPath) {
    (void)relPath;
    const User* user = CurrentUser();
    if(user == nullptr)
        return false;

    if(rootKey == "@private")
        return !owner.empty() && owner == user->name;

    if(rootKey.rfind("mount:", 0) == 0) {
        int id = 0;
        auto* mounts = m_app == nullptr
                           ? nullptr
                           : dynamic_cast<CMountManager*>(m_app->FindModule("mount"));
        return mounts != nullptr && MountIdFromRoot(rootKey, id)
               && mounts->CanAccess(id, user->name, user->role, user->role == "admin",
                                    false);
    }

    if(rootKey.rfind("share:", 0) == 0) {
        ShareDef share;
        if(!FindShare(rootKey.substr(6), share))
            return false;
        return ShareAllows(*user, share, "webdav");
    }
    return false;
}

bool CWebFsPolicy::CanWrite(const std::string& rootKey, const std::string& owner,
                            const std::string& relPath) {
    (void)relPath;
    const User* user = CurrentUser();
    if(user == nullptr)
        return false;

    if(rootKey == "@private") {
        return owner == user->name;      // 网盘是用户自己的上传空间，恒可写
    }

    if(rootKey.rfind("mount:", 0) == 0) {
        int id = 0;
        auto* mounts = m_app == nullptr
                           ? nullptr
                           : dynamic_cast<CMountManager*>(m_app->FindModule("mount"));
        return mounts != nullptr && MountIdFromRoot(rootKey, id)
               && mounts->CanAccess(id, user->name, user->role, user->role == "admin",
                                    true);
    }

    if(rootKey.rfind("share:", 0) == 0) {
        ShareDef share;
        if(!FindShare(rootKey.substr(6), share))
            return false;
        return ShareAllowsWrite(*user, share, "webdav");
    }
    return false;
}

} // namespace linas

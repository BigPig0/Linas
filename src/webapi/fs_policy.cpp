#include "fs_policy.h"

#include <filesystem>
#include <system_error>

#include "api_server_util.h"
#include "config.h"
#include "share.h"
#include "share_access.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

thread_local const User* t_user = nullptr;

bool FindShare(const std::string& name, ShareDef& out) {
    for(const auto& share : ParseSharesFromConfig()) {
        if(share.name == name) {
            out = share;
            return true;
        }
    }
    return false;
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

    if(rootKey == "@public") {
        absPath = FilesRoot();
    } else if(rootKey == "@private") {
        if(owner.empty()) {
            error = "私人空间缺少用户名";
            return false;
        }
        absPath = (fs::path(FilesRoot()) / ".users" / owner).string();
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
    if(rootKey == "@public")
        return true;

    const User* user = CurrentUser();
    if(user == nullptr)
        return false;

    if(rootKey == "@private")
        return !owner.empty() && owner == user->name;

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
    if(rootKey == "@public")
        return CConfig::GetBool("Files", "writable", true);

    const User* user = CurrentUser();
    if(user == nullptr)
        return false;

    if(rootKey == "@private") {
        return owner == user->name && CConfig::GetBool("Files", "writable", true);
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

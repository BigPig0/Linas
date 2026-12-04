#include "share_access.h"

#include "acl_provider.h"

#include <algorithm>

#include "auth_manager.h"
#include "share.h"

namespace linas {

namespace {

bool Listed(const std::vector<std::string>& list, const std::string& value) {
    return std::find(list.begin(), list.end(), value) != list.end();
}

bool ReadAllowed(const User& user, const ShareDef& share) {
    if(user.role == "guest" && share.guestOk)
        return true;
    return Listed(share.readUsers, user.name) || Listed(share.writeUsers, user.name)
           || Listed(share.readGroups, user.role) || Listed(share.writeGroups, user.role);
}

bool WriteAllowed(const User& user, const ShareDef& share) {
    if(user.role == "guest")
        return share.guestOk && share.guestWrite;
    return Listed(share.writeUsers, user.name) || Listed(share.writeGroups, user.role);
}

} // namespace

bool ShareServiceAllowed(const ShareDef& share, const std::string& service) {
    if(service.empty())
        return true;
    if(share.protocol.empty())
        return false;
    return share.protocol == service;
}

bool ShareAllowsPerm(const User& user, const ShareDef& share,
                     const std::string& service, int permission) {
    if(!ShareServiceAllowed(share, service))
        return false;
    if(auto* provider = GetAclProvider();
       provider != nullptr && provider->AclConfigured("share", share.name)) {
        return provider->AclAllowed("share", share.name, user.name, user.role, permission);
    }
    // 旧规则回退：读 = 查看/下载；写 = 上传/删除/分享
    if(permission & (kAclView | kAclDownload))
        return ReadAllowed(user, share);
    if(permission & (kAclUpload | kAclDelete | kAclShare))
        return WriteAllowed(user, share);
    return false;
}

bool ShareAllows(const User& user, const ShareDef& share, const std::string& service) {
    return ShareAllowsPerm(user, share, service, kAclView);
}

bool ShareAllowsWrite(const User& user, const ShareDef& share, const std::string& service) {
    return ShareAllowsPerm(user, share, service, kAclUpload);
}

} // namespace linas

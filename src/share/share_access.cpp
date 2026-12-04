#include "share_access.h"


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
    // 共享是 FTP/SMB/SFTP/WebDAV 协议资源：权限按协议定义只分读/写，
    // 不使用 Linas 业务的 5 位细粒度 ACL。
    (void)permission;
    return permission & (kAclView | kAclDownload)
               ? ReadAllowed(user, share)
               : WriteAllowed(user, share);
}

bool ShareAllows(const User& user, const ShareDef& share, const std::string& service) {
    return ShareAllowsPerm(user, share, service, kAclView);
}

bool ShareAllowsWrite(const User& user, const ShareDef& share, const std::string& service) {
    return ShareAllowsPerm(user, share, service, kAclUpload);
}

} // namespace linas

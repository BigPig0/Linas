#include "share_access.h"

#include "auth_manager.h"
#include "share.h"

namespace linas {

bool ShareServiceAllowed(const ShareDef& share, const std::string& service) {
    if(service.empty() || share.services.empty())
        return true;                       // 空 = 对所有服务可见
    for(const auto& svc : share.services) {
        if(svc == service)
            return true;
    }
    return false;
}

bool ShareAllows(const User& user, const ShareDef& share, const std::string& service) {
    if(!ShareServiceAllowed(share, service))
        return false;
    if(user.role == "admin")
        return true;                       // 管理员始终可访问
    if(!share.users.empty()) {             // 用户名白名单：非空时作为追加限制
        bool listed = false;
        for(const auto& name : share.users) {
            if(name == user.name) {
                listed = true;
                break;
            }
        }
        if(!listed)
            return false;
    }
    if(share.roles.empty())
        return true;
    for(const auto& role : share.roles) {
        if(role == user.role)
            return true;
    }
    return false;
}

bool ShareAllowsWrite(const User& user, const ShareDef& share, const std::string& service) {
    return share.writable && ShareAllows(user, share, service);
}

} // namespace linas

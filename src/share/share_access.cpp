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

bool ShareAllows(const User& user, const ShareDef& share, const std::string& service) {
    if(!ShareServiceAllowed(share, service))
        return false;
    return ReadAllowed(user, share);
}

bool ShareAllowsWrite(const User& user, const ShareDef& share, const std::string& service) {
    if(!ShareServiceAllowed(share, service))
        return false;
    return WriteAllowed(user, share);
}

} // namespace linas

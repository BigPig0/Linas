#pragma once

#include <string>
#include <vector>

namespace linas {

/** 一个共享目录定义（对应配置中的 [Share.<name>] 段）。 */
struct ShareDef {
    std::string              name;
    std::string              path;
    bool                     writable = true;   // 是否允许写入
    std::vector<std::string> roles;             // 允许访问的角色；空=任意已登录用户
    std::vector<std::string> users;             // L3：允许访问的用户名白名单；空=不限制（管理员始终可访问）
    std::vector<std::string> services;          // L3：暴露给哪些服务（ftp/webdav/smb/sftp）；空=全部
    bool                     smbEncrypt = false; // SMB 3.x：该共享要求加密（ShareFlags）
};

} // namespace linas

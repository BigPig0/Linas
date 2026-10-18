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

/** 从配置（CConfig）解析共享定义（shares= 与 [Share.<name>] 段） */
std::vector<ShareDef> ParseSharesFromConfig();

/**
 * 校验一次共享变更（新增/修改）：
 * 名称（1-32、字母数字 _-.、非 IPC$、大小写不敏感唯一）、路径（非空、非根目录、
 * 已存在则必须是目录、不得与其它共享同目录）。
 * @param isNew true = 新增（名称须不重复），false = 修改（须已存在）
 */
bool ValidateShareChange(const std::vector<ShareDef>& current, const ShareDef& candidate,
                         bool isNew, std::string& error);

} // namespace linas

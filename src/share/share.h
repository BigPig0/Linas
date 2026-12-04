#pragma once

#include <string>
#include <vector>

namespace linas {

/**
 * 一个协议专属共享定义（对应配置中的 [Share.<name>] 段）。
 *
 * 授权是显式白名单：未出现在任何列表中的用户/组没有任何权限；管理员也不例外。
 * read/write 分开授权，write 同时隐含 read。组名对应用户的 role（admin/user/child/guest）。
 */
struct ShareDef {
    int                      id = 0;              // 数据库 shares.id（内部键）
    std::string              name;
    std::string              path;
    std::string              protocol;            // ftp/smb/sftp/webdav（每个共享只启用一种协议）
    std::vector<std::string> readUsers;           // 可读用户
    std::vector<std::string> writeUsers;          // 可写用户（同时可读）
    std::vector<std::string> readGroups;          // 可读用户组
    std::vector<std::string> writeGroups;         // 可写用户组（同时可读）
    bool                     smbEncrypt = false;  // SMB 3.x：该共享要求加密（仅 SMB）
    bool                     guestOk = false;     // 允许访客（对应 Samba public/guest ok）
    bool                     guestWrite = false;  // 访客可写（Samba public + writable）
};

/** 从配置（CConfig）解析共享定义（仅用于旧配置迁移/回退） */
std::vector<ShareDef> ParseSharesFromConfig();

/** 共享定义提供者（数据库由 CShareManager 实现并注册）。 */
class IShareProvider {
public:
    virtual ~IShareProvider() = default;
    virtual std::vector<ShareDef> ListShares() const = 0;
    virtual const ShareDef* FindShare(const std::string& name,
                                      const std::string& service = std::string()) const = 0;
};
void SetShareProvider(IShareProvider* provider);
IShareProvider* GetShareProvider();

/** 当前共享列表（优先数据库；未注册时回退配置） */
std::vector<ShareDef> ListShares();
/** 按名称查找（service 非空时限定协议） */
const ShareDef* FindShareByName(const std::string& name,
                                const std::string& service = std::string());

/**
 * 校验一次共享变更（新增/修改）：
 * 名称（1-32、字母数字 _-.、非 IPC$、大小写不敏感唯一）、路径（非空、非根目录、
 * 已存在则必须是目录）、协议（ftp/smb/sftp/webdav 四选一）。
 * 同一目录允许以不同协议分别共享，但同协议内不允许重复。
 * @param isNew true = 新增（名称须不重复），false = 修改（须已存在）
 */
bool ValidateShareChange(const std::vector<ShareDef>& current, const ShareDef& candidate,
                         bool isNew, std::string& error);

} // namespace linas

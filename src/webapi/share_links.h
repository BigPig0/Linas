#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "database.h"

namespace linas {

/**
 * 公开分享链接（无需账号即可访问的只读链接）。
 *
 * 数据表 `share_links`：
 *   id / token / share / path(共享内相对路径) / salt / password(sha1(salt+pwd))
 *   / expires_at(unix 秒，0=永久) / created_by / created_at / downloads / enabled
 *
 * 安全：
 * - token 为 32 位随机十六进制；口令用随机盐 + SHA-1 存储（与用户口令同法）；
 * - 访问时校验链接启用且未过期，且请求路径必须落在链接指向的子树内（防越权）；
 * - 只读（不支持上传/删除/重命名）。
 */
class CShareLinks {
public:
    struct Link {
        int64_t     id = 0;
        int64_t     shareId = 0;
        std::string token;
        std::string share;
        std::string path;          // 共享内相对路径（'' = 共享根）
        bool        hasPassword = false;
        int64_t     expiresAt = 0; // 0 = 永久
        std::string createdBy;
        int64_t     createdAt = 0;
        uint64_t    downloads = 0;
        bool        enabled = true;
    };

    bool Open(const DbConfig& config);
    void Close();

    /** 新建链接；成功时输出完整记录（含 token） */
    bool Create(int64_t shareId, const std::string& share, const std::string& path,
                const std::string& password, int64_t expiresAt,
                const std::string& createdBy, Link& out, std::string& error);
    /** 兼容旧调用（无 share_id） */
    bool Create(const std::string& share, const std::string& path,
                const std::string& password, int64_t expiresAt,
                const std::string& createdBy, Link& out, std::string& error) {
        return Create(0, share, path, password, expiresAt, createdBy, out, error);
    }
    /** 列出（user 为空 = 全部；否则只看该用户创建的） */
    std::vector<Link> List(const std::string& user, int limit = 200);
    bool Remove(int64_t id, const std::string& user, bool isAdmin, std::string& error);
    /** 共享重命名后同步更新链接里的共享名 */
    bool RenameShare(const std::string& oldName, const std::string& newName);
    /** 按 share_id 更新链接里的显示名称（跨协议同名时不会误改别的共享） */
    bool UpdateShareName(int64_t shareId, const std::string& newName);

    /** 按 token 取链接（含口令摘要，供校验）；不存在/未启用/过期返回 false */
    bool Resolve(const std::string& token, Link& out, std::string& error);
    /** 校验口令（链接无口令时返回 true） */
    bool CheckPassword(const Link& link, const std::string& password) const;
    /** 计数一次下载 */
    void CountDownload(int64_t id);

private:
    bool InitSchema();
    CDatabase m_db;
};

} // namespace linas

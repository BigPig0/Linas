#include "share_links.h"

#include <cstdlib>
#include <ctime>
#include <random>

#include "log.h"
#include "random.h"
#include "sha1.h"
#include "schema.h"
#include "sql.h"

namespace linas {

namespace {

constexpr const char* kHex = "0123456789abcdef";

std::string RandomHex(size_t bytes) {
    // 分享链接 token 是公开访问凭据 → 必须用 CSPRNG（此前 mt19937 播种，熵仅约 32 位）
    return CryptoRandomHex(static_cast<int>(bytes));
}

std::string Sha1Hex(const std::string& input) {
    return crypto::SHA1::ComputeHex(reinterpret_cast<const uint8_t*>(input.data()),
                                    input.size());
}

std::string Escape(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for(char c : value) {
        if(c == '\'')
            out += "''";
        else
            out.push_back(c);
    }
    return out;
}

} // namespace

bool CShareLinks::Open(const DbConfig& config) {
    return m_db.Open(config) && InitSchema();
}

void CShareLinks::Close() {
    m_db.Close();
}

bool CShareLinks::InitSchema() {
    const SqlDialect sql = DialectOf(m_db);
    if(!m_db.Execute("CREATE TABLE IF NOT EXISTS share_links ("
                     "  id         " + std::string(sql.AutoIncrementPk()) + ","
                     "  token      VARCHAR(64) UNIQUE,"
                     "  share      VARCHAR(128),"
                     "  path       VARCHAR(1024),"
                     "  salt       VARCHAR(64),"
                     "  password   VARCHAR(64),"
                     "  expires_at BIGINT,"
                     "  created_by VARCHAR(128),"
                     "  created_at BIGINT,"
                     "  downloads  BIGINT,"
                     "  enabled    INTEGER,"
                     "  share_id   INTEGER DEFAULT 0"
                     ");"))
        return false;
    if(!ColumnExists(m_db, "share_links", "share_id"))
        m_db.Execute("ALTER TABLE share_links ADD COLUMN share_id INTEGER DEFAULT 0;");
    EnsureIndex(m_db, "idx_share_links_token", "share_links", "token");
    CSchema::Set(m_db, "share_links", 1);
    return true;
}

bool CShareLinks::Create(int64_t shareId, const std::string& share,
                         const std::string& path, const std::string& password,
                         int64_t expiresAt, const std::string& createdBy,
                         Link& out, std::string& error) {
    error.clear();
    if(share.empty()) {
        error = "缺少共享名";
        return false;
    }
    Link link;
    link.token = RandomHex(16);
    link.shareId = shareId;
    link.share = share;
    link.path = path;
    while(!link.path.empty() && link.path.front() == '/')
        link.path.erase(0, 1);
    link.expiresAt = expiresAt;
    link.createdBy = createdBy;
    link.createdAt = static_cast<int64_t>(std::time(nullptr));
    link.hasPassword = !password.empty();
    std::string salt, digest;
    if(link.hasPassword) {
        salt = RandomHex(8);
        digest = Sha1Hex(salt + password);
    }
    if(!m_db.Execute(SqlDialect(m_db.Backend()).ReplacePrefix("share_links",
            "token,share,path,salt,password,expires_at,created_by,created_at,downloads,enabled,share_id")
            + " VALUES('" + Escape(link.token) + "','" + Escape(link.share) + "','"
            + Escape(link.path) + "','" + Escape(salt) + "','" + Escape(digest) + "',"
            + std::to_string(link.expiresAt) + ",'" + Escape(link.createdBy) + "',"
            + std::to_string(link.createdAt) + ",0,1," + std::to_string(link.shareId) + ");")) {
        error = "写入数据库失败";
        return false;
    }
    {
        auto r = m_db.Query("SELECT id FROM share_links WHERE token='" + Escape(link.token)
                            + "';");
        if(r != nullptr && r->Next())
            link.id = r->GetInt64(1);
    }
    out = link;
    LINAS_INFO("创建分享链接: %s（共享 %s，路径 %s，%s，%s）", link.token.c_str(),
               link.share.c_str(), link.path.empty() ? "/" : link.path.c_str(),
               link.hasPassword ? "有口令" : "无口令",
               link.expiresAt == 0 ? "永久" : "有有效期");
    return true;
}

std::vector<CShareLinks::Link> CShareLinks::List(const std::string& user, int limit) {
    std::vector<Link> out;
    if(limit <= 0 || limit > 1000)
        limit = 200;
    std::string sql = "SELECT id,token,share,path,salt,expires_at,created_by,created_at,"
                      "downloads,enabled,share_id FROM share_links";
    if(!user.empty())
        sql += " WHERE created_by='" + Escape(user) + "'";
    sql += " ORDER BY id DESC LIMIT " + std::to_string(limit) + ";";
    auto r = m_db.Query(sql);
    if(r == nullptr)
        return out;
    while(r->Next()) {
        Link link;
        link.id = r->GetInt64(1);
        link.token = r->GetString(2);
        link.share = r->GetString(3);
        link.path = r->GetString(4);
        link.hasPassword = !r->GetString(5).empty();
        link.expiresAt = r->GetInt64(6);
        link.createdBy = r->GetString(7);
        link.createdAt = r->GetInt64(8);
        link.downloads = static_cast<uint64_t>(r->GetInt64(9));
        link.enabled = r->GetInt(10) != 0;
        link.shareId = r->GetInt64(11);
        out.push_back(std::move(link));
    }
    return out;
}

bool CShareLinks::UpdateShareName(int64_t shareId, const std::string& newName) {
    if(shareId <= 0 || newName.empty())
        return true;
    return m_db.Execute("UPDATE share_links SET share='" + Escape(newName)
                        + "' WHERE share_id=" + std::to_string(shareId) + ";");
}

bool CShareLinks::RenameShare(const std::string& oldName, const std::string& newName) {
    if(oldName.empty() || newName.empty() || oldName == newName)
        return true;
    return m_db.Execute("UPDATE share_links SET share='" + Escape(newName)
                        + "' WHERE share='" + Escape(oldName) + "';");
}

bool CShareLinks::Remove(int64_t id, const std::string& user, bool isAdmin,
                         std::string& error) {
    error.clear();
    auto r = m_db.Query("SELECT created_by FROM share_links WHERE id=" + std::to_string(id) + ";");
    if(r == nullptr || !r->Next()) {
        error = "链接不存在";
        return false;
    }
    if(!isAdmin && r->GetString(1) != user) {
        error = "无权删除他人的链接";
        return false;
    }
    if(!m_db.Execute("DELETE FROM share_links WHERE id=" + std::to_string(id) + ";")) {
        error = "删除失败";
        return false;
    }
    return true;
}

bool CShareLinks::Resolve(const std::string& token, Link& out, std::string& error) {
    error.clear();
    if(token.empty() || token.size() > 64) {
        error = "无效链接";
        return false;
    }
    auto r = m_db.Query("SELECT id,token,share,path,salt,password,expires_at,created_by,"
                        "created_at,downloads,enabled,share_id FROM share_links WHERE token='"
                        + Escape(token) + "';");
    if(r == nullptr || !r->Next()) {
        error = "链接不存在";
        return false;
    }
    out.id = r->GetInt64(1);
    out.token = r->GetString(2);
    out.share = r->GetString(3);
    out.path = r->GetString(4);
    const std::string digest = r->GetString(6);
    out.hasPassword = !digest.empty();
    out.expiresAt = r->GetInt64(7);
    out.createdBy = r->GetString(8);
    out.createdAt = r->GetInt64(9);
    out.downloads = static_cast<uint64_t>(r->GetInt64(10));
    out.enabled = r->GetInt(11) != 0;
    out.shareId = r->GetInt64(12);
    if(!out.enabled) {
        error = "链接已被禁用";
        return false;
    }
    // 到期时刻即失效（含等号：到点后不再可用）
    if(out.expiresAt > 0 && out.expiresAt <= static_cast<int64_t>(std::time(nullptr))) {
        error = "链接已过期";
        return false;
    }
    return true;
}

bool CShareLinks::CheckPassword(const Link& link, const std::string& password) const {
    if(!link.hasPassword)
        return true;
    auto r = const_cast<CShareLinks*>(this)->m_db.Query(
        "SELECT salt,password FROM share_links WHERE id=" + std::to_string(link.id) + ";");
    if(r == nullptr || !r->Next())
        return false;
    const std::string salt = r->GetString(1);
    const std::string digest = r->GetString(2);
    return !digest.empty() && Sha1Hex(salt + password) == digest;
}

void CShareLinks::CountDownload(int64_t id) {
    m_db.Execute("UPDATE share_links SET downloads=downloads+1 WHERE id="
                 + std::to_string(id) + ";");
}

} // namespace linas

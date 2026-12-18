#include "fs_index.h"

#include <ctime>

#include "fs_path.h"
#include "log.h"
#include "sql.h"

namespace linas {

namespace {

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

int64_t Now() {
    return static_cast<int64_t>(std::time(nullptr));
}

const char* kEntryColumns =
    "id,root,owner,rel_path,parent_path,name,kind,size,mtime,inode,"
    "content_hash,hash_state,version,deleted,created_at,updated_at,modified_by";

FsEntry ReadEntry(CQueryResult& row) {
    FsEntry e;
    e.id          = row.GetInt64(1);
    e.root        = row.GetString(2);
    e.owner       = row.GetString(3);
    e.relPath     = row.GetString(4);
    e.parentPath  = row.GetString(5);
    e.name        = row.GetString(6);
    e.kind        = row.GetInt(7);
    e.size        = row.GetInt64(8);
    e.mtime       = row.GetInt64(9);
    e.inode       = row.GetString(10);
    e.contentHash = row.GetString(11);
    e.hashState   = row.GetInt(12);
    e.version     = row.GetInt64(13);
    e.deleted     = row.GetInt(14) != 0;
    e.createdAt   = row.GetInt64(15);
    e.updatedAt   = row.GetInt64(16);
    e.modifiedBy  = row.GetString(17);
    return e;
}

} // namespace

bool CFsIndex::EnsureSchema(CDatabase& db) {
    const SqlDialect sql = DialectOf(db);
    if(!db.Execute(
           "CREATE TABLE IF NOT EXISTS fs_entries ("
           "  id           " + std::string(sql.AutoIncrementPk()) + ","
           "  root         VARCHAR(32)  NOT NULL,"
           "  owner        VARCHAR(128) NOT NULL DEFAULT '',"
           "  path_hash    CHAR(40)     NOT NULL UNIQUE,"
           "  rel_path     VARCHAR(4096) NOT NULL,"
           "  parent_path  VARCHAR(4096) NOT NULL DEFAULT '',"
           "  parent_hash  CHAR(40)     NOT NULL DEFAULT '',"
           "  name         VARCHAR(255) NOT NULL,"
           "  kind         INTEGER      NOT NULL DEFAULT 1,"
           "  size         BIGINT       NOT NULL DEFAULT 0,"
           "  mtime        BIGINT       NOT NULL DEFAULT 0,"
           "  inode        VARCHAR(64)  NOT NULL DEFAULT '',"
           "  content_hash CHAR(64)     NOT NULL DEFAULT '',"
           "  hash_state   INTEGER      NOT NULL DEFAULT 0,"
           "  version      BIGINT       NOT NULL DEFAULT 0,"
           "  deleted      INTEGER      NOT NULL DEFAULT 0,"
           "  created_at   BIGINT       NOT NULL DEFAULT 0,"
           "  updated_at   BIGINT       NOT NULL DEFAULT 0"
           ");"))
        return false;

    // 目录列举与改名识别都要求这些索引；MySQL 不支持 CREATE INDEX IF NOT EXISTS
    return EnsureIndex(db, "idx_fs_parent", "fs_entries", "root,owner,parent_hash,name")
           && EnsureIndex(db, "idx_fs_hash", "fs_entries", "content_hash")
           && EnsureIndex(db, "idx_fs_inode", "fs_entries", "root,owner,inode")
           && EnsureIndex(db, "idx_fs_updated", "fs_entries", "updated_at");
}

bool CFsIndex::Find(const std::string& root, const std::string& owner,
                    const std::string& relPath, FsEntry& out, bool includeDeleted) {
    const std::string hash = CFsPath::PathHash(root, owner, relPath);
    auto row = m_db.Query("SELECT " + std::string(kEntryColumns)
                          + " FROM fs_entries WHERE path_hash='" + Escape(hash) + "'"
                          + (includeDeleted ? "" : " AND deleted=0") + ";");
    if(row == nullptr || !row->Next())
        return false;
    out = ReadEntry(*row);
    return true;
}

bool CFsIndex::GetById(int64_t id, FsEntry& out, bool includeDeleted) {
    if(id <= 0)
        return false;
    auto row = m_db.Query("SELECT " + std::string(kEntryColumns)
                          + " FROM fs_entries WHERE id=" + std::to_string(id)
                          + (includeDeleted ? "" : " AND deleted=0") + ";");
    if(row == nullptr || !row->Next())
        return false;
    out = ReadEntry(*row);
    return true;
}

bool CFsIndex::FindByInode(const std::string& root, const std::string& owner,
                           const std::string& inode, FsEntry& out, bool includeDeleted) {
    if(inode.empty())
        return false;
    auto row = m_db.Query("SELECT " + std::string(kEntryColumns)
                          + " FROM fs_entries WHERE root='" + Escape(root)
                          + "' AND owner='" + Escape(owner) + "' AND inode='"
                          + Escape(inode) + "'"
                          + (includeDeleted ? "" : " AND deleted=0")
                          + " ORDER BY deleted ASC, id ASC LIMIT 1;");
    if(row == nullptr || !row->Next())
        return false;
    out = ReadEntry(*row);
    return true;
}

bool CFsIndex::Upsert(FsEntry& entry, std::string& error) {
    error.clear();
    if(entry.relPath.size() > CFsPath::kMaxRelBytes) {
        error = "路径过长";
        return false;
    }
    if(entry.name.empty())
        entry.name = CFsPath::NameOf(entry.relPath);
    if(entry.name.size() > CFsPath::kMaxNameBytes) {
        error = "文件名过长";
        return false;
    }
    if(entry.parentPath.empty() && !entry.relPath.empty())
        entry.parentPath = CFsPath::ParentOf(entry.relPath);

    const std::string hash = CFsPath::PathHash(entry.root, entry.owner, entry.relPath);
    const std::string parentHash =
        CFsPath::PathHash(entry.root, entry.owner, entry.parentPath);

    FsEntry existing;
    const bool found = (entry.id > 0) ? GetById(entry.id, existing, true)
                                      : Find(entry.root, entry.owner, entry.relPath,
                                             existing, true);
    const int64_t now = Now();

    if(!found) {
        if(entry.version <= 0)
            entry.version = 1;
        if(entry.createdAt <= 0)
            entry.createdAt = now;
        entry.updatedAt = now;
        entry.id = 0;

        if(!m_db.Execute(
               "INSERT INTO fs_entries("
               "root,owner,path_hash,rel_path,parent_path,parent_hash,name,kind,size,mtime,"
               "inode,content_hash,hash_state,version,deleted,created_at,updated_at,"
               "modified_by)"
               " VALUES('"
               + Escape(entry.root) + "','" + Escape(entry.owner) + "','"
               + Escape(hash) + "','" + Escape(entry.relPath) + "','"
               + Escape(entry.parentPath) + "','" + Escape(parentHash) + "','"
               + Escape(entry.name) + "'," + std::to_string(entry.kind) + ","
               + std::to_string(entry.size) + "," + std::to_string(entry.mtime) + ",'"
               + Escape(entry.inode) + "','" + Escape(entry.contentHash) + "',"
               + std::to_string(entry.hashState) + "," + std::to_string(entry.version) + ","
               + (entry.deleted ? "1" : "0") + "," + std::to_string(entry.createdAt) + ","
               + std::to_string(entry.updatedAt) + ",'" + Escape(entry.modifiedBy)
               + "');")) {
            error = "写入 fs_entries 失败";
            return false;
        }

        auto created = m_db.Query("SELECT id FROM fs_entries WHERE path_hash='"
                                  + Escape(hash) + "';");
        if(created == nullptr || !created->Next()) {
            error = "回读 fs_entries.id 失败";
            return false;
        }
        entry.id = created->GetInt64(1);
        return true;
    }

    entry.id = existing.id;
    entry.createdAt = existing.createdAt > 0 ? existing.createdAt : now;
    if(entry.version <= 0)
        entry.version = existing.version;
    entry.updatedAt = now;

    if(!m_db.Execute(
           "UPDATE fs_entries SET root='" + Escape(entry.root)
           + "',owner='" + Escape(entry.owner)
           + "',path_hash='" + Escape(hash)
           + "',rel_path='" + Escape(entry.relPath)
           + "',parent_path='" + Escape(entry.parentPath)
           + "',parent_hash='" + Escape(parentHash)
           + "',name='" + Escape(entry.name)
           + "',kind=" + std::to_string(entry.kind)
           + ",size=" + std::to_string(entry.size)
           + ",mtime=" + std::to_string(entry.mtime)
           + ",inode='" + Escape(entry.inode)
           + "',content_hash='" + Escape(entry.contentHash)
           + "',hash_state=" + std::to_string(entry.hashState)
           + ",version=" + std::to_string(entry.version)
           + ",deleted=" + (entry.deleted ? "1" : "0")
           + ",created_at=" + std::to_string(entry.createdAt)
           + ",updated_at=" + std::to_string(entry.updatedAt)
           + ",modified_by='" + Escape(entry.modifiedBy)
           + "' WHERE id=" + std::to_string(entry.id) + ";")) {
        error = "更新 fs_entries 失败";
        return false;
    }
    return true;
}

bool CFsIndex::ListChildren(const std::string& root, const std::string& owner,
                            const std::string& parentPath, std::vector<FsEntry>& out,
                            bool includeDeleted) {
    out.clear();
    const std::string parentHash = CFsPath::PathHash(root, owner, parentPath);
    const SqlDialect sql = DialectOf(m_db);
    auto rows = m_db.Query(
        "SELECT " + std::string(kEntryColumns) + " FROM fs_entries WHERE root='"
        + Escape(root) + "' AND owner='" + Escape(owner) + "' AND parent_hash='"
        + Escape(parentHash) + "'"
        + (includeDeleted ? "" : " AND deleted=0")
        + " ORDER BY kind DESC, " + sql.CaseInsensitiveOrder("name") + ", id ASC;");
    if(rows == nullptr)
        return false;
    while(rows->Next())
        out.push_back(ReadEntry(*rows));
    return true;
}

bool CFsIndex::ListSubtree(const std::string& root, const std::string& owner,
                           const std::string& relPath, std::vector<FsEntry>& out,
                           bool includeDeleted) {
    out.clear();
    if(relPath.empty())
        return false;

    // LIKE 的通配符转义：用 '!' 作为转义符（反斜杠在 MySQL 关闭转义后语义不同）
    std::string pattern;
    pattern.reserve(relPath.size() + 4);
    for(char c : relPath) {
        if(c == '!' || c == '%' || c == '_')
            pattern.push_back('!');
        pattern.push_back(c);
    }
    pattern += "/%";

    auto rows = m_db.Query(
        "SELECT " + std::string(kEntryColumns) + " FROM fs_entries WHERE root='"
        + Escape(root) + "' AND owner='" + Escape(owner) + "' AND rel_path LIKE '"
        + Escape(pattern) + "' ESCAPE '!'"
        + (includeDeleted ? "" : " AND deleted=0")
        + " ORDER BY rel_path ASC;");
    if(rows == nullptr)
        return false;
    while(rows->Next())
        out.push_back(ReadEntry(*rows));
    return true;
}

bool CFsIndex::MarkDeleted(int64_t id, std::string& error) {    error.clear();
    if(id <= 0) {
        error = "无效条目";
        return false;
    }
    if(!m_db.Execute("UPDATE fs_entries SET deleted=1, version=version+1, updated_at="
                     + std::to_string(Now()) + " WHERE id=" + std::to_string(id) + ";")) {
        error = "标记删除失败";
        return false;
    }
    return true;
}

bool CFsIndex::Remove(int64_t id, std::string& error) {
    error.clear();
    if(id <= 0) {
        error = "无效条目";
        return false;
    }
    if(!m_db.Execute("DELETE FROM fs_entries WHERE id=" + std::to_string(id) + ";")) {
        error = "删除索引行失败";
        return false;
    }
    return true;
}

bool CFsIndex::UpdatePath(int64_t id, const std::string& newRelPath, std::string& error) {    error.clear();
    if(id <= 0 || newRelPath.size() > CFsPath::kMaxRelBytes) {
        error = "非法路径";
        return false;
    }

    FsEntry entry;
    if(!GetById(id, entry, true)) {
        error = "条目不存在";
        return false;
    }

    const std::string parent = CFsPath::ParentOf(newRelPath);
    const std::string name = CFsPath::NameOf(newRelPath);
    const std::string hash = CFsPath::PathHash(entry.root, entry.owner, newRelPath);
    const std::string parentHash = CFsPath::PathHash(entry.root, entry.owner, parent);

    if(!m_db.Execute(
           "UPDATE fs_entries SET rel_path='" + Escape(newRelPath)
           + "',parent_path='" + Escape(parent)
           + "',parent_hash='" + Escape(parentHash)
           + "',path_hash='" + Escape(hash)
           + "',name='" + Escape(name)
           + "',version=version+1,updated_at=" + std::to_string(Now())
           + " WHERE id=" + std::to_string(id) + ";")) {
        error = "更新路径失败";
        return false;
    }
    return true;
}

bool CFsIndex::Count(const std::string& root, const std::string& owner,
                     int64_t& files, int64_t& dirs, int64_t& bytes) {
    files = dirs = bytes = 0;
    auto row = m_db.Query(
        "SELECT COALESCE(SUM(CASE WHEN kind=1 THEN 1 ELSE 0 END),0),"
        "       COALESCE(SUM(CASE WHEN kind=2 THEN 1 ELSE 0 END),0),"
        "       COALESCE(SUM(CASE WHEN kind=1 THEN size ELSE 0 END),0)"
        " FROM fs_entries WHERE root='" + Escape(root) + "' AND owner='"
        + Escape(owner) + "' AND deleted=0;");
    if(row == nullptr || !row->Next())
        return false;
    files = row->GetInt64(1);
    dirs = row->GetInt64(2);
    bytes = row->GetInt64(3);
    return true;
}

bool CFsIndex::Search(const std::string& root, const std::string& owner,
                      const std::string& query, const std::string& pathPrefix,
                      int kind, int limit, int offset, std::vector<FsEntry>& out,
                      int64_t* total) {
    out.clear();
    if(total != nullptr)
        *total = 0;
    if(query.empty())
        return false;

    // LIKE 转义：'%'/'_'/'!' 前加 '!'，与 ListSubtree 保持一致
    auto likeEscape = [](const std::string& value) {
        std::string out;
        out.reserve(value.size() + 8);
        for(char c : value) {
            if(c == '!' || c == '%' || c == '_')
                out.push_back('!');
            out.push_back(c);
        }
        return out;
    };

    std::string where = " FROM fs_entries WHERE root='" + Escape(root) + "' AND owner='"
                        + Escape(owner) + "' AND deleted=0";
    if(kind > 0)
        where += " AND kind=" + std::to_string(kind);
    if(!pathPrefix.empty()) {
        const std::string prefix = likeEscape(pathPrefix);
        where += " AND (rel_path='" + Escape(pathPrefix) + "' OR rel_path LIKE '"
                 + Escape(prefix) + "/%' ESCAPE '!')";
    }
    const std::string pattern = likeEscape(query);
    where += " AND (name LIKE '%" + Escape(pattern) + "%' ESCAPE '!'"
             " OR rel_path LIKE '%" + Escape(pattern) + "%' ESCAPE '!')";

    auto row = m_db.Query("SELECT COUNT(*)" + where + ";");
    if(row == nullptr || !row->Next())
        return false;
    const int64_t matched = row->GetInt64(1);
    if(total != nullptr)
        *total = matched;

    if(limit <= 0)
        limit = 100;
    if(offset < 0)
        offset = 0;
    auto rows = m_db.Query("SELECT " + std::string(kEntryColumns) + where
                           + " ORDER BY rel_path ASC LIMIT " + std::to_string(limit)
                           + " OFFSET " + std::to_string(offset) + ";");
    if(rows == nullptr)
        return false;
    while(rows->Next())
        out.push_back(ReadEntry(*rows));
    return true;
}

} // namespace linas

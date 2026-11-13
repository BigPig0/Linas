#include "fs_journal.h"

#include <ctime>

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

const char* kChangeColumns =
    "seq,root,owner,rel_path,old_rel_path,entry_id,op,version,size,"
    "content_hash,source,device_id,ts";

FsChange ReadChange(CQueryResult& row) {
    FsChange c;
    c.seq         = row.GetInt64(1);
    c.root        = row.GetString(2);
    c.owner       = row.GetString(3);
    c.relPath     = row.GetString(4);
    c.oldRelPath  = row.GetString(5);
    c.entryId     = row.GetInt64(6);
    c.op          = row.GetString(7);
    c.version     = row.GetInt64(8);
    c.size        = row.GetInt64(9);
    c.contentHash = row.GetString(10);
    c.source      = row.GetString(11);
    c.deviceId    = row.GetString(12);
    c.ts          = row.GetInt64(13);
    return c;
}

} // namespace

bool CFsJournal::EnsureSchema(CDatabase& db) {
    const SqlDialect sql = DialectOf(db);
    if(!db.Execute(
           "CREATE TABLE IF NOT EXISTS fs_changes ("
           "  seq          " + std::string(sql.AutoIncrementPk()) + ","
           "  root         VARCHAR(32)  NOT NULL,"
           "  owner        VARCHAR(128) NOT NULL DEFAULT '',"
           "  rel_path     VARCHAR(4096) NOT NULL,"
           "  old_rel_path VARCHAR(4096) NOT NULL DEFAULT '',"
           "  entry_id     BIGINT       NOT NULL DEFAULT 0,"
           "  op           VARCHAR(16)  NOT NULL,"
           "  version      BIGINT       NOT NULL DEFAULT 0,"
           "  size         BIGINT       NOT NULL DEFAULT 0,"
           "  content_hash CHAR(64)     NOT NULL DEFAULT '',"
           "  source       VARCHAR(64)  NOT NULL DEFAULT '',"
           "  device_id    VARCHAR(64)  NOT NULL DEFAULT '',"
           "  ts           BIGINT       NOT NULL DEFAULT 0"
           ");"))
        return false;

    return EnsureIndex(db, "idx_fs_changes_root", "fs_changes", "root,owner,seq")
           && EnsureIndex(db, "idx_fs_changes_entry", "fs_changes", "entry_id,version")
           && EnsureIndex(db, "idx_fs_changes_ts", "fs_changes", "ts");
}

bool CFsJournal::IsValidOp(const std::string& op) {
    static const char* kOps[] = {
        "create", "update", "delete", "move", "rename",
        "restore", "trash", "purge",
    };
    for(const char* known : kOps) {
        if(op == known)
            return true;
    }
    return false;
}

bool CFsJournal::Append(FsChange& change, std::string& error) {
    error.clear();
    if(!IsValidOp(change.op)) {
        error = "非法变更类型: " + change.op;
        return false;
    }
    if(change.ts <= 0)
        change.ts = Now();

    if(!m_db.Execute(
           "INSERT INTO fs_changes("
           "root,owner,rel_path,old_rel_path,entry_id,op,version,size,"
           "content_hash,source,device_id,ts) VALUES('"
           + Escape(change.root) + "','" + Escape(change.owner) + "','"
           + Escape(change.relPath) + "','" + Escape(change.oldRelPath) + "',"
           + std::to_string(change.entryId) + ",'" + Escape(change.op) + "',"
           + std::to_string(change.version) + "," + std::to_string(change.size) + ",'"
           + Escape(change.contentHash) + "','" + Escape(change.source) + "','"
           + Escape(change.deviceId) + "'," + std::to_string(change.ts) + ");")) {
        error = "追加 fs_changes 失败";
        return false;
    }

    const bool sqlite = m_db.IsSqlite();
    auto last = m_db.Query(sqlite ? "SELECT last_insert_rowid();"
                                  : "SELECT LAST_INSERT_ID();");
    if(last != nullptr && last->Next())
        change.seq = last->GetInt64(1);
    if(change.seq <= 0) {
        error = "回读 fs_changes.seq 失败";
        return false;
    }
    return true;
}

bool CFsJournal::Since(const std::string& root, const std::string& owner, int64_t afterSeq,
                       int limit, std::vector<FsChange>& out) {
    out.clear();
    if(limit <= 0 || limit > 10000)
        limit = 500;
    auto rows = m_db.Query(
        "SELECT " + std::string(kChangeColumns) + " FROM fs_changes WHERE root='"
        + Escape(root) + "' AND owner='" + Escape(owner) + "' AND seq>"
        + std::to_string(afterSeq) + " ORDER BY seq ASC LIMIT " + std::to_string(limit) + ";");
    if(rows == nullptr)
        return false;
    while(rows->Next())
        out.push_back(ReadChange(*rows));
    return true;
}

int64_t CFsJournal::LastSeq(const std::string& root, const std::string& owner) {
    auto row = m_db.Query("SELECT MAX(seq) FROM fs_changes WHERE root='" + Escape(root)
                          + "' AND owner='" + Escape(owner) + "';");
    if(row == nullptr || !row->Next())
        return 0;
    return row->GetInt64(1);
}

bool CFsJournal::Prune(int64_t beforeTs, std::string& error) {
    error.clear();
    if(!m_db.Execute("DELETE FROM fs_changes WHERE ts<" + std::to_string(beforeTs) + ";")) {
        error = "清理 fs_changes 失败";
        return false;
    }
    return true;
}

bool CFsJournal::ForEntry(int64_t entryId, int limit, std::vector<FsChange>& out) {
    out.clear();
    if(entryId <= 0)
        return false;
    if(limit <= 0 || limit > 1000)
        limit = 100;
    auto rows = m_db.Query(
        "SELECT " + std::string(kChangeColumns) + " FROM fs_changes WHERE entry_id="
        + std::to_string(entryId) + " ORDER BY seq DESC LIMIT " + std::to_string(limit) + ";");
    if(rows == nullptr)
        return false;
    while(rows->Next())
        out.push_back(ReadChange(*rows));
    return true;
}

} // namespace linas

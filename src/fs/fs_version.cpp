#include "fs_version.h"

#include <ctime>
#include <system_error>

#include "fs_path.h"
#include "log.h"
#include "sql.h"

namespace fs = std::filesystem;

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

/** 版本文件名：去掉路径分隔符，按字节上限截断且不切断 UTF-8。 */
std::string SafeName(const std::string& name) {
    std::string out;
    out.reserve(name.size());
    for(char c : name) {
        if(c == '/' || c == '\\' || c == '\0')
            out.push_back('_');
        else
            out.push_back(c);
    }
    constexpr size_t kMax = 120;
    if(out.size() > kMax) {
        size_t cut = kMax;
        while(cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80)
            --cut;
        out.resize(cut);
    }
    return out;
}

const char* kVersionColumns =
    "id,entry_id,version,size,content_hash,storage_path,created_by,reason,created_at";

FsVersion ReadVersion(CQueryResult& row) {
    FsVersion v;
    v.id          = row.GetInt64(1);
    v.entryId     = row.GetInt64(2);
    v.version     = row.GetInt64(3);
    v.size        = row.GetInt64(4);
    v.contentHash = row.GetString(5);
    v.storagePath = row.GetString(6);
    v.createdBy   = row.GetString(7);
    v.reason      = row.GetString(8);
    v.createdAt   = row.GetInt64(9);
    return v;
}

} // namespace

bool CFsVersion::EnsureSchema(CDatabase& db) {
    const SqlDialect sql = DialectOf(db);
    if(!db.Execute(
           "CREATE TABLE IF NOT EXISTS fs_versions ("
           "  id           " + std::string(sql.AutoIncrementPk()) + ","
           "  entry_id     BIGINT       NOT NULL,"
           "  version      BIGINT       NOT NULL,"
           "  size         BIGINT       NOT NULL DEFAULT 0,"
           "  content_hash CHAR(64)     NOT NULL DEFAULT '',"
           "  storage_path VARCHAR(1024) NOT NULL,"
           "  created_by   VARCHAR(128) NOT NULL DEFAULT '',"
           "  reason       VARCHAR(16)  NOT NULL DEFAULT '',"
           "  created_at   BIGINT       NOT NULL DEFAULT 0,"
           "  UNIQUE(entry_id, version)"
           ");"))
        return false;

    return EnsureIndex(db, "idx_fs_versions_entry", "fs_versions", "entry_id,version")
           && EnsureIndex(db, "idx_fs_versions_created", "fs_versions", "created_at");
}

std::filesystem::path CFsVersion::AbsolutePath(const std::string& rootAbs,
                                               const std::string& storagePath) {
    if(rootAbs.empty() || storagePath.empty())
        return fs::path();
    return (fs::path(rootAbs) / fs::path(storagePath)).lexically_normal();
}

bool CFsVersion::Snapshot(const std::string& rootAbs, const FsEntry& entry,
                          const std::filesystem::path& source, const std::string& reason,
                          const std::string& createdBy, int maxVersions, int maxAgeDays,
                          std::string& error) {
    error.clear();
    if(entry.id <= 0 || entry.version <= 0)
        return true;                     // 新条目，无需快照

    std::error_code ec;
    if(!fs::is_regular_file(source, ec))
        return true;                     // 目录/不存在：由回收站保证内容

    const std::string relative =
        ".linas-versions/" + std::to_string(entry.id) + "/"
        + std::to_string(entry.version) + "_" + SafeName(entry.name);
    const fs::path target = AbsolutePath(rootAbs, relative);
    const fs::path dir = target.parent_path();

    fs::create_directories(dir, ec);
    if(ec) {
        error = "创建版本目录失败: " + ec.message();
        return false;
    }

    // 幂等：同一版本已存在时直接复用
    const int64_t now = Now();
    if(!fs::exists(target, ec)) {
        fs::create_hard_link(source, target, ec);
        if(ec) {
            ec.clear();
            fs::copy_file(source, target, fs::copy_options::overwrite_existing, ec);
            if(ec) {
                error = "生成版本快照失败: " + ec.message();
                return false;
            }
        }
    }

    // 同一 (entry_id, version) 只保留一行；快照重试时覆盖旧记录
    m_db.Execute("DELETE FROM fs_versions WHERE entry_id=" + std::to_string(entry.id)
                 + " AND version=" + std::to_string(entry.version) + ";");
    if(!m_db.Execute(
           "INSERT INTO fs_versions(entry_id,version,size,content_hash,storage_path,"
           "created_by,reason,created_at) VALUES("
           + std::to_string(entry.id) + "," + std::to_string(entry.version) + ","
           + std::to_string(entry.size) + ",'" + Escape(entry.contentHash) + "','"
           + Escape(relative) + "','" + Escape(createdBy) + "','" + Escape(reason) + "',"
           + std::to_string(now) + ");")) {
        error = "写入版本记录失败";
        return false;
    }

    return Prune(rootAbs, entry.id, maxVersions, maxAgeDays, error);
}

bool CFsVersion::Prune(const std::string& rootAbs, int64_t entryId, int maxVersions,
                       int maxAgeDays, std::string& error) {
    error.clear();
    if(entryId <= 0)
        return true;

    std::vector<FsVersion> versions;
    if(!List(entryId, versions))
        return false;
    return PruneLocked(rootAbs, versions, maxVersions, maxAgeDays, error);
}

bool CFsVersion::PruneLocked(const std::string& rootAbs,
                             const std::vector<FsVersion>& versions, int maxVersions,
                             int maxAgeDays, std::string& error) {
    // versions 已按 version DESC 排序
    const int64_t cutoff = (maxAgeDays > 0)
                               ? Now() - static_cast<int64_t>(maxAgeDays) * 86400
                               : 0;
    for(size_t i = 0; i < versions.size(); ++i) {
        const bool tooMany = (maxVersions > 0 && i >= static_cast<size_t>(maxVersions));
        const bool tooOld = (cutoff > 0 && versions[i].createdAt > 0
                             && versions[i].createdAt < cutoff);
        if(!tooMany && !tooOld)
            continue;

        std::error_code ec;
        const fs::path file = AbsolutePath(rootAbs, versions[i].storagePath);
        if(!file.empty())
            fs::remove(file, ec);
        if(!m_db.Execute("DELETE FROM fs_versions WHERE id="
                         + std::to_string(versions[i].id) + ";")) {
            error = "清理版本记录失败";
            return false;
        }
    }
    return true;
}

bool CFsVersion::List(int64_t entryId, std::vector<FsVersion>& out) {
    out.clear();
    if(entryId <= 0)
        return false;
    auto rows = m_db.Query("SELECT " + std::string(kVersionColumns)
                           + " FROM fs_versions WHERE entry_id="
                           + std::to_string(entryId) + " ORDER BY version DESC;");
    if(rows == nullptr)
        return false;
    while(rows->Next())
        out.push_back(ReadVersion(*rows));
    return true;
}

bool CFsVersion::Get(int64_t id, FsVersion& out) {
    out = FsVersion();
    if(id <= 0)
        return false;
    auto row = m_db.Query("SELECT " + std::string(kVersionColumns)
                          + " FROM fs_versions WHERE id=" + std::to_string(id) + ";");
    if(row == nullptr || !row->Next())
        return false;
    out = ReadVersion(*row);
    return true;
}

bool CFsVersion::RemoveAllForEntry(const std::string& rootAbs, int64_t entryId,
                                   std::string& error) {
    error.clear();
    if(entryId <= 0)
        return true;

    std::vector<FsVersion> versions;
    if(!List(entryId, versions))
        return false;
    for(const auto& v : versions) {
        std::error_code ec;
        const fs::path file = AbsolutePath(rootAbs, v.storagePath);
        if(!file.empty())
            fs::remove(file, ec);
    }
    if(!m_db.Execute("DELETE FROM fs_versions WHERE entry_id="
                     + std::to_string(entryId) + ";")) {
        error = "清理版本记录失败";
        return false;
    }
    return true;
}

} // namespace linas

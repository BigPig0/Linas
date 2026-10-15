#include "metadata.h"

#include <cstdlib>

#include "log.h"

namespace linas {

int MediaKindToInt(MediaKind kind) {
    return static_cast<int>(kind);
}

MediaKind MediaKindFromInt(int value) {
    if(value < 0 || value > static_cast<int>(MediaKind::Audio))
        return MediaKind::Unknown;
    return static_cast<MediaKind>(value);
}

const char* MediaKindName(MediaKind kind) {
    switch(kind) {
        case MediaKind::Image: return "image";
        case MediaKind::Video: return "video";
        case MediaKind::Audio: return "audio";
        default:               return "unknown";
    }
}

/** 简单的字符串转义，防止 SQL 注入与语法错误。 */
static std::string Escape(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for(char c : value) {
        if(c == '\'')
            out.push_back('\'');
        out.push_back(c);
    }
    return out;
}

bool CMetadataStore::Open(const std::string& file) {
    return m_db.Open(file) && InitSchema();
}

void CMetadataStore::Close() {
    m_db.Close();
}

bool CMetadataStore::InitSchema() {
    const char* sql =
        "CREATE TABLE IF NOT EXISTS media ("
        "  path      TEXT PRIMARY KEY,"
        "  name      TEXT,"
        "  format    TEXT,"
        "  kind      INTEGER,"
        "  size      INTEGER,"
        "  mtime     INTEGER,"
        "  taken     INTEGER,"
        "  latitude  REAL,"
        "  longitude REAL,"
        "  thumb     TEXT"
        ");";
    if(!m_db.Execute(sql))
        return false;

    // 兼容旧库：补充 thumb 列（已存在时会失败，忽略即可）。
    m_db.Execute("ALTER TABLE media ADD COLUMN thumb TEXT;");
    return true;
}

bool CMetadataStore::UpsertMedia(const MediaRecord& record) {
    std::string sql =
        "INSERT OR REPLACE INTO media(path,name,format,kind,size,mtime,taken,latitude,longitude,thumb) VALUES('"
        + Escape(record.path) + "','"
        + Escape(record.name) + "','"
        + Escape(record.format) + "',"
        + std::to_string(MediaKindToInt(record.kind)) + ","
        + std::to_string(record.size) + ","
        + std::to_string(record.mtime) + ","
        + std::to_string(record.taken) + ","
        + std::to_string(record.latitude) + ","
        + std::to_string(record.longitude) + ",'"
        + Escape(record.thumb) + "');";
    return m_db.Execute(sql);
}

bool CMetadataStore::RemoveMedia(const std::string& path) {
    return m_db.Execute("DELETE FROM media WHERE path='" + Escape(path) + "';");
}

long long CMetadataStore::CountMedia() {
    auto result = m_db.Query("SELECT COUNT(*) FROM media;");
    if(result == nullptr || !result->Next())
        return 0;
    return result->GetInt64(1);
}

std::vector<MediaRecord> CMetadataStore::ListMedia(int limit, int offset) {
    std::vector<MediaRecord> records;
    std::string sql = "SELECT path,name,format,kind,size,mtime,taken,latitude,longitude,thumb"
                      " FROM media ORDER BY mtime DESC LIMIT "
                      + std::to_string(limit) + " OFFSET " + std::to_string(offset) + ";";
    auto result = m_db.Query(sql);
    if(result == nullptr)
        return records;

    while(result->Next()) {
        MediaRecord record;
        record.path = result->GetString(1);
        record.name = result->GetString(2);
        record.format = result->GetString(3);
        record.kind = MediaKindFromInt(result->GetInt(4));
        record.size = static_cast<uint64_t>(result->GetInt64(5));
        record.mtime = result->GetInt64(6);
        record.taken = result->GetInt64(7);
        record.latitude = std::atof(result->GetString(8).c_str());
        record.longitude = std::atof(result->GetString(9).c_str());
        record.thumb = result->GetString(10);
        records.push_back(std::move(record));
    }
    return records;
}

std::map<std::string, std::pair<int64_t, uint64_t>> CMetadataStore::Index() {
    std::map<std::string, std::pair<int64_t, uint64_t>> index;
    auto result = m_db.Query("SELECT path,mtime,size FROM media;");
    if(result == nullptr)
        return index;

    while(result->Next()) {
        std::string path = result->GetString(1);
        index[path] = { result->GetInt64(2),
                        static_cast<uint64_t>(result->GetInt64(3)) };
    }
    return index;
}

size_t CMetadataStore::RemoveMissing(const std::set<std::string>& present) {
    std::vector<std::string> missing;
    auto result = m_db.Query("SELECT path FROM media;");
    if(result != nullptr) {
        while(result->Next()) {
            std::string path = result->GetString(1);
            if(present.find(path) == present.end())
                missing.push_back(path);
        }
    }

    size_t removed = 0;
    for(const auto& path : missing) {
        if(RemoveMedia(path))
            removed++;
    }
    return removed;
}

} // namespace linas

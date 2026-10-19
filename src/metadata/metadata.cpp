#include "metadata.h"

#include "schema.h"
#include "sql.h"

#include <cstdlib>
#include <ctime>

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

bool CMetadataStore::Open(const DbConfig& config) {
    return m_db.Open(config) && InitSchema();
}

bool CMetadataStore::Open(const std::string& file) {
    return Open(DbConfig{DbBackend::Sqlite, file, "127.0.0.1", 3306, "", "", ""});
}

void CMetadataStore::Close() {
    m_db.Close();
}

bool CMetadataStore::InitSchema() {
    // L2：建表与索引按后端方言生成（sqlite / mysql 共用上层代码）
    const std::string ddl =
        "CREATE TABLE IF NOT EXISTS media ("
        "  path      VARCHAR(512) PRIMARY KEY,"   // MySQL 索引键上限 3072 字节（utf8mb4）

        "  name      VARCHAR(255),"
        "  format    VARCHAR(32),"
        "  kind      INTEGER,"
        "  size      BIGINT,"
        "  mtime     BIGINT,"
        "  taken     BIGINT,"
        "  latitude  DOUBLE,"
        "  longitude DOUBLE,"
        "  thumb     VARCHAR(512),"
        "  duration_ms BIGINT"
        ");";
    if(!m_db.Execute(ddl))
        return false;

    // 兼容旧库：补充 thumb 列（已存在时会失败，忽略即可）。
    m_db.Execute("ALTER TABLE media ADD COLUMN thumb VARCHAR(512);");
    m_db.Execute("ALTER TABLE media ADD COLUMN duration_ms BIGINT;");
    // 索引：相册/过滤查询按有效时间、类型、格式、经纬度过滤
    m_db.Execute("CREATE INDEX IF NOT EXISTS idx_media_taken ON media(taken);");
    m_db.Execute("CREATE INDEX IF NOT EXISTS idx_media_mtime ON media(mtime);");
    m_db.Execute("CREATE INDEX IF NOT EXISTS idx_media_kind ON media(kind);");
    m_db.Execute("CREATE INDEX IF NOT EXISTS idx_media_format ON media(format);");

    // 指标采样（趋势图）：容量/索引随时间变化
    m_db.Execute("CREATE TABLE IF NOT EXISTS metric_samples ("
                 "  ts          BIGINT,"
                 "  media_files BIGINT,"
                 "  media_bytes BIGINT,"
                 "  disk_used   BIGINT,"
                 "  disk_total  BIGINT"
                 ");");
    m_db.Execute("CREATE INDEX IF NOT EXISTS idx_metric_ts ON metric_samples(ts);");
    // 版本化迁移：v4 增加收藏与标签表（步骤可重复执行，由版本号保证只跑一次）
    {
        std::vector<CSchema::Step> steps = {
            [this](CDatabase& db) {                       // v1..v3：既有结构（已在上方创建）
                return true;
            },
            [this](CDatabase& db) {
                return true;
            },
            [this](CDatabase& db) {
                return true;
            },
            [this](CDatabase& db) {                       // v4：收藏 + 标签
                if(!db.Execute("CREATE TABLE IF NOT EXISTS media_favorites ("
                               "  path       VARCHAR(512) PRIMARY KEY,"
                               "  created_at BIGINT"
                               ");"))
                    return false;
                return db.Execute("CREATE TABLE IF NOT EXISTS media_tags ("
                                  "  path VARCHAR(512),"
                                  "  tag  VARCHAR(64),"
                                  "  PRIMARY KEY(path, tag)"
                                  ");");
            },
        };
        // 老库（无版本记录）先打标到 v3，再跑 v4
        if(CSchema::Current(m_db, "metadata") == 0)
            CSchema::Set(m_db, "metadata", 3);
        std::string migrationError;
        if(!CSchema::Migrate(m_db, "metadata", steps, migrationError)) {
            LINAS_ERROR("媒体库结构迁移失败: %s", migrationError.c_str());
            return false;
        }
    }
    return true;
}

bool CMetadataStore::UpsertMedia(const MediaRecord& record) {
    std::string sql =
        SqlDialect(m_db.Backend()).ReplacePrefix("media",
            "path,name,format,kind,size,mtime,taken,latitude,longitude,thumb,duration_ms")
        + " VALUES('"
        + Escape(record.path) + "','"
        + Escape(record.name) + "','"
        + Escape(record.format) + "',"
        + std::to_string(MediaKindToInt(record.kind)) + ","
        + std::to_string(record.size) + ","
        + std::to_string(record.mtime) + ","
        + std::to_string(record.taken) + ","
        + std::to_string(record.latitude) + ","
        + std::to_string(record.longitude) + ",'"
        + Escape(record.thumb) + "',"
        + std::to_string(record.durationMs) + ");";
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

long long CMetadataStore::TotalMediaBytes() {
    auto result = m_db.Query("SELECT COALESCE(SUM(size),0) FROM media;");
    if(result == nullptr || !result->Next())
        return 0;
    return result->GetInt64(1);
}

bool CMetadataStore::AddMetricSample(const MetricSample& sample) {
    const std::string sql = SqlDialect(m_db.Backend()).ReplacePrefix("metric_samples",
        "ts,media_files,media_bytes,disk_used,disk_total")
        + " VALUES(" + std::to_string(sample.ts) + "," + std::to_string(sample.mediaFiles)
        + "," + std::to_string(sample.mediaBytes) + "," + std::to_string(sample.diskUsed)
        + "," + std::to_string(sample.diskTotal) + ");";
    return m_db.Execute(sql);
}

std::vector<CMetadataStore::MetricSample> CMetadataStore::ListMetricSamples(int64_t fromTs,
                                                                           int limit) {
    std::vector<MetricSample> out;
    if(limit <= 0 || limit > 1000000)
        limit = 100000;
    std::string sql = "SELECT ts,media_files,media_bytes,disk_used,disk_total FROM metric_samples";
    if(fromTs > 0)
        sql += " WHERE ts >= " + std::to_string(fromTs);
    sql += " ORDER BY ts ASC LIMIT " + std::to_string(limit) + ";";
    auto r = m_db.Query(sql);
    if(r == nullptr)
        return out;
    while(r->Next()) {
        MetricSample s;
        s.ts = r->GetInt64(1);
        s.mediaFiles = r->GetInt64(2);
        s.mediaBytes = r->GetInt64(3);
        s.diskUsed = r->GetInt64(4);
        s.diskTotal = r->GetInt64(5);
        out.push_back(s);
    }
    return out;
}

int CMetadataStore::PruneMetricSamples(int64_t beforeTs) {
    if(beforeTs <= 0)
        return 0;
    auto before = m_db.Query("SELECT COUNT(*) FROM metric_samples WHERE ts < "
                             + std::to_string(beforeTs) + ";");
    int64_t count = 0;
    if(before != nullptr && before->Next())
        count = before->GetInt64(1);
    if(count <= 0)
        return 0;
    if(!m_db.Execute("DELETE FROM metric_samples WHERE ts < " + std::to_string(beforeTs) + ";"))
        return 0;
    return static_cast<int>(count);
}

bool CMetadataStore::SetFavorite(const std::string& path, bool favorite) {
    if(favorite) {
        return m_db.Execute(
            SqlDialect(m_db.Backend()).ReplacePrefix("media_favorites", "path,created_at")
            + " VALUES('" + Escape(path) + "',"
            + std::to_string(static_cast<int64_t>(std::time(nullptr))) + ");");
    }
    return m_db.Execute("DELETE FROM media_favorites WHERE path='" + Escape(path) + "';");
}

std::set<std::string> CMetadataStore::FavoritePaths() {
    std::set<std::string> out;
    auto r = m_db.Query("SELECT path FROM media_favorites;");
    if(r == nullptr)
        return out;
    while(r->Next())
        out.insert(r->GetString(1));
    return out;
}

std::map<std::string, std::vector<std::string>>
CMetadataStore::TagsFor(const std::vector<std::string>& paths) {
    std::map<std::string, std::vector<std::string>> out;
    if(paths.empty())
        return out;
    std::string in;
    for(const auto& p : paths) {
        if(!in.empty())
            in += ",";
        in += "'" + Escape(p) + "'";
    }
    auto r = m_db.Query("SELECT path,tag FROM media_tags WHERE path IN (" + in
                        + ") ORDER BY path,tag;");
    if(r == nullptr)
        return out;
    while(r->Next())
        out[r->GetString(1)].push_back(r->GetString(2));
    return out;
}

bool CMetadataStore::SetTags(const std::string& path, const std::vector<std::string>& tags) {
    if(!m_db.Execute("DELETE FROM media_tags WHERE path='" + Escape(path) + "';"))
        return false;
    for(const auto& tag : tags) {
        std::string trimmed = tag;
        size_t b = trimmed.find_first_not_of(" \t");
        size_t e = trimmed.find_last_not_of(" \t");
        if(b == std::string::npos)
            continue;
        trimmed = trimmed.substr(b, e - b + 1);
        if(trimmed.empty() || trimmed.size() > 64)
            continue;
        if(!m_db.Execute(
               SqlDialect(m_db.Backend()).ReplacePrefix("media_tags", "path,tag")
               + " VALUES('" + Escape(path) + "','" + Escape(trimmed) + "');"))
            return false;
    }
    return true;
}

std::map<std::string, long long> CMetadataStore::AllTags() {
    std::map<std::string, long long> out;
    auto r = m_db.Query("SELECT tag,COUNT(*) FROM media_tags GROUP BY tag ORDER BY tag;");
    if(r == nullptr)
        return out;
    while(r->Next())
        out[r->GetString(1)] = r->GetInt64(2);
    return out;
}

std::vector<std::pair<std::string, uint64_t>> CMetadataStore::ListPathSizes() {
    std::vector<std::pair<std::string, uint64_t>> out;
    auto r = m_db.Query("SELECT path,size FROM media WHERE size>0 ORDER BY size,path;");
    if(r == nullptr)
        return out;
    while(r->Next())
        out.emplace_back(r->GetString(1), static_cast<uint64_t>(r->GetInt64(2)));
    return out;
}

std::vector<MediaRecord> CMetadataStore::ListMedia(int limit, int offset) {
    std::vector<MediaRecord> records;
    std::string sql = "SELECT path,name,format,kind,size,mtime,taken,latitude,longitude,thumb,"
                      "duration_ms"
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

/*================ 相册化（L1）：过滤查询与分组 ================*/

namespace {

/** 有效时间：优先拍摄时间，缺失时退回文件 mtime。 */
constexpr const char* kTimeExpr = "CASE WHEN taken>0 THEN taken ELSE mtime END";

/** 把非 ASCII 转义为 %XX（sqlite LIKE 的大小写不敏感仅对 ASCII 生效）。 */
/** LIKE 值转义：用 '!' 作转义符（避免 MySQL 字符串内的反斜杠转义问题）。 */
std::string EscapeLikeValue(const std::string& value) {
    std::string out;
    for(char c : value) {
        if(c == '%' || c == '_' || c == '!')
            out.push_back('!');        // 自身也要转义
        out.push_back(c);
    }
    return out;
}

/** 拼 WHERE 子句（不含 "WHERE"）。 */
std::string BuildWhere(const CMetadataStore::Query& query) {
    std::string where = "1=1";
    if(!query.nameLike.empty())
        where += " AND name LIKE '%" + Escape(EscapeLikeValue(query.nameLike)) + "%' ESCAPE '!'";
    if(!query.format.empty())
        where += " AND format='" + Escape(query.format) + "'";
    if(query.kind >= 0)
        where += " AND kind=" + std::to_string(query.kind);
    if(query.timeFrom > 0)
        where += " AND " + std::string(kTimeExpr) + ">=" + std::to_string(query.timeFrom);
    if(query.timeTo > 0)
        where += " AND " + std::string(kTimeExpr) + "<=" + std::to_string(query.timeTo);
    if(query.hasGeo == 1)
        where += " AND (latitude<>0 OR longitude<>0)";
    else if(query.hasGeo == 0)
        where += " AND latitude=0 AND longitude=0";
    if(query.favorite == 1)
        where += " AND path IN (SELECT path FROM media_favorites)";
    else if(query.favorite == 0)
        where += " AND path NOT IN (SELECT path FROM media_favorites)";
    if(!query.tag.empty())
        where += " AND path IN (SELECT path FROM media_tags WHERE tag='"
                 + Escape(query.tag) + "')";
    if(query.hasBox)
        where += " AND latitude>=" + std::to_string(query.latMin)
               + " AND latitude<=" + std::to_string(query.latMax)
               + " AND longitude>=" + std::to_string(query.lonMin)
               + " AND longitude<=" + std::to_string(query.lonMax);
    return where;
}

std::string BuildOrder(const std::string& orderBy) {
    if(orderBy == "time_asc")
        return std::string(kTimeExpr) + " ASC";
    if(orderBy == "name")
        return "name ASC";
    if(orderBy == "size_desc")
        return "size DESC";
    return std::string(kTimeExpr) + " DESC";
}

/**
 * 由相册分组键构造等价过滤条件（与 webapi 的过滤口径一致）：
 *   date = "YYYY-MM" / day = "YYYY-MM-DD" → 时间区间
 *   place = "lat,lon"（~1km 网格）→ ±0.005° 经纬度框
 *   type = kind 值 / format = 扩展名
 * 返回 false 表示分组方式/键无法解析。
 */
bool BuildAlbumQuery(const std::string& key, const std::string& by, CMetadataStore::Query& out) {
    out = CMetadataStore::Query();
    if(by == "date" && key.size() == 7) {
        std::tm tm{};
        tm.tm_year = std::atoi(key.substr(0, 4).c_str()) - 1900;
        tm.tm_mon = std::atoi(key.substr(5, 2).c_str()) - 1;
        tm.tm_mday = 1;
        tm.tm_isdst = -1;
        out.timeFrom = static_cast<int64_t>(std::mktime(&tm));
        tm.tm_mon += 1;
        out.timeTo = static_cast<int64_t>(std::mktime(&tm)) - 1;
        return out.timeFrom > 0;
    }
    if(by == "day" && key.size() == 10) {
        std::tm tm{};
        tm.tm_year = std::atoi(key.substr(0, 4).c_str()) - 1900;
        tm.tm_mon = std::atoi(key.substr(5, 2).c_str()) - 1;
        tm.tm_mday = std::atoi(key.substr(8, 2).c_str());
        tm.tm_isdst = -1;
        out.timeFrom = static_cast<int64_t>(std::mktime(&tm));
        out.timeTo = out.timeFrom + 24 * 3600 - 1;
        return out.timeFrom > 0;
    }
    if(by == "place") {
        const size_t comma = key.find(',');
        if(comma == std::string::npos)
            return false;
        const double lat = std::atof(key.substr(0, comma).c_str());
        const double lon = std::atof(key.substr(comma + 1).c_str());
        out.hasBox = true;
        out.latMin = lat - 0.005; out.latMax = lat + 0.005;
        out.lonMin = lon - 0.005; out.lonMax = lon + 0.005;
        return true;
    }
    if(by == "type") {
        out.kind = std::atoi(key.c_str());
        return out.kind >= 0;
    }
    if(by == "format") {
        out.format = key;
        return true;
    }
    return false;
}

MediaRecord ReadRecord(const CQueryResult& result) {
    MediaRecord record;
    record.path = result.GetString(1);
    record.name = result.GetString(2);
    record.format = result.GetString(3);
    record.kind = MediaKindFromInt(result.GetInt(4));
    record.size = static_cast<uint64_t>(result.GetInt64(5));
    record.mtime = result.GetInt64(6);
    record.taken = result.GetInt64(7);
    record.latitude = std::atof(result.GetString(8).c_str());
    record.longitude = std::atof(result.GetString(9).c_str());
    record.thumb = result.GetString(10);
    record.durationMs = result.GetInt64(11);
    return record;
}

} // namespace

std::vector<MediaRecord> CMetadataStore::QueryMedia(const Query& query, int limit, int offset) {
    if(limit <= 0)
        limit = 100;
    std::vector<MediaRecord> records;
    std::string sql = "SELECT path,name,format,kind,size,mtime,taken,latitude,longitude,thumb,"
                      "duration_ms"
                      " FROM media WHERE " + BuildWhere(query)
                      + " ORDER BY " + BuildOrder(query.orderBy)
                      + " LIMIT " + std::to_string(limit)
                      + " OFFSET " + std::to_string(offset < 0 ? 0 : offset) + ";";
    auto result = m_db.Query(sql);
    if(result == nullptr)
        return records;
    while(result->Next())
        records.push_back(ReadRecord(*result));
    return records;
}

long long CMetadataStore::CountMedia(const Query& query) {
    auto result = m_db.Query("SELECT COUNT(*) FROM media WHERE " + BuildWhere(query) + ";");
    if(result == nullptr || !result->Next())
        return 0;
    return result->GetInt64(1);
}

std::vector<CMetadataStore::Album> CMetadataStore::ListAlbums(const std::string& by, int limit,
                                                              int minItems) {
    std::vector<Album> albums;
    if(minItems < 1)
        minItems = 1;
    if(limit <= 0)
        limit = 200;

    /* 分组表达式 + 标签前缀 + 取键方式：
     *   date   : strftime('%Y-%m', …) → "2026-10"
     *   day    : strftime('%Y-%m-%d', …) → "2026-10-18"
     *   place  : ~1km 网格（纬度/经度各保留 2 位小数）
     *   type   : kind（1=照片 2=视频 3=音频）
     *   format : format
     */
    const SqlDialect sql = DialectOf(m_db);
    std::string expr;
    std::string order;
    if(by == "date") {
        expr = sql.UnixToMonth(kTimeExpr);
        order = "grp DESC";
    } else if(by == "day") {
        expr = sql.UnixToDay(kTimeExpr);
        order = "grp DESC";
    } else if(by == "place") {
        expr = sql.FormatLatLon("ROUND(latitude*100)/100.0", "ROUND(longitude*100)/100.0");
        order = "c DESC";
    } else if(by == "type") {
        expr = sql.IsSqlite() ? "CAST(kind AS TEXT)" : "CAST(kind AS CHAR)";
        order = "grp ASC";
    } else if(by == "format") {
        expr = "format";
        order = "c DESC";
    } else {
        return albums;                 // 未知分组方式
    }

    // 先取分组键/条目数/时间范围（封面另按分组条件查询，避免相关子查询里的列名遮蔽）
    const std::string groupSql =
        "SELECT " + expr + " AS grp, COUNT(*) AS c, MIN(" + kTimeExpr + ") AS tmin,"
        " MAX(" + kTimeExpr + ") AS tmax"
        " FROM media GROUP BY grp HAVING c >= " + std::to_string(minItems)
        + " ORDER BY " + order + " LIMIT " + std::to_string(limit) + ";";

    auto result = m_db.Query(groupSql);
    if(result == nullptr)
        return albums;

    std::vector<Album> raw;
    while(result->Next()) {
        Album album;
        album.key = result->GetString(1);
        album.count = result->GetInt64(2);
        album.from = result->GetInt64(3);
        album.to = result->GetInt64(4);
        raw.push_back(std::move(album));
    }

    // 标签 + 封面：封面用与过滤 API 完全一致的分组条件取该组最新一条（含缩略图）
    for(auto& album : raw) {
        if(by == "type") {
            int kind = std::atoi(album.key.c_str());
            if(kind == static_cast<int>(MediaKind::Image)) album.label = "照片";
            else if(kind == static_cast<int>(MediaKind::Video)) album.label = "视频";
            else if(kind == static_cast<int>(MediaKind::Audio)) album.label = "音频";
            else album.label = MediaKindName(MediaKindFromInt(kind));
        } else if(by == "place" && album.key == "0.00,0.00") {
            album.label = "无位置信息";
        } else {
            album.label = album.key;      // 2026-10 / 2026-10-18 / 31.23,121.47 / jpg
        }

        Query cover;
        if(!BuildAlbumQuery(album.key, by, cover))
            continue;                    // 未知分组方式
        auto rows = QueryMedia(cover, 1, 0);
        if(!rows.empty()) {
            album.cover = rows.front().path;
            album.coverThumb = rows.front().thumb;
        }
        albums.push_back(std::move(album));
    }
    return albums;
}

} // namespace linas

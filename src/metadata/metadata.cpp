#include "acl_provider.h"
#include "metadata.h"

#include "schema.h"
#include "sha1.h"
#include "sql.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <ctime>

#include "log.h"

namespace fs = std::filesystem;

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
/** 首个管理员的用户名（用于把存量全局收藏/标签归属到具体用户；没有则空串） */
std::string FirstAdminName(CDatabase& db) {
    auto r = db.Query("SELECT name FROM users WHERE role='admin' ORDER BY id LIMIT 1;");
    if(r == nullptr || !r->Next())
        return std::string();
    return r->GetString(1);
}


/** REAL 列取值为 double（CQueryResult 只提供字符串/整数读取） */
double ToDouble(const std::string& text) {
    return std::strtod(text.c_str(), nullptr);
}

/** 媒体路径的稳定摘要（用于 AI 结果关联，避免超长联合索引） */
std::string PathHash(const std::string& path) {
    return crypto::SHA1::ComputeHex(reinterpret_cast<const uint8_t*>(path.data()),
                                    path.size());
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
        "  duration_ms BIGINT,"
        "  width     INTEGER DEFAULT 0,"
        "  height    INTEGER DEFAULT 0"
        ");";
    if(!m_db.Execute(ddl))
        return false;

    // 兼容旧库：补充 thumb 列（已存在时会失败，忽略即可）。
    if(!ColumnExists(m_db, "media", "thumb"))
            m_db.Execute("ALTER TABLE media ADD COLUMN thumb VARCHAR(512);");
    if(!ColumnExists(m_db, "media", "duration_ms"))
            m_db.Execute("ALTER TABLE media ADD COLUMN duration_ms BIGINT;");
    if(!ColumnExists(m_db, "media", "width"))
            m_db.Execute("ALTER TABLE media ADD COLUMN width INTEGER DEFAULT 0;");
    if(!ColumnExists(m_db, "media", "height"))
            m_db.Execute("ALTER TABLE media ADD COLUMN height INTEGER DEFAULT 0;");
    // 索引：相册/过滤查询按有效时间、类型、格式、经纬度过滤
    EnsureIndex(m_db, "idx_media_taken", "media", "taken");
    EnsureIndex(m_db, "idx_media_mtime", "media", "mtime");
    EnsureIndex(m_db, "idx_media_kind", "media", "kind");
    EnsureIndex(m_db, "idx_media_format", "media", "format");

    // 指标采样（趋势图）：容量/索引随时间变化
    m_db.Execute("CREATE TABLE IF NOT EXISTS metric_samples ("
                 "  ts          BIGINT,"
                 "  media_files BIGINT,"
                 "  media_bytes BIGINT,"
                 "  disk_used   BIGINT,"
                 "  disk_total  BIGINT"
                 ");");
    EnsureIndex(m_db, "idx_metric_ts", "metric_samples", "ts");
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
            [this](CDatabase& db) {                       // v4：收藏 + 标签（按用户隔离）
                if(!db.Execute("CREATE TABLE IF NOT EXISTS media_favorites ("
                               "  path       VARCHAR(512),"
                               "  user_name  VARCHAR(64) NOT NULL DEFAULT '',"
                               "  created_at BIGINT,"
                               "  PRIMARY KEY(path, user_name)"
                               ");"))
                    return false;
                return db.Execute("CREATE TABLE IF NOT EXISTS media_tags ("
                                  "  path      VARCHAR(512),"
                                  "  tag       VARCHAR(64),"
                                  "  user_name VARCHAR(64) NOT NULL DEFAULT '',"
                                  "  PRIMARY KEY(path, tag, user_name)"
                                  ");");
            },
            [this](CDatabase& db) {                       // v5：AI 识别结果
                const SqlDialect sql = DialectOf(db);
                if(!db.Execute("CREATE TABLE IF NOT EXISTS ai_models ("
                               "  name       VARCHAR(64),"
                               "  version    VARCHAR(64),"
                               "  kind       VARCHAR(32),"
                               "  created_at BIGINT,"
                               "  PRIMARY KEY(name, version)"
                               ");"))
                    return false;
                if(!db.Execute("CREATE TABLE IF NOT EXISTS media_ai ("
                               "  id         " + std::string(sql.AutoIncrementPk()) + ","
                               "  path_hash  CHAR(40) NOT NULL,"
                               "  media_path VARCHAR(1024) NOT NULL,"
                               "  model      VARCHAR(96) NOT NULL,"
                               "  kind       VARCHAR(32) NOT NULL,"
                               "  label      VARCHAR(128) NOT NULL,"
                               "  score      REAL,"
                               "  box        VARCHAR(64) NOT NULL,"
                               "  extra      VARCHAR(512),"
                               "  src_size   BIGINT,"
                               "  src_mtime  BIGINT,"
                               "  updated_at BIGINT,"
                               "  UNIQUE(path_hash, model, kind, label, box)"
                               ");"))
                    return false;
                if(!db.Execute("CREATE TABLE IF NOT EXISTS people ("
                               "  id         " + std::string(sql.AutoIncrementPk()) + ","
                               "  person_key VARCHAR(128) NOT NULL,"
                               "  model      VARCHAR(96) NOT NULL,"
                               "  name       VARCHAR(128),"
                               "  cover_path VARCHAR(1024),"
                               "  created_at BIGINT,"
                               "  UNIQUE(model, person_key)"
                               ");"))
                    return false;
                if(!db.Execute("CREATE TABLE IF NOT EXISTS media_people ("
                               "  person_id  BIGINT NOT NULL,"
                               "  path_hash  CHAR(40) NOT NULL,"
                               "  media_path VARCHAR(1024) NOT NULL,"
                               "  score      REAL,"
                               "  box        VARCHAR(64) NOT NULL,"
                               "  updated_at BIGINT,"
                               "  UNIQUE(person_id, path_hash, box)"
                               ");"))
                    return false;
                EnsureIndex(db, "idx_media_ai_path", "media_ai", "path_hash");
                EnsureIndex(db, "idx_media_ai_kind", "media_ai", "kind, label");
                EnsureIndex(db, "idx_media_people_person", "media_people", "person_id");
                if(!db.Execute("ALTER TABLE media ADD COLUMN path_hash CHAR(40);"))
                    return true;                          // 列已存在：忽略（下面回填仍然要做）
                // 回填已有行的 path_hash
                auto rows = db.Query("SELECT path FROM media WHERE path_hash IS NULL;");
                if(rows != nullptr) {
                    std::vector<std::string> paths;
                    while(rows->Next())
                        paths.push_back(rows->GetString(1));
                    for(const auto& path : paths) {
                        if(!db.Execute("UPDATE media SET path_hash='" + PathHash(path)
                                       + "' WHERE path='" + Escape(path) + "';"))
                            return false;
                    }
                }
                return true;
            },
            [this](CDatabase& db) {                       // v6：外部图库 + 缩略图索引
                const SqlDialect sql6 = DialectOf(db);
                db.Execute("ALTER TABLE media ADD COLUMN lib_id INTEGER DEFAULT 0;");
                if(!db.Execute("UPDATE media SET lib_id=0 WHERE lib_id IS NULL;"))
                    return false;
                if(!db.Execute("CREATE TABLE IF NOT EXISTS media_libs ("
                               "  id         " + std::string(sql6.AutoIncrementPk()) + ","
                               "  name       VARCHAR(128) NOT NULL,"
                               "  path       VARCHAR(1024) NOT NULL,"
                               "  created_at BIGINT"
                               ");"))
                    return false;
                if(!db.Execute("CREATE TABLE IF NOT EXISTS media_lib_users ("
                               "  lib_id    BIGINT NOT NULL,"
                               "  user_name VARCHAR(128) NOT NULL,"
                               "  can_write INTEGER DEFAULT 0,"
                               "  PRIMARY KEY(lib_id, user_name)"
                               ");"))
                    return false;
                if(!db.Execute("CREATE TABLE IF NOT EXISTS media_lib_groups ("
                               "  lib_id    BIGINT NOT NULL,"
                               "  group_name VARCHAR(128) NOT NULL,"
                               "  can_write INTEGER DEFAULT 0,"
                               "  PRIMARY KEY(lib_id, group_name)"
                               ");"))
                    return false;
                EnsureIndex(db, "idx_media_lib", "media", "lib_id");
                // v8：搜索用的小写副本列（前缀匹配可走索引）
                if(!ColumnExists(db, "media", "name_lc")) {
                    db.Execute("ALTER TABLE media ADD COLUMN name_lc VARCHAR(512);");
                    db.Execute("UPDATE media SET name_lc=LOWER(name) WHERE name_lc IS NULL "
                               "OR name_lc='';");
                }
                EnsureIndex(db, "idx_media_name_lc", "media", "name_lc");
                // v8：图库种类（external=管理员登记 / personal=用户私有相册）
                if(!ColumnExists(db, "media_libs", "kind"))
                    db.Execute("ALTER TABLE media_libs ADD COLUMN kind VARCHAR(16) DEFAULT 'external';");
                // v9：图库授权升级（用户/组 × 读/写）
                if(!ColumnExists(db, "media_lib_users", "can_write"))
                    db.Execute("ALTER TABLE media_lib_users ADD COLUMN can_write INTEGER DEFAULT 0;");
                // 存量个人相册：owner 直接给管理权限
                db.Execute("UPDATE media_lib_users SET can_write=1 WHERE can_write=0 AND lib_id IN"
                           " (SELECT id FROM media_libs WHERE kind='personal');");
                EnsureIndex(db, "idx_media_path_hash", "media", "path_hash");
                EnsureIndex(db, "idx_media_thumb", "media", "thumb");
                return true;
            },
            [this](CDatabase& db) {                       // v7：收藏/标签按用户隔离
                // 存量库（v4 建的是全局表）→ 重建为带 user_name 的表；
                // 存量数据归属首个管理员（没有则留空 = 共享历史数据）。
                const std::string owner = FirstAdminName(db);
                auto hasColumn = [&](const std::string& table, const std::string& column) {
                    return ColumnExists(db, table, column);
                };
                if(!hasColumn("media_favorites", "user_name")) {
                    if(!db.Execute("CREATE TABLE media_favorites_v7 ("
                                   "  path       VARCHAR(512),"
                                   "  user_name  VARCHAR(64) NOT NULL DEFAULT '',"
                                   "  created_at BIGINT,"
                                   "  PRIMARY KEY(path, user_name)"
                                   ");"))
                        return false;
                    db.Execute("INSERT INTO media_favorites_v7(path,user_name,created_at) "
                               "SELECT path,'" + Escape(owner) + "',created_at FROM "
                               "media_favorites;");
                    db.Execute("DROP TABLE media_favorites;");
                    if(!db.Execute("ALTER TABLE media_favorites_v7 RENAME TO media_favorites;"))
                        return false;
                }
                if(!hasColumn("media_tags", "user_name")) {
                    if(!db.Execute("CREATE TABLE media_tags_v7 ("
                                   "  path      VARCHAR(512),"
                                   "  tag       VARCHAR(64),"
                                   "  user_name VARCHAR(64) NOT NULL DEFAULT '',"
                                   "  PRIMARY KEY(path, tag, user_name)"
                                   ");"))
                        return false;
                    db.Execute("INSERT INTO media_tags_v7(path,tag,user_name) "
                               "SELECT path,tag,'" + Escape(owner) + "' FROM media_tags;");
                    db.Execute("DROP TABLE media_tags;");
                    if(!db.Execute("ALTER TABLE media_tags_v7 RENAME TO media_tags;"))
                        return false;
                }
                return true;
            },
            [this](CDatabase& db) {           // v8：有效时间物化列（排序/范围过滤可走索引）
                if(!ColumnExists(db, "media", "taken_at")) {
                    if(!db.Execute("ALTER TABLE media ADD COLUMN taken_at BIGINT DEFAULT 0;"))
                        return false;
                    if(!db.Execute("UPDATE media SET taken_at=CASE WHEN taken>0 THEN taken "
                                   "ELSE mtime END;"))
                        return false;
                }
                EnsureIndex(db, "idx_media_taken_at", "media", "taken_at");
                // 单库视图（?lib=N）同时按库过滤 + 按时间排序
                EnsureIndex(db, "idx_media_lib_taken", "media", "lib_id, taken_at");
                return true;
            },
            [this](CDatabase& db) {         // v9：本地月份/日期物化列（相册按日期分组走索引）
                const SqlDialect sql9 = DialectOf(db);
                if(!ColumnExists(db, "media", "taken_month"))
                    db.Execute("ALTER TABLE media ADD COLUMN taken_month CHAR(7);");
                if(!ColumnExists(db, "media", "taken_day"))
                    db.Execute("ALTER TABLE media ADD COLUMN taken_day CHAR(10);");
                // 一次性回填：旧实现每次查询都要对每行做时区换算（10 万条约 3 秒）
                if(!db.Execute("UPDATE media SET taken_month=" + sql9.UnixToMonth("taken_at")
                               + ", taken_day=" + sql9.UnixToDay("taken_at")
                               + " WHERE taken_month IS NULL OR taken_month='';"))
                    return false;
                EnsureIndex(db, "idx_media_month_taken", "media", "taken_month, taken_at");
                EnsureIndex(db, "idx_media_day_taken", "media", "taken_day, taken_at");
                return true;
            },
            [](CDatabase& db) {             // v10：图库 ACL 结构兜底（曾并入 v6，老库早已跑过 v6 → 补建）
                const SqlDialect sql10 = DialectOf(db);
                if(!db.Execute("CREATE TABLE IF NOT EXISTS media_libs ("
                               "  id         " + std::string(sql10.AutoIncrementPk()) + ","
                               "  name       VARCHAR(128) NOT NULL,"
                               "  path       VARCHAR(1024) NOT NULL,"
                               "  created_at BIGINT"
                               ");"))
                    return false;
                if(!ColumnExists(db, "media_libs", "kind"))
                    db.Execute("ALTER TABLE media_libs ADD COLUMN kind VARCHAR(16) DEFAULT 'external';");
                // media_lib_users：老库缺 can_write（或整表缺失）→ 重建为完整结构
                if(!ColumnExists(db, "media_lib_users", "can_write")) {
                    if(!db.Execute("CREATE TABLE media_lib_users_v10 ("
                                   "  lib_id    BIGINT NOT NULL,"
                                   "  user_name VARCHAR(128) NOT NULL,"
                                   "  can_write INTEGER DEFAULT 0,"
                                   "  PRIMARY KEY(lib_id, user_name)"
                                   ");"))
                        return false;
                    if(ColumnExists(db, "media_lib_users", "lib_id")
                       && !db.Execute(sql10.ReplacePrefix("media_lib_users_v10",
                                                          "lib_id,user_name,can_write")
                                      + " SELECT lib_id,user_name,0 FROM media_lib_users;"))
                        return false;
                    db.Execute("DROP TABLE media_lib_users;");
                    if(!db.Execute("ALTER TABLE media_lib_users_v10 RENAME TO media_lib_users;"))
                        return false;
                }
                if(!db.Execute("CREATE TABLE IF NOT EXISTS media_lib_groups ("
                               "  lib_id    BIGINT NOT NULL,"
                               "  group_name VARCHAR(128) NOT NULL,"
                               "  can_write INTEGER DEFAULT 0,"
                               "  PRIMARY KEY(lib_id, group_name)"
                               ");"))
                    return false;
                // 存量个人相册：owner 直接给管理权限
                db.Execute("UPDATE media_lib_users SET can_write=1 WHERE can_write=0 AND lib_id IN"
                           " (SELECT id FROM media_libs WHERE kind='personal');");
                return true;
            },
            [this](CDatabase& db) {         // v11：统一收藏（文件+媒体，可带标签）
                // 旧的媒体收藏/标签表废弃（无存量数据），由 favorites/favorite_tags 取代
                db.Execute("DROP TABLE IF EXISTS media_favorites;");
                db.Execute("DROP TABLE IF EXISTS media_tags;");
                const SqlDialect sql11 = DialectOf(db);
                if(!db.Execute("CREATE TABLE IF NOT EXISTS favorites ("
                               "  id         " + std::string(sql11.AutoIncrementPk()) + ","
                               "  user       VARCHAR(128) NOT NULL,"
                               "  kind       VARCHAR(16)  NOT NULL,"
                               "  key_hash   CHAR(40)     NOT NULL,"
                               "  root       VARCHAR(64)  NOT NULL DEFAULT '',"
                               "  owner      VARCHAR(128) NOT NULL DEFAULT '',"
                               "  rel_path   VARCHAR(2048) NOT NULL DEFAULT '',"
                               "  media_path VARCHAR(2048) NOT NULL DEFAULT '',"
                               "  created_at BIGINT NOT NULL DEFAULT 0"
                               ");"))
                    return false;
                if(!db.Execute("CREATE TABLE IF NOT EXISTS favorite_tags ("
                               "  key_hash CHAR(40)     NOT NULL,"
                               "  user     VARCHAR(128) NOT NULL,"
                               "  tag      VARCHAR(64)  NOT NULL,"
                               "  PRIMARY KEY(key_hash, user, tag)"
                               ");"))
                    return false;
                EnsureIndex(db, "idx_fav_user_kind_key", "favorites",
                            "user, kind, key_hash");
                EnsureIndex(db, "idx_fav_user_kind", "favorites", "user, kind, created_at");
                EnsureIndex(db, "idx_fav_tags_user_tag", "favorite_tags", "user, tag");
                return true;
            },
            [](CDatabase& db) {             // v12：图片原始像素尺寸（灯箱首帧铺满用）
                if(!ColumnExists(db, "media", "width"))
                    db.Execute("ALTER TABLE media ADD COLUMN width INTEGER DEFAULT 0;");
                if(!ColumnExists(db, "media", "height"))
                    db.Execute("ALTER TABLE media ADD COLUMN height INTEGER DEFAULT 0;");
                return true;
            },
        };
        // 老库（无版本记录）先打标到 v3，再依次跑 v4/v5/…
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

/** 本地月份/日期（口径与 SqlDialect::UnixToMonth/UnixToDay 的 'localtime' 一致） */
void LocalMonthDay(int64_t epoch, std::string& month, std::string& day) {
    const time_t t = static_cast<time_t>(epoch < 0 ? 0 : epoch);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%04d-%02d", tm.tm_year + 1900, tm.tm_mon + 1);
    month = buf;
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", tm.tm_year + 1900, tm.tm_mon + 1,
                  tm.tm_mday);
    day = buf;
}

bool CMetadataStore::UpsertMedia(const MediaRecord& record) {
    InvalidateCountCache();
    const int64_t effectiveTime = record.taken > 0 ? record.taken : record.mtime;
    std::string takenMonth, takenDay;
    LocalMonthDay(effectiveTime, takenMonth, takenDay);
    std::string sql =
        SqlDialect(m_db.Backend()).ReplacePrefix("media",
            "path,name,name_lc,format,kind,size,mtime,taken,taken_at,taken_month,taken_day,"
            "latitude,longitude,thumb,duration_ms,width,height,path_hash,lib_id")
        + " VALUES('"
        + Escape(record.path) + "','"
        + Escape(record.name) + "',"
        + "LOWER('" + Escape(record.name) + "'),'"
        + Escape(record.format) + "',"
        + std::to_string(MediaKindToInt(record.kind)) + ","
        + std::to_string(record.size) + ","
        + std::to_string(record.mtime) + ","
        + std::to_string(record.taken) + ","
        + std::to_string(effectiveTime) + ",'"
        + takenMonth + "','" + takenDay + "',"
        + std::to_string(record.latitude) + ","
        + std::to_string(record.longitude) + ",'"
        + Escape(record.thumb) + "',"
        + std::to_string(record.durationMs) + ","
        + std::to_string(record.width) + ","
        + std::to_string(record.height) + ",'"
        + PathHash(record.path) + "'," + std::to_string(record.libId) + ");";
    return m_db.Execute(sql);
}

bool CMetadataStore::UpdateMediaSize(const std::string& path, int width, int height) {
    return m_db.Execute("UPDATE media SET width=" + std::to_string(width)
                        + ",height=" + std::to_string(height)
                        + " WHERE path='" + Escape(path) + "';");
}

bool CMetadataStore::RemoveMedia(const std::string& path) {
    InvalidateCountCache();
    return m_db.Execute("DELETE FROM media WHERE path='" + Escape(path) + "';");
}

long long CMetadataStore::CountMedia() {
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    auto it = m_countCache.find("*");
    if(it != m_countCache.end() && now - it->second.first < 5)
        return it->second.second;
    auto result = m_db.Query("SELECT COUNT(*) FROM media;");
    if(result == nullptr || !result->Next())
        return 0;
    const long long count = result->GetInt64(1);
    if(m_countCache.size() > 128)
        m_countCache.clear();
    m_countCache["*"] = {now, count};
    return count;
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

std::vector<CMetadataStore::MetricSample>
CMetadataStore::RawMetricSamples(int64_t fromTs, int64_t toTs, int limit) {
    std::vector<MetricSample> out;
    if(limit <= 0 || limit > 100000)
        limit = 10000;
    std::string sql = "SELECT ts,media_files,media_bytes,disk_used,disk_total FROM metric_samples";
    std::string where;
    if(fromTs > 0)
        where += " WHERE ts>=" + std::to_string(fromTs);
    if(toTs > 0)
        where += (where.empty() ? " WHERE" : " AND") + std::string(" ts<=")
                 + std::to_string(toTs);
    sql += where + " ORDER BY ts ASC LIMIT " + std::to_string(limit) + ";";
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



/*====================== 外部图库（管理员登记 + 按用户授权）======================*/

std::vector<CMetadataStore::MediaLib> CMetadataStore::ListMediaLibs() {
    std::vector<MediaLib> out;
    auto r = m_db.Query("SELECT id,name,path,kind,created_at FROM media_libs ORDER BY name;");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        MediaLib lib;
        lib.id = r->GetInt64(1);
        lib.name = r->GetString(2);
        lib.path = r->GetString(3);
        lib.kind = r->GetString(4);
        lib.createdAt = r->GetInt64(5);
        auto users = m_db.Query("SELECT user_name,can_write FROM media_lib_users WHERE lib_id="
                                + std::to_string(lib.id) + " ORDER BY user_name;");
        if(users != nullptr) {
            while(users->Next()) {
                if(users->GetInt(2))
                    lib.writeUsers.push_back(users->GetString(1));
                else
                    lib.users.push_back(users->GetString(1));
            }
        }
        auto groups = m_db.Query("SELECT group_name,can_write FROM media_lib_groups WHERE lib_id="
                                 + std::to_string(lib.id) + " ORDER BY group_name;");
        if(groups != nullptr) {
            while(groups->Next()) {
                if(groups->GetInt(2))
                    lib.writeGroups.push_back(groups->GetString(1));
                else
                    lib.groups.push_back(groups->GetString(1));
            }
        }
        auto count = m_db.Query("SELECT COUNT(*) FROM media WHERE lib_id="
                                + std::to_string(lib.id) + ";");
        if(count != nullptr && count->Next())
            lib.count = count->GetInt64(1);
        out.push_back(std::move(lib));
    }
    return out;
}

bool CMetadataStore::CreateMediaLib(const std::string& name, const std::string& path,
                                    int64_t& idOut, std::string& error,
                                    const std::string& kind) {
    error.clear();
    if(name.empty() || path.empty()) {
        error = "名称与路径不能为空";
        return false;
    }
    std::error_code ec;
    if(!fs::is_directory(path, ec)) {
        error = "路径不存在或不是目录: " + path;
        return false;
    }
    const std::string canonical = fs::weakly_canonical(fs::path(path), ec).string();
    const std::string root = ec ? path : canonical;
    if(!m_db.Execute(
           SqlDialect(m_db.Backend()).ReplacePrefix("media_libs", "name,path,kind,created_at")
           + " VALUES('" + Escape(name) + "','" + Escape(root) + "','" + Escape(kind) + "',"
           + std::to_string(static_cast<int64_t>(std::time(nullptr))) + ");")) {
        error = "写入数据库失败";
        return false;
    }
    auto created = m_db.Query("SELECT id FROM media_libs WHERE name='" + Escape(name)
                              + "' AND path='" + Escape(root) + "';");
    idOut = (created != nullptr && created->Next()) ? created->GetInt64(1) : 0;
    return true;
}

std::string CMetadataStore::UserRole(const std::string& name) {
    if(name.empty())
        return std::string();
    auto r = m_db.Query("SELECT role FROM users WHERE name='" + Escape(name) + "';");
    if(r == nullptr || !r->Next())
        return std::string();
    return r->GetString(1);
}

std::set<std::string> CMetadataStore::UserNames() {
    std::set<std::string> out;
    auto r = m_db.Query("SELECT name FROM users;");
    if(r == nullptr)
        return out;
    while(r->Next())
        out.insert(r->GetString(1));
    return out;
}

int64_t CMetadataStore::PersonalLibFor(const std::string& user, const std::string& path,
                                       const std::string& name, std::string& error) {
    error.clear();
    if(user.empty() || path.empty())
        return 0;
    auto found = m_db.Query("SELECT id FROM media_libs WHERE path='" + Escape(path)
                            + "' AND kind='personal';");
    if(found != nullptr && found->Next())
        return found->GetInt64(1);
    int64_t id = 0;
    if(!CreateMediaLib(name, path, id, error, "personal"))
        return 0;
    // 私有相册只授权给本人（读 + 写）
    m_db.Execute("DELETE FROM media_lib_users WHERE lib_id=" + std::to_string(id) + ";");
    m_db.Execute("INSERT INTO media_lib_users(lib_id,user_name,can_write) VALUES("
                 + std::to_string(id) + ",'" + Escape(user) + "',1);");
    return id;
}

int CMetadataStore::RemoveMediaLib(int64_t id) {
    InvalidateCountCache();
    if(id <= 0)
        return 0;
    auto count = m_db.Query("SELECT COUNT(*) FROM media WHERE lib_id=" + std::to_string(id)
                            + ";");
    int64_t removed = 0;
    if(count != nullptr && count->Next())
        removed = count->GetInt64(1);
    m_db.Execute("DELETE FROM media WHERE lib_id=" + std::to_string(id) + ";");
    m_db.Execute("DELETE FROM media_lib_users WHERE lib_id=" + std::to_string(id) + ";");
    m_db.Execute("DELETE FROM media_lib_groups WHERE lib_id=" + std::to_string(id) + ";");
    m_db.Execute("DELETE FROM media_libs WHERE id=" + std::to_string(id) + ";");
    return static_cast<int>(removed);
}

bool CMetadataStore::SetMediaLibAcl(int64_t id,
                                    const std::vector<std::string>& readUsers,
                                    const std::vector<std::string>& writeUsers,
                                    const std::vector<std::string>& readGroups,
                                    const std::vector<std::string>& writeGroups) {
    if(id <= 0)
        return false;
    auto writeOf = [&writeUsers](const std::string& user) {
        return std::find(writeUsers.begin(), writeUsers.end(), user) != writeUsers.end();
    };
    auto writeGroupOf = [&writeGroups](const std::string& group) {
        return std::find(writeGroups.begin(), writeGroups.end(), group) != writeGroups.end();
    };
    // 汇总：读 + 写（写含读），写入前先清空旧授权
    std::vector<std::string> allUsers = readUsers;
    for(const auto& user : writeUsers)
        if(std::find(allUsers.begin(), allUsers.end(), user) == allUsers.end())
            allUsers.push_back(user);
    std::vector<std::string> allGroups = readGroups;
    for(const auto& group : writeGroups)
        if(std::find(allGroups.begin(), allGroups.end(), group) == allGroups.end())
            allGroups.push_back(group);

    m_db.Execute("DELETE FROM media_lib_users WHERE lib_id=" + std::to_string(id) + ";");
    for(const auto& user : allUsers) {
        if(user.empty())
            continue;
        if(!m_db.Execute(SqlDialect(m_db.Backend()).ReplacePrefix(
                             "media_lib_users", "lib_id,user_name,can_write")
                         + " VALUES(" + std::to_string(id) + ",'" + Escape(user) + "',"
                         + (writeOf(user) ? "1" : "0") + ");"))
            return false;
    }
    m_db.Execute("DELETE FROM media_lib_groups WHERE lib_id=" + std::to_string(id) + ";");
    for(const auto& group : allGroups) {
        if(group.empty())
            continue;
        if(!m_db.Execute(SqlDialect(m_db.Backend()).ReplacePrefix(
                             "media_lib_groups", "lib_id,group_name,can_write")
                         + " VALUES(" + std::to_string(id) + ",'" + Escape(group) + "',"
                         + (writeGroupOf(group) ? "1" : "0") + ");"))
            return false;
    }
    return true;
}

bool CMetadataStore::CanAccessLib(int64_t libId, const std::string& user,
                                  const std::string& role, bool isAdmin) {
    if(libId <= 0)
        return true;                                  // 自建相册：登录即可
    if(auto* provider = GetAclProvider();
       provider != nullptr
       && provider->AclConfigured("media", std::to_string(libId))) {
        return provider->AclAllowed("media", std::to_string(libId),
                                    user, role, kAclView);
    }
    // 私有相册（kind=personal）是用户自己的数据：管理员也不因角色获得访问权
    std::string kind;
    auto k = m_db.Query("SELECT kind FROM media_libs WHERE id=" + std::to_string(libId) + ";");
    if(k != nullptr && k->Next())
        kind = k->GetString(1);
    if(isAdmin && kind != "personal")
        return true;                                  // 共享/外部相册属于 NAS 内容，管理员可见
    if(user.empty())
        return false;
    // personal 库的 owner 行 / external 库的授权行都在同一张授权表里
    auto r = m_db.Query(
        "SELECT 1 FROM media_lib_users WHERE lib_id=" + std::to_string(libId)
        + " AND user_name='" + Escape(user) + "'"
        + " UNION ALL SELECT 1 FROM media_lib_groups WHERE lib_id=" + std::to_string(libId)
        + " AND group_name='" + Escape(role) + "';");
    return r != nullptr && r->Next();
}

bool CMetadataStore::CanWriteLib(int64_t libId, const std::string& user,
                                 const std::string& role, bool isAdmin) {
    if(libId <= 0)
        return true;                                  // 自建相册：登录即可写
    if(auto* provider = GetAclProvider();
       provider != nullptr
       && provider->AclConfigured("media", std::to_string(libId))) {
        return provider->AclAllowed("media", std::to_string(libId),
                                    user, role, kAclUpload);
    }
    std::string kind;
    auto k = m_db.Query("SELECT kind FROM media_libs WHERE id=" + std::to_string(libId) + ";");
    if(k != nullptr && k->Next())
        kind = k->GetString(1);
    if(isAdmin && kind != "personal")
        return true;
    if(user.empty())
        return false;
    auto r = m_db.Query(
        "SELECT 1 FROM media_lib_users WHERE lib_id=" + std::to_string(libId)
        + " AND user_name='" + Escape(user) + "' AND can_write=1"
        + " UNION ALL SELECT 1 FROM media_lib_groups WHERE lib_id=" + std::to_string(libId)
        + " AND group_name='" + Escape(role) + "' AND can_write=1;");
    return r != nullptr && r->Next();
}

std::vector<int64_t> CMetadataStore::LibsForUser(const std::string& user, bool isAdmin) {
    std::vector<int64_t> out;
    out.push_back(0);                              // 自建相册：所有登录用户可见
    if(isAdmin) {
        // 管理员可见：共享/外部相册（NAS 内容）+ 自己名下的私有相册
        auto r = m_db.Query(
            "SELECT id FROM media_libs WHERE COALESCE(kind,'external')<>'personal'"
            " UNION SELECT lib_id FROM media_lib_users WHERE user_name='"
            + Escape(user) + "';");
        if(r != nullptr) {
            while(r->Next())
                out.push_back(r->GetInt64(1));
        }
        return out;
    }
    if(user.empty())
        return out;
    auto r = m_db.Query("SELECT lib_id FROM media_lib_users WHERE user_name='" + Escape(user)
                        + "' ORDER BY lib_id;");
    if(r != nullptr) {
        while(r->Next())
            out.push_back(r->GetInt64(1));
    }
    return out;
}

int64_t CMetadataStore::LibIdOfPath(const std::string& path) {
    auto r = m_db.Query("SELECT lib_id FROM media WHERE path_hash='" + PathHash(path) + "';");
    if(r == nullptr || !r->Next())
        return -1;
    return r->GetInt64(1);
}

int64_t CMetadataStore::LibIdOfThumb(const std::string& thumb) {
    if(thumb.empty())
        return -1;
    auto r = m_db.Query("SELECT lib_id FROM media WHERE thumb='" + Escape(thumb) + "';");
    if(r == nullptr || !r->Next())
        return -1;
    return r->GetInt64(1);
}

int CMetadataStore::RemoveMissingInLib(int64_t libId, const std::set<std::string>& present) {
    std::vector<std::string> missing;
    auto r = m_db.Query("SELECT path FROM media WHERE lib_id=" + std::to_string(libId) + ";");
    if(r != nullptr) {
        while(r->Next()) {
            const std::string path = r->GetString(1);
            if(present.find(path) == present.end())
                missing.push_back(path);
        }
    }
    int removed = 0;
    for(const auto& path : missing) {
        if(RemoveMedia(path))
            removed++;
    }
    return removed;
}

/*====================== AI 识别结果 ======================*/


/*====================== AI 同步（模型 / 待分析清单 / 统计）======================*/

bool CMetadataStore::RegisterAiModel(const std::string& name, const std::string& version,
                                     const std::string& kind) {
    if(name.empty() || version.empty())
        return false;
    return m_db.Execute(
        SqlDialect(m_db.Backend()).ReplacePrefix("ai_models", "name,version,kind,created_at")
        + " VALUES('" + Escape(name) + "','" + Escape(version) + "','" + Escape(kind) + "',"
        + std::to_string(static_cast<int64_t>(std::time(nullptr))) + ");");
}

std::vector<CMetadataStore::AiModel> CMetadataStore::ListAiModels() {
    std::vector<AiModel> out;
    auto r = m_db.Query("SELECT name,version,kind,created_at FROM ai_models ORDER BY name,version;");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        AiModel model;
        model.name = r->GetString(1);
        model.version = r->GetString(2);
        model.kind = r->GetString(3);
        model.createdAt = r->GetInt64(4);
        out.push_back(std::move(model));
    }
    return out;
}

std::vector<CMetadataStore::AiWorkItem> CMetadataStore::ListAiWork(
    const std::string& model, int64_t since, const std::string& after, int limit,
    long long& total) {
    total = 0;
    std::vector<AiWorkItem> out;
    if(limit <= 0 || limit > 500)
        limit = 100;
    const std::string analyzedSql =
        "EXISTS (SELECT 1 FROM media_ai a WHERE a.path_hash=m.path_hash AND a.model='"
        + Escape(model) + "' AND a.src_size=m.size AND a.src_mtime=m.mtime)";
    std::string where = "1=1";
    if(since > 0)
        where += " AND m.mtime>=" + std::to_string(since);
    if(!after.empty())
        where += " AND m.path>'" + Escape(after) + "'";
    if(!model.empty())
        where += " AND NOT " + analyzedSql;

    auto count = m_db.Query("SELECT COUNT(*) FROM media m WHERE " + where + ";");
    if(count != nullptr && count->Next())
        total = count->GetInt64(1);

    auto r = m_db.Query(
        "SELECT m.path,m.name,m.format,m.kind,m.size,m.mtime,m.taken,m.thumb,m.duration_ms "
        "FROM media m WHERE " + where + " ORDER BY m.path ASC LIMIT " + std::to_string(limit) + ";");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        AiWorkItem item;
        item.record.path = r->GetString(1);
        item.record.name = r->GetString(2);
        item.record.format = r->GetString(3);
        item.record.kind = MediaKindFromInt(r->GetInt(4));
        item.record.size = static_cast<uint64_t>(r->GetInt64(5));
        item.record.mtime = r->GetInt64(6);
        item.record.taken = r->GetInt64(7);
        item.record.thumb = r->GetString(8);
        item.record.durationMs = r->GetInt64(9);
        out.push_back(std::move(item));
    }
    return out;
}

std::vector<CMetadataStore::AiModelStat> CMetadataStore::AiStats() {
    std::vector<AiModelStat> out;
    // 按「媒体」计数（一个文件可能有多条标注）
    auto r = m_db.Query(
        "SELECT a.model,"
        "  COUNT(DISTINCT CASE WHEN a.src_size=m.size AND a.src_mtime=m.mtime "
        "                     THEN a.path_hash END),"
        "  COUNT(DISTINCT CASE WHEN a.src_size<>m.size OR a.src_mtime<>m.mtime "
        "                     THEN a.path_hash END) "
        "FROM media_ai a JOIN media m ON m.path_hash=a.path_hash "
        "GROUP BY a.model ORDER BY a.model;");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        AiModelStat stat;
        stat.model = r->GetString(1);
        stat.analyzed = r->GetInt64(2);
        stat.stale = r->GetInt64(3);
        out.push_back(std::move(stat));
    }
    return out;
}

bool CMetadataStore::GetMedia(const std::string& path, MediaRecord& out) {
    auto r = m_db.Query(
        "SELECT path,name,format,kind,size,mtime,taken,latitude,longitude,thumb,duration_ms,"
        "width,height "
        "FROM media WHERE path='" + Escape(path) + "';");
    if(r == nullptr || !r->Next())
        return false;
    out.path = r->GetString(1);
    out.name = r->GetString(2);
    out.format = r->GetString(3);
    out.kind = MediaKindFromInt(r->GetInt(4));
    out.size = static_cast<uint64_t>(r->GetInt64(5));
    out.mtime = r->GetInt64(6);
    out.taken = r->GetInt64(7);
    out.latitude = ToDouble(r->GetString(8));
    out.longitude = ToDouble(r->GetString(9));
    out.thumb = r->GetString(10);
    out.durationMs = r->GetInt64(11);
    out.width = static_cast<int>(r->GetInt64(12));
    out.height = static_cast<int>(r->GetInt64(13));
    return true;
}

namespace {

/** 取人物 id；不存在则创建（名字可为空，供用户后续命名） */
int64_t EnsurePerson(CDatabase& db, const std::string& model, const std::string& key,
                     const std::string& name, const std::string& cover) {
    auto r = db.Query("SELECT id,COALESCE(name,''),COALESCE(cover_path,'') FROM people "
                      "WHERE model='" + Escape(model) + "' AND person_key='"
                      + Escape(key) + "';");
    if(r != nullptr && r->Next()) {
        const int64_t id = r->GetInt64(1);
        // 用户已改名则保留；封面只在为空时补
        if(r->GetString(2).empty() && !name.empty())
            db.Execute("UPDATE people SET name='" + Escape(name) + "' WHERE id="
                       + std::to_string(id) + ";");
        if(r->GetString(3).empty() && !cover.empty())
            db.Execute("UPDATE people SET cover_path='" + Escape(cover) + "' WHERE id="
                       + std::to_string(id) + ";");
        return id;
    }
    db.Execute(
        SqlDialect(db.Backend()).ReplacePrefix("people",
            "person_key,model,name,cover_path,created_at")
        + " VALUES('" + Escape(key) + "','" + Escape(model) + "','" + Escape(name) + "','"
        + Escape(cover) + "'," + std::to_string(static_cast<int64_t>(std::time(nullptr)))
        + ");");
    auto created = db.Query("SELECT id FROM people WHERE model='" + Escape(model)
                            + "' AND person_key='" + Escape(key) + "';");
    return (created != nullptr && created->Next()) ? created->GetInt64(1) : 0;
}

/** 取媒体缩略图路径（不存在返回空） */
std::string ThumbOf(CDatabase& db, const std::string& path) {
    auto r = db.Query("SELECT thumb FROM media WHERE path='" + Escape(path) + "';");
    if(r != nullptr && r->Next())
        return r->GetString(1);
    return std::string();
}

} // namespace

bool CMetadataStore::ReplaceAiResults(const std::string& path, const std::string& model,
                                      bool replace, const std::vector<AiItem>& items,
                                      const std::vector<AiPerson>& people, int64_t size,
                                      int64_t mtime, std::string& error) {
    error.clear();
    if(path.empty() || model.empty()) {
        error = "path/model 不能为空";
        return false;
    }
    MediaRecord media;
    if(!GetMedia(path, media)) {
        error = "文件不存在";
        return false;
    }
    const std::string hash = PathHash(path);
    const SqlDialect sql = DialectOf(m_db);
    if(replace) {
        m_db.Execute("DELETE FROM media_ai WHERE path_hash='" + hash + "' AND model='"
                     + Escape(model) + "';");
        m_db.Execute("DELETE FROM media_people WHERE path_hash='" + hash
                     + "' AND person_id IN (SELECT id FROM people WHERE model='"
                     + Escape(model) + "');");
    }

    std::map<std::string, int64_t> personIds;
    for(const auto& person : people) {
        if(person.key.empty())
            continue;
        personIds[person.key] = EnsurePerson(m_db, model, person.key, person.name,
                                             person.cover.empty() ? path : person.cover);
    }

    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    for(const auto& item : items) {
        if(item.kind.empty() || item.label.empty())
            continue;
        const std::string box = item.box;
        if(!m_db.Execute(
               sql.ReplacePrefix("media_ai",
                   "path_hash,media_path,model,kind,label,score,box,extra,src_size,"
                   "src_mtime,updated_at")
               + " VALUES('" + hash + "','" + Escape(path) + "','" + Escape(model) + "','"
               + Escape(item.kind) + "','" + Escape(item.label) + "',"
               + std::to_string(item.score) + ",'" + Escape(box) + "','"
               + Escape(item.extra) + "'," + std::to_string(size) + ","
               + std::to_string(mtime) + "," + std::to_string(now) + ");")) {
            error = "写入标注失败";
            return false;
        }
        if(item.kind != "face")
            continue;
        auto found = personIds.find(item.label);
        int64_t personId = (found != personIds.end()) ? found->second : 0;
        if(personId == 0) {
            personId = EnsurePerson(m_db, model, item.label, "", path);
            personIds[item.label] = personId;
        }
        if(personId <= 0)
            continue;
        if(!m_db.Execute(
               sql.ReplacePrefix("media_people", "person_id,path_hash,media_path,score,box,"
                                                 "updated_at")
               + " VALUES(" + std::to_string(personId) + ",'" + hash + "','" + Escape(path)
               + "'," + std::to_string(item.score) + ",'" + Escape(box) + "',"
               + std::to_string(now) + ");")) {
            error = "写入人物关联失败";
            return false;
        }
    }
    return true;
}

bool CMetadataStore::ClearAiResults(const std::string& path, const std::string& model) {
    if(path.empty())
        return false;
    const std::string hash = PathHash(path);
    if(model.empty()) {
        m_db.Execute("DELETE FROM media_people WHERE path_hash='" + hash + "';");
        return m_db.Execute("DELETE FROM media_ai WHERE path_hash='" + hash + "';");
    }
    m_db.Execute("DELETE FROM media_people WHERE path_hash='" + hash
                 + "' AND person_id IN (SELECT id FROM people WHERE model='" + Escape(model)
                 + "');");
    return m_db.Execute("DELETE FROM media_ai WHERE path_hash='" + hash + "' AND model='"
                        + Escape(model) + "';");
}

std::vector<CMetadataStore::AiPersonInfo> CMetadataStore::ListPeople() {
    std::vector<AiPersonInfo> out;
    auto r = m_db.Query(
        "SELECT p.id,p.person_key,COALESCE(p.name,''),COALESCE(p.cover_path,''),"
        "       COUNT(DISTINCT mp.path_hash) "
        "FROM people p LEFT JOIN media_people mp ON mp.person_id=p.id "
        "GROUP BY p.id,p.person_key,p.name,p.cover_path "
        "ORDER BY COUNT(DISTINCT mp.path_hash) DESC,p.id ASC;");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        AiPersonInfo info;
        info.id = r->GetInt64(1);
        info.key = r->GetString(2);
        info.name = r->GetString(3);
        info.cover = r->GetString(4);
        info.count = r->GetInt64(5);
        if(info.cover.empty()) {
            // 没有封面时取一张关联照片
            auto c = m_db.Query("SELECT media_path FROM media_people WHERE person_id="
                                + std::to_string(info.id) + " ORDER BY updated_at DESC LIMIT 1;");
            if(c != nullptr && c->Next())
                info.cover = c->GetString(1);
        }
        out.push_back(std::move(info));
    }
    return out;
}

bool CMetadataStore::RenamePerson(int64_t id, const std::string& name) {
    if(id <= 0)
        return false;
    return m_db.Execute("UPDATE people SET name='" + Escape(name) + "' WHERE id="
                        + std::to_string(id) + ";");
}

bool CMetadataStore::MergePeople(int64_t from, int64_t into) {
    if(from <= 0 || into <= 0 || from == into)
        return false;
    // 把 from 的照片改挂到 into（同一张照片同一框只保留一条）
    auto r = m_db.Query("SELECT path_hash,media_path,score,box FROM media_people "
                        "WHERE person_id=" + std::to_string(from) + ";");
    const SqlDialect sql = DialectOf(m_db);
    if(r != nullptr) {
        while(r->Next()) {
            m_db.Execute(
                sql.ReplacePrefix("media_people", "person_id,path_hash,media_path,score,box,"
                                                  "updated_at")
                + " VALUES(" + std::to_string(into) + ",'" + Escape(r->GetString(1)) + "','"
                + Escape(r->GetString(2)) + "'," + r->GetString(3) + ",'"
                + Escape(r->GetString(4)) + "',"
                + std::to_string(static_cast<int64_t>(std::time(nullptr))) + ");");
        }
    }
    m_db.Execute("DELETE FROM media_people WHERE person_id=" + std::to_string(from) + ";");
    // 目标没有名字时继承来源的名字
    auto src = m_db.Query("SELECT COALESCE(name,''),COALESCE(cover_path,'') FROM people WHERE id="
                          + std::to_string(from) + ";");
    if(src != nullptr && src->Next()) {
        const std::string srcName = src->GetString(1);
        const std::string srcCover = src->GetString(2);
        if(!srcName.empty())
            m_db.Execute("UPDATE people SET name='" + Escape(srcName) + "' WHERE id="
                         + std::to_string(into) + " AND (name IS NULL OR name='');");
        m_db.Execute("UPDATE people SET cover_path='" + Escape(srcCover) + "' WHERE id="
                     + std::to_string(into) + " AND (cover_path IS NULL OR cover_path='');");
    }
    return m_db.Execute("DELETE FROM people WHERE id=" + std::to_string(from) + ";");
}

std::vector<CMetadataStore::AiAlbum> CMetadataStore::ListAiAlbums(const std::string& kind) {
    std::vector<AiAlbum> out;
    if(kind.empty())
        return out;
    const SqlDialect sql = DialectOf(m_db);
    if(kind == "person") {
        auto r = m_db.Query(
            "SELECT p.id,COALESCE(NULLIF(p.name,''),p.person_key),COUNT(DISTINCT mp.path_hash) "
            "FROM people p JOIN media_people mp ON mp.person_id=p.id "
            "GROUP BY p.id,p.name,p.person_key ORDER BY COUNT(DISTINCT mp.path_hash) DESC;");
        if(r == nullptr)
            return out;
        while(r->Next()) {
            AiAlbum album;
            album.key = std::to_string(r->GetInt64(1));
            album.label = r->GetString(2);
            album.count = r->GetInt64(3);
            auto c = m_db.Query("SELECT media_path FROM media_people WHERE person_id="
                                + album.key + " ORDER BY updated_at DESC LIMIT 1;");
            if(c != nullptr && c->Next())
                album.cover = c->GetString(1);
            if(!album.cover.empty())
                album.coverThumb = ThumbOf(m_db, album.cover);
            out.push_back(std::move(album));
        }
        return out;
    }
    auto r = m_db.Query("SELECT label,COUNT(DISTINCT path_hash) FROM media_ai WHERE kind='"
                        + Escape(kind) + "' GROUP BY label "
                        "ORDER BY COUNT(DISTINCT path_hash) DESC,label ASC;");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        AiAlbum album;
        album.label = r->GetString(1);
        album.key = album.label;
        album.count = r->GetInt64(2);
        auto c = m_db.Query("SELECT media_path FROM media_ai WHERE kind='" + Escape(kind)
                            + "' AND label='" + Escape(album.label)
                            + "' ORDER BY updated_at DESC LIMIT 1;");
        if(c != nullptr && c->Next())
            album.cover = c->GetString(1);
        if(!album.cover.empty())
            album.coverThumb = ThumbOf(m_db, album.cover);
        out.push_back(std::move(album));
    }
    return out;
}

std::map<std::string, std::vector<std::string>>
CMetadataStore::AiLabelsFor(const std::vector<std::string>& paths) {
    std::map<std::string, std::vector<std::string>> out;
    if(paths.empty())
        return out;
    std::string in;
    for(const auto& path : paths) {
        if(!in.empty())
            in += ",";
        in += "'" + Escape(path) + "'";
    }
    auto r = m_db.Query(
        "SELECT a.media_path,a.kind,a.label,COALESCE(p.name,'') FROM media_ai a "
        "LEFT JOIN people p ON (a.kind='face' AND p.model=a.model AND p.person_key=a.label) "
        "WHERE a.media_path IN (" + in + ") ORDER BY a.kind,a.label;");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        const std::string kind = r->GetString(2);
        std::string label = r->GetString(3);
        if(kind == "face" && !r->GetString(4).empty())
            label = r->GetString(4);                 // 人物已命名则显示名字
        auto& list = out[r->GetString(1)];
        const std::string text = kind + ":" + label;
        if(std::find(list.begin(), list.end(), text) == list.end())
            list.push_back(text);
    }
    return out;
}

/*==================== 统一收藏（文件 + 媒体，可带标签） ====================*/

namespace {

/** 收藏唯一键：SHA1(user|kind|定位键)，与 media.path_hash 同一套约定 */
std::string FavoriteKeyHash(const std::string& user, const std::string& kind,
                            const std::string& key) {
    const std::string material = user + "|" + kind + "|" + key;
    return crypto::SHA1::ComputeHex(reinterpret_cast<const uint8_t*>(material.data()),
                                    material.size());
}

/** 标签集合 → 逗号分隔（写入前已过滤逗号/空白） */
std::string JoinTags(const std::vector<std::string>& tags) {
    std::string out;
    for(const auto& t : tags) {
        if(!out.empty())
            out += ",";
        out += t;
    }
    return out;
}

} // namespace

std::string CMetadataStore::FavoriteKey(const std::string& kind,
                                        const std::string& root,
                                        const std::string& owner,
                                        const std::string& relPath,
                                        const std::string& mediaPath) {
    return kind == "media" ? mediaPath
                           : root + "|" + owner + "|" + relPath;
}

bool CMetadataStore::SetFavorite(const std::string& user, const std::string& kind,
                                 const std::string& key, const std::string& root,
                                 const std::string& owner, const std::string& relPath,
                                 const std::string& mediaPath,
                                 const std::vector<std::string>& tags) {
    if(user.empty() || kind.empty() || key.empty())
        return false;
    std::vector<std::string> clean;
    for(const auto& t : tags) {
        std::string tag = t;
        while(!tag.empty() && (tag.front() == ' ' || tag.front() == '\t'))
            tag.erase(tag.begin());
        while(!tag.empty() && (tag.back() == ' ' || tag.back() == '\t'))
            tag.pop_back();
        if(!tag.empty() && tag.find(',') == std::string::npos && tag.size() <= 64)
            clean.push_back(tag);
    }
    const std::string hash = FavoriteKeyHash(user, kind, key);
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    // 先删旧行再插入（同一收藏只保留一条，标签集合在下方整体替换）
    if(!m_db.Execute("DELETE FROM favorites WHERE user='" + Escape(user)
                     + "' AND kind='" + Escape(kind) + "' AND key_hash='"
                     + Escape(hash) + "';"))
        return false;
    if(!m_db.Execute(SqlDialect(m_db.Backend()).ReplacePrefix(
           "favorites",
           "user,kind,key_hash,root,owner,rel_path,media_path,created_at")
           + " VALUES('" + Escape(user) + "','" + Escape(kind) + "','"
           + Escape(hash) + "','" + Escape(root) + "','" + Escape(owner) + "','"
           + Escape(relPath) + "','" + Escape(mediaPath) + "',"
           + std::to_string(now) + ");"))
        return false;
    // 替换标签集合（无标签 = 默认收藏）
    if(!m_db.Execute("DELETE FROM favorite_tags WHERE key_hash='" + Escape(hash)
                     + "' AND user='" + Escape(user) + "';"))
        return false;
    for(const auto& tag : clean) {
        if(!m_db.Execute("INSERT INTO favorite_tags(key_hash,user,tag) VALUES('"
                         + Escape(hash) + "','" + Escape(user) + "','"
                         + Escape(tag) + "');"))
            return false;
    }
    return true;
}

bool CMetadataStore::RemoveFavorite(const std::string& user, const std::string& kind,
                                    const std::string& key) {
    const std::string hash = FavoriteKeyHash(user, kind, key);
    if(!m_db.Execute("DELETE FROM favorite_tags WHERE key_hash='" + Escape(hash)
                     + "' AND user='" + Escape(user) + "';"))
        return false;
    return m_db.Execute("DELETE FROM favorites WHERE user='" + Escape(user)
                        + "' AND kind='" + Escape(kind) + "' AND key_hash='"
                        + Escape(hash) + "';");
}

bool CMetadataStore::IsFavorite(const std::string& user, const std::string& kind,
                                const std::string& key) {
    const std::string hash = FavoriteKeyHash(user, kind, key);
    auto r = m_db.Query("SELECT 1 FROM favorites WHERE user='" + Escape(user)
                        + "' AND kind='" + Escape(kind) + "' AND key_hash='"
                        + Escape(hash) + "';");
    return r != nullptr && r->Next();
}

std::set<std::string> CMetadataStore::FavoriteKeysOf(
    const std::string& user, const std::string& kind,
    const std::vector<std::string>& keys) {
    std::set<std::string> out;
    if(keys.empty())
        return out;
    std::string in;
    std::map<std::string, std::string> hashToKey;
    for(const auto& k : keys) {
        const std::string hash = FavoriteKeyHash(user, kind, k);
        if(!in.empty())
            in += ",";
        in += "'" + Escape(hash) + "'";
        hashToKey[hash] = k;
    }
    auto r = m_db.Query("SELECT key_hash FROM favorites WHERE user='" + Escape(user)
                        + "' AND kind='" + Escape(kind) + "' AND key_hash IN ("
                        + in + ");");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        const auto it = hashToKey.find(r->GetString(1));
        if(it != hashToKey.end())
            out.insert(it->second);
    }
    return out;
}

std::vector<CMetadataStore::FavoriteItem> CMetadataStore::ListFavorites(
    const std::string& user, const std::string& kind,
    const std::string& tag, int limit) {
    std::vector<FavoriteItem> out;
    if(limit <= 0)
        limit = 200;
    std::string where = "WHERE f.user='" + Escape(user) + "'";
    if(!kind.empty())
        where += " AND f.kind='" + Escape(kind) + "'";
    if(tag == "-") {
        // 仅默认（无标签）
        where += " AND NOT EXISTS (SELECT 1 FROM favorite_tags t"
                 " WHERE t.key_hash=f.key_hash AND t.user=f.user)";
    } else if(!tag.empty()) {
        where += " AND EXISTS (SELECT 1 FROM favorite_tags t WHERE t.key_hash=f.key_hash"
                 " AND t.user=f.user AND t.tag='" + Escape(tag) + "')";
    }
    auto r = m_db.Query(
        "SELECT f.id,f.kind,f.root,f.owner,f.rel_path,f.media_path,f.created_at,"
        " COALESCE(m.name,''),COALESCE(m.size,0),COALESCE(m.mtime,0),COALESCE(m.taken,0),"
        " COALESCE(m.thumb,''),COALESCE(m.format,'')"
        " FROM favorites f LEFT JOIN media m ON m.path=f.media_path "
        + where + " ORDER BY f.created_at DESC, f.id DESC LIMIT "
        + std::to_string(limit) + ";");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        FavoriteItem item;
        item.id = r->GetInt64(1);
        item.kind = r->GetString(2);
        item.root = r->GetString(3);
        item.owner = r->GetString(4);
        item.relPath = r->GetString(5);
        item.mediaPath = r->GetString(6);
        item.createdAt = r->GetInt64(7);
        item.name = r->GetString(8);
        item.size = static_cast<uint64_t>(r->GetInt64(9));
        item.mtime = r->GetInt64(10);
        item.taken = r->GetInt64(11);
        item.thumb = r->GetString(12);
        item.format = r->GetString(13);
        const std::string key = FavoriteKey(item.kind, item.root, item.owner,
                                            item.relPath, item.mediaPath);
        auto tr = m_db.Query("SELECT tag FROM favorite_tags WHERE key_hash='"
                             + FavoriteKeyHash(user, item.kind, key)
                             + "' AND user='" + Escape(user) + "' ORDER BY tag;");
        while(tr != nullptr && tr->Next())
            item.tags.push_back(tr->GetString(1));
        out.push_back(std::move(item));
    }
    return out;
}

std::map<std::string, long long> CMetadataStore::FavoriteTags(
    const std::string& user, const std::string& kind) {
    std::map<std::string, long long> out;
    std::string where = "WHERE t.user='" + Escape(user) + "'";
    if(!kind.empty())
        where += " AND f.kind='" + Escape(kind) + "'";
    auto r = m_db.Query("SELECT t.tag,COUNT(*) FROM favorite_tags t JOIN favorites f "
                        "ON f.key_hash=t.key_hash AND f.user=t.user " + where +
                        " GROUP BY t.tag ORDER BY t.tag;");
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

std::vector<MediaRecord> CMetadataStore::ListAllMedia() {
    std::vector<MediaRecord> records;
    auto result = m_db.Query("SELECT path,name,format,kind,size,mtime,taken,latitude,"
                             "longitude,thumb,duration_ms,width,height "
                             "FROM media ORDER BY mtime DESC;");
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
        record.durationMs = result->GetInt64(11);
        record.width = static_cast<int>(result->GetInt64(12));
        record.height = static_cast<int>(result->GetInt64(13));
        records.push_back(std::move(record));
    }
    return records;
}

std::vector<MediaRecord> CMetadataStore::ListMedia(int limit, int offset) {
    std::vector<MediaRecord> records;
    std::string sql = "SELECT path,name,format,kind,size,mtime,taken,latitude,longitude,thumb,"
                      "duration_ms,width,height"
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
        record.durationMs = result->GetInt64(11);
        record.width = static_cast<int>(result->GetInt64(12));
        record.height = static_cast<int>(result->GetInt64(13));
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

size_t CMetadataStore::RemoveMissing(const std::set<std::string>& present,
                                     const std::vector<int64_t>& protectedLibs) {
    // 受保护的图库（本次未扫全：路径掉线/无权限）其条目不得被当作"已消失"清理，
    // 否则拔盘一次就会把该图库的照片连同收藏/标签/AI 结果一起清空。
    std::vector<std::string> missing;
    auto result = m_db.Query("SELECT path,lib_id FROM media;");
    if(result != nullptr) {
        while(result->Next()) {
            std::string path = result->GetString(1);
            if(present.find(path) != present.end())
                continue;
            const int64_t libId = result->GetInt64(2);
            if(!protectedLibs.empty()
               && std::find(protectedLibs.begin(), protectedLibs.end(), libId)
                      != protectedLibs.end())
                continue;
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
/* 有效时间（拍摄时间，缺失时退回 mtime）已物化为 taken_at 列：
 * 原先每次排序/范围过滤都要算 CASE 表达式，无法走索引 → 大库下每次翻页全表扫描 + 排序。 */
constexpr const char* kTimeExpr = "taken_at";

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
std::string BuildWhere(const CMetadataStore::Query& query, DbBackend backend) {
    std::string where = "1=1";
    if(!query.nameLike.empty()) {
        // 无通配符 → 前缀匹配（走 name_lc 索引）；含通配符 → 退化为包含匹配（全表扫描）
        if(query.nameLike.find_first_of("%_!") == std::string::npos) {
            where += " AND " + SqlDialect(backend).PrefixMatch("name_lc", query.nameLike);
        } else {
            where += " AND name LIKE '%" + Escape(EscapeLikeValue(query.nameLike))
                   + "%' ESCAPE '!'";
        }
    }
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
    if(!query.dir.empty())
        where += " AND SUBSTR(path,1,LENGTH(path)-LENGTH(name)-1)='" + Escape(query.dir) + "'";
    if(!query.libs.empty()) {
        std::string in;
        for(int64_t libId : query.libs) {
            if(!in.empty())
                in += ",";
            in += std::to_string(libId);
        }
        where += " AND lib_id IN (" + in + ")";
    }
    if(query.personId > 0)
        where += " AND path_hash IN (SELECT path_hash FROM media_people WHERE person_id="
                 + std::to_string(query.personId) + ")";
    if(!query.aiKind.empty()) {
        where += " AND path_hash IN (SELECT path_hash FROM media_ai WHERE kind='"
                 + Escape(query.aiKind) + "'";
        if(!query.aiLabel.empty())
            where += " AND label='" + Escape(query.aiLabel) + "'";
        where += ")";
    }
    if(query.hasBox)
        where += " AND latitude>=" + std::to_string(query.latMin)
               + " AND latitude<=" + std::to_string(query.latMax)
               + " AND longitude>=" + std::to_string(query.lonMin)
               + " AND longitude<=" + std::to_string(query.lonMax);
    if(!query.placeKeys.empty()) {
        std::string in;
        for(const auto& k : query.placeKeys) {
            if(!in.empty())
                in += ",";
            in += "'" + Escape(k) + "'";
        }
        where += " AND place IN (" + in + ")";
    }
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
    record.width = static_cast<int>(result.GetInt64(12));
    record.height = static_cast<int>(result.GetInt64(13));
    return record;
}

} // namespace

std::vector<MediaRecord> CMetadataStore::QueryMedia(const Query& query, int limit, int offset) {
    if(limit <= 0)
        limit = 100;
    std::vector<MediaRecord> records;
    std::string sql = "SELECT path,name,format,kind,size,mtime,taken,latitude,longitude,thumb,"
                      "duration_ms,width,height"
                      " FROM media WHERE " + BuildWhere(query, m_db.Backend())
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

/** 过滤条件 → 计数缓存键（不含分页/排序：计数与它们无关）。 */
std::string QueryKey(const CMetadataStore::Query& q) {
    std::string key = q.nameLike + "|" + q.format + "|" + std::to_string(q.kind) + "|"
                      + std::to_string(q.timeFrom) + "|" + std::to_string(q.timeTo) + "|"
                      + std::to_string(q.hasGeo) + "|" + std::to_string(q.hasBox) + "|"
                      + std::to_string(q.latMin) + "," + std::to_string(q.latMax) + ","
                      + std::to_string(q.lonMin) + "," + std::to_string(q.lonMax) + "|"
                      + q.user + "|"
                      + q.dir + "|" + std::to_string(q.personId) + "|" + q.aiKind + ":" + q.aiLabel + "|";
    for(int64_t lib : q.libs)
        key += std::to_string(lib) + ",";
    for(const auto& k : q.placeKeys)
        key += k + ",";
    return key;
}

long long CMetadataStore::CountMedia(const Query& query) {
    // 无限滚动时会用同一组过滤条件反复计数 → 缓存 5 秒；
    // 任何写入都会清空缓存，所以不会读到过期值。
    const std::string key = QueryKey(query);
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    auto it = m_countCache.find(key);
    if(it != m_countCache.end() && now - it->second.first < 5)
        return it->second.second;
    auto result = m_db.Query("SELECT COUNT(*) FROM media WHERE "
                             + BuildWhere(query, m_db.Backend()) + ";");
    if(result == nullptr || !result->Next())
        return 0;
    const long long count = result->GetInt64(1);
    if(m_countCache.size() > 128)
        m_countCache.clear();
    m_countCache[key] = {now, count};
    return count;
}

std::vector<CMetadataStore::Album> CMetadataStore::ListAlbums(
    const std::string& by, int limit, int minItems, const std::vector<int64_t>& libs) {
    std::vector<Album> albums;
    if(minItems < 1)
        minItems = 1;
    if(limit <= 0)
        limit = 200;

    /* 分组表达式：
     *   date   : taken_month（写入时物化的本地月份 "2026-10"，带索引）
     *   day    : taken_day  （"2026-10-18"）
     *   place  : ~1km 网格（纬度/经度各保留 2 位小数）
     *   type   : kind（1=照片 2=视频 3=音频）
     *   format : format
     */
    const SqlDialect sql = DialectOf(m_db);
    std::string expr;
    if(by == "date")
        expr = "taken_month";
    else if(by == "day")
        expr = "taken_day";
    else if(by == "place")
        expr = sql.FormatLatLon("ROUND(latitude*100)/100.0", "ROUND(longitude*100)/100.0");
    else if(by == "type")
        expr = sql.IsSqlite() ? "CAST(kind AS TEXT)" : "CAST(kind AS CHAR)";
    else if(by == "format")
        expr = "format";
    else if(by == "path")
        expr = "SUBSTR(path,1,LENGTH(path)-LENGTH(name)-1)";
    else
        return albums;                 // 未知分组方式

    // 相册列表是首页高频视图：按「分组方式 + 参数 + 库」缓存 5 分钟。
    // 任何媒体写入（新增/删除/删库）都会清空缓存，不会读到过期数据。
    std::string cacheKey = by + "|" + std::to_string(limit) + "|" + std::to_string(minItems) + "|";
    for(int64_t libId : libs)
        cacheKey += std::to_string(libId) + ",";
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    auto cached = m_albumCache.find(cacheKey);
    if(cached != m_albumCache.end() && now - cached->second.first < 300)
        return cached->second.second;

    std::string libWhere;
    std::string libCond;       // 封面子查询用（列带 m2. 前缀）
    if(!libs.empty()) {
        std::string in;
        for(int64_t libId : libs) {
            if(!in.empty())
                in += ",";
            in += std::to_string(libId);
        }
        libWhere = " WHERE lib_id IN (" + in + ")";
        libCond = " AND m2.lib_id IN (" + in + ")";
    }
    const std::string order = (by == "place" || by == "format")
                                  ? "c DESC, grp ASC"
                                  : ((by == "type" || by == "path") ? "grp ASC" : "grp DESC");
    const std::string groupSql =
        "SELECT " + expr + " AS grp, COUNT(*) AS c, MIN(" + kTimeExpr + ") AS tmin,"
        " MAX(" + kTimeExpr + ") AS tmax"
        " FROM media" + libWhere + " GROUP BY grp HAVING c >= " + std::to_string(minItems)
        + " ORDER BY " + order + " LIMIT " + std::to_string(limit);

    // 标签 + 封面
    std::map<std::string, std::pair<std::string, std::string>> covers;   // grp -> (path, thumb)
    if(by == "date" || by == "day") {
        // 日期分组的键是物化列，配 (月份, 时间) 复合索引：
        // 分组统计走覆盖索引，封面用相关子查询按索引各取一条 —— 一条 SQL 完成。
        // 此前封面用窗口函数对全表分区排序，10 万条要 2.5 秒。
        const std::string coverSql =
            "SELECT g.grp,g.c,g.tmin,g.tmax,c.path,c.thumb FROM (" + groupSql + ") g"
            " LEFT JOIN media c ON c.path = (SELECT m2.path FROM media m2"
            "   WHERE m2." + expr + "=g.grp" + libCond + " ORDER BY m2." + kTimeExpr
            + " DESC LIMIT 1)";
        auto rows = m_db.Query(coverSql);
        if(rows == nullptr)
            return albums;
        while(rows->Next()) {
            Album album;
            album.key = rows->GetString(1);
            album.count = rows->GetInt64(2);
            album.from = rows->GetInt64(3);
            album.to = rows->GetInt64(4);
            album.cover = rows->GetString(5);
            album.coverThumb = rows->GetString(6);
            albums.push_back(std::move(album));
        }
    } else {
        auto result = m_db.Query(groupSql + ";");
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
        if(raw.empty()) {
            if(m_albumCache.size() > 64)
                m_albumCache.clear();
            m_albumCache[cacheKey] = {now, albums};
            return albums;
        }

        // 封面：每个分组按时间相关子查询取一条（不用窗口函数，兼容 SQLite 3.24）
        Query base;
        base.libs = libs;
        const std::string where = BuildWhere(base, m_db.Backend());
        std::string grpFilter;
        for(const auto& album : raw) {
            if(grpFilter.empty())
                grpFilter = " AND " + expr + " IN (";
            else
                grpFilter += ",";
            grpFilter += "'" + Escape(album.key) + "'";
        }
        grpFilter += ")";
        const std::string coverSql =
            "SELECT grp,path,thumb FROM (SELECT " + expr + " AS grp, path, thumb FROM media"
            " WHERE " + where + grpFilter + ") c"
            " WHERE c.path = (SELECT m2.path FROM media m2 WHERE m2." + expr + "=c.grp"
            + libCond + " ORDER BY m2." + kTimeExpr + " DESC LIMIT 1);";
        auto rows = m_db.Query(coverSql);
        if(rows != nullptr) {
            while(rows->Next()) {
                const std::string grp = rows->GetString(1);
                covers[grp] = {rows->GetString(2), rows->GetString(3)};
            }
        }
        for(auto& album : raw) {
            auto it = covers.find(album.key);
            if(it != covers.end()) {
                album.cover = it->second.first;
                album.coverThumb = it->second.second;
            }
            albums.push_back(std::move(album));
        }
    }

    for(auto& album : albums) {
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
    }

    if(m_albumCache.size() > 64)
        m_albumCache.clear();
    m_albumCache[cacheKey] = {now, albums};
    return albums;
}
/*==================== 数据库维护与诊断 ====================*/

CMetadataStore::DbDiagnostics CMetadataStore::Diagnostics(bool quickCheck) {
    DbDiagnostics out;
    out.checkedAt = static_cast<int64_t>(std::time(nullptr));
    out.sqlite = m_db.IsSqlite();
    out.backend = out.sqlite ? "sqlite" : "mysql";
    if(!out.sqlite) {
        out.quickCheck = quickCheck ? "n/a" : "";
        return out;
    }

    out.path = m_db.DatabaseName();
    std::error_code ec;
    out.fileBytes = static_cast<long long>(fs::file_size(out.path, ec));
    if(ec)
        out.fileBytes = 0;
    ec.clear();
    out.walBytes = static_cast<long long>(fs::file_size(out.path + "-wal", ec));
    if(ec)
        out.walBytes = 0;
    ec.clear();
    out.shmBytes = static_cast<long long>(fs::file_size(out.path + "-shm", ec));
    if(ec)
        out.shmBytes = 0;

    auto number = [this](const char* sql) -> long long {
        auto result = m_db.Query(sql);
        return (result && result->Next()) ? result->GetInt64(1) : 0;
    };
    out.pageSize = number("PRAGMA page_size;");
    out.pageCount = number("PRAGMA page_count;");
    out.freelist = number("PRAGMA freelist_count;");
    auto mode = m_db.Query("PRAGMA journal_mode;");
    if(mode && mode->Next())
        out.journalMode = mode->GetString(1);

    if(quickCheck) {
        auto result = m_db.Query("PRAGMA quick_check;");
        if(!result) {
            out.quickCheck = "quick_check 查询失败";
            out.ok = false;
        } else {
            std::string all;
            while(result->Next()) {
                if(!all.empty())
                    all += "; ";
                all += result->GetString(1);
            }
            out.quickCheck = all.empty() ? "ok" : all;
            out.ok = (out.quickCheck == "ok");
        }
    }
    return out;
}

bool CMetadataStore::Optimize(std::string& error) {
    error.clear();
    if(!m_db.IsSqlite()) {
        error = "仅 sqlite 支持 PRAGMA optimize";
        return false;
    }
    if(!m_db.Execute("PRAGMA optimize;")) {
        error = "PRAGMA optimize 执行失败";
        return false;
    }
    m_db.Execute("PRAGMA wal_checkpoint(PASSIVE);");   // 尽力而为，不阻塞读
    return true;
}

bool CMetadataStore::Vacuum(std::string& error) {
    error.clear();
    if(!m_db.IsSqlite()) {
        error = "仅 sqlite 支持 VACUUM";
        return false;
    }
    if(!m_db.Execute("VACUUM;")) {
        error = "VACUUM 失败（数据库可能被其它进程占用）";
        return false;
    }
    m_db.Execute("PRAGMA wal_checkpoint(TRUNCATE);");
    m_db.Execute("PRAGMA optimize;");
    return true;
}

long long CMetadataStore::CountMissingThumbs(long long& checked) {
    checked = 0;
    auto result = m_db.Query(
        "SELECT thumb FROM media WHERE thumb IS NOT NULL AND thumb <> '';");
    if(!result)
        return -1;
    long long missing = 0;
    while(result->Next()) {
        const std::string thumb = result->GetString(1);
        ++checked;
        std::error_code ec;
        if(!fs::exists(thumb, ec))
            ++missing;
    }
    return missing;
}

} // namespace linas

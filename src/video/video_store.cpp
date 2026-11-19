#include "video_store.h"

#include <algorithm>
#include <functional>
#include <ctime>
#include <filesystem>
#include <set>

#include "log.h"
#include "schema.h"
#include "sha1.h"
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

std::string PathHash(const std::string& path) {
    return crypto::SHA1::ComputeHex(reinterpret_cast<const uint8_t*>(path.data()),
                                    path.size());
}

std::string Lower(const std::string& in) {
    std::string out = in;
    for(char& c : out)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

/** 大小写不敏感的 LIKE 值（sqlite 的 LIKE 对 ASCII 不敏感；mysql 视排序规则而定） */
std::string LikeValue(const std::string& text) {
    std::string out;
    for(char c : text) {
        if(c == '%' || c == '_' || c == '!')
            out.push_back('!');
        out.push_back(c);
    }
    return out;
}

} // namespace

bool CVideoStore::Open(const DbConfig& config) {
    if(!m_db.Open(config))
        return false;
    const SqlDialect sql = SqlDialect(m_db.Backend());
    if(!m_db.Execute(
           "CREATE TABLE IF NOT EXISTS video_items ("
           "  id          " + std::string(sql.AutoIncrementPk()) + ","
           "  path        VARCHAR(1024) NOT NULL,"
           "  path_hash   CHAR(40) NOT NULL UNIQUE,"
           "  root        VARCHAR(512),"
           "  kind        VARCHAR(16),"
           "  title       VARCHAR(256),"
           "  year        INTEGER,"
           "  series_name VARCHAR(256),"
           "  series_key  VARCHAR(256),"
           "  season      INTEGER,"
           "  episode     INTEGER,"
           "  plot        VARCHAR(4000),"
           "  genres      VARCHAR(256),"
           "  rating      REAL,"
           "  poster      VARCHAR(1024),"
           "  duration_ms BIGINT,"
           "  size        BIGINT,"
           "  mtime       BIGINT,"
           "  added_at    BIGINT,"
           "  updated_at  BIGINT"
           ");"))
        return false;
    EnsureIndex(m_db, "idx_video_kind", "video_items", "kind");
    EnsureIndex(m_db, "idx_video_series", "video_items", "series_key, season, episode");
    EnsureIndex(m_db, "idx_video_mtime", "video_items", "mtime");
    if(!m_db.Execute(
           "CREATE TABLE IF NOT EXISTS video_progress ("
           "  item_id     BIGINT NOT NULL,"
           "  user        VARCHAR(64) NOT NULL,"
           "  position_ms BIGINT,"
           "  duration_ms BIGINT,"
           "  watched     INTEGER,"
           "  updated_at  BIGINT,"
           "  PRIMARY KEY(item_id, user)"
           ");"))
        return false;
    // v2：刮削字段 + 音频标签（老库用 ALTER 补齐；失败说明列已存在，忽略）
    if(!ColumnExists(m_db, "video_items", "scraped_at"))
            m_db.Execute("ALTER TABLE video_items ADD COLUMN scraped_at BIGINT;");
    if(!ColumnExists(m_db, "video_items", "provider"))
            m_db.Execute("ALTER TABLE video_items ADD COLUMN provider VARCHAR(32);");
    if(!ColumnExists(m_db, "video_items", "artist"))
            m_db.Execute("ALTER TABLE video_items ADD COLUMN artist VARCHAR(256);");
    if(!ColumnExists(m_db, "video_items", "album"))
            m_db.Execute("ALTER TABLE video_items ADD COLUMN album VARCHAR(256);");
    if(!ColumnExists(m_db, "video_items", "track_no"))
            m_db.Execute("ALTER TABLE video_items ADD COLUMN track_no INTEGER;");
    if(!m_db.Execute(
           "CREATE TABLE IF NOT EXISTS video_series_watchlist ("
           "  user        VARCHAR(64) NOT NULL,"
           "  series_key  VARCHAR(256) NOT NULL,"
           "  added_at    BIGINT,"
           "  PRIMARY KEY(user, series_key)"
           ");"))
        return false;
    if(!m_db.Execute(
           "CREATE TABLE IF NOT EXISTS video_watchlist ("
           "  user        VARCHAR(64) NOT NULL,"
           "  item_id     BIGINT NOT NULL,"
           "  added_at    BIGINT,"
           "  PRIMARY KEY(user, item_id)"
           ");"))
        return false;
    CSchema::Set(m_db, "video", 3);
    return true;
}

namespace {
/** 根目录过滤：nullptr = 不限制；空数组 = 全部拒绝。 */
std::string RootFilter(const char* column, const std::vector<std::string>* roots) {
    if(roots == nullptr)
        return std::string();
    if(roots->empty())
        return " AND 1=0";
    std::string in;
    for(const auto& root : *roots) {
        if(!in.empty())
            in += ",";
        in += "'" + Escape(root) + "'";
    }
    return std::string(" AND ") + column + " IN (" + in + ")";
}

/** 媒体类型过滤：video=电影/剧集，audio=音乐；空/all=不过滤（影视与音乐共用接口）。 */
std::string KindFilter(const char* column, const std::string& kind) {
    if(kind.empty() || kind == "all")
        return std::string();
    if(kind == "video")
        return std::string(" AND ") + column + " IN ('movie','episode')";
    if(kind == "audio")
        return std::string(" AND ") + column + "='audio'";
    return std::string();
}
} // namespace

void CVideoStore::Close() {
    m_db.Close();
}

bool CVideoStore::Upsert(const Item& item, int64_t& idOut) {
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    const std::string hash = PathHash(item.path);
    auto existing = m_db.Query("SELECT id,added_at FROM video_items WHERE path_hash='"
                               + hash + "';");
    int64_t id = 0;
    int64_t addedAt = now;
    if(existing != nullptr && existing->Next()) {
        id = existing->GetInt64(1);
        addedAt = existing->GetInt64(2);
    }
    const SqlDialect sql = SqlDialect(m_db.Backend());
    const std::string columns =
        "path,path_hash,root,kind,title,year,series_name,series_key,season,episode,plot,"
        "genres,rating,poster,duration_ms,size,mtime,added_at,updated_at,scraped_at,provider,"
        "artist,album,track_no";
    const std::string values =
        "'" + Escape(item.path) + "','" + hash + "','" + Escape(item.root) + "','"
        + Escape(item.kind) + "','" + Escape(item.title) + "'," + std::to_string(item.year)
        + ",'" + Escape(item.seriesName) + "','" + Escape(item.seriesKey) + "',"
        + std::to_string(item.season) + "," + std::to_string(item.episode) + ",'"
        + Escape(item.plot) + "','" + Escape(item.genres) + "',"
        + std::to_string(item.rating) + ",'" + Escape(item.poster) + "',"
        + std::to_string(item.durationMs) + "," + std::to_string(item.size) + ","
        + std::to_string(item.mtime) + "," + std::to_string(addedAt) + ","
        + std::to_string(now) + "," + std::to_string(item.scrapedAt) + ",'"
        + Escape(item.provider) + "','" + Escape(item.artist) + "','" + Escape(item.album)
        + "'," + std::to_string(item.trackNo);
    if(id > 0) {
        // 刮削过的条目（scraped_at>0）：刮削结果优先，扫描不得用空值覆盖
        // （否则每次重扫都会把 TMDB/Bangumi 的简介/评分/海报清空）。
        // 音频标签（artist/album/track_no）只在扫描值非空时写入，避免清掉已补全的标签。
        const std::string keepIfScraped = "CASE WHEN scraped_at>0 THEN ";
        const std::string newTitle = keepIfScraped + "title ELSE '" + Escape(item.title) + "' END";
        const std::string newYear = keepIfScraped + "year ELSE "
                                    + std::to_string(item.year) + " END";
        const std::string newPlot = keepIfScraped + "plot ELSE '" + Escape(item.plot) + "' END";
        const std::string newGenres = keepIfScraped + "genres ELSE '" + Escape(item.genres)
                                      + "' END";
        const std::string newRating = keepIfScraped + "rating ELSE "
                                      + std::to_string(item.rating) + " END";
        const std::string newPoster = keepIfScraped + "poster ELSE '" + Escape(item.poster)
                                      + "' END";
        const std::string newArtist = item.artist.empty()
            ? "artist"
            : "'" + Escape(item.artist) + "'";
        const std::string newAlbum = item.album.empty() ? "album" : "'" + Escape(item.album) + "'";
        const std::string newTrack = item.trackNo > 0
            ? std::to_string(item.trackNo)
            : "track_no";
        if(!m_db.Execute("UPDATE video_items SET path='" + Escape(item.path) + "',root='"
                         + Escape(item.root) + "',kind='" + Escape(item.kind) + "',title="
                         + newTitle + ",year=" + newYear
                         + ",series_name='" + Escape(item.seriesName) + "',series_key='"
                         + Escape(item.seriesKey) + "',season=" + std::to_string(item.season)
                         + ",episode=" + std::to_string(item.episode) + ",plot=" + newPlot
                         + ",genres=" + newGenres
                         + ",rating=" + newRating + ",poster=" + newPoster + ",duration_ms="
                         + std::to_string(item.durationMs) + ",size="
                         + std::to_string(item.size) + ",mtime=" + std::to_string(item.mtime)
                         + ",artist=" + newArtist + ",album=" + newAlbum + ",track_no=" + newTrack
                         + ",updated_at=" + std::to_string(now) + " WHERE id="
                         + std::to_string(id) + ";"))
            return false;
    } else {
        if(!m_db.Execute(sql.ReplacePrefix("video_items", columns) + " VALUES(" + values
                         + ");"))
            return false;
        auto created = m_db.Query("SELECT id FROM video_items WHERE path_hash='" + hash
                                  + "';");
        if(created == nullptr || !created->Next())
            return false;
        id = created->GetInt64(1);
    }
    idOut = id;
    return true;
}

bool CVideoStore::SetScraped(int64_t id, const std::string& provider,
                             const std::string& title, const std::string& plot,
                             const std::string& genres, int year, double rating,
                             const std::string& poster) {
    if(id <= 0)
        return false;
    std::string sql = "UPDATE video_items SET scraped_at="
                      + std::to_string(static_cast<int64_t>(std::time(nullptr)))
                      + ",provider='" + Escape(provider) + "'";
    if(!title.empty())
        sql += ",title='" + Escape(title) + "'";
    if(!plot.empty())
        sql += ",plot='" + Escape(plot) + "'";
    if(!genres.empty())
        sql += ",genres='" + Escape(genres) + "'";
    if(year > 0)
        sql += ",year=" + std::to_string(year);
    if(rating > 0)
        sql += ",rating=" + std::to_string(rating);
    if(!poster.empty())
        sql += ",poster='" + Escape(poster) + "'";
    sql += " WHERE id=" + std::to_string(id) + ";";
    return m_db.Execute(sql);
}

int CVideoStore::RemoveMissing(const std::vector<std::string>& seen,
                               const std::vector<std::string>& protectedRoots) {
    // 扫描未完成的根（掉线/无权限）必须保护：其条目不得被当作"已删除"清理，
    // 否则拔盘一次就会把该盘的电影/剧集/刮削数据全部清空。
    std::vector<std::pair<std::string, std::string>> known;   // (path, root)
    auto rows = m_db.Query("SELECT path,root FROM video_items;");
    if(rows != nullptr) {
        while(rows->Next())
            known.emplace_back(rows->GetString(1), rows->GetString(2));
    }
    int removed = 0;
    // seen 可能很大（万级）→ 用集合查找，避免 O(N·M) 全表比对
    const std::set<std::string> seenSet(seen.begin(), seen.end());
    for(const auto& entry : known) {
        const std::string& path = entry.first;
        if(seenSet.find(path) != seenSet.end())
            continue;
        if(!protectedRoots.empty()
           && std::find(protectedRoots.begin(), protectedRoots.end(), entry.second)
                  != protectedRoots.end())
            continue;                                   // 该根本次未扫全：保留
        if(m_db.Execute("DELETE FROM video_items WHERE path_hash='" + PathHash(path) + "';"))
            removed++;
        // 进度随条目一并失效（按 path_hash 关联，避免留下指向已删条目的进度）
        m_db.Execute("DELETE FROM video_progress WHERE item_id NOT IN "
                     "(SELECT id FROM video_items);");
    }
    return removed;
}

namespace {

void FillItem(CQueryResult& row, CVideoStore::Item& out) {
    out.id = row.GetInt64(1);
    out.path = row.GetString(2);
    out.root = row.GetString(3);
    out.kind = row.GetString(4);
    out.title = row.GetString(5);
    out.year = row.GetInt(6);
    out.seriesName = row.GetString(7);
    out.seriesKey = row.GetString(8);
    out.season = row.GetInt(9);
    out.episode = row.GetInt(10);
    out.plot = row.GetString(11);
    out.genres = row.GetString(12);
    out.rating = std::strtod(row.GetString(13).c_str(), nullptr);
    out.poster = row.GetString(14);
    out.durationMs = row.GetInt64(15);
    out.size = row.GetInt64(16);
    out.mtime = row.GetInt64(17);
    out.addedAt = row.GetInt64(18);
    out.updatedAt = row.GetInt64(19);
    out.scrapedAt = row.GetInt64(20);
    out.provider = row.GetString(21);
    out.artist = row.GetString(22);
    out.album = row.GetString(23);
    out.trackNo = row.GetInt(24);
}

const char* const kColumns =
    "id,path,root,kind,title,year,series_name,series_key,season,episode,plot,genres,rating,"
    "poster,duration_ms,size,mtime,added_at,updated_at,scraped_at,provider,artist,album,"
    "track_no";

/** 同上，但带表别名 v.（JOIN 查询用；注意不能写 v.* —— 表里还有 path_hash，
 *  列顺序会和 FillItem 对不上，导致按错位读整型列（触发 stoi 异常）。 */
const char* const kColumnsV =
    "v.id,v.path,v.root,v.kind,v.title,v.year,v.series_name,v.series_key,v.season,v.episode,"
    "v.plot,v.genres,v.rating,v.poster,v.duration_ms,v.size,v.mtime,v.added_at,v.updated_at,"
    "v.scraped_at,v.provider,v.artist,v.album,v.track_no";

} // namespace

bool CVideoStore::Get(int64_t id, Item& out) {
    auto r = m_db.Query(std::string("SELECT ") + kColumns
                        + " FROM video_items WHERE id=" + std::to_string(id) + ";");
    if(r == nullptr || !r->Next())
        return false;
    FillItem(*r, out);
    return true;
}

bool CVideoStore::GetByPath(const std::string& path, Item& out) {
    auto r = m_db.Query(std::string("SELECT ") + kColumns
                        + " FROM video_items WHERE path_hash='" + PathHash(path) + "';");
    if(r == nullptr || !r->Next())
        return false;
    FillItem(*r, out);
    return true;
}

std::vector<CVideoStore::Item> CVideoStore::List(const std::string& kind,
                                                 const std::string& q,
                                                 const std::string& sort, int limit,
                                                 int offset, long long& total,
                                                 const std::string& album,
                                                 const std::string& artist,
                                                 const std::vector<std::string>* roots,
                                                 const std::string& genre, int year) {
    total = 0;
    std::vector<Item> out;
    if(limit <= 0)
        limit = 60;
    if(limit > 500)
        limit = 500;              // 上限 500（原先 >500 会被静默改成 60，导致大批量任务漏处理）
    if(offset < 0)
        offset = 0;
    std::string where = "1=1";
    if(!kind.empty())
        where += " AND kind='" + Escape(kind) + "'";
    if(!q.empty()) {
        const std::string like = Escape(LikeValue(q));
        where += " AND (title LIKE '%" + like + "%' ESCAPE '!' OR series_name LIKE '%"
                 + like + "%' ESCAPE '!' OR artist LIKE '%" + like + "%' ESCAPE '!'"
                 " OR album LIKE '%" + like + "%' ESCAPE '!'"
                 " OR plot LIKE '%" + like + "%' ESCAPE '!'"
                 " OR genres LIKE '%" + like + "%' ESCAPE '!')";
    }
    if(!album.empty()) {
        if(album == kUntaggedAudioKey)
            where += " AND album=''";
        else
            where += " AND album='" + Escape(album) + "'";
    }
    if(!artist.empty()) {
        if(artist == kUntaggedAudioKey)
            where += " AND artist=''";
        else
            where += " AND artist='" + Escape(artist) + "'";
    }
    if(!genre.empty()) {
        const std::string like = Escape(LikeValue(genre));
        where += " AND genres LIKE '%" + like + "%' ESCAPE '!'";
    }
    if(year > 0)
        where += " AND year=" + std::to_string(year);
    where += RootFilter("root", roots);
    auto count = m_db.Query("SELECT COUNT(*) FROM video_items WHERE " + where + ";");
    if(count != nullptr && count->Next())
        total = count->GetInt64(1);

    std::string order = "mtime DESC";
    if(sort == "title")
        order = SqlDialect(m_db.Backend())
                    .CaseInsensitiveOrder("COALESCE(NULLIF(title,''),series_name)") + " ASC";
    else if(sort == "year_desc")
        order = "year DESC,mtime DESC";
    else if(sort == "added_desc")
        order = "added_at DESC,id DESC";
    else if(sort == "year_asc")
        order = "year ASC,mtime DESC";
    else if(sort == "rating_desc")
        order = "rating DESC,mtime DESC";
    else if(sort == "name_asc" || sort == "name")
        order = SqlDialect(m_db.Backend())
                    .CaseInsensitiveOrder("COALESCE(NULLIF(title,''),series_name)") + " ASC";
    auto r = m_db.Query(std::string("SELECT ") + kColumns + " FROM video_items WHERE " + where
                        + " ORDER BY " + order + " LIMIT " + std::to_string(limit)
                        + " OFFSET " + std::to_string(offset) + ";");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        Item item;
        FillItem(*r, item);
        out.push_back(std::move(item));
    }
    return out;
}

std::vector<CVideoStore::SeriesRow> CVideoStore::ListSeries(
    const std::string& q, int limit, const std::vector<std::string>* roots,
    const std::string& genre, int year, const std::string& sort) {
    std::vector<SeriesRow> out;
    if(limit <= 0 || limit > 500)
        limit = 200;
    std::string where = "kind='episode' AND series_key<>''";
    if(!q.empty()) {
        const std::string like = Escape(LikeValue(q));
        where += " AND (series_name LIKE '%" + like + "%' ESCAPE '!' OR series_key LIKE '%"
                 + like + "%' ESCAPE '!')";
    }
    if(!genre.empty()) {
        const std::string like = Escape(LikeValue(genre));
        where += " AND genres LIKE '%" + like + "%' ESCAPE '!'";
    }
    if(year > 0)
        where += " AND year=" + std::to_string(year);
    where += RootFilter("root", roots);
    std::string order = "MAX(added_at) DESC,MIN(series_name) ASC";
    if(sort == "name_asc")
        order = "MIN(series_name) ASC";
    else if(sort == "rating_desc")
        order = "MAX(rating) DESC,MAX(added_at) DESC";
    else if(sort == "episodes_desc")
        order = "COUNT(*) DESC,MAX(added_at) DESC";
    auto r = m_db.Query(
        "SELECT series_key,MIN(series_name),COUNT(*),COUNT(DISTINCT season),"
        "       MAX(added_at),MAX(rating) FROM video_items WHERE " + where
        + " GROUP BY series_key ORDER BY " + order + " LIMIT "
        + std::to_string(limit) + ";");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        SeriesRow row;
        row.seriesKey = r->GetString(1);
        row.seriesName = r->GetString(2);
        row.episodeCount = r->GetInt64(3);
        row.seasonCount = r->GetInt(4);
        row.latestAdded = r->GetInt64(5);
        row.rating = std::strtod(r->GetString(6).c_str(), nullptr);
        // 海报：取该剧任意一张非空封面
        auto p = m_db.Query("SELECT poster FROM video_items WHERE series_key='"
                            + Escape(row.seriesKey) + "' AND poster<>'' AND kind='episode'"
                            + RootFilter("root", roots)
                            + " ORDER BY season,episode LIMIT 1;");
        if(p != nullptr && p->Next())
            row.poster = p->GetString(1);
        out.push_back(std::move(row));
    }
    return out;
}

std::vector<CVideoStore::Item> CVideoStore::ListEpisodes(const std::string& seriesKey,
                                                         const std::vector<std::string>* roots) {
    std::vector<Item> out;
    auto r = m_db.Query(std::string("SELECT ") + kColumns
                        + " FROM video_items WHERE series_key='" + Escape(seriesKey)
                        + "' AND kind='episode'" + RootFilter("root", roots)
                        + " ORDER BY season,episode,path;");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        Item item;
        FillItem(*r, item);
        out.push_back(std::move(item));
    }
    return out;
}

std::vector<CVideoStore::AudioGroup> CVideoStore::ListAudioGroups(const std::string& by,
                                                                 int limit,
                                                                 const std::vector<std::string>* roots) {
    std::vector<AudioGroup> out;
    if(limit <= 0 || limit > 500)
        limit = 200;
    const std::string column = (by == "artist") ? "artist" : "album";
    auto r = m_db.Query("SELECT " + column + ",MIN(artist),COUNT(*),MAX(poster) "
                        "FROM video_items WHERE kind='audio' AND " + column + "<>'' "
                        + RootFilter("root", roots) + " GROUP BY " + column + " ORDER BY "
                        + SqlDialect(m_db.Backend()).CaseInsensitiveOrder(column) + " "
                        "LIMIT " + std::to_string(limit) + ";");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        AudioGroup group;
        group.key = r->GetString(1);
        group.artist = r->GetString(2);
        group.trackCount = r->GetInt64(3);
        group.poster = r->GetString(4);
        out.push_back(std::move(group));
    }
    // 未打标签的曲目单独归入「未分类」：平铺目录 / 无标签文件很常见，
    // 不单独分组的话它们在专辑、歌手视图里完全不出现（只能靠搜索找到）。
    auto untagged = m_db.Query("SELECT COUNT(*),MAX(poster) FROM video_items "
                               "WHERE kind='audio' AND " + column + "=''"
                               + RootFilter("root", roots) + ";");
    if(untagged != nullptr && untagged->Next() && untagged->GetInt64(1) > 0) {
        AudioGroup group;
        group.key = kUntaggedAudioKey;
        group.trackCount = untagged->GetInt64(1);
        group.poster = untagged->GetString(2);
        out.push_back(std::move(group));
    }
    return out;
}

int64_t CVideoStore::FirstCoverId(const std::string& album, const std::string& artist,
                                  const std::vector<std::string>* roots) {
    // 注意：不能用「分组内第一条」当封面——它多半没有内嵌封面（poster 为空），
    // 前端会拿到一个 404 的封面 URL。必须专门挑有海报的条目。
    std::string where = "kind='audio' AND poster<>''";
    if(!album.empty())
        where += album == kUntaggedAudioKey
            ? std::string(" AND album=''")
            : " AND album='" + Escape(album) + "'";
    if(!artist.empty())
        where += artist == kUntaggedAudioKey
            ? std::string(" AND artist=''")
            : " AND artist='" + Escape(artist) + "'";
    where += RootFilter("root", roots);
    auto r = m_db.Query("SELECT id FROM video_items WHERE " + where
                        + " ORDER BY id LIMIT 1;");
    if(r != nullptr && r->Next())
        return r->GetInt64(1);
    return 0;
}

std::vector<CVideoStore::Item> CVideoStore::ListRecent(
    int days, int limit, const std::vector<std::string>* roots, const std::string& kind) {
    std::vector<Item> out;
    if(limit <= 0 || limit > 200)
        limit = 24;
    const int64_t from = static_cast<int64_t>(std::time(nullptr))
                         - static_cast<int64_t>(days > 0 ? days : 30) * 86400;
    auto r = m_db.Query(std::string("SELECT ") + kColumns
                        + " FROM video_items WHERE added_at>=" + std::to_string(from)
                        + KindFilter("kind", kind)
                        + RootFilter("root", roots)
                        + " ORDER BY added_at DESC,id DESC LIMIT " + std::to_string(limit)
                        + ";");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        Item item;
        FillItem(*r, item);
        out.push_back(std::move(item));
    }
    return out;
}

std::vector<CVideoStore::Item> CVideoStore::ListContinue(
    const std::string& user, int limit, const std::vector<std::string>* roots,
    const std::string& kind) {
    std::vector<Item> out;
    if(user.empty())
        return out;
    if(limit <= 0 || limit > 100)
        limit = 20;
    // 注意：video_items 与 video_progress 都有 duration_ms，JOIN 后裸列名会歧义，
    // 因此显式列出带别名的列（不能用 v.*：表里还有 path_hash，会错位）。
    auto r = m_db.Query(
        std::string("SELECT ") + kColumnsV
        + " FROM video_items v JOIN video_progress p ON p.item_id=v.id WHERE p.user='"
        + Escape(user) + "'"
        + KindFilter("v.kind", kind)
        + " AND p.watched=0 AND p.position_ms>5000 AND "
          "(p.duration_ms=0 OR p.position_ms < p.duration_ms*95/100)"
          + RootFilter("v.root", roots)
          + " ORDER BY p.updated_at DESC LIMIT " + std::to_string(limit) + ";");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        Item item;
        FillItem(*r, item);
        out.push_back(std::move(item));
    }
    return out;
}

std::vector<CVideoStore::Item> CVideoStore::ListPlayed(
    const std::string& user, int limit, const std::vector<std::string>* roots,
    const std::string& kind) {
    std::vector<Item> out;
    if(user.empty())
        return out;
    if(limit <= 0 || limit > 200)
        limit = 40;
    auto r = m_db.Query(
        std::string("SELECT ") + kColumnsV
        + " FROM video_items v JOIN video_progress p ON p.item_id=v.id WHERE p.user='"
        + Escape(user) + "'"
        + KindFilter("v.kind", kind)
        + RootFilter("v.root", roots)
        + " ORDER BY p.updated_at DESC LIMIT " + std::to_string(limit) + ";");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        Item item;
        FillItem(*r, item);
        out.push_back(std::move(item));
    }
    return out;
}

bool CVideoStore::NextEpisode(int64_t id, int64_t& nextId,
                              const std::vector<std::string>* roots) {
    nextId = 0;
    Item current;
    if(!Get(id, current) || current.kind != "episode" || current.seriesKey.empty())
        return false;
    // 同剧：先找同季的下一集，再找下一季最小的一集（按 季,集,路径 排序）
    auto r = m_db.Query(
        std::string("SELECT ") + kColumns
        + " FROM video_items WHERE series_key='" + Escape(current.seriesKey)
        + "' AND kind='episode'" + RootFilter("root", roots)
        + " AND (season > " + std::to_string(current.season)
        + " OR (season = " + std::to_string(current.season) + " AND episode > "
        + std::to_string(current.episode) + ")) ORDER BY season,episode,path LIMIT 1;");
    if(r == nullptr || !r->Next())
        return false;
    Item next;
    FillItem(*r, next);
    nextId = next.id;
    return true;
}

int CVideoStore::DedupeEpisodes() {
    auto groups = m_db.Query(
        "SELECT series_key,season,episode,MIN(id),COUNT(*) FROM video_items"
        " WHERE kind='episode' AND series_key<>''"
        " GROUP BY series_key,season,episode HAVING COUNT(*)>1;");
    if(groups == nullptr)
        return 0;
    struct Group { std::string key; int season; int episode; int64_t keep; };
    std::vector<Group> list;
    while(groups->Next()) {
        Group g;
        g.key = groups->GetString(1);
        g.season = groups->GetInt(2);
        g.episode = groups->GetInt(3);
        g.keep = groups->GetInt64(4);
        list.push_back(std::move(g));
    }
    int removed = 0;
    for(const auto& g : list) {
        auto rows = m_db.Query(
            "SELECT id FROM video_items WHERE kind='episode' AND series_key='"
            + Escape(g.key) + "' AND season=" + std::to_string(g.season)
            + " AND episode=" + std::to_string(g.episode)
            + " AND id<>" + std::to_string(g.keep) + ";");
        if(rows == nullptr)
            continue;
        std::vector<int64_t> drop;
        while(rows->Next())
            drop.push_back(rows->GetInt64(1));
        for(int64_t id : drop) {
            const std::string idText = std::to_string(id);
            m_db.Execute("DELETE FROM video_progress WHERE item_id=" + idText + ";");
            m_db.Execute("DELETE FROM video_watchlist WHERE item_id=" + idText + ";");
            if(m_db.Execute("DELETE FROM video_items WHERE id=" + idText + ";"))
                removed++;
        }
    }
    if(removed > 0)
        LINAS_INFO("影视库：清理 %d 条重复剧集（同剧同季同集保留最早一条）", removed);
    return removed;
}

void CVideoStore::Facets(const std::string& kind,
                         const std::vector<std::string>* roots,
                         std::vector<std::string>& genres,
                         std::vector<int>& years) {
    genres.clear();
    years.clear();
    std::string where = "1=1";
    if(!kind.empty())
        where += " AND kind='" + Escape(kind) + "'";
    where += RootFilter("root", roots);
    auto r = m_db.Query("SELECT genres,year FROM video_items WHERE " + where + ";");
    if(r == nullptr)
        return;
    std::vector<std::string> genreList;
    std::vector<int> yearList;
    while(r->Next()) {
        const std::string text = r->GetString(1);
        const int year = r->GetInt(2);
        if(year > 0
           && std::find(yearList.begin(), yearList.end(), year) == yearList.end())
            yearList.push_back(year);
        // genres 形如 "动作 / 科幻 / 冒险"
        std::string cur;
        for(size_t i = 0; i <= text.size(); ++i) {
            if(i == text.size() || text[i] == '/') {
                const size_t b = cur.find_first_not_of(" \t");
                const size_t e = cur.find_last_not_of(" \t");
                if(b != std::string::npos) {
                    const std::string g = cur.substr(b, e - b + 1);
                    if(std::find(genreList.begin(), genreList.end(), g) == genreList.end())
                        genreList.push_back(g);
                }
                cur.clear();
            } else {
                cur.push_back(text[i]);
            }
        }
    }
    std::sort(yearList.begin(), yearList.end(), std::greater<int>());
    std::sort(genreList.begin(), genreList.end());
    genres = std::move(genreList);
    years = std::move(yearList);
}

bool CVideoStore::SetWatchlist(const std::string& user, int64_t itemId, bool add) {
    if(user.empty() || itemId <= 0)
        return false;
    m_db.Execute("DELETE FROM video_watchlist WHERE user='" + Escape(user)
                 + "' AND item_id=" + std::to_string(itemId) + ";");
    if(!add)
        return true;
    return m_db.Execute("INSERT INTO video_watchlist(user,item_id,added_at) VALUES('"
                        + Escape(user) + "'," + std::to_string(itemId) + ","
                        + std::to_string(static_cast<int64_t>(std::time(nullptr))) + ");");
}

bool CVideoStore::IsWatchlisted(const std::string& user, int64_t itemId) {
    auto r = m_db.Query("SELECT 1 FROM video_watchlist WHERE user='" + Escape(user)
                        + "' AND item_id=" + std::to_string(itemId) + ";");
    return r != nullptr && r->Next();
}

std::vector<CVideoStore::Item> CVideoStore::ListWatchlist(
    const std::string& user, int limit, const std::vector<std::string>* roots) {
    std::vector<Item> out;
    if(limit <= 0 || limit > 500)
        limit = 200;
    std::string where = "w.user='" + Escape(user) + "'" + RootFilter("v.root", roots);
    auto r = m_db.Query(std::string("SELECT ") + kColumnsV
                        + " FROM video_items v JOIN video_watchlist w ON w.item_id=v.id"
                        + " WHERE " + where + " ORDER BY w.added_at DESC LIMIT "
                        + std::to_string(limit) + ";");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        Item item;
        FillItem(*r, item);
        out.push_back(std::move(item));
    }
    return out;
}

std::vector<int64_t> CVideoStore::EpisodeIds(const std::string& seriesKey) {
    std::vector<int64_t> out;
    if(seriesKey.empty())
        return out;
    auto r = m_db.Query("SELECT id FROM video_items WHERE kind='episode' AND series_key='"
                        + Escape(seriesKey) + "' ORDER BY season,episode,id;");
    if(r == nullptr)
        return out;
    while(r->Next())
        out.push_back(r->GetInt64(1));
    return out;
}

bool CVideoStore::SetSeriesWatchlist(const std::string& user,
                                     const std::string& seriesKey, bool add) {
    if(user.empty() || seriesKey.empty())
        return false;
    m_db.Execute("DELETE FROM video_series_watchlist WHERE user='" + Escape(user)
                 + "' AND series_key='" + Escape(seriesKey) + "';");
    if(!add)
        return true;
    return m_db.Execute("INSERT INTO video_series_watchlist(user,series_key,added_at)"
                        " VALUES('" + Escape(user) + "','" + Escape(seriesKey) + "',"
                        + std::to_string(static_cast<int64_t>(std::time(nullptr))) + ");");
}

bool CVideoStore::IsSeriesWatchlisted(const std::string& user,
                                      const std::string& seriesKey) {
    auto r = m_db.Query("SELECT 1 FROM video_series_watchlist WHERE user='"
                        + Escape(user) + "' AND series_key='" + Escape(seriesKey) + "';");
    return r != nullptr && r->Next();
}

std::vector<CVideoStore::SeriesRow> CVideoStore::ListSeriesWatchlist(
    const std::string& user, int limit, const std::vector<std::string>* roots) {
    std::vector<SeriesRow> out;
    if(limit <= 0 || limit > 500)
        limit = 200;
    std::string where = "kind='episode' AND series_key<>'' AND series_key IN"
                        " (SELECT series_key FROM video_series_watchlist WHERE user='"
                        + Escape(user) + "')";
    where += RootFilter("root", roots);
    auto r = m_db.Query(
        "SELECT series_key,MIN(series_name),COUNT(*),COUNT(DISTINCT season),"
        "       MAX(added_at),MAX(rating) FROM video_items WHERE " + where
        + " GROUP BY series_key ORDER BY MAX(added_at) DESC LIMIT "
        + std::to_string(limit) + ";");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        SeriesRow row;
        row.seriesKey = r->GetString(1);
        row.seriesName = r->GetString(2);
        row.episodeCount = r->GetInt64(3);
        row.seasonCount = r->GetInt(4);
        row.latestAdded = r->GetInt64(5);
        row.rating = std::strtod(r->GetString(6).c_str(), nullptr);
        auto p = m_db.Query("SELECT poster FROM video_items WHERE series_key='"
                            + Escape(row.seriesKey) + "' AND poster<>'' AND kind='episode'"
                            + RootFilter("root", roots)
                            + " ORDER BY season,episode LIMIT 1;");
        if(p != nullptr && p->Next())
            row.poster = p->GetString(1);
        out.push_back(std::move(row));
    }
    return out;
}

bool CVideoStore::SetProgress(int64_t itemId, const std::string& user, int64_t positionMs,
                              int64_t durationMs, bool watched) {
    if(itemId <= 0 || user.empty())
        return false;
    return m_db.Execute(
        SqlDialect(m_db.Backend()).ReplacePrefix(
            "video_progress", "item_id,user,position_ms,duration_ms,watched,updated_at")
        + " VALUES(" + std::to_string(itemId) + ",'" + Escape(user) + "',"
        + std::to_string(positionMs) + "," + std::to_string(durationMs) + ","
        + (watched ? "1" : "0") + ","
        + std::to_string(static_cast<int64_t>(std::time(nullptr))) + ");");
}

bool CVideoStore::GetProgress(int64_t itemId, const std::string& user, Progress& out) {
    if(itemId <= 0 || user.empty())
        return false;
    auto r = m_db.Query("SELECT position_ms,duration_ms,watched,updated_at FROM "
                        "video_progress WHERE item_id=" + std::to_string(itemId)
                        + " AND user='" + Escape(user) + "';");
    if(r == nullptr || !r->Next())
        return false;
    out.positionMs = r->GetInt64(1);
    out.durationMs = r->GetInt64(2);
    out.watched = r->GetInt(3) != 0;
    out.updatedAt = r->GetInt64(4);
    return true;
}

std::map<int64_t, CVideoStore::Progress> CVideoStore::ProgressFor(
    const std::string& user, const std::vector<int64_t>& ids) {
    std::map<int64_t, Progress> out;
    if(user.empty() || ids.empty())
        return out;
    std::string in;
    for(int64_t id : ids) {
        if(!in.empty())
            in += ",";
        in += std::to_string(id);
    }
    auto r = m_db.Query("SELECT item_id,position_ms,duration_ms,watched,updated_at FROM "
                        "video_progress WHERE user='" + Escape(user) + "' AND item_id IN ("
                        + in + ");");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        Progress progress;
        progress.positionMs = r->GetInt64(2);
        progress.durationMs = r->GetInt64(3);
        progress.watched = r->GetInt(4) != 0;
        progress.updatedAt = r->GetInt64(5);
        out[r->GetInt64(1)] = progress;
    }
    return out;
}

long long CVideoStore::CountByRoot(const std::string& root, const std::string& kind) {
    std::string where = "root='" + Escape(root) + "'";
    if(!kind.empty())
        where += " AND kind='" + Escape(kind) + "'";
    auto r = m_db.Query("SELECT COUNT(*) FROM video_items WHERE " + where + ";");
    return (r != nullptr && r->Next()) ? r->GetInt64(1) : 0;
}

long long CVideoStore::Count(const std::string& kind) {
    std::string where = "1=1";
    if(!kind.empty())
        where += " AND kind='" + Escape(kind) + "'";
    auto r = m_db.Query("SELECT COUNT(*) FROM video_items WHERE " + where + ";");
    if(r != nullptr && r->Next())
        return r->GetInt64(1);
    return 0;
}

} // namespace linas

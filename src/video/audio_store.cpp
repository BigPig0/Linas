#include "audio_store.h"

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <set>

#include "log.h"
#include "schema.h"
#include "sha1.h"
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

std::string PathHash(const std::string& path) {
    return crypto::SHA1::ComputeHex(reinterpret_cast<const uint8_t*>(path.data()),
                                    path.size());
}

std::string LikeValue(const std::string& text) {
    std::string out;
    for(char c : text) {
        if(c == '%' || c == '_' || c == '!')
            out.push_back('!');
        out.push_back(c);
    }
    return out;
}

/** 根目录过滤：nullptr = 不限制；空数组 = 全部拒绝。 */
std::string RootFilter(const std::vector<std::string>* roots) {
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
    return " AND root IN (" + in + ")";
}

const char* const kColumns =
    "id,path,root,title,artist,album,track_no,poster,lyrics,lyrics_source,"
    "duration_ms,size,mtime,added_at,updated_at";

/** 同上，但带表别名 a.（JOIN 用） */
const char* const kColumnsA =
    "a.id,a.path,a.root,a.title,a.artist,a.album,a.track_no,a.poster,"
    "a.lyrics,a.lyrics_source,a.duration_ms,a.size,a.mtime,a.added_at,a.updated_at";

void FillItem(CQueryResult& row, CAudioStore::Item& out) {
    out.id = row.GetInt64(1);
    out.path = row.GetString(2);
    out.root = row.GetString(3);
    out.title = row.GetString(4);
    out.artist = row.GetString(5);
    out.album = row.GetString(6);
    out.trackNo = row.GetInt(7);
    out.poster = row.GetString(8);
    out.lyrics = row.GetString(9);
    out.lyricsSource = row.GetString(10);
    out.durationMs = row.GetInt64(11);
    out.size = row.GetInt64(12);
    out.mtime = row.GetInt64(13);
    out.addedAt = row.GetInt64(14);
    out.updatedAt = row.GetInt64(15);
}

/** 旧版本把音乐放在 video_items(kind='audio') 里：首次打开时一次性搬到音频表。 */
bool MigrateLegacyAudio(CDatabase& db) {
    auto legacy = db.Query("SELECT COUNT(*) FROM video_items WHERE kind='audio';");
    if(legacy == nullptr || !legacy->Next())
        return true;                        // 没有旧表 / 没有音乐：无需迁移
    if(legacy->GetInt64(1) <= 0) {
        // 旧表存在但没有音乐：顺手清掉可能残留的进度/片单（幂等）
        db.Execute("DELETE FROM video_progress WHERE item_id NOT IN "
                   "(SELECT id FROM video_items);");
        return true;
    }
    LINAS_INFO("音乐库：从 video_items 迁移 %lld 首旧曲目到 audio_items",
               legacy->GetInt64(1));
    // 保留原 id：进度与封面文件名（a-<id>）都不需要重写
    if(!db.Execute(
           "INSERT INTO audio_items"
           "(id,path,path_hash,root,title,artist,album,track_no,poster,"
           " duration_ms,size,mtime,added_at,updated_at) "
           "SELECT v.id,v.path,v.path_hash,v.root,v.title,v.artist,v.album,v.track_no,"
           "v.poster,v.duration_ms,v.size,v.mtime,v.added_at,v.updated_at "
           "FROM video_items v WHERE v.kind='audio' AND NOT EXISTS "
           "(SELECT 1 FROM audio_items a WHERE a.id=v.id);"))
        return false;
    if(!db.Execute(
           "INSERT INTO audio_progress(item_id,user,position_ms,duration_ms,watched,updated_at) "
           "SELECT p.item_id,p.user,p.position_ms,p.duration_ms,p.watched,p.updated_at "
           "FROM video_progress p JOIN video_items v ON v.id=p.item_id "
           "WHERE v.kind='audio' AND NOT EXISTS "
           "(SELECT 1 FROM audio_progress a WHERE a.item_id=p.item_id AND a.user=p.user);"))
        return false;
    db.Execute("DELETE FROM video_watchlist WHERE item_id IN "
               "(SELECT id FROM video_items WHERE kind='audio');");
    db.Execute("DELETE FROM video_progress WHERE item_id IN "
               "(SELECT id FROM video_items WHERE kind='audio');");
    if(!db.Execute("DELETE FROM video_items WHERE kind='audio';"))
        return false;
    return true;
}

} // namespace

bool CAudioStore::Open(const DbConfig& config) {
    if(!m_db.Open(config))
        return false;
    const SqlDialect sql = SqlDialect(m_db.Backend());
    if(!m_db.Execute(
           "CREATE TABLE IF NOT EXISTS audio_items ("
           "  id          " + std::string(sql.AutoIncrementPk()) + ","
           "  path        VARCHAR(1024) NOT NULL,"
           "  path_hash   CHAR(40) NOT NULL UNIQUE,"
           "  root        VARCHAR(512),"
           "  title       VARCHAR(256),"
           "  artist      VARCHAR(256),"
           "  album       VARCHAR(256),"
           "  track_no    INTEGER,"
           "  poster      VARCHAR(1024),"
           "  duration_ms BIGINT,"
           "  size        BIGINT,"
           "  mtime       BIGINT,"
           "  added_at    BIGINT,"
           "  updated_at  BIGINT"
           ");"))
        return false;
    EnsureIndex(m_db, "idx_audio_root", "audio_items", "root");
    EnsureIndex(m_db, "idx_audio_album", "audio_items", "album");
    EnsureIndex(m_db, "idx_audio_artist", "audio_items", "artist");
    EnsureIndex(m_db, "idx_audio_mtime", "audio_items", "mtime");
    if(!m_db.Execute(
           "CREATE TABLE IF NOT EXISTS audio_progress ("
           "  item_id     BIGINT NOT NULL,"
           "  user        VARCHAR(64) NOT NULL,"
           "  position_ms BIGINT,"
           "  duration_ms BIGINT,"
           "  watched     INTEGER,"
           "  updated_at  BIGINT,"
           "  PRIMARY KEY(item_id, user)"
           ");"))
        return false;

    // schema 0 → 1：音频表首次启用。老库里的 kind='audio' 行一次性迁出影视表。
    if(CSchema::Current(m_db, "audio") < 1) {
        if(!MigrateLegacyAudio(m_db)) {
            LINAS_ERROR("音乐库：旧数据迁移失败");
            return false;
        }
        CSchema::Set(m_db, "audio", 1);
    }
    // schema 1 → 2：歌词列（LRC 文本 + 来源）
    if(CSchema::Current(m_db, "audio") < 2) {
        m_db.Execute("ALTER TABLE audio_items ADD COLUMN lyrics TEXT;");
        m_db.Execute("ALTER TABLE audio_items ADD COLUMN lyrics_source VARCHAR(64);");
        CSchema::Set(m_db, "audio", 2);
    }
    return true;
}

void CAudioStore::Close() {
    m_db.Close();
}

bool CAudioStore::Upsert(const Item& item, int64_t& idOut) {
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    const std::string hash = PathHash(item.path);
    auto existing = m_db.Query("SELECT id,added_at FROM audio_items WHERE path_hash='"
                               + hash + "';");
    int64_t id = 0;
    int64_t addedAt = now;
    if(existing != nullptr && existing->Next()) {
        id = existing->GetInt64(1);
        addedAt = existing->GetInt64(2);
    }
    const std::string newArtist = item.artist.empty()
        ? "artist" : "'" + Escape(item.artist) + "'";
    const std::string newAlbum = item.album.empty()
        ? "album" : "'" + Escape(item.album) + "'";
    const std::string newTrack = item.trackNo > 0
        ? std::to_string(item.trackNo) : "track_no";
    // 扫描不产出封面：新值为空时保留已抽取的封面，避免重扫后封面消失
    const std::string newPoster = item.poster.empty()
        ? "poster" : "'" + Escape(item.poster) + "'";
    if(id > 0) {
        if(!m_db.Execute("UPDATE audio_items SET path='" + Escape(item.path)
                         + "',root='" + Escape(item.root) + "',title='"
                         + Escape(item.title) + "',artist=" + newArtist
                         + ",album=" + newAlbum + ",track_no=" + newTrack
                         + ",poster=" + newPoster + ",duration_ms="
                         + (item.durationMs > 0 ? std::to_string(item.durationMs)
                                                : "duration_ms")
                         + ",size=" + std::to_string(item.size) + ",mtime="
                         + std::to_string(item.mtime) + ",updated_at="
                         + std::to_string(now) + " WHERE id=" + std::to_string(id) + ";"))
            return false;
    } else {
        const std::string columns =
            "path,path_hash,root,title,artist,album,track_no,poster,duration_ms,size,"
            "mtime,added_at,updated_at";
        const std::string values =
            "'" + Escape(item.path) + "','" + hash + "','" + Escape(item.root) + "','"
            + Escape(item.title) + "','" + Escape(item.artist) + "','"
            + Escape(item.album) + "'," + std::to_string(item.trackNo) + ",'"
            + Escape(item.poster) + "'," + std::to_string(item.durationMs) + ","
            + std::to_string(item.size) + "," + std::to_string(item.mtime) + ","
            + std::to_string(addedAt) + "," + std::to_string(now);
        if(!m_db.Execute(SqlDialect(m_db.Backend()).ReplacePrefix("audio_items", columns)
                         + " VALUES(" + values + ");"))
            return false;
        auto created = m_db.Query("SELECT id FROM audio_items WHERE path_hash='" + hash
                                  + "';");
        if(created == nullptr || !created->Next())
            return false;
        id = created->GetInt64(1);
    }
    idOut = id;
    return true;
}

bool CAudioStore::SetLyrics(int64_t id, const std::string& lyrics,
                            const std::string& source) {
    return m_db.Execute("UPDATE audio_items SET lyrics='" + Escape(lyrics)
                        + "',lyrics_source='" + Escape(source) + "' WHERE id="
                        + std::to_string(id) + ";");
}

bool CAudioStore::Get(int64_t id, Item& out) {
    auto r = m_db.Query(std::string("SELECT ") + kColumns
                        + " FROM audio_items WHERE id=" + std::to_string(id) + ";");
    if(r == nullptr || !r->Next())
        return false;
    FillItem(*r, out);
    return true;
}

bool CAudioStore::GetByPath(const std::string& path, Item& out) {
    auto r = m_db.Query(std::string("SELECT ") + kColumns
                        + " FROM audio_items WHERE path_hash='" + PathHash(path) + "';");
    if(r == nullptr || !r->Next())
        return false;
    FillItem(*r, out);
    return true;
}

int CAudioStore::RemoveMissing(const std::vector<std::string>& seen,
                               const std::vector<std::string>& protectedRoots) {
    std::vector<std::pair<std::string, std::string>> known;   // (path, root)
    auto rows = m_db.Query("SELECT path,root FROM audio_items;");
    if(rows != nullptr) {
        while(rows->Next())
            known.emplace_back(rows->GetString(1), rows->GetString(2));
    }
    int removed = 0;
    const std::set<std::string> seenSet(seen.begin(), seen.end());
    for(const auto& entry : known) {
        const std::string& path = entry.first;
        if(seenSet.find(path) != seenSet.end())
            continue;
        if(!protectedRoots.empty()
           && std::find(protectedRoots.begin(), protectedRoots.end(), entry.second)
                  != protectedRoots.end())
            continue;
        if(m_db.Execute("DELETE FROM audio_items WHERE path_hash='" + PathHash(path) + "';"))
            removed++;
        m_db.Execute("DELETE FROM audio_progress WHERE item_id NOT IN "
                     "(SELECT id FROM audio_items);");
    }
    return removed;
}

std::vector<CAudioStore::Item> CAudioStore::List(const std::string& q,
                                                 const std::string& sort, int limit,
                                                 int offset, long long& total,
                                                 const std::string& album,
                                                 const std::string& artist,
                                                 const std::vector<std::string>* roots) {
    total = 0;
    std::vector<Item> out;
    if(limit <= 0)
        limit = 60;
    if(limit > 500)
        limit = 500;
    if(offset < 0)
        offset = 0;
    std::string where = "1=1";
    if(!q.empty()) {
        const std::string like = Escape(LikeValue(q));
        where += " AND (title LIKE '%" + like + "%' ESCAPE '!'"
                 " OR artist LIKE '%" + like + "%' ESCAPE '!'"
                 " OR album LIKE '%" + like + "%' ESCAPE '!')";
    }
    if(!album.empty())
        where += album == kUntaggedKey
            ? std::string(" AND album=''")
            : " AND album='" + Escape(album) + "'";
    if(!artist.empty())
        where += artist == kUntaggedKey
            ? std::string(" AND artist=''")
            : " AND artist='" + Escape(artist) + "'";
    where += RootFilter(roots);
    auto count = m_db.Query("SELECT COUNT(*) FROM audio_items WHERE " + where + ";");
    if(count != nullptr && count->Next())
        total = count->GetInt64(1);

    const SqlDialect dialect = SqlDialect(m_db.Backend());
    const std::string byTitle = dialect.CaseInsensitiveOrder(
        "COALESCE(NULLIF(title,''),path)") + " ASC";
    // 专辑内按曲目号（缺失的排最后）——同一批扫描的文件 mtime 常相同，
    // 只按 mtime 排序顺序不稳定，前端列表/测试都会随机。
    const std::string byTrack =
        "CASE WHEN track_no>0 THEN track_no ELSE 999999 END ASC," + byTitle;
    const std::string byAlbum =
        dialect.CaseInsensitiveOrder("COALESCE(NULLIF(album,''),path)") + " ASC,"
        + byTrack;
    std::string order = "mtime DESC";
    if(sort == "title" || sort == "name_asc" || sort == "name")
        order = byTitle;
    else if(sort == "added_desc")
        order = "added_at DESC,id DESC";
    else if(sort == "mtime_desc")
        order = "mtime DESC";
    else if(sort == "track" || (sort.empty() && !album.empty()))
        order = byTrack;
    else if(sort.empty() && !artist.empty())
        order = byAlbum;
    auto r = m_db.Query(std::string("SELECT ") + kColumns + " FROM audio_items WHERE "
                        + where + " ORDER BY " + order + " LIMIT " + std::to_string(limit)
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

std::vector<CAudioStore::Group> CAudioStore::Groups(
    const std::string& by, int limit, const std::vector<std::string>* roots) {
    std::vector<Group> out;
    if(limit <= 0 || limit > 500)
        limit = 200;
    const std::string column = (by == "artist") ? "artist" : "album";
    auto r = m_db.Query("SELECT " + column + ",MIN(artist),COUNT(*),MAX(poster) "
                        "FROM audio_items WHERE " + column + "<>''" + RootFilter(roots)
                        + " GROUP BY " + column + " ORDER BY "
                        + SqlDialect(m_db.Backend()).CaseInsensitiveOrder(column) + " "
                        "LIMIT " + std::to_string(limit) + ";");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        Group group;
        group.key = r->GetString(1);
        group.artist = r->GetString(2);
        group.trackCount = r->GetInt64(3);
        group.poster = r->GetString(4);
        out.push_back(std::move(group));
    }
    // 未打标签的曲目单独归入「未分类」：平铺目录 / 无标签文件很常见
    auto untagged = m_db.Query("SELECT COUNT(*),MAX(poster) FROM audio_items WHERE "
                               + column + "=''" + RootFilter(roots) + ";");
    if(untagged != nullptr && untagged->Next() && untagged->GetInt64(1) > 0) {
        Group group;
        group.key = kUntaggedKey;
        group.trackCount = untagged->GetInt64(1);
        group.poster = untagged->GetString(2);
        out.push_back(std::move(group));
    }
    return out;
}

int64_t CAudioStore::FirstCoverId(const std::string& album, const std::string& artist,
                                  const std::vector<std::string>* roots) {
    // 不能用「分组内第一条」当封面——它多半没有内嵌封面，前端会拿到 404。
    std::string where = "poster<>''";
    if(!album.empty())
        where += album == kUntaggedKey
            ? std::string(" AND album=''")
            : " AND album='" + Escape(album) + "'";
    if(!artist.empty())
        where += artist == kUntaggedKey
            ? std::string(" AND artist=''")
            : " AND artist='" + Escape(artist) + "'";
    where += RootFilter(roots);
    auto r = m_db.Query("SELECT id FROM audio_items WHERE " + where
                        + " ORDER BY id LIMIT 1;");
    if(r != nullptr && r->Next())
        return r->GetInt64(1);
    return 0;
}

std::vector<CAudioStore::Item> CAudioStore::ListRecent(
    int days, int limit, const std::vector<std::string>* roots) {
    std::vector<Item> out;
    if(limit <= 0 || limit > 200)
        limit = 24;
    const int64_t from = static_cast<int64_t>(std::time(nullptr))
                         - static_cast<int64_t>(days > 0 ? days : 30) * 86400;
    auto r = m_db.Query(std::string("SELECT ") + kColumns
                        + " FROM audio_items WHERE added_at>=" + std::to_string(from)
                        + RootFilter(roots)
                        + " ORDER BY added_at DESC,id DESC LIMIT "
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

std::vector<CAudioStore::Item> CAudioStore::ListContinue(
    const std::string& user, int limit, const std::vector<std::string>* roots) {
    std::vector<Item> out;
    if(user.empty())
        return out;
    if(limit <= 0 || limit > 100)
        limit = 20;
    auto r = m_db.Query(
        std::string("SELECT ") + kColumnsA
        + " FROM audio_items a JOIN audio_progress p ON p.item_id=a.id WHERE p.user='"
        + Escape(user) + "' AND p.watched=0 AND p.position_ms>5000 AND "
          "(p.duration_ms=0 OR p.position_ms < p.duration_ms*95/100)"
        + RootFilter(roots)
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

std::vector<CAudioStore::Item> CAudioStore::ListPlayed(
    const std::string& user, int limit, const std::vector<std::string>* roots) {
    std::vector<Item> out;
    if(user.empty())
        return out;
    if(limit <= 0 || limit > 200)
        limit = 40;
    auto r = m_db.Query(
        std::string("SELECT ") + kColumnsA
        + " FROM audio_items a JOIN audio_progress p ON p.item_id=a.id WHERE p.user='"
        + Escape(user) + "'" + RootFilter(roots)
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

long long CAudioStore::Count() const {
    auto r = const_cast<CDatabase&>(m_db).Query("SELECT COUNT(*) FROM audio_items;");
    if(r != nullptr && r->Next())
        return r->GetInt64(1);
    return 0;
}

long long CAudioStore::CountByRoot(const std::string& root) const {
    auto r = const_cast<CDatabase&>(m_db).Query(
        "SELECT COUNT(*) FROM audio_items WHERE root='" + Escape(root) + "';");
    if(r != nullptr && r->Next())
        return r->GetInt64(1);
    return 0;
}

bool CAudioStore::SetProgress(int64_t itemId, const std::string& user, int64_t positionMs,
                              int64_t durationMs, bool watched) {
    if(itemId <= 0 || user.empty())
        return false;
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    const SqlDialect sql = SqlDialect(m_db.Backend());
    const std::string columns =
        "item_id,user,position_ms,duration_ms,watched,updated_at";
    const std::string values =
        std::to_string(itemId) + ",'" + Escape(user) + "'," + std::to_string(positionMs)
        + "," + std::to_string(durationMs) + "," + (watched ? "1" : "0") + ","
        + std::to_string(now);
    if(!m_db.Execute(sql.ReplacePrefix("audio_progress", columns) + " VALUES(" + values
                     + ");"))
        return false;
    return true;
}

bool CAudioStore::GetProgress(int64_t itemId, const std::string& user, Progress& out) const {
    auto r = const_cast<CDatabase&>(m_db).Query(
        "SELECT position_ms,duration_ms,watched,updated_at FROM audio_progress "
        "WHERE item_id=" + std::to_string(itemId) + " AND user='" + Escape(user) + "';");
    if(r == nullptr || !r->Next())
        return false;
    out.positionMs = r->GetInt64(1);
    out.durationMs = r->GetInt64(2);
    out.watched = r->GetInt(3) != 0;
    out.updatedAt = r->GetInt64(4);
    return true;
}

std::map<int64_t, CAudioStore::Progress> CAudioStore::ProgressFor(
    const std::string& user, const std::vector<int64_t>& ids) const {
    std::map<int64_t, Progress> out;
    if(user.empty() || ids.empty())
        return out;
    std::string in;
    for(int64_t id : ids) {
        if(!in.empty())
            in += ",";
        in += std::to_string(id);
    }
    auto r = const_cast<CDatabase&>(m_db).Query(
        "SELECT item_id,position_ms,duration_ms,watched,updated_at FROM audio_progress "
        "WHERE user='" + Escape(user) + "' AND item_id IN (" + in + ");");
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

} // namespace linas

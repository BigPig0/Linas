/**
 * 媒体相关单元测试：文件签名识别（纯函数，内存缓冲区）、离线地理索引。
 */
#include "test_framework.h"

#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "exif_parser.h"
#include "file_signature.h"
#include "media_library.h"
#include "metadata.h"
#include "remux.h"
#include "thumbnail.h"
#include "schema.h"
#include "storage_manager.h"
#include "geo_index.h"
#include "media_types.h"

namespace fs = std::filesystem;
using namespace linas;

namespace {

/** 用一段内存内容识别格式与类别 */
std::string DetectBuffer(const std::string& data, MediaKind& kind) {
    return CFileSignature::Detect(data.data(), static_cast<int>(data.size()), kind);
}

std::string FtypBox(const std::string& brand) {
    // 注意：C++ 的 \x 转义会吞掉后续十六进制字符（\x18f 会被当成一个转义），
    // 因此 size 字段单独构造，避免 \x18 与 "ftyp" 的 f 连读。
    std::string data("\x00\x00\x00\x18", 4);
    data += "ftyp";
    data += brand;
    data += std::string(4, '\0');
    return data;
}

std::string MakeTextFile(const std::string& name, const std::string& content) {
    const std::string path = "/tmp/linas_test_geo_" + name;
    std::ofstream out(path);
    out << content;
    return path;
}

} // namespace

/*==================== 文件签名识别 ====================*/

TEST_CASE(Media_Signature_Jpeg) {
    const std::string data = std::string("\xFF\xD8\xFF\xE0", 4) + std::string("\x00\x10JFIF\x00\x01", 8);
    MediaKind kind = MediaKind::Unknown;
    CHECK_EQ(DetectBuffer(data, kind), std::string("jpg"));
    CHECK_EQ(static_cast<int>(kind), static_cast<int>(MediaKind::Image));
}

TEST_CASE(Media_Signature_Png) {
    const std::string data = std::string("\x89PNG\r\n\x1A\n", 8) + std::string(8, '\0');
    MediaKind kind = MediaKind::Unknown;
    CHECK_EQ(DetectBuffer(data, kind), std::string("png"));
    CHECK_EQ(static_cast<int>(kind), static_cast<int>(MediaKind::Image));
}

TEST_CASE(Media_Signature_BmpGifWebp) {
    MediaKind kind = MediaKind::Unknown;
    CHECK_EQ(DetectBuffer(std::string("BM", 2) + std::string(32, '\0'), kind), std::string("bmp"));
    CHECK_EQ(DetectBuffer(std::string("GIF89a", 6) + std::string(16, '\0'), kind), std::string("gif"));
    // RIFF....WEBP
    std::string webp("RIFF", 4);
    webp += std::string("\x24\x00\x00\x00", 4);
    webp += "WEBP";
    webp += std::string(16, '\0');
    kind = MediaKind::Unknown;
    CHECK_EQ(DetectBuffer(webp, kind), std::string("webp"));
}

TEST_CASE(Media_Signature_HeicAvif) {
    MediaKind heicKind = MediaKind::Unknown, avifKind = MediaKind::Unknown;
    CHECK_EQ(DetectBuffer(FtypBox("heic"), heicKind), std::string("heic"));
    CHECK_EQ(DetectBuffer(FtypBox("avif"), avifKind), std::string("avif"));
    CHECK_EQ(static_cast<int>(heicKind), static_cast<int>(MediaKind::Image));
    CHECK_EQ(static_cast<int>(avifKind), static_cast<int>(MediaKind::Image));
}

TEST_CASE(Media_Signature_VideoMp4AndAvi) {
    MediaKind kind = MediaKind::Unknown;
    CHECK_EQ(DetectBuffer(FtypBox("isom"), kind), std::string("mp4"));
    CHECK_EQ(static_cast<int>(kind), static_cast<int>(MediaKind::Video));

    std::string avi("RIFF", 4);
    avi += std::string("\x24\x00\x00\x00", 4);
    avi += "AVI ";
    avi += std::string(16, '\0');
    kind = MediaKind::Unknown;
    CHECK_EQ(DetectBuffer(avi, kind), std::string("avi"));
    CHECK_EQ(static_cast<int>(kind), static_cast<int>(MediaKind::Video));
}

TEST_CASE(Media_Signature_MkvEbml) {
    const std::string data = std::string("\x1A\x45\xDF\xA3", 4) + std::string(32, '\0');
    MediaKind kind = MediaKind::Unknown;
    const std::string format = DetectBuffer(data, kind);
    CHECK(!format.empty());                            // EBML 家族（mkv/webm）
    CHECK_EQ(static_cast<int>(kind), static_cast<int>(MediaKind::Video));
}

TEST_CASE(Media_Signature_AudioMp3FlacOggWav) {
    MediaKind kind = MediaKind::Unknown;
    CHECK_EQ(DetectBuffer(std::string("ID3\x03\x00\x00\x00", 7) + std::string(16, '\0'), kind),
             std::string("mp3"));
    CHECK_EQ(static_cast<int>(kind), static_cast<int>(MediaKind::Audio));

    kind = MediaKind::Unknown;
    CHECK_EQ(DetectBuffer(std::string("fLaC", 4) + std::string(32, '\0'), kind), std::string("flac"));

    kind = MediaKind::Unknown;
    CHECK_EQ(DetectBuffer(std::string("OggS", 4) + std::string(32, '\0'), kind), std::string("ogg"));

    std::string wav("RIFF", 4);
    wav += std::string("\x24\x00\x00\x00", 4);
    wav += "WAVE";
    wav += std::string(16, '\0');
    kind = MediaKind::Unknown;
    CHECK_EQ(DetectBuffer(wav, kind), std::string("wav"));
}

TEST_CASE(Media_Signature_UnknownRejected) {
    MediaKind kind = MediaKind::Image;
    CHECK(DetectBuffer("this is not media at all", kind).empty());
    CHECK_EQ(static_cast<int>(kind), static_cast<int>(MediaKind::Unknown));
    // 空缓冲 / 超短缓冲不崩溃
    CHECK(DetectBuffer(std::string(), kind).empty());
    CHECK(DetectBuffer(std::string("M", 1), kind).empty());
}

TEST_CASE(Media_Signature_FakeExtensionIgnored) {
    // 内容不是媒体（文本），即使调用方给的是 .jpg 也不会被识别
    MediaKind kind = MediaKind::Image;
    CHECK(DetectBuffer("plain text pretending to be a jpeg", kind).empty());
    CHECK_EQ(static_cast<int>(kind), static_cast<int>(MediaKind::Unknown));
}

/*==================== 离线地理索引 ====================*/

TEST_CASE(Geo_LoadAndNearest) {
    const std::string csv = MakeTextFile(
        "places.csv",
        "# 纬度,经度,名称\n"
        "39.9042,116.4074,北京\n"
        "31.2304,121.4737,上海\n"
        "22.5431,114.0579,深圳\n");
    CGeoIndex geo;
    std::string error;
    CHECK(geo.Load(csv, error));
    CHECK(geo.Loaded());
    CHECK_EQ(geo.Size(), static_cast<size_t>(3));
    CHECK_EQ(geo.Nearest(39.91, 116.41, 50.0), std::string("北京"));
    CHECK_EQ(geo.Nearest(31.23, 121.48, 50.0), std::string("上海"));
    CHECK(geo.Nearest(35.0, -120.0, 50.0).empty());   // 半径外
    fs::remove(csv);
}

TEST_CASE(Geo_SkipsInvalidLines) {
    const std::string csv = MakeTextFile(
        "bad.csv",
        "# comment\n"
        "not,a,place\n"
        "39.9,116.4,北京\n"
        "999,999,越界\n"
        "31.2,121.5\n");                       // 缺名称
    CGeoIndex geo;
    std::string error;
    CHECK(geo.Load(csv, error));
    CHECK_EQ(geo.Size(), static_cast<size_t>(1));
    CHECK_EQ(geo.Nearest(39.9, 116.4, 10.0), std::string("北京"));
    fs::remove(csv);
}

TEST_CASE(Geo_EmptyFileFails) {
    const std::string csv = MakeTextFile("empty.csv", "# only comments\n");
    CGeoIndex geo;
    std::string error;
    CHECK(!geo.Load(csv, error));
    CHECK(!error.empty());
    CHECK(!geo.Loaded());
    fs::remove(csv);
}

TEST_CASE(Geo_MissingFileFails) {
    CGeoIndex geo;
    std::string error;
    CHECK(!geo.Load("/tmp/linas_test_geo_not_exist.csv", error));
    CHECK_CONTAINS(error, "无法读取");
}

TEST_CASE(Geo_PicksClosestAmongSeveral) {
    const std::string csv = MakeTextFile(
        "near.csv",
        "39.9000,116.4000,A\n"
        "39.9100,116.4100,B\n"
        "39.9200,116.4200,C\n");
    CGeoIndex geo;
    std::string error;
    CHECK(geo.Load(csv, error));
    CHECK_EQ(geo.Nearest(39.9110, 116.4110, 5.0), std::string("B"));
    fs::remove(csv);
}

TEST_CASE(Geo_TabSeparated) {
    const std::string csv = MakeTextFile("tab.csv", "39.9\t116.4\tTabCity\n");
    CGeoIndex geo;
    std::string error;
    CHECK(geo.Load(csv, error));
    CHECK_EQ(geo.Nearest(39.9, 116.4, 1.0), std::string("TabCity"));
    fs::remove(csv);
}


/*==================== 收藏与标签（元数据存储）====================*/

namespace {

bool OpenStore(CMetadataStore& store) {
    std::error_code ec;
    const std::string file = "/tmp/linas_test_media.db";
    fs::remove(file, ec);
    fs::remove(file + "-wal", ec);
    fs::remove(file + "-shm", ec);
    DbConfig cfg;
    cfg.backend = DbBackend::Sqlite;
    cfg.file = file;
    return store.Open(cfg);
}

MediaRecord MakeRecord(const std::string& path, const std::string& name) {
    MediaRecord record;
    record.path = path;
    record.name = name;
    record.format = "jpg";
    record.kind = MediaKind::Image;
    record.size = 100;
    record.mtime = 1000;
    record.taken = 1000;
    return record;
}

} // namespace


TEST_CASE(Media_LegacyFavoritesMigrateToOwner) {
    // 存量库（v4 建的是全局收藏/标签表，无 user_name）→ v7 迁移必须保留数据并归属到首个管理员
    const std::string file = "/tmp/linas_test_media_legacy.db";
    std::error_code ec;
    fs::remove(file, ec);
    fs::remove(file + "-wal", ec);
    fs::remove(file + "-shm", ec);
    {
        CDatabase db;
        DbConfig cfg;
        cfg.backend = DbBackend::Sqlite;
        cfg.file = file;
        CHECK(db.Open(cfg));
        db.Execute("CREATE TABLE users (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT, "
                   "salt TEXT, password TEXT, role TEXT);");
        db.Execute("INSERT INTO users(name,salt,password,role) "
                   "VALUES('admin','s','p','admin');");
        db.Execute("CREATE TABLE media_favorites (path VARCHAR(512) PRIMARY KEY, "
                   "created_at BIGINT);");
        db.Execute("INSERT INTO media_favorites(path,created_at) VALUES('/m/old.jpg',1);");
        db.Execute("CREATE TABLE media_tags (path VARCHAR(512), tag VARCHAR(64), "
                   "PRIMARY KEY(path, tag));");
        db.Execute("INSERT INTO media_tags(path,tag) VALUES('/m/old.jpg','旧标签');");
        db.Close();
    }
    CMetadataStore store;
    DbConfig cfg;
    cfg.backend = DbBackend::Sqlite;
    cfg.file = file;
    CHECK(store.Open(cfg));
    // 数据仍在，并归属到 admin
    const auto favs = store.FavoritePaths("admin");
    CHECK_EQ(favs.size(), static_cast<size_t>(1));
    CHECK(favs.count("/m/old.jpg") == 1);
    const auto tags = store.TagsFor({"/m/old.jpg"}, "admin");
    CHECK_EQ(tags.at("/m/old.jpg").size(), static_cast<size_t>(1));
    CHECK_EQ(tags.at("/m/old.jpg")[0], std::string("旧标签"));
    // 其它用户看不到（迁移后是 admin 的私有数据）
    CHECK(store.FavoritePaths("bob").empty());
    store.Close();
    fs::remove(file, ec);
}


TEST_CASE(Media_LargeTableAlbumCoversAndPrefixSearch) {
    // 大表场景：3000 条 → 相册列表必须一次查询取封面（此前每组一次全表查询），
    // 前缀搜索必须走 name_lc 索引（此前 LIKE '%x%' 全表扫描）。
    CMetadataStore store;
    CHECK(OpenStore(store));
    const int total = 3000;
    for(int i = 0; i < total; ++i) {
        MediaRecord r = MakeRecord("/m/big/" + std::to_string(i) + ".jpg", "photo_" +
                                   std::to_string(i) + ".jpg");
        r.taken = 1700000000 + (i % 40) * 86400;      // 40 天 → 40 个月分组
        r.mtime = r.taken;
        r.thumb = "/thumbs/" + std::to_string(i) + ".png";
        CHECK(store.UpsertMedia(r));
    }
    CHECK_EQ(store.CountMedia(), static_cast<long long>(total));

    // 相册列表：分组数与封面都要正确（一次查询取封面）
    auto albums = store.ListAlbums("date", 200, 1);
    CHECK(!albums.empty());
    bool coversOk = true;
    for(const auto& a : albums) {
        if(a.cover.empty() || a.coverThumb.empty())
            coversOk = false;
    }
    CHECK(coversOk);
    // 分组内条目数之和 = 总数
    long long sum = 0;
    for(const auto& a : albums)
        sum += a.count;
    CHECK_EQ(sum, static_cast<long long>(total));

    // 前缀搜索：命中以 photo_ 开头的条目
    CMetadataStore::Query q;
    q.nameLike = "photo_1";
    auto hits = store.QueryMedia(q, 20, 0);
    CHECK(!hits.empty());
    for(const auto& h : hits)
        CHECK(h.name.rfind("photo_1", 0) == 0);
    // 含 LIKE 通配符的输入走「字面量」路径（%/_ 被转义，不会误当通配符）
    CMetadataStore::Query q2;
    q2.nameLike = "photo_1%";
    CHECK_EQ(store.CountMedia(q2), static_cast<long long>(0));

    store.Close();
}


TEST_CASE(Media_EffectiveTimeMaterialized) {
    // taken_at = 拍摄时间，缺失时退回 mtime。物化后排序/范围过滤可走索引
    // （此前是 CASE 表达式，10 万条下每次翻页全表扫描 + 排序）。
    CMetadataStore store;
    CHECK(OpenStore(store));

    MediaRecord noTaken = MakeRecord("/m/a.jpg", "a.jpg");
    noTaken.taken = 0;
    noTaken.mtime = 5000;
    CHECK(store.UpsertMedia(noTaken));

    MediaRecord withTaken = MakeRecord("/m/b.jpg", "b.jpg");
    withTaken.taken = 9000;
    withTaken.mtime = 1000;
    CHECK(store.UpsertMedia(withTaken));

    // 有效时间排序：b(9000) 在前，a(5000) 在后
    CMetadataStore::Query q;
    auto rows = store.QueryMedia(q, 10, 0);
    CHECK_EQ(rows.size(), static_cast<size_t>(2));
    if(rows.size() == 2) {
        CHECK_EQ(rows[0].path, std::string("/m/b.jpg"));
        CHECK_EQ(rows[1].path, std::string("/m/a.jpg"));
    }

    // 范围过滤按有效时间（a 的有效时间是 mtime=5000）
    CMetadataStore::Query range;
    range.timeFrom = 4000;
    range.timeTo = 6000;
    auto inRange = store.QueryMedia(range, 10, 0);
    CHECK_EQ(inRange.size(), static_cast<size_t>(1));
    if(!inRange.empty())
        CHECK_EQ(inRange[0].path, std::string("/m/a.jpg"));

    // 覆盖写入：补上拍摄时间后 taken_at 必须跟着变
    noTaken.taken = 7000;
    CHECK(store.UpsertMedia(noTaken));
    CMetadataStore::Query after;
    after.timeFrom = 6500;
    auto updated = store.QueryMedia(after, 10, 0);
    CHECK_EQ(updated.size(), static_cast<size_t>(2));      // 7000 和 9000

    store.Close();
}

TEST_CASE(Media_CountCacheInvalidatedOnWrite) {
    // 翻页计数有 5 秒缓存；任何写入都必须让缓存失效（否则新上传的文件不计入总数）。
    CMetadataStore store;
    CHECK(OpenStore(store));
    CHECK(store.UpsertMedia(MakeRecord("/m/1.jpg", "1.jpg")));

    CMetadataStore::Query q;
    CHECK_EQ(store.CountMedia(q), 1LL);
    CHECK_EQ(store.CountMedia(q), 1LL);                    // 命中缓存

    CHECK(store.UpsertMedia(MakeRecord("/m/2.jpg", "2.jpg")));
    CHECK_EQ(store.CountMedia(q), 2LL);                    // 缓存已失效

    CHECK(store.RemoveMedia("/m/1.jpg"));
    CHECK_EQ(store.CountMedia(q), 1LL);

    // 页内收藏：只返回给定路径里的收藏
    CHECK(store.SetFavorite("/m/2.jpg", true, "alice"));
    const auto favs = store.FavoritePathsOf({"/m/2.jpg", "/m/other.jpg"}, "alice");
    CHECK_EQ(favs.size(), static_cast<size_t>(1));
    CHECK(favs.count("/m/2.jpg") == 1);
    // 别人的收藏不返回
    CHECK(store.FavoritePathsOf({"/m/2.jpg"}, "bob").empty());

    store.Close();
}



TEST_CASE(Media_UpgradeFromV8_BackfillsDateColumns) {
    // 模拟 v8 老库（没有 taken_month/taken_day）：升级到 v9 必须自动补列并回填，
    // 否则相册按日期分组会把所有媒体归到空组。
    const std::string file = "/tmp/linas_test_album_upgrade.db";
    std::error_code ec;
    fs::remove(file, ec);
    fs::remove(file + "-wal", ec);
    fs::remove(file + "-shm", ec);

    const int64_t base = 1700000000;
    {
        CMetadataStore store;
        CHECK(store.Open(file));
        for(int i = 0; i < 3; ++i) {
            MediaRecord r = MakeRecord("/u/" + std::to_string(i) + ".jpg", "u.jpg");
            r.taken = base + i * 86400;
            r.mtime = r.taken;
            r.thumb = "/thumbs/u" + std::to_string(i) + ".png";
            CHECK(store.UpsertMedia(r));
        }
        store.Close();
    }
    {   // 回退到 v8 结构
        CDatabase db;
        DbConfig cfg;
        cfg.backend = DbBackend::Sqlite;
        cfg.file = file;
        CHECK(db.Open(cfg));
        CHECK(db.Execute("DROP INDEX IF EXISTS idx_media_month_taken;"));
        CHECK(db.Execute("DROP INDEX IF EXISTS idx_media_day_taken;"));
        CHECK(db.Execute("ALTER TABLE media DROP COLUMN taken_month;"));
        CHECK(db.Execute("ALTER TABLE media DROP COLUMN taken_day;"));
        CHECK(CSchema::Set(db, "metadata", 8));
        CHECK_EQ(CSchema::Current(db, "metadata"), 8);
        db.Close();
    }
    {   // 重新打开：迁移 v9 补列 + 回填
        CMetadataStore store;
        CHECK(store.Open(file));
        const auto albums = store.ListAlbums("date", 200, 1);
        CHECK_EQ(albums.size(), static_cast<size_t>(1));      // 3 条落在同一个月
        CHECK_EQ(albums.front().count, 3LL);
        CHECK(!albums.front().cover.empty());
        CHECK(!albums.front().coverThumb.empty());
        store.Close();
    }
    {
        CDatabase db;
        DbConfig cfg;
        cfg.backend = DbBackend::Sqlite;
        cfg.file = file;
        CHECK(db.Open(cfg));
        CHECK_EQ(CSchema::Current(db, "metadata"), 10);
        auto rows = db.Query("SELECT SUM(CASE WHEN taken_month IS NULL OR taken_month='' "
                             "THEN 1 ELSE 0 END), SUM(CASE WHEN taken_day IS NULL OR taken_day='' "
                             "THEN 1 ELSE 0 END) FROM media;");
        CHECK(rows != nullptr);
        CHECK(rows->Next());
        CHECK_EQ(rows->GetInt64(1), 0LL);
        CHECK_EQ(rows->GetInt64(2), 0LL);
        db.Close();
    }
}


TEST_CASE(Media_AlbumCoverRespectsLibFilter) {
    // 相册封面必须限定在可见图库里：管理员用 ?lib=N 看外部图库时，
    // 封面不能取到别的库、更新的照片。
    CMetadataStore store;
    CHECK(OpenStore(store));

    const int64_t newer = 1700000000;
    const int64_t older = newer - 3 * 86400;

    MediaRecord visible = MakeRecord("/m/lib/visible.jpg", "visible.jpg");
    visible.taken = older;
    visible.mtime = older;
    visible.thumb = "/thumbs/visible.png";
    visible.libId = 7;
    CHECK(store.UpsertMedia(visible));

    MediaRecord other = MakeRecord("/m/lib/other.jpg", "other.jpg");
    other.taken = newer;                 // 更新 → 不限定图库时会是封面
    other.mtime = newer;
    other.thumb = "/thumbs/other.png";
    other.libId = 7;
    CHECK(store.UpsertMedia(other));

    MediaRecord hidden = MakeRecord("/m/lib/hidden.jpg", "hidden.jpg");
    hidden.taken = newer;
    hidden.mtime = newer;
    hidden.thumb = "/thumbs/hidden.png";
    hidden.libId = 8;                   // 另一个库
    CHECK(store.UpsertMedia(hidden));

    const auto all = store.ListAlbums("date", 200, 1);
    CHECK_EQ(all.size(), static_cast<size_t>(1));
    CHECK_EQ(all.front().count, 3LL);
    CHECK_EQ(all.front().coverThumb, std::string("/thumbs/hidden.png"));

    const auto lib7 = store.ListAlbums("date", 200, 1, {7});
    CHECK_EQ(lib7.size(), static_cast<size_t>(1));
    CHECK_EQ(lib7.front().count, 2LL);
    CHECK_EQ(lib7.front().coverThumb, std::string("/thumbs/other.png"));

    const auto lib8 = store.ListAlbums("date", 200, 1, {8});
    CHECK_EQ(lib8.size(), static_cast<size_t>(1));
    CHECK_EQ(lib8.front().count, 1LL);
    CHECK_EQ(lib8.front().coverThumb, std::string("/thumbs/hidden.png"));
    store.Close();
}

TEST_CASE(Media_AlbumDateGroupingAndCache) {
    // 相册按日期分组：taken_month/taken_day 是写入时物化的本地日期列
    // （此前每次查询对每行做 strftime+时区换算，10 万条约 3 秒）。
    CMetadataStore store;
    CHECK(OpenStore(store));

    const int64_t tNew = 1700000000;            // 较新
    const int64_t tOld = tNew - 40LL * 86400;   // 约 40 天前

    auto put = [&](const std::string& path, int64_t taken) {
        MediaRecord r = MakeRecord(path, path);
        r.taken = taken;
        r.mtime = taken;
        r.thumb = path + ".png";
        CHECK(store.UpsertMedia(r));
    };
    put("/m/a1.jpg", tNew);
    put("/m/a2.jpg", tNew);
    put("/m/a3.jpg", tOld);

    auto byDate = store.ListAlbums("date", 200, 1);
    CHECK_EQ(byDate.size(), static_cast<size_t>(2));      // 两个不同的月份
    long long sum = 0;
    for(const auto& a : byDate) {
        sum += a.count;
        CHECK_EQ(a.key.size(), static_cast<size_t>(7));   // YYYY-MM
        CHECK(!a.cover.empty());
        CHECK(!a.coverThumb.empty());
    }
    CHECK_EQ(sum, 3LL);
    // 新的月份排在前
    CHECK_EQ(byDate.front().count, 2LL);

    auto byDay = store.ListAlbums("day", 200, 1);
    long long daySum = 0;
    for(const auto& a : byDay) {
        daySum += a.count;
        CHECK_EQ(a.key.size(), static_cast<size_t>(10));  // YYYY-MM-DD
        CHECK_EQ(a.key.substr(0, 7), byDate.front().key.substr(0, 7).empty()
                                        ? a.key.substr(0, 7) : a.key.substr(0, 7));
    }
    CHECK_EQ(daySum, 3LL);

    // 缓存：命中时返回同一结果；写入后必须失效（新条目要立刻反映到相册计数）
    auto again = store.ListAlbums("date", 200, 1);
    CHECK_EQ(again.size(), byDate.size());
    put("/m/a4.jpg", tNew);
    auto refreshed = store.ListAlbums("date", 200, 1);
    long long newSum = 0;
    for(const auto& a : refreshed)
        newSum += a.count;
    CHECK_EQ(newSum, 4LL);

    store.Close();
}

TEST_CASE(Media_FavoriteAddListRemove) {
    CMetadataStore store;
    CHECK(OpenStore(store));
    CHECK(store.UpsertMedia(MakeRecord("/m/a.jpg", "a.jpg")));
    CHECK(store.UpsertMedia(MakeRecord("/m/b.jpg", "b.jpg")));
    CHECK(store.FavoritePaths("alice").empty());

    CHECK(store.SetFavorite("/m/a.jpg", true, "alice"));
    auto favorites = store.FavoritePaths("alice");
    CHECK_EQ(favorites.size(), static_cast<size_t>(1));
    CHECK(favorites.count("/m/a.jpg") == 1);

    CHECK(store.SetFavorite("/m/a.jpg", true, "alice"));       // 幂等（REPLACE）
    CHECK_EQ(store.FavoritePaths("alice").size(), static_cast<size_t>(1));

    CHECK(store.SetFavorite("/m/a.jpg", false, "alice"));
    CHECK(store.FavoritePaths("alice").empty());
    store.Close();
}

TEST_CASE(Media_FavoriteFilterQuery) {
    CMetadataStore store;
    CHECK(OpenStore(store));
    CHECK(store.UpsertMedia(MakeRecord("/m/a.jpg", "a.jpg")));
    CHECK(store.UpsertMedia(MakeRecord("/m/b.jpg", "b.jpg")));
    CHECK(store.SetFavorite("/m/a.jpg", true, "alice"));

    CMetadataStore::Query onlyFav;
    onlyFav.favorite = 1;
    onlyFav.user = "alice";
    CHECK_EQ(store.CountMedia(onlyFav), static_cast<long long>(1));
    const auto favs = store.QueryMedia(onlyFav, 10, 0);
    CHECK_EQ(favs.size(), static_cast<size_t>(1));
    CHECK_EQ(favs[0].path, std::string("/m/a.jpg"));

    CMetadataStore::Query notFav;
    notFav.favorite = 0;
    notFav.user = "alice";
    CHECK_EQ(store.CountMedia(notFav), static_cast<long long>(1));
    store.Close();
}

TEST_CASE(Media_FavoriteAndTagsArePerUser) {
    CMetadataStore store;
    CHECK(OpenStore(store));
    CHECK(store.UpsertMedia(MakeRecord("/m/a.jpg", "a.jpg")));
    CHECK(store.SetFavorite("/m/a.jpg", true, "alice"));
    CHECK(store.SetTags("/m/a.jpg", {"风景"}, "alice"));

    // alice 看得到自己的收藏与标签
    CHECK_EQ(store.FavoritePaths("alice").size(), static_cast<size_t>(1));
    CHECK_EQ(store.TagsFor({"/m/a.jpg"}, "alice")["/m/a.jpg"].size(), static_cast<size_t>(1));
    CHECK_EQ(store.AllTags("alice").size(), static_cast<size_t>(1));

    // bob 看不到（收藏/标签不再全局共享）
    CHECK(store.FavoritePaths("bob").empty());
    CHECK(store.TagsFor({"/m/a.jpg"}, "bob").empty());
    CHECK(store.AllTags("bob").empty());

    // bob 自己的收藏与 alice 互不影响
    CHECK(store.SetFavorite("/m/a.jpg", true, "bob"));
    CHECK(store.SetFavorite("/m/a.jpg", false, "bob"));
    CHECK_EQ(store.FavoritePaths("alice").size(), static_cast<size_t>(1));
    CHECK(store.FavoritePaths("bob").empty());

    // 查询过滤按用户
    CMetadataStore::Query onlyFav;
    onlyFav.favorite = 1;
    onlyFav.user = "alice";
    CHECK_EQ(store.CountMedia(onlyFav), static_cast<long long>(1));
    onlyFav.user = "bob";
    CHECK_EQ(store.CountMedia(onlyFav), static_cast<long long>(0));
    store.Close();
}

TEST_CASE(Media_TagsSetReplaceClear) {
    CMetadataStore store;
    CHECK(OpenStore(store));
    CHECK(store.UpsertMedia(MakeRecord("/m/a.jpg", "a.jpg")));
    CHECK(store.SetTags("/m/a.jpg", {"风景", "2026"}, "alice"));

    auto tags = store.TagsFor({"/m/a.jpg"}, "alice");
    CHECK_EQ(tags["/m/a.jpg"].size(), static_cast<size_t>(2));
    auto all = store.AllTags("alice");
    CHECK_EQ(all["风景"], static_cast<long long>(1));
    CHECK_EQ(all["2026"], static_cast<long long>(1));

    // 替换：旧标签消失
    CHECK(store.SetTags("/m/a.jpg", {"人物"}, "alice"));
    tags = store.TagsFor({"/m/a.jpg"}, "alice");
    CHECK_EQ(tags["/m/a.jpg"].size(), static_cast<size_t>(1));
    CHECK_EQ(tags["/m/a.jpg"][0], std::string("人物"));
    CHECK(store.AllTags("alice").count("风景") == 0);

    // 清除
    CHECK(store.SetTags("/m/a.jpg", {}, "alice"));
    CHECK(store.TagsFor({"/m/a.jpg"}, "alice").empty());
    CHECK(store.AllTags("alice").empty());
    store.Close();
}

TEST_CASE(Media_TagsFilterAndBlankIgnored) {
    CMetadataStore store;
    CHECK(OpenStore(store));
    CHECK(store.UpsertMedia(MakeRecord("/m/a.jpg", "a.jpg")));
    CHECK(store.UpsertMedia(MakeRecord("/m/b.jpg", "b.jpg")));
    CHECK(store.SetTags("/m/a.jpg", {"x"}, "alice"));
    CHECK(store.SetTags("/m/b.jpg", {"y"}, "alice"));
    // 空白标签被忽略
    CHECK(store.SetTags("/m/b.jpg", {"", "   ", " y "}, "alice"));
    const auto tags = store.TagsFor({"/m/a.jpg", "/m/b.jpg"}, "alice");
    CHECK_EQ(tags.at("/m/a.jpg").size(), static_cast<size_t>(1));
    CHECK_EQ(tags.at("/m/b.jpg").size(), static_cast<size_t>(1));
    CHECK_EQ(tags.at("/m/b.jpg")[0], std::string("y"));   // 已 trim

    CMetadataStore::Query byTag;
    byTag.tag = "x";
    byTag.user = "alice";
    CHECK_EQ(store.CountMedia(byTag), static_cast<long long>(1));
    byTag.tag = "nope";
    CHECK_EQ(store.CountMedia(byTag), static_cast<long long>(0));
    store.Close();
}

TEST_CASE(Media_TagsBatchLookupEmpty) {
    CMetadataStore store;
    CHECK(OpenStore(store));
    CHECK(store.TagsFor({}, "alice").empty());                  // 空集合不查库
    CHECK(store.SetTags("/m/x.jpg", {"t"}, "alice"));           // 未入库的 path 也允许（调用方负责校验）
    CHECK_EQ(store.TagsFor({"/m/x.jpg"}, "alice").at("/m/x.jpg").size(), static_cast<size_t>(1));
    store.Close();
}


/*==================== 卷用量采样（存储模块）====================*/

namespace {

bool OpenStorage(CStorageManager& storage) {
    std::error_code ec;
    const std::string file = "/tmp/linas_test_storage.db";
    fs::remove(file, ec);
    fs::remove(file + "-wal", ec);
    fs::remove(file + "-shm", ec);
    DbConfig cfg;
    cfg.backend = DbBackend::Sqlite;
    cfg.file = file;
    return storage.Open(cfg);
}

} // namespace

TEST_CASE(Storage_VolumeSamples_AddListPrune) {
    CStorageManager storage;
    CHECK(OpenStorage(storage));
    CHECK(storage.AddVolumeSample("vol1", 100, 1000));
    CHECK(storage.AddVolumeSample("vol1", 200, 1000));
    CHECK(storage.AddVolumeSample("vol2", 50, 500));

    auto samples = storage.ListVolumeSamples("vol1", 0);
    CHECK_EQ(samples.size(), static_cast<size_t>(2));
    CHECK_EQ(samples[0].volume, std::string("vol1"));
    CHECK_EQ(samples[0].total, static_cast<uint64_t>(1000));
    CHECK_EQ(storage.ListVolumeSamples("vol2", 0).size(), static_cast<size_t>(1));
    CHECK(storage.ListVolumeSamples("nope", 0).empty());

    // 时间下界过滤：取未来时间应无结果
    const int64_t future = static_cast<int64_t>(std::time(nullptr)) + 3600;
    CHECK(storage.ListVolumeSamples("vol1", future).empty());

    // 清理：早于未来的全部删除
    CHECK(storage.PruneVolumeSamples(future) >= 3);
    CHECK(storage.ListVolumeSamples("vol1", 0).empty());
    CHECK_EQ(storage.PruneVolumeSamples(0), 0);        // 0 = 不清理
    storage.Close();
}

TEST_CASE(Storage_VolumeSamples_SchemaVersion) {
    CStorageManager storage;
    CHECK(OpenStorage(storage));
    storage.Close();
    // 迁移后 schema_version 中 storage=3（含 volume_samples）
    CDatabase db;
    DbConfig cfg;
    cfg.backend = DbBackend::Sqlite;
    cfg.file = "/tmp/linas_test_storage.db";
    CHECK(db.Open(cfg));
    CHECK_EQ(CSchema::Current(db, "storage"), 3);
    db.Close();
}


/*==================== 转封装输出路径 ====================*/

TEST_CASE(Media_RemuxSuggestOutput_Basic) {
    std::error_code ec;
    fs::remove("/tmp/linas_remux_a.mkv", ec);
    fs::remove("/tmp/linas_remux_a.mp4", ec);
    CHECK_EQ(CVideoRemux::SuggestOutput("/tmp/linas_remux_a.mkv"),
             std::string("/tmp/linas_remux_a.mp4"));
}

TEST_CASE(Media_RemuxSuggestOutput_NoOverwrite) {
    std::error_code ec;
    fs::remove("/tmp/linas_remux_b.mp4", ec);
    fs::remove("/tmp/linas_remux_b.remux.mp4", ec);
    fs::remove("/tmp/linas_remux_b.remux-2.mp4", ec);
    // 目标已被占用 → 退到 .remux.mp4
    { std::ofstream out("/tmp/linas_remux_b.mp4"); out << "keep"; }
    CHECK_EQ(CVideoRemux::SuggestOutput("/tmp/linas_remux_b.mkv"),
             std::string("/tmp/linas_remux_b.remux.mp4"));
    // 再占一个 → 追加序号
    { std::ofstream out("/tmp/linas_remux_b.remux.mp4"); out << "keep"; }
    CHECK_EQ(CVideoRemux::SuggestOutput("/tmp/linas_remux_b.mkv"),
             std::string("/tmp/linas_remux_b.remux-2.mp4"));
    fs::remove("/tmp/linas_remux_b.mp4", ec);
    fs::remove("/tmp/linas_remux_b.remux.mp4", ec);
}

TEST_CASE(Media_RemuxSuggestOutput_SourceIsMp4) {
    std::error_code ec;
    fs::remove("/tmp/linas_remux_c.mp4", ec);
    fs::remove("/tmp/linas_remux_c.remux.mp4", ec);
    CHECK_EQ(CVideoRemux::SuggestOutput("/tmp/linas_remux_c.mp4"),
             std::string("/tmp/linas_remux_c.remux.mp4"));
}

TEST_CASE(Media_RemuxRun_RejectsBadInput) {
    std::string error;
    CVideoRemux::Result result;
    // 不存在的源
    CHECK(!CVideoRemux::Run("/tmp/linas_remux_missing.mkv", "/tmp/linas_remux_out.mp4",
                            &result, error));
    CHECK(!error.empty());
    fs::remove("/tmp/linas_remux_out.mp4");
    // 源与目标相同
    error.clear();
    CHECK(!CVideoRemux::Run("/tmp/linas_remux_c.mp4", "/tmp/linas_remux_c.mp4", &result,
                            error));
    CHECK_CONTAINS(error, "相同");
}


/*==================== 存储运维：RAID / SMART 自检解析 ====================*/

TEST_CASE(Storage_Raid_ParsesHealthyAndDegraded) {
    const std::string mdstat = "/tmp/linas_test_mdstat";
    {
        std::ofstream out(mdstat);
        out << "Personalities : [raid1] [raid5]\n"
               "md0 : active raid1 sda1[0] sdb1[1]\n"
               "      1046528 blocks super 1.2 [2/2] [UU]\n"
               "\n"
               "md1 : active raid5 sdc1[0] sdd1[1] sde1[2]\n"
               "      2093056 blocks super 1.2 level 5, 512k chunk, algorithm 2 [3/2] [UU_]\n"
               "\n"
               "unused devices: <none>\n";
    }
    CStorageManager storage;
    std::string error;
    const auto arrays = storage.ListRaidFrom(mdstat, error);
    CHECK_EQ(arrays.size(), static_cast<size_t>(2));
    CHECK_EQ(arrays[0].name, std::string("md0"));
    CHECK_EQ(arrays[0].level, std::string("raid1"));
    CHECK_EQ(arrays[0].status, std::string("active"));
    CHECK_EQ(arrays[0].totalDevices, 2);
    CHECK_EQ(arrays[0].activeDevices, 2);
    CHECK_EQ(arrays[1].name, std::string("md1"));
    CHECK_EQ(arrays[1].status, std::string("degraded"));
    CHECK_EQ(arrays[1].totalDevices, 3);
    CHECK_EQ(arrays[1].activeDevices, 2);
    fs::remove(mdstat);
}

TEST_CASE(Storage_Raid_MissingFileReportsError) {
    CStorageManager storage;
    std::string error;
    CHECK(storage.ListRaidFrom("/tmp/linas_test_mdstat_missing", error).empty());
    CHECK(!error.empty());
}

TEST_CASE(Storage_Raid_InactiveArray) {
    const std::string mdstat = "/tmp/linas_test_mdstat2";
    {
        std::ofstream out(mdstat);
        out << "md2 : inactive sdf1[0]\n      1024 blocks super 1.2\n";
    }
    CStorageManager storage;
    std::string error;
    const auto arrays = storage.ListRaidFrom(mdstat, error);
    CHECK_EQ(arrays.size(), static_cast<size_t>(1));
    CHECK_EQ(arrays[0].status, std::string("inactive"));
    fs::remove(mdstat);
}

TEST_CASE(Storage_SelfTestHistory_Parses) {
    const std::string text =
        "=== START OF READ SMART DATA SECTION ===\n"
        "Num  Test_Description    Status                  Remaining  LifeTime(hours)  LBA\n"
        "# 1  Short offline       Completed without error       00%      1234         -\n"
        "# 2  Extended offline    Completed: read failure       60%      1200         445566\n"
        "# 3  Short offline       Aborted by host               90%      1000         -\n";
    const auto history = CStorageManager::ParseSelfTestHistory(text);
    CHECK_EQ(history.size(), static_cast<size_t>(3));
    CHECK_EQ(history[0].index, 1);
    CHECK_EQ(history[0].type, std::string("Short offline"));
    CHECK_EQ(history[0].status, std::string("Completed without error"));
    CHECK_EQ(history[0].remainingPercent, 0);
    CHECK_EQ(history[0].lifeHours, static_cast<int64_t>(1234));
    CHECK_EQ(history[1].type, std::string("Extended offline"));
    CHECK_CONTAINS(history[1].status, "read failure");
    CHECK_EQ(history[1].remainingPercent, 60);
    CHECK_EQ(history[2].remainingPercent, 90);
}

TEST_CASE(Storage_SelfTestHistory_Empty) {
    CHECK(CStorageManager::ParseSelfTestHistory("no entries here\n").empty());
}


/*==================== EXIF 解析（fixture: tests/fixtures/exif_gps.jpg）====================*/

namespace {

std::string FixturePath(const std::string& name) {
    // 测试二进制在 build/Linas/bin/，源码树通过编译期宏定位（见 tests/CMakeLists.txt）
    return std::string(LINAS_TEST_FIXTURES_DIR) + "/" + name;
}

std::string ReadBinary(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

} // namespace

TEST_CASE(Media_Exif_ParsesMakeModelDateTimeGps) {
    const std::string data = ReadBinary(FixturePath("exif_gps.jpg"));
    CHECK(!data.empty());
    CExifParser::Info info;
    CHECK(CExifParser::Parse(data.data(), static_cast<int>(data.size()), info));
    CHECK_EQ(info.make, std::string("LinasCam"));
    CHECK_EQ(info.model, std::string("Test X1"));
    CHECK(info.taken > 0);                       // 2026-10-20 09:30:00 本地时间
    // GPS：31°13'48" N / 121°28'12" E → 31.23 / 121.47
    CHECK(info.latitude > 31.22 && info.latitude < 31.24);
    CHECK(info.longitude > 121.46 && info.longitude < 121.48);
}

TEST_CASE(Media_Exif_RejectsNonExifData) {
    CExifParser::Info info;
    CHECK(!CExifParser::Parse(nullptr, 0, info));
    const std::string junk = "definitely not a jpeg";
    CHECK(!CExifParser::Parse(junk.data(), static_cast<int>(junk.size()), info));
    // 有 SOI 但没有 EXIF
    const std::string soi = std::string("\xFF\xD8\xFF\xD9", 4);
    CHECK(!CExifParser::Parse(soi.data(), static_cast<int>(soi.size()), info));
}

/*==================== 缩略图：时长 + 封面一次打开 ====================*/

TEST_CASE(Media_Thumbnail_VideoDurationAndCoverTogether) {
    const std::string out = "/tmp/linas_test_thumb_video.png";
    std::error_code ec;
    fs::remove(out, ec);
    fs::remove(out + ".tmp", ec);

    int64_t duration = 0;
    const bool ok = CThumbnailer::GenerateWithDuration(FixturePath("sample.mp4"), out, 320,
                                                       &duration, 10, 0);
#if defined(LINAS_TEST_HAS_THUMBNAILS)
    CHECK(ok);
    CHECK(fs::exists(out));
    CHECK(fs::file_size(out, ec) > 0);
    // 样张约 1.97s：取的是 10% 处那一帧，时长由同一次容器解析给出
    CHECK(duration > 1800 && duration < 2100);
    // PNG 魔数
    {
        std::ifstream in(out, std::ios::binary);
        char magic[4] = {0};
        in.read(magic, 4);
        CHECK_EQ(static_cast<unsigned char>(magic[0]), 0x89u);
        CHECK_EQ(magic[1], 'P');
    }
#else
    CHECK(!ok);              // 未启用 ffmpeg：降级路径不产生缩略图
    CHECK_EQ(duration, 0LL);
#endif
    fs::remove(out, ec);
}

TEST_CASE(Media_Thumbnail_SeekPicksDifferentFrame) {
    // 回归：av_seek_frame 的时间戳单位是流时间基，不是毫秒。
    // 单位搞错时会跳到文件尾 → 回退首帧，于是「0% 处」和「90% 处」封面完全相同。
    const std::string head = "/tmp/linas_test_thumb_head.png";
    const std::string tail = "/tmp/linas_test_thumb_tail.png";
    std::error_code ec;
    fs::remove(head, ec);
    fs::remove(tail, ec);
    fs::remove(head + ".tmp", ec);
    fs::remove(tail + ".tmp", ec);

    const std::string src = FixturePath("sample.mp4");
    const bool okHead = CThumbnailer::GenerateWithDuration(src, head, 160, nullptr, 0, 0);
    const bool okTail = CThumbnailer::GenerateWithDuration(src, tail, 160, nullptr, 90, 0);
#if defined(LINAS_TEST_HAS_THUMBNAILS)
    CHECK(okHead);
    CHECK(okTail);
    CHECK(!ReadBinary(head).empty());
    CHECK(ReadBinary(head) != ReadBinary(tail));    // 不同位置的帧内容必须不同
#else
    CHECK(!okHead);
    CHECK(!okTail);
#endif
    fs::remove(head, ec);
    fs::remove(tail, ec);
}

TEST_CASE(Media_Thumbnail_ImageHasNoDuration) {
    const std::string out = "/tmp/linas_test_thumb_image.png";
    std::error_code ec;
    fs::remove(out, ec);
    fs::remove(out + ".tmp", ec);

    int64_t duration = -1;
    const bool ok = CThumbnailer::GenerateWithDuration(FixturePath("exif_gps.jpg"), out, 160,
                                                       &duration, 10, 0);
#if defined(LINAS_TEST_HAS_THUMBNAILS)
    CHECK(ok);
    CHECK(fs::exists(out));
    // 静态图片没有真实时长（个别解复用器会给出「一帧」的标称时长，远小于 1 秒；
    // 调用方只对视频/音频使用该值）
    CHECK(duration >= 0 && duration < 1000);
#else
    CHECK(!ok);
#endif
    fs::remove(out, ec);

    // 不存在的文件：失败且时长归零（不能把上一次的值带出去）
    int64_t missing = 123;
    CHECK(!CThumbnailer::GenerateWithDuration("/tmp/linas_no_such_media.bin", out, 160,
                                              &missing, 10, 0));
    CHECK_EQ(missing, 0LL);
    CHECK(!fs::exists(out));
}

/*==================== AI 识别结果（外部 AI 回写的数据层）====================*/

namespace {

/** 建一条媒体并返回其记录（供 AI 用例复用） */
MediaRecord SeedMedia(CMetadataStore& store, const std::string& path, uint64_t size = 100,
                      int64_t mtime = 1000) {
    MediaRecord record = MakeRecord(path, path.substr(path.find_last_of('/') + 1));
    record.size = size;
    record.mtime = mtime;
    record.thumb = path + ".thumb.jpg";
    store.UpsertMedia(record);
    return record;
}

CMetadataStore::AiItem Item(const std::string& kind, const std::string& label,
                            const std::string& box = std::string(), double score = 0.9) {
    CMetadataStore::AiItem item;
    item.kind = kind;
    item.label = label;
    item.box = box;
    item.score = score;
    return item;
}

} // namespace

TEST_CASE(Ai_WriteIsIdempotent) {
    CMetadataStore store;
    CHECK(OpenStore(store));
    const MediaRecord media = SeedMedia(store, "/m/ai1.jpg", 2048, 1700000000);
    const std::vector<CMetadataStore::AiItem> items = {
        Item("object", "cat"), Item("scene", "beach"),
        Item("face", "p1", "0.1,0.1,0.2,0.2"),
    };
    std::string error;
    CHECK(store.ReplaceAiResults(media.path, "faces@1.0", true, items, {}, media.size,
                                 media.mtime, error));
    CHECK(store.ReplaceAiResults(media.path, "faces@1.0", true, items, {}, media.size,
                                 media.mtime, error));       // 重复提交
    const auto labels = store.AiLabelsFor({media.path});
    CHECK_EQ(labels.at(media.path).size(), static_cast<size_t>(3));
    // 人物自动建立（face 的 label 即人物键）
    const auto people = store.ListPeople();
    CHECK_EQ(people.size(), static_cast<size_t>(1));
    CHECK_EQ(people[0].key, std::string("p1"));
    CHECK_EQ(people[0].count, static_cast<long long>(1));
    store.Close();
}

TEST_CASE(Ai_ReplaceDropsOldAndKeepsOtherModels) {
    CMetadataStore store;
    CHECK(OpenStore(store));
    const MediaRecord media = SeedMedia(store, "/m/ai2.jpg");
    std::string error;
    CHECK(store.ReplaceAiResults(media.path, "faces@1.0", true,
                                 {Item("object", "cat")}, {}, media.size, media.mtime, error));
    CHECK(store.ReplaceAiResults(media.path, "clip@2.0", true,
                                 {Item("scene", "indoor")}, {}, media.size, media.mtime,
                                 error));
    CHECK(store.ReplaceAiResults(media.path, "faces@1.0", true,
                                 {Item("object", "dog")}, {}, media.size, media.mtime, error));
    const auto labels = store.AiLabelsFor({media.path});
    CHECK(!labels.at(media.path).empty());
    bool hasDog = false;
    for(const auto& text : labels.at(media.path))
        if(text == "object:dog")
            hasDog = true;
    CHECK(hasDog);
    // 旧物体被替换掉
    bool hasCat = false, hasIndoor = false;
    for(const auto& text : labels.at(media.path)) {
        if(text == "object:cat")
            hasCat = true;
        if(text == "scene:indoor")
            hasIndoor = true;
    }
    CHECK(!hasCat);
    CHECK(hasIndoor);                       // 另一个模型的结果不受影响
    store.Close();
}

TEST_CASE(Ai_FiltersAndAlbums) {
    CMetadataStore store;
    CHECK(OpenStore(store));
    const MediaRecord a = SeedMedia(store, "/m/a1.jpg");
    const MediaRecord b = SeedMedia(store, "/m/a2.jpg");
    const MediaRecord c = SeedMedia(store, "/m/a3.jpg");
    std::string error;
    CHECK(store.ReplaceAiResults(a.path, "faces@1.0", true,
                                 {Item("object", "cat"), Item("face", "p1", "0.1,0.1,0.1,0.1")},
                                 {CMetadataStore::AiPerson{"p1", "张三", ""}}, a.size, a.mtime,
                                 error));
    CHECK(store.ReplaceAiResults(b.path, "faces@1.0", true,
                                 {Item("object", "cat"), Item("face", "p1", "0.2,0.2,0.1,0.1")},
                                 {}, b.size, b.mtime, error));
    CHECK(store.ReplaceAiResults(c.path, "faces@1.0", true, {Item("scene", "mountain")}, {},
                                 c.size, c.mtime, error));

    CMetadataStore::Query byObject;
    byObject.aiKind = "object";
    byObject.aiLabel = "cat";
    CHECK_EQ(store.CountMedia(byObject), static_cast<long long>(2));
    CMetadataStore::Query anyScene;
    anyScene.aiKind = "scene";
    CHECK_EQ(store.CountMedia(anyScene), static_cast<long long>(1));

    const auto people = store.ListPeople();
    CHECK_EQ(people.size(), static_cast<size_t>(1));
    CHECK_EQ(people[0].name, std::string("张三"));
    CHECK_EQ(people[0].count, static_cast<long long>(2));   // p1 出现在两张照片

    CMetadataStore::Query byPerson;
    byPerson.personId = people[0].id;
    CHECK_EQ(store.CountMedia(byPerson), static_cast<long long>(2));

    const auto personAlbums = store.ListAiAlbums("person");
    CHECK_EQ(personAlbums.size(), static_cast<size_t>(1));
    CHECK_EQ(personAlbums[0].label, std::string("张三"));
    CHECK_EQ(personAlbums[0].count, static_cast<long long>(2));
    CHECK(!personAlbums[0].cover.empty());
    CHECK(!personAlbums[0].coverThumb.empty());

    const auto objectAlbums = store.ListAiAlbums("object");
    CHECK_EQ(objectAlbums.size(), static_cast<size_t>(1));
    CHECK_EQ(objectAlbums[0].label, std::string("cat"));
    CHECK_EQ(objectAlbums[0].count, static_cast<long long>(2));
    CHECK_EQ(store.ListAiAlbums("scene").size(), static_cast<size_t>(1));
    store.Close();
}

TEST_CASE(Ai_PeopleRenameAndMerge) {
    CMetadataStore store;
    CHECK(OpenStore(store));
    const MediaRecord a = SeedMedia(store, "/m/m1.jpg");
    const MediaRecord b = SeedMedia(store, "/m/m2.jpg");
    std::string error;
    CHECK(store.ReplaceAiResults(a.path, "faces@1.0", true,
                                 {Item("face", "k1", "0.1,0.1,0.1,0.1")},
                                 {CMetadataStore::AiPerson{"k1", "张三", ""}}, a.size, a.mtime,
                                 error));
    CHECK(store.ReplaceAiResults(b.path, "faces@1.0", true,
                                 {Item("face", "k2", "0.3,0.3,0.1,0.1")},
                                 {}, b.size, b.mtime, error));
    auto people = store.ListPeople();
    CHECK_EQ(people.size(), static_cast<size_t>(2));
    const int64_t zhang = people[0].id;      // 有名字的排在前面
    const int64_t unnamed = people[1].id;

    CHECK(store.RenamePerson(unnamed, "李四"));
    people = store.ListPeople();
    bool renamed = false;
    for(const auto& person : people)
        if(person.id == unnamed && person.name == "李四")
            renamed = true;
    CHECK(renamed);

    // 合并：李四 → 张三
    CHECK(store.MergePeople(unnamed, zhang));
    people = store.ListPeople();
    CHECK_EQ(people.size(), static_cast<size_t>(1));
    CHECK_EQ(people[0].id, zhang);
    CHECK_EQ(people[0].count, static_cast<long long>(2));
    // 合并非法参数
    CHECK(!store.MergePeople(zhang, zhang));
    CHECK(!store.MergePeople(0, zhang));
    store.Close();
}

TEST_CASE(Ai_ListWorkSkipsAnalyzedAndReappearsOnChange) {
    CMetadataStore store;
    CHECK(OpenStore(store));
    const MediaRecord a = SeedMedia(store, "/m/w1.jpg", 111, 1700000000);
    SeedMedia(store, "/m/w2.jpg", 222, 1700000100);
    long long total = 0;
    auto work = store.ListAiWork("faces@1.0", 0, "", 100, total);
    CHECK_EQ(work.size(), static_cast<size_t>(2));
    CHECK_EQ(total, static_cast<long long>(2));

    std::string error;
    CHECK(store.ReplaceAiResults(a.path, "faces@1.0", true, {Item("object", "cat")}, {},
                                 a.size, a.mtime, error));
    work = store.ListAiWork("faces@1.0", 0, "", 100, total);
    CHECK_EQ(work.size(), static_cast<size_t>(1));
    CHECK_EQ(work[0].record.path, std::string("/m/w2.jpg"));
    CHECK_EQ(total, static_cast<long long>(1));

    // 文件被替换（size/mtime 变）→ 重新出现在待分析清单
    MediaRecord changed = a;
    changed.size = 999;
    changed.mtime = 1800000000;
    store.UpsertMedia(changed);
    work = store.ListAiWork("faces@1.0", 0, "", 100, total);
    CHECK_EQ(total, static_cast<long long>(2));

    // 不传 model：全部返回（只是浏览）
    work = store.ListAiWork("", 0, "", 100, total);
    CHECK_EQ(total, static_cast<long long>(2));

    // since 过滤 + keyset 分页
    work = store.ListAiWork("", 1800000000, "", 100, total);
    CHECK_EQ(total, static_cast<long long>(1));
    work = store.ListAiWork("", 0, "/m/w1.jpg", 100, total);
    CHECK_EQ(total, static_cast<long long>(1));
    CHECK_EQ(work[0].record.path, std::string("/m/w2.jpg"));
    store.Close();
}

TEST_CASE(Ai_StatsAndClear) {
    CMetadataStore store;
    CHECK(OpenStore(store));
    const MediaRecord a = SeedMedia(store, "/m/s1.jpg", 10, 1700000000);
    const MediaRecord b = SeedMedia(store, "/m/s2.jpg", 20, 1700000000);
    std::string error;
    CHECK(store.ReplaceAiResults(a.path, "faces@1.0", true, {Item("object", "cat")}, {},
                                 a.size, a.mtime, error));
    CHECK(store.ReplaceAiResults(b.path, "faces@1.0", true, {Item("object", "dog")}, {},
                                 b.size, b.mtime, error));
    auto stats = store.AiStats();
    CHECK_EQ(stats.size(), static_cast<size_t>(1));
    CHECK_EQ(stats[0].model, std::string("faces@1.0"));
    CHECK_EQ(stats[0].analyzed, static_cast<long long>(2));
    CHECK_EQ(stats[0].stale, static_cast<long long>(0));

    // 一个文件被替换 → stale=1
    MediaRecord changed = b;
    changed.size = 21;
    changed.mtime = 1700000999;
    store.UpsertMedia(changed);
    stats = store.AiStats();
    CHECK_EQ(stats[0].analyzed, static_cast<long long>(1));
    CHECK_EQ(stats[0].stale, static_cast<long long>(1));

    // 清理后统计消失
    CHECK(store.ClearAiResults(a.path, "faces@1.0"));
    CHECK(store.ClearAiResults(b.path, ""));
    CHECK(store.AiStats().empty());
    CHECK(store.AiLabelsFor({a.path}).empty());
    store.Close();
}

TEST_CASE(Ai_RejectsUnknownMedia) {
    CMetadataStore store;
    CHECK(OpenStore(store));
    std::string error;
    CHECK(!store.ReplaceAiResults("/m/nope.jpg", "faces@1.0", true,
                                  {Item("object", "cat")}, {}, 1, 1, error));
    CHECK_CONTAINS(error, "文件不存在");
    store.Close();
}

/*==================== 相册自动归档（YYYY/MM + 重名处理）====================*/

TEST_CASE(Media_DateSubdir_FromTimestamp) {
    // 用本地时间构造期望值，避免依赖时区
    const int64_t ts = 1792459800;                 // 2026-10-20 09:30:00 本地
    std::time_t t = static_cast<std::time_t>(ts);
    std::tm tm{};
    localtime_r(&t, &tm);
    char expect[16] = {0};
    std::snprintf(expect, sizeof(expect), "%04d/%02d", tm.tm_year + 1900, tm.tm_mon + 1);
    CHECK_EQ(CMediaLibrary::DateSubdir(ts), std::string(expect));
    // 0 / 负数用当前时间兜底（不崩溃、格式正确）
    const std::string nowDir = CMediaLibrary::DateSubdir(0);
    CHECK_EQ(nowDir.size(), static_cast<size_t>(7));
    CHECK_EQ(nowDir[4], '/');
}

TEST_CASE(Media_UniqueName_AvoidsCollision) {
    const std::string dir = "/tmp/linas_test_unique";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    // 目录为空 → 原名
    CHECK_EQ(CMediaLibrary::UniqueName(dir, "a.jpg"), std::string("a.jpg"));
    { std::ofstream out(dir + "/a.jpg"); out << "1"; }
    CHECK_EQ(CMediaLibrary::UniqueName(dir, "a.jpg"), std::string("a-2.jpg"));
    { std::ofstream out(dir + "/a-2.jpg"); out << "2"; }
    CHECK_EQ(CMediaLibrary::UniqueName(dir, "a.jpg"), std::string("a-3.jpg"));
    // 无扩展名 / 多点文件名
    { std::ofstream out(dir + "/v1.2.mov"); out << "x"; }
    CHECK_EQ(CMediaLibrary::UniqueName(dir, "v1.2.mov"), std::string("v1.2-2.mov"));
    { std::ofstream out(dir + "/noext"); out << "x"; }
    CHECK_EQ(CMediaLibrary::UniqueName(dir, "noext"), std::string("noext-2"));
    fs::remove_all(dir, ec);
}

/*==================== 数据库维护与诊断 ====================*/

TEST_CASE(Media_DatabaseMaintenance) {
    const std::string thumb = "/tmp/linas_test_maintenance_thumb.jpg";
    std::error_code ec;
    fs::remove(thumb, ec);
    {
        CMetadataStore store;
        CHECK(OpenStore(store));

        MediaRecord rec = MakeRecord("/tmp/linas_test_maintenance.jpg", "maintenance.jpg");
        rec.thumb = thumb;
        CHECK(store.UpsertMedia(rec));

        long long checked = 0;
        CHECK(store.CountMissingThumbs(checked) == 1);   // 缩略图不存在
        CHECK(checked == 1);

        { std::ofstream out(thumb); out << "thumb"; }
        checked = 0;
        CHECK(store.CountMissingThumbs(checked) == 0);
        CHECK(checked == 1);

        const auto d = store.Diagnostics(true);
        CHECK(d.sqlite);
        CHECK(d.quickCheck == "ok");
        CHECK(d.pageCount > 0);
        CHECK(d.fileBytes > 0);
        CHECK(d.journalMode == "wal");

        std::string error;
        CHECK(store.Optimize(error));
        CHECK(error.empty());
        CHECK(store.Vacuum(error));
        CHECK(error.empty());
    }
    fs::remove(thumb, ec);
    fs::remove("/tmp/linas_test_media.db", ec);
    fs::remove("/tmp/linas_test_media.db-wal", ec);
    fs::remove("/tmp/linas_test_media.db-shm", ec);
}

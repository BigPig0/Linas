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
#include "metadata.h"
#include "remux.h"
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

TEST_CASE(Media_FavoriteAddListRemove) {
    CMetadataStore store;
    CHECK(OpenStore(store));
    CHECK(store.UpsertMedia(MakeRecord("/m/a.jpg", "a.jpg")));
    CHECK(store.UpsertMedia(MakeRecord("/m/b.jpg", "b.jpg")));
    CHECK(store.FavoritePaths().empty());

    CHECK(store.SetFavorite("/m/a.jpg", true));
    auto favorites = store.FavoritePaths();
    CHECK_EQ(favorites.size(), static_cast<size_t>(1));
    CHECK(favorites.count("/m/a.jpg") == 1);

    CHECK(store.SetFavorite("/m/a.jpg", true));       // 幂等（REPLACE）
    CHECK_EQ(store.FavoritePaths().size(), static_cast<size_t>(1));

    CHECK(store.SetFavorite("/m/a.jpg", false));
    CHECK(store.FavoritePaths().empty());
    store.Close();
}

TEST_CASE(Media_FavoriteFilterQuery) {
    CMetadataStore store;
    CHECK(OpenStore(store));
    CHECK(store.UpsertMedia(MakeRecord("/m/a.jpg", "a.jpg")));
    CHECK(store.UpsertMedia(MakeRecord("/m/b.jpg", "b.jpg")));
    CHECK(store.SetFavorite("/m/a.jpg", true));

    CMetadataStore::Query onlyFav;
    onlyFav.favorite = 1;
    CHECK_EQ(store.CountMedia(onlyFav), static_cast<long long>(1));
    const auto favs = store.QueryMedia(onlyFav, 10, 0);
    CHECK_EQ(favs.size(), static_cast<size_t>(1));
    CHECK_EQ(favs[0].path, std::string("/m/a.jpg"));

    CMetadataStore::Query notFav;
    notFav.favorite = 0;
    CHECK_EQ(store.CountMedia(notFav), static_cast<long long>(1));
    store.Close();
}

TEST_CASE(Media_TagsSetReplaceClear) {
    CMetadataStore store;
    CHECK(OpenStore(store));
    CHECK(store.UpsertMedia(MakeRecord("/m/a.jpg", "a.jpg")));
    CHECK(store.SetTags("/m/a.jpg", {"风景", "2026"}));

    auto tags = store.TagsFor({"/m/a.jpg"});
    CHECK_EQ(tags["/m/a.jpg"].size(), static_cast<size_t>(2));
    auto all = store.AllTags();
    CHECK_EQ(all["风景"], static_cast<long long>(1));
    CHECK_EQ(all["2026"], static_cast<long long>(1));

    // 替换：旧标签消失
    CHECK(store.SetTags("/m/a.jpg", {"人物"}));
    tags = store.TagsFor({"/m/a.jpg"});
    CHECK_EQ(tags["/m/a.jpg"].size(), static_cast<size_t>(1));
    CHECK_EQ(tags["/m/a.jpg"][0], std::string("人物"));
    CHECK(store.AllTags().count("风景") == 0);

    // 清除
    CHECK(store.SetTags("/m/a.jpg", {}));
    CHECK(store.TagsFor({"/m/a.jpg"}).empty());
    CHECK(store.AllTags().empty());
    store.Close();
}

TEST_CASE(Media_TagsFilterAndBlankIgnored) {
    CMetadataStore store;
    CHECK(OpenStore(store));
    CHECK(store.UpsertMedia(MakeRecord("/m/a.jpg", "a.jpg")));
    CHECK(store.UpsertMedia(MakeRecord("/m/b.jpg", "b.jpg")));
    CHECK(store.SetTags("/m/a.jpg", {"x"}));
    CHECK(store.SetTags("/m/b.jpg", {"y"}));
    // 空白标签被忽略
    CHECK(store.SetTags("/m/b.jpg", {"", "   ", " y "}));
    const auto tags = store.TagsFor({"/m/a.jpg", "/m/b.jpg"});
    CHECK_EQ(tags.at("/m/a.jpg").size(), static_cast<size_t>(1));
    CHECK_EQ(tags.at("/m/b.jpg").size(), static_cast<size_t>(1));
    CHECK_EQ(tags.at("/m/b.jpg")[0], std::string("y"));   // 已 trim

    CMetadataStore::Query byTag;
    byTag.tag = "x";
    CHECK_EQ(store.CountMedia(byTag), static_cast<long long>(1));
    byTag.tag = "nope";
    CHECK_EQ(store.CountMedia(byTag), static_cast<long long>(0));
    store.Close();
}

TEST_CASE(Media_TagsBatchLookupEmpty) {
    CMetadataStore store;
    CHECK(OpenStore(store));
    CHECK(store.TagsFor({}).empty());                  // 空集合不查库
    CHECK(store.SetTags("/m/x.jpg", {"t"}));           // 未入库的 path 也允许（调用方负责校验）
    CHECK_EQ(store.TagsFor({"/m/x.jpg"}).at("/m/x.jpg").size(), static_cast<size_t>(1));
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

/**
 * 影视库路径解析单元测试（不依赖文件系统，纯字符串逻辑）。
 *
 * 用例全部取自真实库的命名习惯：中文片名 + 发布组标记 + 第N季/第N集。
 */
#include "test_framework.h"

#include <chrono>
#include <cmath>
#include <filesystem>
#include <thread>

#include "scraper.h"
#include "video_parser.h"

using namespace linas;
namespace fs = std::filesystem;

TEST_CASE(Video_Movie_ChineseTitleWithReleaseTags) {
    const VideoInfo info = ParseVideoPath("/videos/movie",
                                          "/videos/movie/白蛇：缘起.BD.1080p.国语中英双字.mkv");
    CHECK(!info.isEpisode);
    CHECK_EQ(info.title, std::string("白蛇：缘起"));
    CHECK_EQ(info.year, 0);
}

TEST_CASE(Video_Movie_BracketedChineseName) {
    const VideoInfo info = ParseVideoPath(
        "/videos/movie",
        "/videos/movie/[阿丽塔：战斗天使].Alita.Battle.Angel.2019.UHD.BluRay.2160p.x265-10bit/"
        "Alita.Battle.Angel.2019.mkv");
    CHECK(!info.isEpisode);
    CHECK_EQ(info.title, std::string("阿丽塔：战斗天使"));
    CHECK_EQ(info.year, 2019);
}

TEST_CASE(Video_Movie_ChinesePrefixWithYearInsideName) {
    const VideoInfo info = ParseVideoPath(
        "/videos/movie",
        "/videos/movie/变相怪杰2：面具之子.特效中英字幕.V2.Son.of.The.Mask.2005.BD1080P.x264.mkv");
    CHECK(!info.isEpisode);
    CHECK_EQ(info.title, std::string("变相怪杰2：面具之子"));
    CHECK_EQ(info.year, 2005);
}

TEST_CASE(Video_Movie_EnglishDottedName) {
    const VideoInfo info = ParseVideoPath(
        "/videos/movie",
        "/videos/movie/The.Wandering.Earth.2019.CHINESE.1080p.BluRay/"
        "The.Wandering.Earth.2019.1080p.mkv");
    CHECK(!info.isEpisode);
    CHECK_EQ(info.title, std::string("The Wandering Earth"));
    CHECK_EQ(info.year, 2019);
}

TEST_CASE(Video_Movie_FileAtRootWithoutYear) {
    const VideoInfo info = ParseVideoPath("/videos/Videos",
                                          "/videos/Videos/My.Trip.2020.1080p.WEB-DL.mp4");
    CHECK(!info.isEpisode);
    CHECK_EQ(info.title, std::string("My Trip"));
    CHECK_EQ(info.year, 2020);
}

TEST_CASE(Video_Movie_ParentFolderYear) {
    const VideoInfo info = ParseVideoPath("/videos/movie",
                                          "/videos/movie/阿凡达 (2009)/阿凡达.mkv");
    CHECK(!info.isEpisode);
    CHECK_EQ(info.title, std::string("阿凡达"));
    CHECK_EQ(info.year, 2009);
}

TEST_CASE(Video_Episode_SeriesNameFromFile) {
    // 目录带宣传后缀，文件名里集号之前才是干净剧名
    VideoInfo info = ParseVideoPath(
        "/videos/cartorn",
        "/videos/cartorn/海尔兄弟20周年纪念版（全集） Haier.Brothers.20th.1080P/"
        "[WEBHD.co]海尔兄弟20周年纪念版第064集 Haier.Brothers.20th.EP064.mp4");
    CHECK(info.isEpisode);
    CHECK_EQ(info.seriesName, std::string("海尔兄弟"));
    CHECK_EQ(info.episode, 64);

    info = ParseVideoPath(
        "/videos/cartorn",
        "/videos/cartorn/Tom.and.Jerry.The.Golden.Collection.Volume.One.1940-1948/"
        "Tom.and.Jerry.EP01.Puss.Gets.the.Boot.1940.mkv");
    CHECK(info.isEpisode);
    CHECK_EQ(info.seriesName, std::string("Tom and Jerry"));
    CHECK_EQ(info.episode, 1);

    info = ParseVideoPath(
        "/videos/cartorn",
        "/videos/cartorn/迪迦奥特曼（国日双语）（52集全+剧场版+OV）1080P/"
        "第15集-梦幻疾走1080P.mkv");
    CHECK(info.isEpisode);
    CHECK_EQ(info.seriesName, std::string("迪迦奥特曼"));
    CHECK_EQ(info.episode, 15);

    info = ParseVideoPath(
        "/videos/film",
        "/videos/film/BBC纪录片-蓝色星球.SE1-2.H265.1080P/SE01/"
        "蓝色星球.SE01.01蓝色星球.mkv");
    CHECK(info.isEpisode);
    CHECK_EQ(info.seriesName, std::string("蓝色星球"));
    CHECK_EQ(info.season, 1);
    CHECK_EQ(info.episode, 1);
}

TEST_CASE(Video_Movie_RootBracketTitle) {
    const VideoInfo info = ParseVideoPath(
        "/videos/cartorn",
        "/videos/cartorn/【晨曦制作&滴彩制作组】【捷德奥特曼】【剧场版-心意相通吧!!】"
        "【2in1】【BDrip】【1080P】【HEVC Main10P FLACx3 MKV】.mkv");
    CHECK(!info.isEpisode);
    CHECK_EQ(info.title, std::string("捷德奥特曼 - 剧场版-心意相通吧!!"));
}

TEST_CASE(Video_Movie_BookTitleWithLanguageTag) {
    const VideoInfo info = ParseVideoPath(
        "/videos", "/videos/《赌侠II之上海滩赌圣 [国语]》720p.HDTV中文字幕.mp4");
    CHECK(!info.isEpisode);
    CHECK_EQ(info.title, std::string("赌侠II之上海滩赌圣"));
}

TEST_CASE(Video_Movie_FolderWithYearParen) {
    const VideoInfo info = ParseVideoPath(
        "/videos", "/videos/Movie (2019)/Movie.2019.1080p.mp4");
    CHECK(!info.isEpisode);
    CHECK_EQ(info.title, std::string("Movie"));
    CHECK_EQ(info.year, 2019);
}

TEST_CASE(Video_Movie_VariantTitles) {
    VideoInfo info = ParseVideoPath(
        "/videos/cartorn",
        "/videos/cartorn/捷德奥特曼【中日双字幕】【BDrip】【1080P】/"
        "【晨曦制作&滴彩制作组】【捷德奥特曼】【奥特胶囊导航01】"
        "【中日双字幕】【BDrip】【1080P】.mkv");
    CHECK(!info.isEpisode);
    CHECK_EQ(info.title, std::string("捷德奥特曼 - 奥特胶囊导航01"));

    info = ParseVideoPath(
        "/videos/cartorn",
        "/videos/cartorn/迪迦奥特曼（国日双语）（52集全+剧场版+OV）1080P/"
        "【蓝色狂想制作】迪迦奥特曼OV：远古复苏的巨人1080P.mkv");
    CHECK(!info.isEpisode);
    CHECK_EQ(info.title, std::string("迪迦奥特曼 - OV：远古复苏的巨人"));

    // 正常的方括号中文片名不受影响
    info = ParseVideoPath(
        "/videos/movie",
        "/videos/movie/[阿丽塔：战斗天使].Alita.Battle.Angel.2019.UHD/"
        "Alita.Battle.Angel.2019.mkv");
    CHECK(!info.isEpisode);
    CHECK_EQ(info.title, std::string("阿丽塔：战斗天使"));
}

TEST_CASE(Video_Episode_BracketNumber) {
    const VideoInfo info = ParseVideoPath(
        "/videos/cartorn",
        "/videos/cartorn/小糊涂神/[央视][小糊涂神][08][sub_cn].rmvb");
    CHECK(info.isEpisode);
    CHECK_EQ(info.seriesName, std::string("小糊涂神"));
    CHECK_EQ(info.episode, 8);
    CHECK_EQ(info.season, 1);
}

TEST_CASE(Video_Episode_FullWidthBracket) {
    const VideoInfo info = ParseVideoPath(
        "/videos/cartorn",
        "/videos/cartorn/捷德奥特曼【中日双字幕】【BDrip】【1080P】【HEVC Main10P FLAC】【MKV】/"
        "【晨曦制作&滴彩制作组】【捷德奥特曼】【11】【捷德的身份】"
        "【中日双字幕】【BDrip】【1080P】【HEVC Main10P FLAC】【MKV】.mkv");
    CHECK(info.isEpisode);
    CHECK_EQ(info.seriesName, std::string("捷德奥特曼"));
    CHECK_EQ(info.episode, 11);
}

TEST_CASE(Video_Episode_ParentEcho) {
    const VideoInfo info = ParseVideoPath(
        "/videos/cartorn",
        "/videos/cartorn/霹雳兵燹之刀戟戡魔录Ⅱ/【PL38】霹雳兵燹之刀戟戡魔录Ⅱ05.rmvb");
    CHECK(info.isEpisode);
    CHECK_EQ(info.seriesName, std::string("霹雳兵燹之刀戟戡魔录Ⅱ"));
    CHECK_EQ(info.episode, 5);
}

TEST_CASE(Video_Episode_SeasonFolderSE) {
    const VideoInfo info = ParseVideoPath(
        "/videos/film",
        "/videos/film/BBC地球脉动.H265.4K.1-2季.非凡科技影视小组/SE01/"
        "地球脉动.H265.1080P.国语音频.SE01.02.mkv");
    CHECK(info.isEpisode);
    CHECK_EQ(info.season, 1);
    CHECK_EQ(info.episode, 2);
    CHECK_EQ(info.seriesName, std::string("地球脉动"));
}

TEST_CASE(Video_Movie_YearBracketNotEpisode) {
    const VideoInfo info = ParseVideoPath(
        "/videos/movie", "/videos/movie/Movie.[2020].1080p.BluRay.mkv");
    CHECK(!info.isEpisode);
}

TEST_CASE(Video_Movie_SequelNumberNotEpisode) {
    const VideoInfo info = ParseVideoPath(
        "/videos/movie", "/videos/movie/流浪地球2/流浪地球2.2023.2160p.mkv");
    CHECK(!info.isEpisode);
    CHECK_EQ(info.title, std::string("流浪地球2"));
}

TEST_CASE(Video_Episode_ChineseSeasonEpisode) {
    const VideoInfo info = ParseVideoPath(
        "/videos/tv", "/videos/tv/生活大爆炸/第1季/生活大爆炸第1季第10集.mkv");
    CHECK(info.isEpisode);
    CHECK_EQ(info.seriesName, std::string("生活大爆炸"));
    CHECK_EQ(info.season, 1);
    CHECK_EQ(info.episode, 10);
}

TEST_CASE(Video_Episode_SxxExx) {
    const VideoInfo info = ParseVideoPath("/videos/tv",
                                          "/videos/tv/Show/Season 01/S01E02.mkv");
    CHECK(info.isEpisode);
    CHECK_EQ(info.seriesName, std::string("Show"));
    CHECK_EQ(info.season, 1);
    CHECK_EQ(info.episode, 2);
}

TEST_CASE(Video_Episode_SeasonDirAndNxM) {
    const VideoInfo info = ParseVideoPath("/videos/tv",
                                          "/videos/tv/Show/Season 2/Show - 2x05.mkv");
    CHECK(info.isEpisode);
    CHECK_EQ(info.season, 2);
    CHECK_EQ(info.episode, 5);
}

TEST_CASE(Video_Episode_ChineseSeasonDirBareEpisode) {
    const VideoInfo info = ParseVideoPath("/videos/tv",
                                          "/videos/tv/某剧/第2季/第03集.mkv");
    CHECK(info.isEpisode);
    CHECK_EQ(info.seriesName, std::string("某剧"));
    CHECK_EQ(info.season, 2);
    CHECK_EQ(info.episode, 3);
}

TEST_CASE(Video_Episode_DefaultSeasonWhenMissing) {
    const VideoInfo info = ParseVideoPath("/videos/tv", "/videos/tv/Series/EP07.mkv");
    CHECK(info.isEpisode);
    CHECK_EQ(info.season, 1);                 // 未标季时归入第 1 季
    CHECK_EQ(info.episode, 7);
}

TEST_CASE(Video_Movie_ResolutionNotMistakenForEpisode) {
    // 1280x720 里的 "80x720" 不能被当成 第80季第720集
    const VideoInfo info = ParseVideoPath(
        "/videos/movie",
        "/videos/movie/变态假面.Hentai Kamen.2013.Chi.1280x720.深夜剧バー.字幕组.mkv");
    CHECK(!info.isEpisode);
    CHECK_CONTAINS(info.title, std::string("变态假面"));
    CHECK_EQ(info.year, 2013);
    // 1920x1080 同样
    const VideoInfo info2 = ParseVideoPath("/videos/movie", "/videos/movie/Foo.2020.1920x1080.mkv");
    CHECK(!info2.isEpisode);
    CHECK_EQ(info2.title, std::string("Foo"));
}

TEST_CASE(Video_SeriesKey_Normalized) {
    CHECK_EQ(SeriesKeyOf("生活大爆炸"), std::string("生活大爆炸"));
    CHECK_EQ(SeriesKeyOf("The  Big   Bang"), std::string("the big bang"));
    CHECK_EQ(SeriesKeyOf(" Show.Name "), std::string("show name"));
    CHECK_EQ(SeriesKeyOf(""), std::string(""));
}

TEST_CASE(Video_Extension_Recognised) {
    CHECK(IsVideoExtension(".mkv"));
    CHECK(IsVideoExtension(".MP4"));
    CHECK(IsVideoExtension(".ts"));
    CHECK(IsVideoExtension(".rmvb"));
    CHECK(!IsVideoExtension(".jpg"));
    CHECK(!IsVideoExtension("mkv"));
}

TEST_CASE(Video_Title_NoReleaseTagsLeft) {
    const std::string title = CleanVideoTitle("Movie.2019.2160p.HDR.DTS-HD.MA.x265-GROUP");
    CHECK_EQ(title, std::string("Movie"));
    const std::string chinese = CleanVideoTitle("流浪地球2[HDR+杜比视界][IMAX满屏版][国语]");
    CHECK(!chinese.empty());
    CHECK_CONTAINS(chinese, std::string("流浪地球2"));
}

/*==================== 影视库存储（DB） ====================*/

#include "video_store.h"

namespace {

bool OpenVideo(CVideoStore& store) {
    std::error_code ec;
    const std::string file = "/tmp/linas_test_video.db";
    fs::remove(file, ec);
    fs::remove(file + "-wal", ec);
    fs::remove(file + "-shm", ec);
    DbConfig cfg;
    cfg.backend = DbBackend::Sqlite;
    cfg.file = file;
    return store.Open(cfg);
}

CVideoStore::Item MakeMovie(const std::string& path, const std::string& title, int year) {
    CVideoStore::Item item;
    item.path = path;
    item.root = "/videos/movie";
    item.kind = "movie";
    item.title = title;
    item.year = year;
    item.mtime = 1700000000;
    item.size = 100;
    return item;
}

CVideoStore::Item MakeEpisode(const std::string& path, const std::string& series, int season,
                              int episode) {
    CVideoStore::Item item;
    item.path = path;
    item.root = "/videos/tv";
    item.kind = "episode";
    item.seriesName = series;
    item.seriesKey = SeriesKeyOf(series);
    item.season = season;
    item.episode = episode;
    item.mtime = 1700000000;
    item.size = 200;
    return item;
}

} // namespace

TEST_CASE(VideoStore_UpsertKeepsIdAndListFilters) {
    CVideoStore store;
    CHECK(OpenVideo(store));
    int64_t id = 0;
    CHECK(store.Upsert(MakeMovie("/v/a.mkv", "Alpha", 2019), id));
    int64_t id2 = 0;
    CHECK(store.Upsert(MakeMovie("/v/b.mkv", "Beta", 2021), id2));
    CHECK(store.Upsert(MakeEpisode("/v/s/S01E01.mkv", "Show", 1, 1), id2));
    CHECK(store.Upsert(MakeEpisode("/v/s/S01E02.mkv", "Show", 1, 2), id2));

    // 同一个 path 再写：id 不变、不会重复
    auto again = MakeMovie("/v/a.mkv", "Alpha 2", 2019);
    int64_t sameId = 0;
    CHECK(store.Upsert(again, sameId));
    CHECK_EQ(sameId, id);

    long long total = 0;
    const auto movies = store.List("movie", "", "title", 10, 0, total);
    CHECK_EQ(total, static_cast<long long>(2));
    CHECK_EQ(movies.size(), static_cast<size_t>(2));
    CHECK_EQ(movies[0].title, std::string("Alpha 2"));      // 按标题升序
    CHECK_EQ(store.Count("episode"), static_cast<long long>(2));

    // 搜索
    long long hit = 0;
    store.List("", "show", "title", 10, 0, hit);
    CHECK_EQ(hit, static_cast<long long>(2));
    store.Close();
}

TEST_CASE(VideoStore_SeriesAndEpisodes) {
    CVideoStore store;
    CHECK(OpenVideo(store));
    int64_t id = 0;
    CHECK(store.Upsert(MakeEpisode("/v/s/1.mkv", "生活大爆炸", 1, 1), id));
    CHECK(store.Upsert(MakeEpisode("/v/s/2.mkv", "生活大爆炸", 1, 2), id));
    CHECK(store.Upsert(MakeEpisode("/v/s/3.mkv", "生活大爆炸", 2, 1), id));
    CHECK(store.Upsert(MakeEpisode("/v/o/1.mkv", "Other Show", 1, 1), id));

    const auto series = store.ListSeries("", 10);
    CHECK_EQ(series.size(), static_cast<size_t>(2));
    bool found = false;
    for(const auto& row : series) {
        if(row.seriesName == "生活大爆炸") {
            found = true;
            CHECK_EQ(row.episodeCount, static_cast<int64_t>(3));
            CHECK_EQ(row.seasonCount, 2);
        }
    }
    CHECK(found);

    const auto episodes = store.ListEpisodes(SeriesKeyOf("生活大爆炸"));
    CHECK_EQ(episodes.size(), static_cast<size_t>(3));
    CHECK_EQ(episodes[0].season, 1);
    CHECK_EQ(episodes[0].episode, 1);
    CHECK_EQ(episodes[2].season, 2);                 // 先按季、再按集
    store.Close();
}

TEST_CASE(VideoStore_ProgressAndContinue) {
    CVideoStore store;
    CHECK(OpenVideo(store));
    int64_t a = 0, b = 0;
    CHECK(store.Upsert(MakeMovie("/v/a.mkv", "A", 2020), a));
    CHECK(store.Upsert(MakeMovie("/v/b.mkv", "B", 2021), b));

    // 未看：不在继续观看
    CHECK(store.ListContinue("alice", 10).empty());

    // 看了 5 分钟：进继续观看
    CHECK(store.SetProgress(a, "alice", 300000, 6000000, false));
    auto cont = store.ListContinue("alice", 10);
    CHECK_EQ(cont.size(), static_cast<size_t>(1));
    CHECK_EQ(cont[0].id, a);

    // 别人看不到
    CHECK(store.ListContinue("bob", 10).empty());

    // 刚开播 3 秒：不算"继续"
    CHECK(store.SetProgress(b, "alice", 3000, 6000000, false));
    CHECK_EQ(store.ListContinue("alice", 10).size(), static_cast<size_t>(1));

    // 标记看完：移出继续观看，进度仍可读
    CHECK(store.SetProgress(a, "alice", 6000000, 6000000, true));
    CHECK(store.ListContinue("alice", 10).empty());
    CVideoStore::Progress progress;
    CHECK(store.GetProgress(a, "alice", progress));
    CHECK(progress.watched);
    CHECK_EQ(progress.positionMs, static_cast<int64_t>(6000000));

    // 批量取进度
    const auto all = store.ProgressFor("alice", {a, b});
    CHECK_EQ(all.size(), static_cast<size_t>(2));
    store.Close();
}

TEST_CASE(VideoStore_RemoveMissing) {
    CVideoStore store;
    CHECK(OpenVideo(store));
    int64_t id = 0;
    CHECK(store.Upsert(MakeMovie("/v/keep.mkv", "Keep", 2020), id));
    CHECK(store.Upsert(MakeMovie("/v/gone.mkv", "Gone", 2020), id));
    CHECK_EQ(store.Count("movie"), static_cast<long long>(2));
    // 只见到一个文件 → 另一个被清理
    CHECK_EQ(store.RemoveMissing({"/v/keep.mkv"}), 1);
    CHECK_EQ(store.Count("movie"), static_cast<long long>(1));
    CVideoStore::Item item;
    CHECK(!store.GetByPath("/v/gone.mkv", item));
    CHECK(store.GetByPath("/v/keep.mkv", item));
    store.Close();
}

/*==================== 最近播放 / 剧集联播 ====================*/

TEST_CASE(VideoStore_ListPlayed_OrderAndIncludesWatched) {
    CVideoStore store;
    CHECK(OpenVideo(store));
    int64_t a = 0, b = 0;
    CHECK(store.Upsert(MakeEpisode("/v/s/1.mkv", "Show", 1, 1), a));
    CHECK(store.Upsert(MakeEpisode("/v/s/2.mkv", "Show", 1, 2), b));
    // 未播放：不在最近播放里
    CHECK(store.ListPlayed("alice", 10).empty());

    CHECK(store.SetProgress(a, "alice", 60000, 600000, false));
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    CHECK(store.SetProgress(b, "alice", 600000, 600000, true));      // 看完也算"最近播放"

    // 音乐（kind=audio）即便有播放进度，也不能出现在影视的最近播放/继续观看/最近添加里
    CVideoStore::Item song;
    song.path = "/v/music/a.mp3";
    song.root = "/videos/audios";
    song.kind = "audio";
    song.title = "Song";
    song.artist = "Artist";
    int64_t songId = 0;
    CHECK(store.Upsert(song, songId));
    CHECK(store.SetProgress(songId, "alice", 60000, 300000, false));

    auto played = store.ListPlayed("alice", 10, nullptr, "video");
    CHECK_EQ(played.size(), static_cast<size_t>(2));
    CHECK_EQ(played[0].id, b);                                       // 最近播放的在前
    CHECK_EQ(played[1].id, a);
    for(const auto& item : played)
        CHECK(item.kind != "audio");
    // kind=audio 只看音乐；默认（不传 kind）保持向后兼容，仍然包含音乐
    auto songs = store.ListPlayed("alice", 10, nullptr, "audio");
    CHECK_EQ(songs.size(), static_cast<size_t>(1));
    CHECK_EQ(songs[0].id, songId);
    CHECK_EQ(store.ListPlayed("alice", 10).size(), static_cast<size_t>(3));
    // 别人看不到
    CHECK(store.ListPlayed("bob", 10).empty());
    // 继续观看：kind=video 只含未看完的影视（不含音乐）
    auto cont = store.ListContinue("alice", 10, nullptr, "video");
    CHECK_EQ(cont.size(), static_cast<size_t>(1));
    CHECK_EQ(cont[0].id, a);
    auto contSongs = store.ListContinue("alice", 10, nullptr, "audio");
    CHECK_EQ(contSongs.size(), static_cast<size_t>(1));
    CHECK_EQ(contSongs[0].id, songId);
    CHECK_EQ(store.ListContinue("alice", 10).size(), static_cast<size_t>(2));
    // 最近添加：kind=video 只列影视，kind=audio 只列音乐
    for(const auto& item : store.ListRecent(30, 10, nullptr, "video"))
        CHECK(item.kind != "audio");
    CHECK_EQ(store.ListRecent(30, 10).size(), static_cast<size_t>(3));
    store.Close();
}

TEST_CASE(VideoStore_NextEpisode) {
    CVideoStore store;
    CHECK(OpenVideo(store));
    int64_t e1 = 0, e2 = 0, e3 = 0, other = 0, movie = 0;
    CHECK(store.Upsert(MakeEpisode("/v/s/1.mkv", "Show", 1, 1), e1));
    CHECK(store.Upsert(MakeEpisode("/v/s/2.mkv", "Show", 1, 2), e2));
    CHECK(store.Upsert(MakeEpisode("/v/s/3.mkv", "Show", 2, 1), e3));
    CHECK(store.Upsert(MakeEpisode("/v/o/1.mkv", "Other", 1, 1), other));
    CHECK(store.Upsert(MakeMovie("/v/m/a.mkv", "Movie", 2020), movie));

    int64_t next = 0;
    // 同季内：第 1 集 → 第 2 集
    CHECK(store.NextEpisode(e1, next));
    CHECK_EQ(next, e2);
    // 跨季：第 1 季第 2 集 → 第 2 季第 1 集（不会跳到别的剧）
    CHECK(store.NextEpisode(e2, next));
    CHECK_EQ(next, e3);
    // 最后一集：没有下一集
    CHECK(!store.NextEpisode(e3, next));
    CHECK_EQ(next, static_cast<int64_t>(0));
    // 别的剧只有一集 → 没有下一集（不能跨剧）
    CHECK(!store.NextEpisode(other, next));
    // 电影 → 没有下一集
    CHECK(!store.NextEpisode(movie, next));
    CHECK(!store.NextEpisode(99999, next));                          // 不存在的 id
    store.Close();
}

/*==================== 数据安全：重扫不得破坏刮削/标签 ====================*/

TEST_CASE(VideoStore_RescanKeepsScrapedMetadata) {
    CVideoStore store;
    CHECK(OpenVideo(store));
    int64_t id = 0;
    CHECK(store.Upsert(MakeMovie("/v/scrape.mkv", "标题A", 2019), id));
    // 刮削写入简介/评分/类型/海报
    CHECK(store.SetScraped(id, "tmdb", "标题B", "简介内容", "剧情,动作", 2020, 8.5,
                            "/posters/scrape.jpg"));
    // 重扫：扫描结果里的空字段不得覆盖刮削结果
    CVideoStore::Item rescanned = MakeMovie("/v/scrape.mkv", "标题A", 2019);
    rescanned.title = "标题A";                 // 文件名解析出的标题
    CHECK(store.Upsert(rescanned, id));
    CVideoStore::Item after;
    CHECK(store.Get(id, after));
    CHECK_EQ(after.plot, std::string("简介内容"));
    CHECK_EQ(after.genres, std::string("剧情,动作"));
    CHECK_EQ(after.poster, std::string("/posters/scrape.jpg"));
    CHECK_EQ(after.title, std::string("标题B"));
    CHECK_EQ(after.year, 2020);
    store.Close();
}

TEST_CASE(VideoStore_RescanKeepsAudioTags) {
    CVideoStore store;
    CHECK(OpenVideo(store));
    int64_t id = 0;
    CVideoStore::Item item;
    item.path = "/v/a.mp3";
    item.root = "/videos/audios";
    item.kind = "audio";
    item.title = "歌名";
    item.artist = "歌手";
    item.album = "专辑";
    item.trackNo = 3;
    CHECK(store.Upsert(item, id));
    // 再次 Upsert（扫描结果没有标签）不得清掉已有标签
    CVideoStore::Item plain;
    plain.path = "/v/a.mp3";
    plain.root = "/videos/audios";
    plain.kind = "audio";
    plain.title = "歌名";
    CHECK(store.Upsert(plain, id));
    CVideoStore::Item after;
    CHECK(store.Get(id, after));
    CHECK_EQ(after.artist, std::string("歌手"));
    CHECK_EQ(after.album, std::string("专辑"));
    CHECK_EQ(after.trackNo, 3);
    store.Close();
}

TEST_CASE(VideoStore_AudioGroupsIncludeUntagged) {
    CVideoStore store;
    CHECK(OpenVideo(store));
    int64_t id = 0;
    CVideoStore::Item song;
    song.path = "/v/tagged.mp3";
    song.root = "/videos/audios";
    song.kind = "audio";
    song.title = "有标签";
    song.artist = "歌手";
    song.album = "专辑";
    CHECK(store.Upsert(song, id));
    CVideoStore::Item loose;
    loose.path = "/v/loose.mp3";
    loose.root = "/videos/audios";
    loose.kind = "audio";
    loose.title = "未打标签";
    CHECK(store.Upsert(loose, id));
    // 未打标签的曲目要单独出现在分组列表里（否则专辑/歌手视图完全看不到）
    const auto albums = store.ListAudioGroups("album", 200);
    long long untaggedCount = 0;
    bool tagged = false;
    for(const auto& g : albums) {
        if(g.key == "专辑")
            tagged = true;
        if(g.key == CVideoStore::kUntaggedAudioKey)
            untaggedCount = g.trackCount;
    }
    CHECK(tagged);
    CHECK_EQ(untaggedCount, 1);
    const auto artists = store.ListAudioGroups("artist", 200);
    CHECK_EQ(artists.back().key, std::string(CVideoStore::kUntaggedAudioKey));
    CHECK_EQ(artists.back().trackCount, 1);
    // 用占位键过滤 = 取未打标签的曲目
    long long total = 0;
    const auto rows = store.List("audio", "", "title", 50, 0, total,
                                 CVideoStore::kUntaggedAudioKey);
    CHECK_EQ(total, 1);
    CHECK_EQ(rows.size(), std::size_t(1));
    CHECK_EQ(rows[0].title, std::string("未打标签"));
    // 分组封面必须取「有海报」的条目（FirstCoverId），而不是分组内第一条
    CVideoStore::Item covered;
    covered.path = "/v/cover.mp3";
    covered.root = "/videos/audios";
    covered.kind = "audio";
    covered.title = "带封面";
    covered.poster = "/posters/a-9.jpg";
    CHECK(store.Upsert(covered, id));
    CHECK_EQ(store.FirstCoverId(CVideoStore::kUntaggedAudioKey, "", nullptr), id);
    CHECK_EQ(store.FirstCoverId("专辑", "", nullptr), (int64_t)0);
    CHECK_EQ(store.FirstCoverId("", "歌手", nullptr), (int64_t)0);
    store.Close();
}

TEST_CASE(VideoStore_RemoveMissingKeepsProtectedRoots) {
    CVideoStore store;
    CHECK(OpenVideo(store));
    int64_t a = 0, b = 0;
    CHECK(store.Upsert(MakeMovie("/v/keep.mkv", "Keep", 2020), a));
    CHECK(store.Upsert(MakeMovie("/v/gone.mkv", "Gone", 2020), b));
    // "/videos/movie" 根未扫全 → 其条目必须保留
    const int removed = store.RemoveMissing({}, {"/videos/movie"});
    CHECK_EQ(removed, 0);
    CVideoStore::Item kept;
    CHECK(store.Get(a, kept));
    CHECK_EQ(kept.title, std::string("Keep"));
    // 不保护时才会被清理（两条同根）
    CHECK_EQ(store.RemoveMissing({}, {}), 2);
    store.Close();
}

TEST_CASE(VideoStore_ListLimitClampedTo500) {
    CVideoStore store;
    CHECK(OpenVideo(store));
    long long total = 0;
    // limit>500 应截断到 500（原先会静默变成 60）
    auto items = store.List("", "", "name_asc", 5000, 0, total);
    CHECK(items.size() <= static_cast<size_t>(500));
    store.Close();
}

TEST_CASE(Metadata_TmdbTokenPreferredOverApiKey) {
    CVideoScraper::Config config;
    config.provider = "tmdb";
    config.tmdbApiBase = "https://api.themoviedb.org/3";
    config.tmdbAccessToken = "token-123";
    config.tmdbApiKey = "key-456";
    config.tmdbLanguage = "zh-CN";
    ScrapeQuery query;
    query.title = "Dune";
    query.year = 2021;
    CVideoScraper::Request request;
    std::string error;
    CHECK(CVideoScraper::BuildSearchRequest(config, query, request, error));
    CHECK(error.empty());
    CHECK(request.url.find("api_key=") == std::string::npos);
    CHECK(request.authorization == "Bearer token-123");
}

TEST_CASE(Metadata_TmdbApiKeyFallback) {
    CVideoScraper::Config config;
    config.provider = "tmdb";
    config.tmdbApiBase = "https://api.themoviedb.org/3";
    config.tmdbApiKey = "key-456";
    config.tmdbLanguage = "zh-CN";
    ScrapeQuery query;
    query.title = "Dune";
    CVideoScraper::Request request;
    std::string error;
    CHECK(CVideoScraper::BuildSearchRequest(config, query, request, error));
    CHECK(request.authorization.empty());
    CHECK(request.url.find("api_key=key-456") != std::string::npos);
}

TEST_CASE(Metadata_TmdbYearOnlyForAsciiTitle) {
    CVideoScraper::Config config;
    config.provider = "tmdb";
    config.tmdbApiBase = "https://api.themoviedb.org/3";
    config.tmdbAccessToken = "token";
    ScrapeQuery query;
    query.title = "小糊涂神";
    query.year = 1986;
    CVideoScraper::Request request;
    std::string error;
    CHECK(CVideoScraper::BuildSearchRequest(config, query, request, error));
    CHECK(request.url.find("year=") == std::string::npos);

    query.title = "WALL-E";
    query.year = 2008;
    CHECK(CVideoScraper::BuildSearchRequest(config, query, request, error));
    CHECK(request.url.find("year=2008") != std::string::npos);
}

TEST_CASE(Metadata_TmdbSearchPicksBestMatch) {
    CVideoScraper::Config config;
    config.provider = "tmdb";
    config.tmdbApiBase = "https://api.themoviedb.org/3";
    config.tmdbAccessToken = "token";
    config.tmdbLanguage = "zh-CN";
    ScrapeQuery query;
    query.title = "小糊涂神";
    ScrapeData data;
    std::string secondUrl;
    std::string error;
    const std::string body = R"({"results":[
        {"id":111,"title":"糊涂妙贼小神偷","release_date":"1986-01-01","vote_count":5,
         "overview":"","poster_path":"/wrong.jpg"},
        {"id":222,"title":"小糊涂神","release_date":"1995-01-01","vote_count":50,
         "overview":"正确的简介","poster_path":"/right.jpg"}
    ]})";
    CHECK(CVideoScraper::ParseSearchResponse(config, query, body, data, secondUrl, error));
    CHECK_EQ(data.title, std::string("小糊涂神"));
    CHECK(secondUrl.find("/movie/222") != std::string::npos);
}

TEST_CASE(Metadata_TmdbManualCandidatesAndDetailRequest) {
    CVideoScraper::Config config;
    config.provider = "tmdb";
    config.tmdbApiBase = "https://api.themoviedb.org/3";
    config.tmdbImageBase = "https://image.tmdb.org/t/p";
    config.tmdbAccessToken = "token";
    config.tmdbLanguage = "zh-CN";

    const std::string movieBody = R"({"results":[
        {"id":424242,"title":"Mock 电影","original_title":"Mock Movie",
         "release_date":"2019-05-01","overview":"简介","vote_average":8.2,
         "poster_path":"/p.jpg"},
        {"id":0,"title":"无效"}
    ]})";
    std::vector<ScrapeCandidate> list;
    std::string error;
    CHECK(CVideoScraper::ParseSearchCandidates(config, false, movieBody, list, error));
    CHECK_EQ(list.size(), std::size_t(1));
    CHECK_EQ(list[0].id, 424242);
    CHECK_EQ(list[0].title, std::string("Mock 电影"));
    CHECK_EQ(list[0].originalTitle, std::string("Mock Movie"));
    CHECK_EQ(list[0].year, 2019);
    CHECK(std::abs(list[0].rating - 8.2) < 0.001);
    CHECK(list[0].posterUrl.find("/w500/p.jpg") != std::string::npos);

    const std::string tvBody = R"({"results":[
        {"id":434343,"name":"Mock 剧集","original_name":"Mock Show",
         "first_air_date":"2020-03-01","vote_average":7.9}
    ]})";
    list.clear();
    CHECK(CVideoScraper::ParseSearchCandidates(config, true, tvBody, list, error));
    CHECK_EQ(list.size(), std::size_t(1));
    CHECK_EQ(list[0].id, 434343);
    CHECK_EQ(list[0].year, 2020);

    std::string url;
    std::string authorization;
    CHECK(CVideoScraper::BuildDetailRequest(config, 222, false, url, authorization, error));
    CHECK(url.find("/movie/222") != std::string::npos);
    CHECK(authorization == "Bearer token");
    CHECK(CVideoScraper::BuildDetailRequest(config, 333, true, url, authorization, error));
    CHECK(url.find("/tv/333") != std::string::npos);

    config.tmdbAccessToken.clear();
    config.tmdbApiKey = "key-456";
    CHECK(CVideoScraper::BuildDetailRequest(config, 222, false, url, authorization, error));
    CHECK(authorization.empty());
    CHECK(url.find("api_key=key-456") != std::string::npos);

    CHECK(!CVideoScraper::BuildDetailRequest(config, 0, false, url, authorization, error));
    CHECK(!error.empty());
}

TEST_CASE(Metadata_TmdbSearchSuffixedFolderName) {
    CVideoScraper::Config config;
    config.provider = "tmdb";
    config.tmdbApiBase = "https://api.themoviedb.org/3";
    config.tmdbAccessToken = "token";
    ScrapeQuery query;
    query.title = "海尔兄弟20周年纪念版（全集） Haier Brothers 20th";
    query.isSeries = true;
    ScrapeData data;
    std::string secondUrl;
    std::string error;
    const std::string body = R"({"results":[
        {"id":999,"name":"海尔兄弟","first_air_date":"1995-01-01","vote_count":100}
    ]})";
    CHECK(CVideoScraper::ParseSearchResponse(config, query, body, data, secondUrl, error));
    CHECK_EQ(data.title, std::string("海尔兄弟"));
    CHECK(secondUrl.find("/tv/999") != std::string::npos);
}

TEST_CASE(Metadata_TmdbSearchMatchesOriginalName) {
    CVideoScraper::Config config;
    config.provider = "tmdb";
    config.tmdbApiBase = "https://api.themoviedb.org/3";
    config.tmdbAccessToken = "token";
    ScrapeQuery query;
    query.title = "Blue Planet II";
    query.isSeries = true;
    ScrapeData data;
    std::string secondUrl;
    std::string error;
    const std::string body = R"({"results":[
        {"id":777,"name":"蓝色星球II","original_name":"Blue Planet II",
         "first_air_date":"2017-10-29","vote_count":200}
    ]})";
    CHECK(CVideoScraper::ParseSearchResponse(config, query, body, data, secondUrl, error));
    CHECK(secondUrl.find("/tv/777") != std::string::npos);
}

TEST_CASE(Metadata_TmdbSearchRejectsWeakMatch) {
    CVideoScraper::Config config;
    config.provider = "tmdb";
    config.tmdbApiBase = "https://api.themoviedb.org/3";
    config.tmdbAccessToken = "token";
    ScrapeQuery query;
    query.title = "小糊涂神";
    ScrapeData data;
    std::string secondUrl;
    std::string error;
    const std::string body = R"({"results":[
        {"id":111,"title":"糊涂妙贼小神偷","release_date":"1986-01-01","vote_count":5}
    ]})";
    CHECK(!CVideoScraper::ParseSearchResponse(config, query, body, data, secondUrl, error));
    CHECK_EQ(error, std::string("未找到匹配条目"));
}

TEST_CASE(Metadata_TmdbSearchPrefersMatchingYear) {
    CVideoScraper::Config config;
    config.provider = "tmdb";
    config.tmdbApiBase = "https://api.themoviedb.org/3";
    config.tmdbAccessToken = "token";
    ScrapeQuery query;
    query.title = "Dune";
    query.year = 2021;
    ScrapeData data;
    std::string secondUrl;
    std::string error;
    const std::string body = R"({"results":[
        {"id":11,"title":"Dune","release_date":"1984-12-14","vote_count":100},
        {"id":22,"title":"Dune","release_date":"2021-10-22","vote_count":80}
    ]})";
    CHECK(CVideoScraper::ParseSearchResponse(config, query, body, data, secondUrl, error));
    CHECK(secondUrl.find("/movie/22") != std::string::npos);
}

TEST_CASE(Metadata_Proxy_AutoDefaultsToLocalAndAllowsFallback) {
    CVideoScraper::Config config;
    config.proxy = "auto";
    std::string url;
    bool fallback = false;
    std::string error;
    CHECK(CVideoScraper::ResolveProxy(config, url, fallback, error));
    CHECK_EQ(url, std::string("http://127.0.0.1:7890"));
    CHECK(fallback);
    CHECK(error.empty());
}

TEST_CASE(Metadata_Proxy_DirectAndExplicit) {
    CVideoScraper::Config config;
    std::string url;
    bool fallback = true;
    std::string error;

    config.proxy = "direct";
    CHECK(CVideoScraper::ResolveProxy(config, url, fallback, error));
    CHECK(url.empty());
    CHECK(!fallback);

    config.proxy = "http://user:pass@127.0.0.1:7891";
    CHECK(CVideoScraper::ResolveProxy(config, url, fallback, error));
    CHECK_EQ(url, config.proxy);
    CHECK(!fallback);
    CHECK(error.empty());
}

TEST_CASE(Metadata_Proxy_RejectsUnsupportedSchemes) {
    CVideoScraper::Config config;
    config.proxy = "socks5://127.0.0.1:1080";
    std::string url;
    bool fallback = false;
    std::string error;
    CHECK(!CVideoScraper::ResolveProxy(config, url, fallback, error));
    CHECK(!error.empty());
    CHECK(url.empty());
}

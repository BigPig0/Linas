#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "database.h"

namespace linas {

/**
 * 影视库存储（电影 / 剧集 / 观看进度）。
 *
 * 与相册（media 表）完全分离：相册只认 scanDir，影视库只认 [Video] roots。
 * 表结构随 schema 模块版本化（module = "video"）。
 */
class CVideoStore {
public:
    struct Item {
        int64_t     id = 0;
        std::string path;
        std::string root;
        std::string kind;          // movie | episode
        std::string title;         // 电影名 / 剧集留空
        int         year = 0;
        std::string seriesName;
        std::string seriesKey;
        int         season = 0;
        int         episode = 0;
        std::string plot;
        std::string genres;
        double      rating = 0.0;
        std::string poster;        // 本地海报或抽帧封面
        int64_t     durationMs = 0;
        int64_t     size = 0;
        int64_t     mtime = 0;
        int64_t     addedAt = 0;
        int64_t     updatedAt = 0;
        int64_t     scrapedAt = 0;     // 上次刮削时间（0 = 没刮过）
        std::string provider;          // tmdb / bangumi
        // 音频（kind = "audio"）标签
        std::string artist;
        std::string album;
        int         trackNo = 0;
    };

    struct Progress {
        int64_t positionMs = 0;
        int64_t durationMs = 0;
        bool    watched = false;
        int64_t updatedAt = 0;
    };

    struct SeriesRow {
        std::string seriesKey;
        std::string seriesName;
        int64_t     episodeCount = 0;
        int         seasonCount = 0;
        int64_t     latestAdded = 0;
        std::string poster;
        double      rating = 0.0;
    };

    bool Open(const DbConfig& config);
    void Close();

    /** 按 path 幂等写入（保留首次 added_at）；返回记录 id */
    bool Upsert(const Item& item, int64_t& idOut);
    /** 写入刮削结果（只更新刮削字段，不碰扫描产生的路径/大小等） */
    bool SetScraped(int64_t id, const std::string& provider, const std::string& title,
                    const std::string& plot, const std::string& genres, int year,
                    double rating, const std::string& poster);
    /** 删除不在 seen 中的记录（全量扫描后清理已删除文件），返回删除条数 */
    /** 清理已不存在的条目；protectedRoots 中的根本次未扫全，其条目一律保留 */
    int  RemoveMissing(const std::vector<std::string>& seen,
                       const std::vector<std::string>& protectedRoots = {});
    bool Get(int64_t id, Item& out);
    bool GetByPath(const std::string& path, Item& out);

    /** 列表（kind 空=全部；q 匹配标题/剧名）；sort: added_desc|title|year_desc|year_asc|rating_desc|mtime_desc */
    std::vector<Item> List(const std::string& kind, const std::string& q,
                           const std::string& sort, int limit, int offset, long long& total,
                           const std::string& album = std::string(),
                           const std::string& artist = std::string(),
                           const std::vector<std::string>* roots = nullptr,
                           const std::string& genre = std::string(), int year = 0);
    /** 剧集汇总（每个 series_key 一条）；sort: latest|name_asc|rating_desc|episodes_desc */
    std::vector<SeriesRow> ListSeries(const std::string& q, int limit,
                                      const std::vector<std::string>* roots = nullptr,
                                      const std::string& genre = std::string(),
                                      int year = 0, const std::string& sort = std::string());
    /** 某剧的全部集（按季、集排序） */
    std::vector<Item> ListEpisodes(const std::string& seriesKey,
                                   const std::vector<std::string>* roots = nullptr);
    /** 音乐专辑/歌手汇总（by = album | artist） */
    struct AudioGroup {
        std::string key;        // 专辑名 / 歌手名
        std::string artist;
        long long   trackCount = 0;
        std::string poster;
    };
    /** 分组列表中「未打标签」曲目的占位键（接口显示为「未分类/未知歌手」） */
    static constexpr const char* kUntaggedAudioKey = "__untagged__";
    std::vector<AudioGroup> ListAudioGroups(const std::string& by, int limit,
                                            const std::vector<std::string>* roots = nullptr);

    /** 分组封面：该分组（album/artist 过滤，支持未分类占位键）里第一张有海报的曲目 id；0 = 无 */
    int64_t FirstCoverId(const std::string& album, const std::string& artist,
                         const std::vector<std::string>* roots = nullptr);

    /** 最近入库；kind: ""/"all"=全部，video=电影/剧集，audio=音乐 */
    std::vector<Item> ListRecent(int days, int limit,
                                     const std::vector<std::string>* roots = nullptr,
                                     const std::string& kind = "");
    /** 继续观看（有进度、未看完；kind 同上） */
    std::vector<Item> ListContinue(const std::string& user, int limit,
                                       const std::vector<std::string>* roots = nullptr,
                                       const std::string& kind = "");
    /** 最近播放（按播放时间倒序；含已看完的；kind 同上） */
    std::vector<Item> ListPlayed(const std::string& user, int limit,
                                     const std::vector<std::string>* roots = nullptr,
                                     const std::string& kind = "");
    /** 同剧的下一集（按季/集排序）；没有则 nextId=0 */
    bool NextEpisode(int64_t id, int64_t& nextId,
                      const std::vector<std::string>* roots = nullptr);

    /** 筛选面板用：类型/年份去重列表（kind 空=全部） */
    void Facets(const std::string& kind, const std::vector<std::string>* roots,
                std::vector<std::string>& genres, std::vector<int>& years);

    /** 删除同一剧集同一季/集的重复条目（保留最早入库的一条），返回删除数 */
    int DedupeEpisodes();

    /*---------- 片单 ----------*/
    bool SetWatchlist(const std::string& user, int64_t itemId, bool add);
    bool IsWatchlisted(const std::string& user, int64_t itemId);
    std::vector<Item> ListWatchlist(const std::string& user, int limit,
                                    const std::vector<std::string>* roots = nullptr);
    /** 某剧全部集 id（按季/集排序，用于手动匹配整剧） */
    std::vector<int64_t> EpisodeIds(const std::string& seriesKey);
    bool SetSeriesWatchlist(const std::string& user, const std::string& seriesKey, bool add);
    bool IsSeriesWatchlisted(const std::string& user, const std::string& seriesKey);
    std::vector<SeriesRow> ListSeriesWatchlist(const std::string& user, int limit,
                                               const std::vector<std::string>* roots = nullptr);

    bool SetProgress(int64_t itemId, const std::string& user, int64_t positionMs,
                     int64_t durationMs, bool watched);
    bool GetProgress(int64_t itemId, const std::string& user, Progress& out);
    std::map<int64_t, Progress> ProgressFor(const std::string& user,
                                            const std::vector<int64_t>& ids);

    long long Count(const std::string& kind);
    /** 某根目录下指定 kind 的条目数（kind 为空 = 全部）。 */
    long long CountByRoot(const std::string& root, const std::string& kind);

private:
    CDatabase m_db;
};

} // namespace linas

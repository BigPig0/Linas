#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "database.h"

namespace linas {

/** 媒体类别。 */
enum class MediaKind {
    Unknown = 0,
    Image,
    Video,
    Audio
};

/**
 * 媒体文件的持久化记录。
 *
 * 这一层刻意不依赖 media 模块，作为更底层的存储结构，
 * 由上层（media / webapi）负责与各自的数据结构互转。
 */
struct MediaRecord {
    std::string path;
    std::string name;
    std::string format;      // jpg/png/mp4...
    MediaKind   kind = MediaKind::Unknown;
    uint64_t    size = 0;
    int64_t     mtime = 0;
    int64_t     taken = 0;   // 拍摄时间（unix 秒，0 表示未知）
    double      latitude = 0.0;
    double      longitude = 0.0;
    std::string thumb;       // 缩略图路径（空表示无）
    int64_t     durationMs = 0;  // 时长（毫秒；视频/音频，0 = 未知）
};

/**
 * 媒体元数据存储（sqlite）。
 */
class CMetadataStore {
public:
    /** 按配置打开（L2：sqlite / mysql 可切换） */
    bool Open(const DbConfig& config);
    /** 兼容旧接口：sqlite 文件 */
    bool Open(const std::string& file);
    void Close();

    bool UpsertMedia(const MediaRecord& record);
    bool RemoveMedia(const std::string& path);
    long long CountMedia();
    /** 媒体文件总字节数（Prometheus 指标/概览用） */
    long long TotalMediaBytes();

    /*================ 指标采样（趋势图）================*/

    /** 一次容量/索引采样 */
    struct MetricSample {
        int64_t   ts = 0;              // unix 秒
        long long mediaFiles = 0;
        long long mediaBytes = 0;
        long long diskUsed = 0;        // 所有磁盘已用字节
        long long diskTotal = 0;       // 所有磁盘总字节
    };
    bool AddMetricSample(const MetricSample& sample);
    /** 取 ts >= fromTs 的采样（升序；最多 limit 条） */
    std::vector<MetricSample> ListMetricSamples(int64_t fromTs, int limit = 100000);
    /** 删除 ts < beforeTs 的采样，返回删除条数 */
    int PruneMetricSamples(int64_t beforeTs);
    std::vector<MediaRecord> ListMedia(int limit, int offset);

    /** 索引：path -> (mtime, size)，用于增量扫描比对。 */
    std::map<std::string, std::pair<int64_t, uint64_t>> Index();

    /** 删除不在 present 集合中的记录（源文件已消失），返回删除条数。 */
    size_t RemoveMissing(const std::set<std::string>& present);

    /*================ 相册化（L1）：过滤查询与分组 ================*/

    /** 媒体查询条件（各字段默认“不过滤”）。 */
    struct Query {
        std::string nameLike;      // 名称包含（大小写不敏感）
        std::string format;        // jpg/png/mp4...
        int         kind = -1;     // -1 = 全部，否则 MediaKindToInt
        int64_t     timeFrom = 0;  // 拍摄时间（无拍摄时间用 mtime）下界（含）
        int64_t     timeTo = 0;    // 上界（含；0 = 不限）
        int         hasGeo = -1;   // -1 = 不限，1 = 仅带 GPS，0 = 仅无 GPS
        double      latMin = 0, latMax = 0, lonMin = 0, lonMax = 0;   // 需同时设置
        bool        hasBox = false;
        std::string orderBy = "time_desc";  // time_desc / time_asc / name / size_desc
        int         favorite = -1;          // -1 = 不限，1 = 仅收藏，0 = 仅未收藏
        std::string tag;                    // 非空 = 仅含该标签
    };

    /** 按条件查询（分页）。 */
    std::vector<MediaRecord> QueryMedia(const Query& query, int limit, int offset);
    /** 按条件计数（用于分页/相册计数）。 */
    long long CountMedia(const Query& query);

    /*================ 收藏与标签 ================*/

    /** 设置/取消收藏（path 必须存在于 media 表） */
    bool SetFavorite(const std::string& path, bool favorite);
    /** 全部收藏路径（通常远小于媒体总数） */
    std::set<std::string> FavoritePaths();
    /** 批量取若干媒体的标签（path -> tags）；无标签的 path 不出现 */
    std::map<std::string, std::vector<std::string>> TagsFor(const std::vector<std::string>& paths);
    /** 替换某媒体的标签集（空数组 = 清除全部标签） */
    bool SetTags(const std::string& path, const std::vector<std::string>& tags);
    /** 全部出现过的标签及计数（用于前端标签云/筛选） */
    std::map<std::string, long long> AllTags();

    /** 全部媒体的 (path,size)（重复文件检测用；只返回 size>0 的行） */
    std::vector<std::pair<std::string, uint64_t>> ListPathSizes();

    /** 相册分组结果。 */
    struct Album {
        std::string key;        // 分组键（如 2026-10 / 3 / 31.23,121.47）
        std::string label;      // 展示名（如 2026年10月 / 照片 / 31.23,121.47）
        long long   count = 0;  // 条目数
        std::string cover;      // 封面文件路径
        std::string coverThumb; // 封面缩略图（可能为空）
        int64_t     from = 0;   // 组内最早拍摄时间
        int64_t     to = 0;     // 组内最晚拍摄时间
    };

    /**
     * 相册分组：
     *   by = "date"（按年月）/ "day"（按日）/ "place"（按 ~1km 经纬度网格）/ "type" / "format"
     * minItems：条目数下限（少于该值的组不返回）
     */
    std::vector<Album> ListAlbums(const std::string& by, int limit, int minItems);

private:
    bool InitSchema();

    CDatabase m_db;
};

/** 将 MediaKind 转为可存储的整数。 */
int         MediaKindToInt(MediaKind kind);
MediaKind   MediaKindFromInt(int value);
/** 将 MediaKind 转为字符串（用于 API 输出）。 */
const char* MediaKindName(MediaKind kind);

} // namespace linas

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
    int64_t     libId = 0;   // 0 = 自建相册（scanDir）；>0 = 管理员登记的外部图库
    int64_t     durationMs = 0;  // 时长（毫秒；视频/音频，0 = 未知）
    int         width = 0;   // 原始像素宽（图片，0 = 未知）
    int         height = 0;  // 原始像素高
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
    /** 仅回填图片原始尺寸（扫描增量跳过老记录时补字段用） */
    bool UpdateMediaSize(const std::string& path, int width, int height);
    /** 全部条目（无分页）——缓存垃圾回收等全量用途 */
    std::vector<MediaRecord> ListAllMedia();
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
    /** 原始指标样本（导出用；fromTs=0 表示不限，limit ≤ 100000） */
    std::vector<MetricSample> RawMetricSamples(int64_t fromTs, int64_t toTs, int limit);

    bool AddMetricSample(const MetricSample& sample);
    /** 取 ts >= fromTs 的采样（升序；最多 limit 条） */
    std::vector<MetricSample> ListMetricSamples(int64_t fromTs, int limit = 100000);
    /** 删除 ts < beforeTs 的采样，返回删除条数 */
    int PruneMetricSamples(int64_t beforeTs);
    std::vector<MediaRecord> ListMedia(int limit, int offset);

    /** 索引：path -> (mtime, size)，用于增量扫描比对。 */
    std::map<std::string, std::pair<int64_t, uint64_t>> Index();

    /** 删除不在 present 集合中的记录（源文件已消失），返回删除条数。 */
    /** 清理已不存在的条目；protectedLibs 中的图库本次未扫全，其条目一律保留 */
    size_t RemoveMissing(const std::set<std::string>& present,
                         const std::vector<int64_t>& protectedLibs = {});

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
        std::string dir;                    // 非空 = 仅该目录（按路径分组用）
        std::string user;                   // 收藏/标签的归属用户（按用户隔离）
        int64_t     personId = 0;           // >0 = 仅该人物
        std::string aiKind;                 // 非空 = 仅含该 AI 标注类型
        std::string aiLabel;                // 非空（需同时给 aiKind）= 仅该标签
        std::vector<int64_t> libs;          // 非空 = 只在这些图库内（0 = 自建相册）
        std::vector<std::string> placeKeys; // 非空 = 按城市检索时的 ~1km 网格键集合
    };

    /** 按条件查询（分页）。 */
    std::vector<MediaRecord> QueryMedia(const Query& query, int limit, int offset);
    /** 按条件计数（用于分页/相册计数）。 */
    long long CountMedia(const Query& query);

    /*================ 统一收藏（文件 + 媒体，可带标签） ================*/

    struct FavoriteItem {
        int64_t     id = 0;
        std::string kind;        // 'file' | 'media'
        std::string root;        // file: 根键（@private / share:<名> / mount:<id>）
        std::string owner;       // file: 根 owner（通常空）
        std::string relPath;     // file: 根内相对路径
        std::string mediaPath;   // media: 媒体绝对路径
        int64_t     createdAt = 0;
        std::vector<std::string> tags;   // 空 = 默认收藏
        // 仅 kind=media 时由列表接口联查 media 表填充：
        std::string name;
        uint64_t    size = 0;
        int64_t     mtime = 0;
        int64_t     taken = 0;
        std::string thumb;
        std::string format;
    };

    /** 定位键：media 用绝对路径；file 用 root|owner|rel 组合 */
    static std::string FavoriteKey(const std::string& kind, const std::string& root,
                                   const std::string& owner,
                                   const std::string& relPath,
                                   const std::string& mediaPath);
    /** 收藏/更新标签；已收藏时只替换标签集合。tags 空 = 默认收藏 */
    bool SetFavorite(const std::string& user, const std::string& kind,
                     const std::string& key, const std::string& root,
                     const std::string& owner, const std::string& relPath,
                     const std::string& mediaPath,
                     const std::vector<std::string>& tags);
    bool RemoveFavorite(const std::string& user, const std::string& kind,
                        const std::string& key);
    bool IsFavorite(const std::string& user, const std::string& kind,
                    const std::string& key);
    /** 给定键中已收藏的（列表页星标状态用） */
    std::set<std::string> FavoriteKeysOf(const std::string& user,
                                         const std::string& kind,
                                         const std::vector<std::string>& keys);
    /** 收藏列表：kind 空 = 全部；tag 空 = 全部，"-" = 仅默认（无标签） */
    std::vector<FavoriteItem> ListFavorites(const std::string& user,
                                            const std::string& kind,
                                            const std::string& tag,
                                            int limit);
    /** 用户使用中的标签及收藏数（两个页面共用同一套标签） */
    std::map<std::string, long long> FavoriteTags(const std::string& user,
                                                  const std::string& kind = "");

    /*================ 数据库维护与诊断 ================*/

    /** 数据库文件/页统计与完整性检查结果（mysql 后端仅返回 backend，不跑 PRAGMA）。 */
    struct DbDiagnostics {
        std::string backend;          // sqlite / mysql
        std::string path;             // sqlite 文件路径
        bool        sqlite = false;
        long long   fileBytes = 0;
        long long   walBytes = 0;
        long long   shmBytes = 0;
        long long   pageSize = 0;
        long long   pageCount = 0;
        long long   freelist = 0;
        std::string journalMode;
        std::string quickCheck;       // "ok" 或错误摘要（quickCheck=false 时为空）
        bool        ok = true;        // quickCheck 通过（未检查时 true）
        int64_t     checkedAt = 0;    // 本次统计/检查时间（unix 秒）
    };
    /** quickCheck=true 时执行 PRAGMA quick_check（可能较慢；调用方负责缓存/限频）。 */
    DbDiagnostics Diagnostics(bool quickCheck);

    /** PRAGMA optimize（sqlite）：更新查询规划器统计；失败时 error 给原因。 */
    bool Optimize(std::string& error);
    /** VACUUM（sqlite）：重建数据库文件回收空闲页；会独占数据库，建议低峰执行。 */
    bool Vacuum(std::string& error);

    /** 扫描 media 表里的缩略图路径，统计不存在的数量；checked 返回检查总数。 */
    long long CountMissingThumbs(long long& checked);

    /** 全部媒体的 (path,size)（重复文件检测用；只返回 size>0 的行） */
    std::vector<std::pair<std::string, uint64_t>> ListPathSizes();

    /*================ 外部图库（管理员登记路径 + 按用户授权）================*/

    struct MediaLib {
        int64_t     id = 0;
        std::string name;
        std::string path;
        std::string kind = "external";   // external=管理员登记 | personal=用户私有
        int64_t     createdAt = 0;
        std::vector<std::string> users;        // 可见用户（读权限）
        std::vector<std::string> writeUsers;   // 可管理用户（上传/删除/修改，含可见）
        std::vector<std::string> groups;       // 可见用户组
        std::vector<std::string> writeGroups;  // 可管理用户组（含可见）
        long long   count = 0;            // 已索引条目数
    };
    std::vector<MediaLib> ListMediaLibs();
    bool CreateMediaLib(const std::string& name, const std::string& path, int64_t& idOut,
                        std::string& error, const std::string& kind = "external");
    /** 删除图库：只删索引记录与授权，**不动磁盘文件**；返回删除的条目数 */
    int  RemoveMediaLib(int64_t id);
    /**
     * 设置图库授权：可见用户/组 + 可管理用户/组（写含可见）。
     * 替代旧的仅用户白名单模型；空白名单 = 只有管理员可见。
     */
    bool SetMediaLibAcl(int64_t id,
                        const std::vector<std::string>& readUsers,
                        const std::vector<std::string>& writeUsers,
                        const std::vector<std::string>& readGroups,
                        const std::vector<std::string>& writeGroups);
    /** 用户是否可见该图库（external 库管理员恒可见；personal 库只有本人可见，管理员亦然） */
    bool CanAccessLib(int64_t libId, const std::string& user, const std::string& role,
                      bool isAdmin);
    /** 用户是否可管理该图库（external 库管理员恒可；personal 库仅本人可写） */
    bool CanWriteLib(int64_t libId, const std::string& user, const std::string& role,
                     bool isAdmin);
    /** 用户可访问的图库 id（含 0 = 自建相册；管理员拿到 external + 自己的 personal） */
    std::vector<int64_t> LibsForUser(const std::string& user, bool isAdmin);
    /** 全部用户名（清理已删账号的孤儿相册时用；users 表由 auth 模块维护） */
    std::set<std::string> UserNames();
    /** 某用户的角色（空 = 不存在）；users 表由 auth 模块维护 */
    std::string UserRole(const std::string& name);
    /** 取（或创建）某用户的私有相册；未启用用户相册时返回 0 */
    int64_t PersonalLibFor(const std::string& user, const std::string& path,
                           const std::string& name, std::string& error);
    /** 某条媒体所属图库（-1 = 不存在） */
    int64_t LibIdOfPath(const std::string& path);
    /** 某缩略图所属图库（-1 = 不存在） */
    int64_t LibIdOfThumb(const std::string& thumb);
    /** 清理某图库下已不存在的条目（外部图库缩水时用），返回删除数 */
    int  RemoveMissingInLib(int64_t libId, const std::set<std::string>& present);

    /*================ AI 识别结果（由外部 AI 通过 API 回写）================*/

    /** 一条 AI 标注：kind=face/object/scene/text/nsfw/clip，box 为归一化 "x,y,w,h" */
    struct AiItem {
        std::string kind;
        std::string label;      // 物体名/场景名/文本/人物键（face 时等于 AiPerson::key）
        double      score = 0.0;
        std::string box;        // 空 = 整图
        std::string extra;      // 自由字段（模型附加信息/向量 id）
    };

    /** AI 侧聚类出的人物（face 标注的 label 即 key） */
    struct AiPerson {
        std::string key;
        std::string name;       // 可选；仅首次写入，用户改名优先
        std::string cover;      // 可选封面媒体路径
    };

    /**
     * 幂等地写入某文件在某模型下的结果。
     * @param model   "name@version"（如 faces@1.0），同一文件可多模型共存
     * @param replace true = 先删除该文件该模型的旧结果（重算场景）
     * @param size/mtime AI 分析时看到的文件版本；用于判定结果是否过期
     * @return false 时 error 给原因（文件不存在 → "文件不存在"）
     */
    bool ReplaceAiResults(const std::string& path, const std::string& model, bool replace,
                          const std::vector<AiItem>& items,
                          const std::vector<AiPerson>& people,
                          int64_t size, int64_t mtime, std::string& error);
    /** 清空某文件某模型的结果 */
    bool ClearAiResults(const std::string& path, const std::string& model);

    struct AiPersonInfo {
        int64_t     id = 0;
        std::string key;
        std::string name;
        std::string cover;
        long long   count = 0;      // 关联媒体数
    };
    std::vector<AiPersonInfo> ListPeople();
    bool RenamePerson(int64_t id, const std::string& name);
    /** 合并人物（把 from 的所有照片并入 into，然后删除 from） */
    bool MergePeople(int64_t from, int64_t into);

    /** AI 相册（kind = person / object / scene / ...） */
    struct AiAlbum {
        std::string key;        // person: 人物 id；其余: label
        std::string label;      // 展示名
        long long   count = 0;
        std::string cover;      // 封面媒体路径
        std::string coverThumb;
    };
    std::vector<AiAlbum> ListAiAlbums(const std::string& kind);

    /** 批量取若干媒体的 AI 标签（path -> ["scene:beach", "object:cat", "face:张三"]） */
    std::map<std::string, std::vector<std::string>> AiLabelsFor(
        const std::vector<std::string>& paths);

    /*---------- AI 同步（外部 AI 拉清单用）----------*/

    struct AiModel {
        std::string name;
        std::string version;
        std::string kind;
        int64_t     createdAt = 0;
    };
    bool RegisterAiModel(const std::string& name, const std::string& version,
                         const std::string& kind);
    std::vector<AiModel> ListAiModels();

    /** AI 工作项（媒体 + 是否已按当前文件版本分析过） */
    struct AiWorkItem {
        MediaRecord record;
        bool        analyzed = false;
    };
    /**
     * 列出待分析媒体：model 非空时排除「已用当前 size/mtime 分析过」的；
     * since 过滤 mtime>=，after 用于 keyset 分页（按 path 升序）。
     */
    std::vector<AiWorkItem> ListAiWork(const std::string& model, int64_t since,
                                       const std::string& after, int limit,
                                       long long& total);

    struct AiModelStat {
        std::string model;
        long long   analyzed = 0;   // 结果与当前文件版本一致
        long long   stale = 0;      // 结果过期（文件已变）
    };
    std::vector<AiModelStat> AiStats();

    /** 按路径取单条媒体（不存在返回 false） */
    bool GetMedia(const std::string& path, MediaRecord& out);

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
    std::vector<Album> ListAlbums(const std::string& by, int limit, int minItems,
                                  const std::vector<int64_t>& libs = {});

private:
    bool InitSchema();

    CDatabase m_db;
    /** 计数缓存（key=过滤条件，TTL 5s）：翻页时避免重复全表 COUNT */
    std::map<std::string, std::pair<int64_t, long long>> m_countCache;
    /** 相册列表缓存（key=分组方式+参数+库，TTL 5 分钟）：首页高频视图 */
    std::map<std::string, std::pair<int64_t, std::vector<Album>>> m_albumCache;
    void InvalidateCountCache() { m_countCache.clear(); m_albumCache.clear(); }
};

/** 将 MediaKind 转为可存储的整数。 */
int         MediaKindToInt(MediaKind kind);
MediaKind   MediaKindFromInt(int value);
/** 将 MediaKind 转为字符串（用于 API 输出）。 */
const char* MediaKindName(MediaKind kind);

} // namespace linas

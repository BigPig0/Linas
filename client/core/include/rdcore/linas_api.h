#pragma once

#include <map>
#include <string>
#include <vector>

#include "rdcore/http_client.h"

namespace lrd {

struct FeatureInfo {
    std::string key;
    std::string label;
};

struct LoginResult {
    bool ok = false;
    bool need2fa = false;
    std::string token;
    std::string username;
    std::string role;
    std::string error;
};

/**
 * Linas 服务端 REST API 客户端（对齐管理页 www/app.js 的调用方式）。
 * 同步阻塞调用 —— 调用方自行放后台线程，UI 结果经 Dispatcher 回投。
 */
class LinasApi {
public:
    LinasApi() = default;
    explicit LinasApi(std::string baseUrl);

    void setBaseUrl(const std::string& baseUrl);
    void setToken(const std::string& token) { m_http.setToken(token); }
    /** 服务端基址（含路径前缀，如 https://host:port/linas） */
    [[nodiscard]] const std::string& baseUrl() const { return m_baseUrl; }

    /** POST /api/login {username,password} → {token,expiresIn,username,role} */
    LoginResult login(const std::string& username, const std::string& password);

    /** POST /api/logout（尽力而为） */
    void logout();

    /** POST /api/ticket → 短时票据（校验 token 有效性） */
    bool ticket(std::string& ticketOut);

    /** GET /api/permissions → 功能权限清单（管理员） */
    bool features(std::vector<FeatureInfo>& out);

    /** 通用调用（带 Bearer 头） */
    HttpResponse get(const std::string& path) { return m_http.get(path); }
    HttpResponse postJson(const std::string& path, const std::string& json) {
        return m_http.postJson(path, json);
    }
    HttpResponse request(const std::string& method, const std::string& path,
                         const std::string& body = {}) {
        return m_http.request(method, path, body);
    }

    // ======== 模块化 API（M1.5：文件/共享/媒体/视频/下载/系统/远控） ========

    struct FileRoot { std::string key, label, kind; };
    struct FileEntry { std::string name, path; bool isDir = false; long long size = 0; long long mtime = 0; };
    struct ShareInfo { std::string name, protocol, path; };
    struct DiskInfo { std::string name, mountPoint, fsType; long long total = 0, free = 0; };
    struct DownloadPeer {
        std::string address, client;
        long long downloadRate = 0, uploadRate = 0;
        long long downloaded = 0, uploaded = 0;
        long long progress = 0;
        bool seed = false;
    };
    struct DownloadTask {
        std::string id, status, name;
        std::string kind;               // bt / http
        std::string error;
        std::string destRoot, destPath, source, finalPath, stagingPath, infoHash;
        std::string btState;
        std::string userAgent, referer, sha256;
        bool seeding = false;
        double progress = 0;            // 0..1000（服务端千分比）
        long long totalBytes = 0;
        long long downloadedBytes = 0;
        long long uploadRate = 0;
        long long downloadRate = 0;     // 字节/秒
        long long etaSeconds = -1;      // -1 = 未知
        long long ratio = 0;            // 分享率 ×1000
        long long downloadLimit = 0;
        long long uploadLimit = 0;
        long long createdAt = 0, startedAt = 0, finishedAt = 0, updatedAt = 0;
        std::vector<std::string> trackers;
        std::vector<DownloadPeer> peers;
        int peersCount = 0;
    };

    /** GET /api/files/roots → 位置清单（key：'' = 网盘、'@private'、'share:*'、'lib:*'） */
    bool fileRoots(std::vector<FileRoot>& out);
    /** GET /api/files?share&path&sort&order&limit&offset → 目录清单（sort: name_asc 等） */
    bool fileList(const std::string& share, const std::string& rel,
                  std::vector<FileEntry>& out, bool& writable, std::string& err,
                  const std::string& sort = "name_asc");
    bool fileMkdir(const std::string& share, const std::string& rel);
    bool fileRename(const std::string& share, const std::string& rel,
                    const std::string& newName);
    bool fileDelete(const std::string& share, const std::string& rel);
    /** GET /api/files/download → 流式保存本地 */
    using FileProgress = std::function<void(size_t done, size_t total)>;
    bool fileDownload(const std::string& share, const std::string& rel,
                      const std::string& savePath, size_t* sizeOut, std::string& err,
                      FileProgress progress = {});
    /** PUT /api/files/upload → 上传本地文件 */
    bool fileUpload(const std::string& share, const std::string& rel,
                    const std::string& localPath, size_t* sizeOut, std::string& err,
                    FileProgress progress = {});
    /** GET /api/files/zip → 流式保存文件夹为 ZIP */
    bool fileZipDownload(const std::string& share, const std::string& rel,
                         const std::string& savePath, size_t* sizeOut, std::string& err,
                         FileProgress progress = {});
    struct FileFavorite {
        std::string root, path, name;
        bool isDir = false;
        bool exists = false;
        long long size = 0;
        long long mtime = 0;
        long long at = 0;
        std::vector<std::string> tags;
    };
    /** GET /api/files/favorites?tag= → 文件收藏列表 */
    bool fileFavorites(std::vector<FileFavorite>& out, std::string& err,
                       const std::string& tag = "");
    /** POST /api/files/favorite {share,path,favorite,tags} */
    bool fileFavorite(const std::string& share, const std::string& rel, bool favorite,
                      const std::vector<std::string>& tags, std::string& err);
    struct FileDetail {
        std::string name, path, root, share, owner, hash;
        bool isDir = false;
        bool favorite = false;
        long long size = 0;
        long long mtime = 0;
        long long version = 0;
        long long versionCount = 0;
        long long id = 0;
    };
    /** GET /api/files/entry?share=&path= → 单条目详情 */
    bool fileDetail(const std::string& share, const std::string& rel,
                    FileDetail& out, std::string& err);
    /** POST /api/fs/reindex?share= → 重建当前位置索引 */
    bool fsReindex(const std::string& share, std::string& err);

    /** GET /api/shares → 共享清单 */
    bool shares(std::vector<ShareInfo>& out);
    /** POST /api/shares {name,protocol,path} → 新建共享 */
    bool shareCreate(const std::string& name, const std::string& protocol,
                     const std::string& path, std::string& err);
    /** DELETE /api/shares?name= → 删除共享（按名称） */
    bool shareDelete(const std::string& name, std::string& err);
    /** GET /api/disks → 磁盘/挂载/容量清单 */
    bool disks(std::vector<DiskInfo>& out);
    /** GET /api/health → {status, issues[]} */
    bool health(std::string& status, std::vector<std::string>& issues);
    /** GET /api/system → 原始 JSON（cJSON，调用方 cJSON_Delete） */
    bool systemJson(std::string& raw);

    /** GET /api/downloads[?scope=all] → 任务清单 */
    bool downloads(std::vector<DownloadTask>& out);
    /** GET /api/downloads/roots → 可下载目标（key/label/writable/freeBytes） */
    struct DownloadRoot {
        std::string key, label;
        bool writable = false;
        long long freeBytes = 0;
    };
    bool downloadRoots(std::vector<DownloadRoot>& out, bool* btAvailable, std::string& err,
                       bool* enabled = nullptr, bool* engineReady = nullptr);
    /** POST /api/downloads {kind, source, dest:{root,path}} */
    bool downloadCreate(const std::string& kind, const std::string& source,
                        const std::string& destRoot, const std::string& destPath,
                        std::string& err);
    bool downloadAction(const std::string& id, const char* action);   // pause/resume/cancel
    bool downloadDelete(const std::string& id, bool deleteData);
    /** 任务详情（get /api/downloads/<id>，含文件清单） */
    struct DownloadFile {
        int index = 0;
        std::string path;
        long long size = 0;
        long long downloaded = 0;
        bool selected = false;
    };
    bool downloadTask(const std::string& id, DownloadTask& out,
                      std::vector<DownloadFile>& files, std::string& err);
    /** POST /api/downloads/<id>/(pause|resume|retry|cancel)，返回服务端错误文本 */
    bool downloadActionErr(const std::string& id, const char* action, std::string& err);
    /** POST /api/downloads/<id>/limits */
    bool downloadSetLimits(const std::string& id, long long downloadLimit,
                           long long uploadLimit, std::string& err);
    /** 通用带 JSON 的 POST（qb/scan、qb/import、batch、port-test 等），返回响应体 */
    bool downloadPost(const std::string& path, const std::string& payload,
                      std::string& outBody, std::string& err);
    /** 应用文件选择（POST /api/downloads/<id>/files {"selected":[index...]}） */
    bool downloadSelectFiles(const std::string& id, const std::vector<int>& indexes,
                             std::string& err);

    /** GET /api/audit?limit= → 原始 JSON 由 jsonRows 处理；下面为审计导出与统计 */
    /** GET /api/audit/export → 保存 CSV 到本地 */
    bool auditExport(const std::string& savePath, size_t* sizeOut, std::string& err);
    /** GET /api/audit/stats?days= → 每日总数（date,total）与合计 */
    bool auditStats(int days, std::vector<std::pair<std::string, long long>>& daily,
                    long long& total, long long& okCount, long long& failCount);

    /** 用户管理（管理员） */
    bool userCreate(const std::string& name, const std::string& password,
                    const std::string& role, std::string& err);
    bool userDelete(const std::string& name, std::string& err);
    bool userSetQuota(const std::string& name, long long quotaBytes, std::string& err);
    bool userSetLimits(const std::string& name, int uploadKbps, int downloadKbps,
                       std::string& err);
    bool userSetRole(const std::string& name, const std::string& role, std::string& err);

    /** GET /api/media/libs → 图库清单 */
    bool mediaLibs(std::vector<std::pair<int, std::string>>& out);
    /** 聚合（挂载） */
    struct MountInfo {
        long long id = 0;
        std::string name, driver, path;
        bool readOnly = false;
        bool enabled = true;
    };
    /** GET /api/mounts → 挂载清单 */
    bool mountsList(std::vector<MountInfo>& out);
    /** GET /api/mounts/list?mount=&path= → 挂载目录清单 */
    bool mountDirList(long long id, const std::string& rel, std::vector<FileEntry>& out,
                      bool& readOnly, std::string& err);
    /** GET /api/mounts/download?mount=&path= → 流式保存 */
    bool mountDownload(long long id, const std::string& rel, const std::string& savePath,
                       size_t* sizeOut, std::string& err, FileProgress progress = {});
    /** 图库条目（含数量） */
    struct MediaLibEx {
        long long id = 0;
        std::string name;
        long long count = 0;
    };
    bool mediaLibsEx(std::vector<MediaLibEx>& out);
    /** 媒体条目（图/视频/音乐共用：path/name/format/kind/thumb/size/mtime） */
    struct MediaItem {
        std::string path, name, format, kind, thumb;
        long long size = 0;
        long long mtime = 0;
        long long taken = 0;
        long long durationMs = 0;
        bool favorite = false;
        std::vector<std::string> tags;
    };
    /** 相册分组条目（/api/media/albums） */
    struct MediaAlbum {
        std::string key, label, cover, coverThumb;
        long long count = 0;
        long long from = 0;
        long long to = 0;
    };
    /** GET /api/media?kind=&lib=&limit=&offset= → 媒体数组（无 total，满页视为还有下一页） */
    bool mediaList(long long libId, const std::string& kind, int limit, int offset,
                   std::vector<MediaItem>& out, std::string& err);
    /** GET /api/media/albums?by=&lib= → 相册分组 */
    bool mediaAlbums(const std::string& by, const std::string& lib,
                     std::vector<MediaAlbum>& out, std::string& err);
    /** GET /api/media 高级查询（相册/搜索/排序/分页） */
    struct MediaQuery {
        std::string kind, album, place, city, format, dir, q, order, ai, tag, lib;
        long long person = 0;
        int limit = 120;
        int offset = 0;
    };
    bool mediaQuery(const MediaQuery& q, std::vector<MediaItem>& out, int& total,
                    std::string& err);
    /** GET /api/media/favorites?kind=media 统一收藏列表 */
    bool mediaFavorites(std::vector<MediaItem>& out, std::string& err);
    /** POST /api/media/favorite {path,favorite,tags} */
    bool mediaFavorite(const std::string& path, bool favorite,
                       const std::vector<std::string>& tags, std::string& err);
    /** GET /api/media/file?path=&ticket= → 原图/原文件字节 */
    bool mediaFile(const std::string& path, const std::string& ticket,
                   std::string& bytesOut, std::string& err);
    /** GET /api/media/thumb?path=&ticket= → 缩略图字节（二进制） */
    bool mediaThumb(const std::string& thumbPath, const std::string& ticket,
                    std::string& bytesOut, std::string& err);
    /** 视频/音频条目（id/title/artist/album/durationMs/size/watched） */
    struct VideoItem {
        long long id = 0;
        std::string kind, title, artist, album;
        long long durationMs = 0;
        long long size = 0;
        bool watched = false;
    };
    bool videosEx(const std::string& kind, int limit, int offset,
                  std::vector<VideoItem>& out, int& total);

    /** 影视卡片（/api/videos、/recent、/played 共用字段） */
    struct VideoCardInfo {
        long long id = 0;
        std::string kind, title, seriesName, episodeLabel, plot;
        long long year = 0;
        double rating = 0;
        bool hasPoster = false;
        bool watched = false;
        long long durationMs = 0;
        long long positionMs = 0;
        long long size = 0;
    };
    /** GET <pathQuery>（完整路径+查询，如 /api/videos?kind=movie&limit=60）→ items 数组 */
    bool videosList(const std::string& pathQuery, std::vector<VideoCardInfo>& out,
                    std::string& err);
    /** GET /api/videos/status → 电影/剧集数量、是否扫描中 */
    bool videoStatus(long long& movies, long long& episodes, bool& scanning, long long& roots);
    /** GET /api/videos/facets?kind= → 类型/年份筛选项 */
    bool videoFacets(const std::string& kind, std::vector<std::string>& genres,
                     std::vector<long long>& years);
    /** GET /api/videos/poster?id=&ticket= → 海报字节 */
    bool videoPoster(long long id, const std::string& ticket, std::string& bytesOut,
                     std::string& err);
    /** GET /api/videos/item?id= → 详情（含音轨/字幕/下一集/续播进度） */
    struct VideoDetail {
        long long id = 0;
        std::string kind, title, seriesName, seriesKey, episodeLabel, plot, genres;
        long long season = 0, episode = 0;
        long long year = 0;
        double rating = 0;
        long long durationMs = 0;
        long long positionMs = 0;
        bool watched = false;
        long long nextEpisodeId = 0;
        std::string nextEpisodeLabel;
        bool watchlisted = false;
        bool audioUnsupported = false;
        /** 字幕轨（外挂/内嵌）：url 为相对的 /api/videos/subtitle?... 形式 */
        struct Subtitle {
            std::string kind, name, format, url;
            int index = 0;
            int track = -1;
            bool webPlayable = false;
        };
        std::vector<Subtitle> subtitles;
        /** 音频轨（多音轨选择） */
        struct AudioTrack {
            int streamIndex = 0;
            std::string codec, language, title;
            int channels = 0;
            bool browserSupported = false;
        };
        std::vector<AudioTrack> audioTracks;
    };
    bool videoItem(long long id, VideoDetail& out, std::string& err);
    /** GET /api/videos/series/<key> → 剧集聚合（含全部单集与进度） */
    struct SeriesDetail {
        std::string key, name, plot, genres;
        long long year = 0;
        double rating = 0;
        long long nextEpisodeId = 0;
        bool watchlisted = false;
        std::vector<VideoCardInfo> episodes;
    };
    bool videoSeries(const std::string& key, SeriesDetail& out, std::string& err);
    /** POST /api/videos/progress {id,positionMs,durationMs,watched}（kind: video/audio） */
    bool videoProgress(long long id, long long positionMs, long long durationMs,
                       bool watched, std::string& err, const std::string& kind = "video");
    /** GET /api/videos/subtitle?id=&index=|&track= → WebVTT 文本 */
    bool videoSubtitle(long long id, const std::string& querySuffix, std::string& vtt,
                       std::string& err);
    /** 手动匹配：GET /api/videos/scrape/search?id=&q=&year= */
    struct ScrapeCandidate {
        long long providerId = 0;
        std::string title, originalTitle, overview;
        long long year = 0;
        double rating = 0;
    };
    bool scrapeSearch(long long itemId, const std::string& query, long long year,
                      std::vector<ScrapeCandidate>& out, std::string& err);
    /** POST /api/videos/scrape/apply {id,tmdbId}（剧集=整剧所有集） */
    bool scrapeApply(long long itemId, long long providerId, std::string& err);
    /** POST /api/videos/scrape/item {id} → 刷新单条元数据 */
    bool scrapeItem(long long itemId, std::string& err);
    /** POST /api/videos/watchlist {id|seriesKey, add} */
    bool watchlistSet(long long itemId, const std::string& seriesKey, bool add,
                      std::string& err);
    /** GET /api/videos/discover?id= → 演职员/预告片/相似推荐 */
    struct DiscoverInfo {
        struct Person {
            std::string name, role;
        };
        struct Similar {
            std::string title;
            long long year = 0;
            double rating = 0;
        };
        std::vector<Person> cast;
        std::string trailerName, trailerUrl;
        std::vector<Similar> similar;
    };
    bool videoDiscover(long long itemId, DiscoverInfo& out, std::string& err);

    // ======== 音乐库（kind=audio） ========
    struct AudioItem {
        long long id = 0;
        std::string title, artist, album;
        long long trackNo = 0;
        long long durationMs = 0;
        long long size = 0;
        bool hasPoster = false;
        bool watched = false;
        long long positionMs = 0;
    };
    /** GET /api/videos?<query>（query 需自带 kind=audio 与过滤参数） */
    bool audioList(const std::string& query, std::vector<AudioItem>& out,
                   std::string& err);
    /** GET /api/videos/paths?kind=audio → 音乐根路径节点 */
    struct AudioPath {
        std::string path;
        long long count = 0;
    };
    bool audioPaths(std::vector<AudioPath>& out, std::string& err);
    /** GET /api/videos/albums?by=album|artist[&root=] → 分组卡片 */
    struct AudioAlbum {
        std::string key, name, artist;
        long long trackCount = 0;
        long long coverId = 0;
    };
    bool audioAlbums(const std::string& by, const std::string& root,
                     std::vector<AudioAlbum>& out, std::string& err);
    /** GET /api/videos/poster?kind=audio&id= → 封面字节 */
    bool audioPoster(long long id, const std::string& ticket, std::string& bytesOut,
                     std::string& err);
    /** GET /api/videos/lyrics?id= → {lyrics,source} */
    bool audioLyrics(long long id, std::string& lyrics, std::string& source,
                     std::string& err);
    /** POST /api/videos/lyrics/scrape {id} → 网易云刮削 */
    struct LyricsScrape {
        std::string lyrics, source;
        std::string matchedTitle, matchedArtist;
    };
    bool lyricsScrape(long long id, LyricsScrape& out, std::string& err);
    /** POST /api/videos/rescan → 触发重新扫描 */
    bool videoRescan(std::string& err);
    /** GET /api/videos?kind=&limit= → 条目清单（id/title） */
    bool videos(const std::string& kind, int limit,
                std::vector<std::pair<long long, std::string>>& out, int& total);

    /** GET /api/rdesk/peers → 原始 JSON（设备清单 + key/relayServer 等） */
    bool rdeskPeersJson(std::string& raw);
    /** GET /api/rdesk/credentials → {peerId: hashB64} */
    bool rdeskCredentials(std::map<std::string, std::string>& out);

    /** 通用清单：GET path → 数组（根数组 / containerKey 数组 / 首个数组成员），
     *  每行扁平化为 标量键值。行内嵌套结构以 JSON 文本呈现。 */
    bool jsonRows(const std::string& path, const std::string& containerKey,
                  std::vector<std::map<std::string, std::string>>& out);
    /** GET /api/files/search?q=&limit=200 → {entries:[...]} */
    bool fileSearch(const std::string& q,
                    std::vector<std::map<std::string, std::string>>& out);
    /** GET /api/trash/all → {entries:[...], enabled, writable} */
    bool trashRows(std::vector<std::map<std::string, std::string>>& out, bool& enabled);
    /** POST /api/trash/purge[?share=]（share 空 = 全部） */
    bool trashPurge(const std::string& share);
    /** POST /api/trash/restore?share= + {"id"} → 还原单项 */
    bool trashRestore(const std::string& share, const std::string& id, std::string& err);
    /** POST /api/trash/purge?share= + {"id"} → 永久删除单项 */
    bool trashPurgeOne(const std::string& share, const std::string& id, std::string& err);
    /** GET /api/logs?lines= → {lines:[...]} */
    bool logsTail(int lines, std::vector<std::string>& out);

private:
    HttpClient m_http;
    std::string m_baseUrl;
};

} // namespace lrd

#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "database.h"

namespace linas {

/**
 * 音乐库存储（音乐条目 / 收听进度 / 专辑与歌手分组）。
 *
 * **与影视完全解耦**：影视使用 `video_items` / `video_progress`，
 * 音乐使用独立的 `audio_items` / `audio_progress` 表（schema 模块 = "audio"）。
 * 影视页面与音乐页面互不查询对方的表，也不再需要 kind 过滤。
 */
class CAudioStore {
public:
    struct Item {
        int64_t     id = 0;
        std::string path;
        std::string root;
        std::string title;
        std::string artist;
        std::string album;
        int         trackNo = 0;
        std::string poster;        // 内嵌封面抽取出的本地文件
        std::string lyrics;        // LRC 文本（刮削/导入）
        std::string lyricsSource;  // netease / file / manual
        int64_t     durationMs = 0;
        int64_t     size = 0;
        int64_t     mtime = 0;
        int64_t     addedAt = 0;
        int64_t     updatedAt = 0;
    };

    struct Progress {
        int64_t positionMs = 0;
        int64_t durationMs = 0;
        bool    watched = false;
        int64_t updatedAt = 0;
    };

    /** 专辑/歌手分组（by = album | artist） */
    struct Group {
        std::string key;        // 专辑名 / 歌手名（未打标签为 __untagged__）
        std::string artist;
        long long   trackCount = 0;
        std::string poster;
    };

    /** 分组列表中「未打标签」曲目的占位键（接口显示为「未分类/未知歌手」） */
    static constexpr const char* kUntaggedKey = "__untagged__";

    bool Open(const DbConfig& config);
    void Close();

    /** 按 path 幂等写入（保留首次 added_at；标签为空时不覆盖已有标签） */
    bool Upsert(const Item& item, int64_t& idOut);
    bool Get(int64_t id, Item& out);
    bool GetByPath(const std::string& path, Item& out);
    /** 删除不在 seen 中的记录（protectedRoots 中的根本次未扫全，一律保留） */
    int  RemoveMissing(const std::vector<std::string>& seen,
                       const std::vector<std::string>& protectedRoots = {});

    /** 曲目列表；sort: added_desc|title|mtime_desc|track（默认：
     *  album 过滤=按曲目号，artist 过滤=按专辑+曲目号，否则按 mtime 倒序）；
     *  album/artist 支持未打标签占位键 */
    std::vector<Item> List(const std::string& q, const std::string& sort,
                           int limit, int offset, long long& total,
                           const std::string& album = std::string(),
                           const std::string& artist = std::string(),
                           const std::vector<std::string>* roots = nullptr);
    /** 专辑/歌手分组 */
    std::vector<Group> Groups(const std::string& by, int limit,
                              const std::vector<std::string>* roots = nullptr);
    /** 分组封面：该分组里第一张有封面的曲目 id；0 = 无 */
    int64_t FirstCoverId(const std::string& album, const std::string& artist,
                         const std::vector<std::string>* roots = nullptr);

    /** 最近入库 */
    std::vector<Item> ListRecent(int days, int limit,
                                 const std::vector<std::string>* roots = nullptr);
    /** 继续收听（有进度、未听完） */
    std::vector<Item> ListContinue(const std::string& user, int limit,
                                   const std::vector<std::string>* roots = nullptr);
    /** 最近播放（按播放时间倒序；含已听完的） */
    std::vector<Item> ListPlayed(const std::string& user, int limit,
                                 const std::vector<std::string>* roots = nullptr);

    long long Count() const;
    long long CountByRoot(const std::string& root) const;

    bool SetProgress(int64_t itemId, const std::string& user, int64_t positionMs,
                     int64_t durationMs, bool watched);
    bool GetProgress(int64_t itemId, const std::string& user, Progress& out) const;
    /** 写入歌词（LRC 文本）；source 记录来源（netease/file/manual） */
    bool SetLyrics(int64_t id, const std::string& lyrics, const std::string& source);
    std::map<int64_t, Progress> ProgressFor(const std::string& user,
                                            const std::vector<int64_t>& ids) const;

private:
    CDatabase m_db;
};

} // namespace linas

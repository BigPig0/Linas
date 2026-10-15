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
};

/**
 * 媒体元数据存储（sqlite）。
 */
class CMetadataStore {
public:
    bool Open(const std::string& file);
    void Close();

    bool UpsertMedia(const MediaRecord& record);
    bool RemoveMedia(const std::string& path);
    long long CountMedia();
    std::vector<MediaRecord> ListMedia(int limit, int offset);

    /** 索引：path -> (mtime, size)，用于增量扫描比对。 */
    std::map<std::string, std::pair<int64_t, uint64_t>> Index();

    /** 删除不在 present 集合中的记录（源文件已消失），返回删除条数。 */
    size_t RemoveMissing(const std::set<std::string>& present);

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

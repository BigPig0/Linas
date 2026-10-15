#pragma once

#include <cstdint>
#include <string>

#include "metadata.h" // MediaKind

namespace linas {

/** 扫描得到的媒体文件信息（运行时结构）。 */
struct MediaFile {
    std::string path;
    std::string name;
    std::string format;   // jpg/png/mp4...
    MediaKind   kind = MediaKind::Unknown;
    uint64_t    size = 0;
    int64_t     mtime = 0;
    int64_t     taken = 0;      // 拍摄时间（unix 秒，0 表示未知）
    double      latitude = 0.0;
    double      longitude = 0.0;
};

/** MediaFile -> MediaRecord（用于持久化）。 */
inline MediaRecord ToRecord(const MediaFile& file) {
    MediaRecord record;
    record.path = file.path;
    record.name = file.name;
    record.format = file.format;
    record.kind = file.kind;
    record.size = file.size;
    record.mtime = file.mtime;
    record.taken = file.taken;
    record.latitude = file.latitude;
    record.longitude = file.longitude;
    return record;
}

} // namespace linas

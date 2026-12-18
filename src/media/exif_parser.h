#pragma once

#include <cstdint>
#include <string>

namespace linas {

/**
 * EXIF 解析封装（底层使用内置的 easyexif）。
 */
class CExifParser {
public:
    struct Info {
        int64_t     taken = 0;        // 拍摄时间（unix 秒，0 表示未知）
        double      latitude = 0.0;
        double      longitude = 0.0;
        int         orientation = 0;  // EXIF Orientation（1-8，5-8 表示旋转 90/270）
        std::string make;             // 相机厂商
        std::string model;            // 相机型号
    };

    /** 从 JPEG 数据解析 EXIF；成功返回 true。 */
    static bool Parse(const char* data, int length, Info& info);
};

} // namespace linas

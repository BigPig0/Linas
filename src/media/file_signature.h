#pragma once

#include <string>

#include "metadata.h" // MediaKind

namespace linas {

/**
 * 通过文件头字节识别媒体格式。
 *
 * 支持常见图片（jpg/png/bmp/tif/gif/webp）与视频（avi/mp4/mov/mpeg）。
 */
class CFileSignature {
public:
    /** 读取用于识别的文件头长度。 */
    static const int kProbeSize = 64 * 1024;

    /**
     * 识别格式。
     * @param data   文件头数据
     * @param length 数据长度
     * @param kind   输出：媒体类别
     * @return 格式名（小写）；未知返回空串
     */
    static std::string Detect(const char* data, int length, MediaKind& kind);
};

} // namespace linas

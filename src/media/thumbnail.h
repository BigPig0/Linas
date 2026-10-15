#pragma once

#include <string>

namespace linas {

/**
 * 缩略图生成（基于 ffmpeg）。
 *
 * 对图片解码后缩放；对视频取首帧。输出为 PNG。
 * 若构建时未找到 ffmpeg，则始终返回 false（功能降级）。
 */
class CThumbnailer {
public:
    /**
     * 生成缩略图。
     * @param srcPath 源文件（图片或视频）
     * @param dstPath 输出 png 路径
     * @param maxSize 长边最大像素
     * @return 成功与否
     */
    static bool Generate(const std::string& srcPath, const std::string& dstPath, int maxSize);
};

} // namespace linas

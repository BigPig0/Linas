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
     * @param atMs    视频取帧位置（毫秒；0 = 首帧。片头常是黑屏/厂标，海报建议取 10% 处）
     * @return 成功与否
     */
    static bool Generate(const std::string& srcPath, const std::string& dstPath, int maxSize,
                         int64_t atMs = 0);

    /**
     * 一次打开同时取「时长 + 封面帧」。
     *
     * 视频扫描时原本先 ProbeDurationMs 再 Generate —— 同一个文件要
     * 打开容器并 find_stream_info 两次（大 MKV 每次几十到几百毫秒）。
     *
     * @param durationMs  输出时长（毫秒；失败/未知为 0），可为 nullptr
     * @param coverPercent 视频取帧位置（按时长百分比；片头多是黑屏，默认 10%）
     * @param fallbackMs  未知时长时的取帧位置（毫秒；图片会忽略）
     */
    static bool GenerateWithDuration(const std::string& srcPath, const std::string& dstPath,
                                     int maxSize, int64_t* durationMs = nullptr,
                                     int coverPercent = 10, int64_t fallbackMs = 0);

    /**
     * 探测媒体时长（毫秒；基于 ffmpeg 的容器时长）。
     * 不支持的格式/无 ffmpeg 时返回 0。
     */
    static int64_t ProbeDurationMs(const std::string& srcPath);
};

} // namespace linas

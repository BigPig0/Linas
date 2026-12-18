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
     * 生成「看图预览」：渐进式 JPEG（progressive / interlaced），长边不超过 maxSize。
     *
     * 灯箱大图用：先显示缩略图（模糊放大），预览加载完淡入替换——慢网下先见全貌，
     * 划走就不必下原图。转换失败（ImageMagick 不可用等）返回 false，由调用方
     * 回退直发原图。
     *
     * @param srcPath 源图片
     * @param dstPath 输出 jpeg 路径
     * @param maxSize 长边最大像素（默认 2560）
     * @param quality JPEG 质量（默认 87）
     */
    static bool GeneratePreview(const std::string& srcPath, const std::string& dstPath,
                                int maxSize = 2560, int quality = 87);

    /**
     * 只读文件头解析图片像素尺寸（JPEG 基线/渐进、PNG、GIF、WebP），不整读大图。
     * 扫描入库时记录尺寸；灯箱首帧按铺满比例显示也依赖它。
     */
    static bool ProbeImageSize(const std::string& path, int& width, int& height);

    /** 从扫描已读入的文件头缓冲区解析尺寸（JPEG 需 SOF 在缓冲内） */
    static bool ProbeImageSizeFromBuffer(const unsigned char* data, size_t length,
                                         int& width, int& height);

    /**
     * 探测媒体时长（毫秒；基于 ffmpeg 的容器时长）。
     * 不支持的格式/无 ffmpeg 时返回 0。
     */
    static int64_t ProbeDurationMs(const std::string& srcPath);
};

} // namespace linas

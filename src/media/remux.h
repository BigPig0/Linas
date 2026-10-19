#pragma once

#include <cstdint>
#include <string>

namespace linas {

/**
 * 视频/音频转封装（remux）：只重排容器，不重新编码（`-c copy` 语义）。
 *
 * 用途：把 mkv/avi/mov 等容器里的 H.264/AAC 流转成 mp4，提升浏览器/移动端兼容性，
 * 代价接近磁盘拷贝（远低于转码）。
 *
 * 说明：
 * - 阻塞调用（大量磁盘 IO），必须在工作线程执行；
 * - 输出固定为 mp4；失败时会删除半成品；
 * - 构建时未启用 ffmpeg 则始终返回 false（功能降级）。
 */
class CVideoRemux {
public:
    struct Result {
        uint64_t inputBytes = 0;
        int      videoStreams = 0;
        int      audioStreams = 0;
        int64_t  durationMs = 0;
    };

    /** 把 src 的音视频流复制到 mp4（dst）；失败时 error 给原因 */
    static bool Run(const std::string& src, const std::string& dst, Result* result,
                    std::string& error);

    /** 建议的输出路径：<同目录>/<主名>.mp4；若与源相同则 <主名>.remux.mp4 */
    static std::string SuggestOutput(const std::string& src);
};

} // namespace linas

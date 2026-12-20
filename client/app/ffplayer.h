#pragma once

/**
 * @file ffplayer.h
 * @brief 客户端内置 FFmpeg 播放引擎（软件解码 + WASAPI 音频 + GDI 视频呈现）
 *
 * 目标：客户端不依赖服务器转码，直接播放 MKV/MP4/TS 等容器与
 * H.264/HEVC/AV1/DTS/TrueHD/FLAC/AC3 等编码；支持多音轨、多字幕
 * （文本 + 位图 idx/sub / PGS）与本地分辨率缩放。
 */

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace linas {

class FfPlayer {
public:
    struct Track {
        int streamIndex = -1;
        std::string label;
    };
    struct TextCue {
        long long startMs = 0;
        long long endMs = 0;
        std::string text;
    };
    struct BitmapCue {
        long long startMs = 0;
        long long endMs = 0;
        int x = 0, y = 0, w = 0, h = 0;   // 视频像素坐标系
        std::vector<uint32_t> argb;        // w*h，0xAARRGGBB
    };

    FfPlayer();
    ~FfPlayer();
    FfPlayer(const FfPlayer&) = delete;
    FfPlayer& operator=(const FfPlayer&) = delete;

    /** 打开媒体（url 可以是 http(s) 或本地文件）；videoHwnd 用于 GDI 呈现 */
    bool Open(const std::string& url, void* videoHwnd, std::string& err);

    /** 帧回调呈现模式：设置后 Open 的 videoHwnd 可传 nullptr，解码线程直接输出
     *  BGRA 帧（由调用方经 SwapChainPanel 等呈现；缩放/铺满由面板处理） */
    void SetFrameCallback(std::function<void(const std::uint8_t* bgra, int width,
                                             int height, int stride)> callback);

    void Close();
    /** 仅请求中断当前 Open/播放（不释放资源）；用于跨线程取消，由持有者随后 Close */
    void Abort();

    void Play();
    void Pause();
    [[nodiscard]] bool IsPaused() const;

    /** 跳转（毫秒） */
    void Seek(long long ms);
    /** 音量 0..1 / 静音 */
    void SetVolume(float volume);
    void SetMuted(bool muted);
    /** 播放倍率（0.25..4；音频按倍率变速，视频跟随时钟） */
    void SetRate(double rate);
    [[nodiscard]] double Rate() const;
    /** 输出分辨率上限：0=原画，1080/720/480 */
    void SetMaxHeight(int px);

    /** 音轨/字幕选择（streamIndex 来自 Track；字幕 -1 = 关闭） */
    [[nodiscard]] std::vector<Track> AudioTracks() const;
    [[nodiscard]] std::vector<Track> SubtitleTracks() const;
    void SelectAudio(int streamIndex);
    void SelectSubtitle(int streamIndex);
    [[nodiscard]] int CurrentAudio() const;
    [[nodiscard]] int CurrentSubtitle() const;

    [[nodiscard]] long long PositionMs() const;
    [[nodiscard]] long long DurationMs() const;
    [[nodiscard]] int VideoWidth() const;
    [[nodiscard]] int VideoHeight() const;
    [[nodiscard]] bool HasVideo() const;
    [[nodiscard]] bool Ended() const;
    [[nodiscard]] bool Failed() const;
    [[nodiscard]] std::string Error() const;

    /** 取当前时刻字幕（文本 + 位图，线程安全） */
    void SnapshotSubtitles(long long posMs, std::string& text,
                           std::vector<BitmapCue>& bitmaps) const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace linas

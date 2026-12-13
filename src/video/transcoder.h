#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace linas {

/**
 * 在线转码（fMP4 分块输出）。
 *
 * 用途：源是浏览器不支持的编码（4K HEVC / DoVi / TrueHD…）时，实时转成
 * H.264 + AAC 的 **fragmented MP4**，由 HTTP 分块发给浏览器直接播放。
 *
 * 特性与边界：
 * - 纯 CPU 软编（libx264 + aac），**不依赖 /dev/dri**；机器越强越流畅，
 *   弱机可能慢于实时（表现为缓冲/变慢），功能本身仍可用；
 * - 构建时未启用 ffmpeg 或找不到 H.264 编码器时，Create() 返回 nullptr（调用方回 501）；
 * - 生产者是独立线程，消费者是事件循环（按 tick 取数据，带背压上限），
 *   连接断开时 Cancel() 让生产者立即停止。
 */
class CTranscodeSession : public std::enable_shared_from_this<CTranscodeSession> {
public:
    struct Options {
        int    maxHeight = 720;        // 0 = 保持原高度（仍会转码换编码）
        int    videoBitrateKbps = 2000;
        int    audioBitrateKbps = 128;
        double startSec = 0.0;         // 从第几秒开始（续播/拖动）
        /** 音轨选择：源文件的音频流序号；-1 = 自动选最佳 */
        int    audioStreamIndex = -1;
        /**
         * 视频直通（不重编码），只把音轨转 AAC。
         * 用于「画面浏览器能解、音轨（TrueHD/DTS/AC3…）不能解」的片源：
         * CPU 开销几乎为零，画质无损；maxHeight 忽略。
         */
        bool   copyVideo = false;
    };

    /** 创建会话（会先探测容器/编码器）；不可用返回 nullptr 并给出原因 */
    static std::shared_ptr<CTranscodeSession> Create(const std::string& source,
                                                     const Options& options,
                                                     std::string& error);

    /**
     * 把转码结果直接写成 mp4 文件（阻塞；在后台/工作线程调用）。
     * 输出为 fragmented MP4（frag_keyframe + empty_moov），现代浏览器可直接播放；
     * 失败时删除半成品。成功只表示转码完成，源文件不会被修改。
     */
    static bool RunToFile(const std::string& source, const std::string& output,
                          const Options& options, std::string& error);

    ~CTranscodeSession();

    /** 启动转码线程（只调一次） */
    void Start();

    struct Chunk {
        std::string data;
        bool        finished = false;   // 已结束（可能带 error）
        std::string error;
    };
    /** 事件循环调用：取一段输出（最多 maxBytes） */
    Chunk Take(size_t maxBytes);

    /** 停止（连接断开/客户端取消） */
    void Cancel();
    bool Running() const;

    const Options& OptionsOf() const { return m_options; }

private:
    CTranscodeSession() = default;
    friend struct SessionAccess;      // AVIO 回调入口（transcoder.cpp）

    void Worker();
    /** AVIO write 回调：把编码后的字节放进队列（背压上限 4MB） */
    int  Append(const uint8_t* data, int size);
    void Finish(const std::string& error);

    std::string              m_source;
    struct Options           m_options;

    std::mutex               m_mutex;
    std::condition_variable  m_cv;           // 生产者等待"队列有空间"
    std::condition_variable  m_spaceCv;
    std::deque<std::string>  m_chunks;
    size_t                   m_queued = 0;
    bool                     m_finished = false;
    bool                     m_cancelled = false;
    std::string              m_error;
    mutable std::mutex       m_stateMutex;
    bool                     m_running = false;
};

/**
 * 探测文件首个音轨的编码名（如 "truehd"/"dts"/"ac3"/"aac"）。
 * 播放器据此判断浏览器能否直接解码；无 ffmpeg / 无音轨 / 打不开时返回空串。
 */
std::string ProbeAudioCodecName(const std::string& path);

/** 容器内音频流（多音轨选择用） */
struct AudioTrackInfo {
    int         streamIndex = 0;   // AVFormatContext 的流序号
    std::string codec;             // aac/ac3/dts/truehd...
    std::string language;          // ISO 639-2
    std::string title;             // 容器元数据 title
    int         channels = 0;
    int         sampleRate = 0;
    bool        browserSupported = false;  // aac/mp3/opus/vorbis/flac
};

/** 列出容器内所有音频流（只读头部）。 */
std::vector<AudioTrackInfo> ProbeAudioTracks(const std::string& path);

/** 内嵌字幕流（容器内多语言字幕轨） */
struct EmbeddedSubtitle {
    int         streamIndex = 0;
    std::string codec;      // ass / subrip / mov_text / hdmv_pgs_subtitle ...
    std::string language;   // 容器元数据 language（ISO 639-2）
    std::string title;      // 容器元数据 title
};

/** 列出容器内所有字幕流（不做解码，只读头部）。 */
std::vector<EmbeddedSubtitle> ProbeEmbeddedSubtitles(const std::string& path);

/**
 * 单次顺序读盘提取**全部**文本字幕轨（ASS/SSA/SRT/mov_text/WebVTT）→ WebVTT。
 * 大文件（Remux）需要顺序读完整个容器，可能耗时数分钟，调用方必须放到后台线程。
 * 图形字幕（PGS/VobSub）无法转换，跳过。out: 流序号 → WebVTT 文本。
 */
bool ExtractTextSubtitles(const std::string& path, std::map<int, std::string>& out,
                          std::string& error);

/**
 * 把内嵌字幕流解码并转成 WebVTT 文本（供浏览器 <track> 使用）。
 * 图形字幕（PGS/VobSub）无法转换时返回空串并给出 error。
 */
std::string ExtractEmbeddedSubtitleVtt(const std::string& path, int streamIndex,
                                       std::string& error);

/** 容器时长（秒）；未知/打不开返回 0。 */
double ProbeDurationSeconds(const std::string& path);

} // namespace linas

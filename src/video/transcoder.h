#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <memory>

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

} // namespace linas

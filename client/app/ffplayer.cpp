/**
 * @file ffplayer.cpp
 * @brief 客户端 FFmpeg 播放引擎实现
 *
 * 线程模型：
 *  - media 线程：demux + 视频解码/按音频时钟呈现 + 字幕解码
 *  - audio 线程：音频包解码 -> swresample -> WASAPI 共享模式输出，并作为主时钟
 * 渲染：sws_scale 到 BGRA，StretchDIBits 到 videoHost（GDI）。
 */

#include "ffplayer.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <audioclient.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/display.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/time.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <rdcore/log.h>

namespace linas {
namespace {

void FfDbg(const char* msg) {
    if (std::getenv("LINAS_VIDEO_LOG") == nullptr) return;
    const char* base = std::getenv("TEMP");
    const std::string path = std::string(base ? base : ".") + "/linas_video.log";
    std::FILE* f = std::fopen(path.c_str(), "ab");
    if (!f) return;
    std::fprintf(f, "[ff] %s\n", msg);
    std::fclose(f);
}

constexpr int kMaxAudioQueue = 400;      // 音频包队列上限（约数秒）
constexpr int kMaxVideoFrames = 12;      // 视频解码提前量
constexpr int kMaxCueSeconds = 120;      // 字幕缓存窗口

long long FramePtsMs(AVFrame* frame, AVRational timeBase) {
    if (frame->best_effort_timestamp == AV_NOPTS_VALUE) return -1;
    return av_rescale_q(frame->best_effort_timestamp, timeBase, AVRational{1, 1000});
}

long long PacketPtsMs(AVPacket* packet, AVRational timeBase) {
    if (packet->pts == AV_NOPTS_VALUE) return -1;
    return av_rescale_q(packet->pts, timeBase, AVRational{1, 1000});
}

std::string StripAssTags(const std::string& input) {
    std::string out;
    out.reserve(input.size());
    for (size_t i = 0; i < input.size(); ++i) {
        const char c = input[i];
        if (c == '{') {
            const size_t end = input.find('}', i);
            if (end == std::string::npos) break;
            i = end;
            continue;
        }
        if (c == '<') {
            const size_t end = input.find('>', i);
            if (end == std::string::npos) continue;
            i = end;
            continue;
        }
        if (c == '\\' && i + 1 < input.size() && (input[i + 1] == 'N' || input[i + 1] == 'n')) {
            out.push_back('\n');
            ++i;
            continue;
        }
        out.push_back(c);
    }
    // 去掉首尾空白
    const size_t begin = out.find_first_not_of(" \t\r\n");
    const size_t end = out.find_last_not_of(" \t\r\n");
    return begin == std::string::npos ? std::string() : out.substr(begin, end - begin + 1);
}

/** AVSubtitleRect -> ARGB（支持 pal8+alpha 与 RGBA 两种形态） */
bool RectToArgb(const AVSubtitleRect* rect, std::vector<uint32_t>& out, int& x, int& y,
                int& w, int& h) {
    if (rect == nullptr || rect->data[0] == nullptr) return false;
    x = rect->x;
    y = rect->y;
    w = rect->w;
    h = rect->h;
    if (w <= 0 || h <= 0 || w > 4096 || h > 4096) return false;
    out.assign(static_cast<size_t>(w) * h, 0);
    const bool paletted = rect->data[1] != nullptr && rect->data[2] != nullptr &&
                          rect->linesize[0] >= w;
    if (paletted) {
        const uint32_t* palette = reinterpret_cast<const uint32_t*>(rect->data[2]);
        for (int row = 0; row < h; ++row) {
            const uint8_t* indexRow = rect->data[0] + row * rect->linesize[0];
            const uint8_t* alphaRow = rect->data[1] + row * rect->linesize[1];
            uint32_t* dst = out.data() + static_cast<size_t>(row) * w;
            for (int col = 0; col < w; ++col) {
                const uint8_t index = indexRow[col];
                const uint8_t alpha = alphaRow != nullptr ? alphaRow[col] : 0xFF;
                const uint32_t color = palette[index];
                // palette 通常为 0xAARRGGBB
                const uint32_t a = (color >> 24) & 0xFF;
                const uint32_t finalAlpha = alpha * a / 255;
                dst[col] = (finalAlpha << 24) | (color & 0x00FFFFFF);
            }
        }
        return true;
    }
    // 已是 32 位 RGBA/ARGB
    if (rect->linesize[0] >= w * 4) {
        for (int row = 0; row < h; ++row) {
            const uint32_t* src =
                reinterpret_cast<const uint32_t*>(rect->data[0] + row * rect->linesize[0]);
            uint32_t* dst = out.data() + static_cast<size_t>(row) * w;
            std::memcpy(dst, src, static_cast<size_t>(w) * 4);
        }
        return true;
    }
    return false;
}

} // namespace

// ============================ 实现 ============================

struct FfPlayer::Impl {
    std::string url;
    HWND videoHwnd = nullptr;
    std::function<void(const std::uint8_t*, int, int, int)> frameCb;

    AVFormatContext* fmt = nullptr;
    int videoIndex = -1;
    int audioIndex = -1;
    int subtitleIndex = -1;

    AVCodecContext* vdec = nullptr;
    AVCodecContext* adec = nullptr;
    AVCodecContext* sdec = nullptr;

    AVRational vTimeBase{1, 1000};
    AVRational aTimeBase{1, 1000};
    AVRational sTimeBase{1, 1000};

    std::atomic<bool> abort_{false};
    std::atomic<bool> running_{false};
    std::atomic<bool> paused_{true};
    std::atomic<bool> ended_{false};
    std::atomic<bool> failed_{false};
    std::atomic<long long> seekRequestMs_{-1};
    std::atomic<long long> clockMs_{0};
    std::atomic<long long> durationMs_{0};
    std::atomic<int> maxHeight_{0};
    std::atomic<float> volume_{1.0f};
    std::atomic<bool> muted_{false};
    std::atomic<double> rate_{1.0};
    std::atomic<int> pendingAudio_{-1};
    std::atomic<int> pendingSubtitle_{-1};
    mutable std::mutex errorMutex_;
    std::string error_;

    int videoW_ = 0;
    int videoH_ = 0;
    int rotationCw_ = 0;   // 显示旋转（顺时针 0/90/180/270，来自 display matrix / rotate 元数据）
    std::vector<uint8_t> rotBgra_;

    // ---- 音频包队列（media -> audio） ----
    std::deque<AVPacket*> audioQueue_;
    std::mutex audioQueueMutex_;
    std::condition_variable audioQueueCond_;

    // ---- 视频帧队列 ----
    std::deque<AVFrame*> videoFrames_;
    SwsContext* sws_ = nullptr;
    int swsW_ = 0;
    int swsH_ = 0;
    std::vector<uint8_t> bgra_;
    BITMAPINFO bitmapInfo_{};

    // ---- 字幕 ----
    mutable std::mutex cuesMutex_;
    std::deque<TextCue> textCues_;
    std::deque<BitmapCue> bitmapCues_;

    // ---- 线程 ----
    std::thread mediaThread_;
    std::thread audioThread_;

    // ---- WASAPI ----
    IMMDeviceEnumerator* deviceEnumerator_ = nullptr;
    IAudioClient* audioClient_ = nullptr;
    IAudioRenderClient* audioRender_ = nullptr;
    ISimpleAudioVolume* audioVolume_ = nullptr;
    IAudioClock* audioClock_ = nullptr;
    HANDLE audioEvent_ = nullptr;
    WAVEFORMATEX* mixFormat_ = nullptr;
    UINT32 deviceBufferFrames_ = 0;
    UINT64 deviceFrequency_ = 0;
    UINT64 audioBaseDevicePos_ = 0;
    long long audioBaseMediaMs_ = 0;
    bool audioReady_ = false;
    bool audioStarted_ = false;
    float lastAppliedVolume_ = -1.0f;
    bool lastAppliedMute_ = false;
    int dbgAudioFrames_ = 0;
    bool dbgAudioPumped_ = false;
    UINT64 lastDevicePos_ = 0;
    std::atomic<bool> resetAudio_{false};
    std::atomic<bool> resumeRequest_{false};
    bool audioRunning_ = false;   // 仅音频线程访问
    SwrContext* swr_ = nullptr;
    int swrRate_ = 0;
    AVChannelLayout swrLayout_{};
    AVSampleFormat swrFormat_ = AV_SAMPLE_FMT_NONE;

    // 音频环形缓冲（按混音格式的样本，交错）
    std::mutex ringMutex_;
    std::condition_variable ringCond_;
    std::vector<uint8_t> ring_;
    size_t ringSize_ = 0;          // 字节
    size_t ringRead_ = 0;
    size_t ringWrite_ = 0;
    size_t ringUsed_ = 0;
    UINT32 bytesPerFrame_ = 4;     // mixFormat block align

    // 无音频时的墙钟
    long long wallBaseMs_ = 0;
    int64_t wallStartUs_ = 0;
    bool useAudioClock_ = false;

    bool loggedFirstFrame_ = false;
    bool loggedFirstPresent_ = false;

    // ---------------- 工具 ----------------
    static int InterruptCallback(void* opaque) {
        auto* self = static_cast<Impl*>(opaque);
        return self->abort_.load() ? 1 : 0;
    }

    void SetError(const std::string& message) {
        std::lock_guard<std::mutex> lock(errorMutex_);
        error_ = message;
        failed_ = true;
    }

    void ClearError() {
        std::lock_guard<std::mutex> lock(errorMutex_);
        error_.clear();
        failed_ = false;
    }

    [[nodiscard]] std::string ErrorText() const {
        std::lock_guard<std::mutex> lock(errorMutex_);
        return error_;
    }

    long long ClockNow() const {
        const double rate = std::clamp(rate_.load(), 0.25, 4.0);
        long long wall = wallBaseMs_;
        if (!paused_.load())
            wall += static_cast<long long>((av_gettime() - wallStartUs_) / 1000 * rate);
        if (useAudioClock_ && audioReady_ && audioClock_ != nullptr) {
            UINT64 pos = 0;
            UINT64 freq = deviceFrequency_;
            if (SUCCEEDED(audioClock_->GetPosition(&pos, &freq)) && freq > 0) {
                if (pos >= audioBaseDevicePos_) {
                    const long long deltaMs = static_cast<long long>(
                        (pos - audioBaseDevicePos_) * 1000 / freq / rate);
                    const long long audio = audioBaseMediaMs_ + deltaMs;
                    // 音频设备停摆时用墙钟兜底，避免画面永远等 0ms
                    return std::max(audio, wall);
                }
            }
        }
        return wall;
    }

    void RebaseWallClock(long long mediaMs) {
        wallBaseMs_ = mediaMs;
        wallStartUs_ = av_gettime();
    }

    void RebaseAudioClock(long long mediaMs) {
        audioBaseMediaMs_ = mediaMs;
        audioBaseDevicePos_ = 0;
        if (audioClock_ != nullptr) {
            UINT64 pos = 0;
            UINT64 freq = deviceFrequency_;
            if (SUCCEEDED(audioClock_->GetPosition(&pos, &freq))) {
                audioBaseDevicePos_ = pos;
                if (freq > 0) deviceFrequency_ = freq;
            }
        }
    }

    // ---------------- 打开/关闭 ----------------
    bool Open(const std::string& mediaUrl, void* hwnd, std::string& err) {
        url = mediaUrl;
        videoHwnd = static_cast<HWND>(hwnd);
        abort_ = false;
        ended_ = false;
        ClearError();

        AVIOInterruptCB interrupt{&Impl::InterruptCallback, this};
        fmt = avformat_alloc_context();
        if (fmt == nullptr) {
            err = "分配解复用上下文失败";
            return false;
        }
        fmt->interrupt_callback = interrupt;
        AVDictionary* options = nullptr;
        av_dict_set(&options, "reconnect", "1", 0);
        av_dict_set(&options, "rw_timeout", "20000000", 0);
        // 直连 HTTPS（自签证书）时跳过校验；未知选项会被 ffmpeg 忽略
        av_dict_set(&options, "tls_verify", "0", 0);
        av_dict_set(&options, "verify", "0", 0);
        const int ret = avformat_open_input(&fmt, url.c_str(), nullptr, &options);
        av_dict_free(&options);
        if (ret < 0) {
            char buf[256] = {};
            av_strerror(ret, buf, sizeof(buf));
            err = std::string("打开媒体失败：") + buf;
            Close();
            return false;
        }
        if (avformat_find_stream_info(fmt, nullptr) < 0) {
            err = "读取媒体流信息失败（格式不支持或文件损坏）";
            Close();
            return false;
        }

        videoIndex = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
        audioIndex = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
        if (videoIndex < 0 && audioIndex < 0) {
            err = "文件里没有可播放的音视频流";
            Close();
            return false;
        }
        rotationCw_ = 0;
        if (videoIndex >= 0) {
            AVStream* stream = fmt->streams[videoIndex];
            vTimeBase = stream->time_base;
            videoW_ = stream->codecpar->width;
            videoH_ = stream->codecpar->height;
            // 手机竖拍等视频带显示旋转矩阵：提取顺时针旋转角（0/90/180/270）
            for (unsigned k = 0; k < stream->codecpar->nb_coded_side_data; ++k) {
                const auto& sd = stream->codecpar->coded_side_data[k];
                if (sd.type == AV_PKT_DATA_DISPLAYMATRIX && sd.data != nullptr) {
                    const double deg = av_display_rotation_get(
                        reinterpret_cast<const int32_t*>(sd.data));
                    if (deg == deg) {   // 非 NaN
                        int cw = static_cast<int>(std::lround(-deg)) % 360;
                        if (cw < 0) cw += 360;
                        rotationCw_ = ((cw + 45) / 90 * 90) % 360;
                    }
                    break;
                }
            }
            if (rotationCw_ == 0) {
                if (AVDictionaryEntry* e = av_dict_get(stream->metadata, "rotate", nullptr, 0)) {
                    int cw = std::atoi(e->value) % 360;
                    if (cw < 0) cw += 360;
                    rotationCw_ = ((cw + 45) / 90 * 90) % 360;
                }
            }
            if (rotationCw_ == 90 || rotationCw_ == 270)
                std::swap(videoW_, videoH_);   // 对外报告显示方向尺寸
        }
        if (fmt->duration > 0) durationMs_ = fmt->duration / 1000;

        if (videoIndex >= 0 && !OpenVideoDecoder(videoIndex, err)) {
            Close();
            return false;
        }
        if (audioIndex >= 0) {
            if (!OpenAudioDecoder(audioIndex, err)) {
                audioIndex = -1;   // 音频失败不致命，尽量放视频
            } else {
                useAudioClock_ = true;
            }
        }
        InitWasapi();
        if (!audioReady_) {
            // 没有可用音频设备：只放视频，避免音频队列把解复用线程堵死
            LRI("ffplayer: WASAPI 不可用，转为纯视频播放");
            if (adec != nullptr) avcodec_free_context(&adec);
            audioIndex = -1;
            useAudioClock_ = false;
        }
        if (!useAudioClock_ && videoIndex >= 0) RebaseWallClock(0);
        return true;
    }

    bool OpenVideoDecoder(int index, std::string& err) {
        AVStream* stream = fmt->streams[index];
        const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
        if (codec == nullptr) {
            err = "找不到视频解码器：" + std::string(avcodec_get_name(stream->codecpar->codec_id));
            return false;
        }
        vdec = avcodec_alloc_context3(codec);
        if (vdec == nullptr || avcodec_parameters_to_context(vdec, stream->codecpar) < 0 ||
            avcodec_open2(vdec, codec, nullptr) < 0) {
            err = "打开视频解码器失败";
            return false;
        }
        vdec->thread_count = 0;   // 自动多线程
        return true;
    }

    bool OpenAudioDecoder(int index, std::string& err) {
        AVStream* stream = fmt->streams[index];
        const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
        if (codec == nullptr) {
            err = "找不到音频解码器：" + std::string(avcodec_get_name(stream->codecpar->codec_id));
            return false;
        }
        if (adec != nullptr) {
            avcodec_free_context(&adec);
        }
        adec = avcodec_alloc_context3(codec);
        if (adec == nullptr || avcodec_parameters_to_context(adec, stream->codecpar) < 0 ||
            avcodec_open2(adec, codec, nullptr) < 0) {
            err = "打开音频解码器失败";
            return false;
        }
        aTimeBase = stream->time_base;
        if (swr_ != nullptr) {
            swr_free(&swr_);
            swrRate_ = 0;
        }
        return true;
    }

    bool OpenSubtitleDecoder(int index) {
        if (sdec != nullptr) {
            avcodec_free_context(&sdec);
        }
        if (index < 0 || index >= static_cast<int>(fmt->nb_streams)) return true;
        AVStream* stream = fmt->streams[index];
        const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
        if (codec == nullptr) return false;
        sdec = avcodec_alloc_context3(codec);
        if (sdec == nullptr || avcodec_parameters_to_context(sdec, stream->codecpar) < 0 ||
            avcodec_open2(sdec, codec, nullptr) < 0) {
            avcodec_free_context(&sdec);
            return false;
        }
        sTimeBase = stream->time_base;
        return true;
    }

    // ---------------- WASAPI ----------------
    void InitWasapi() {
        auto fail = [](const char* step) {
            LRE("ffplayer: WASAPI 初始化失败（%s）", step);
            FfDbg((std::string("WASAPI fail ") + step).c_str());
        };
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                    IID_PPV_ARGS(&deviceEnumerator_)))) {
            fail("MMDeviceEnumerator");
            return;
        }
        if (deviceEnumerator_ == nullptr) return;
        if (FAILED(deviceEnumerator_->GetDefaultAudioEndpoint(eRender, eConsole, &device_))) {
            fail("GetDefaultAudioEndpoint");
            return;
        }
        if (FAILED(device_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                     reinterpret_cast<void**>(&audioClient_)))) {
            fail("Activate IAudioClient");
            return;
        }
        if (FAILED(audioClient_->GetMixFormat(&mixFormat_)) || mixFormat_ == nullptr) {
            fail("GetMixFormat");
            return;
        }
        bytesPerFrame_ = mixFormat_->nBlockAlign;
        if (FAILED(audioClient_->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                            AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 200000, 0,
                                            mixFormat_, nullptr))) {
            fail("Initialize");
            return;
        }
        audioEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (audioEvent_ == nullptr || FAILED(audioClient_->SetEventHandle(audioEvent_))) {
            fail("SetEventHandle");
            return;
        }
        if (FAILED(audioClient_->GetBufferSize(&deviceBufferFrames_))) {
            fail("GetBufferSize");
            return;
        }
        if (FAILED(audioClient_->GetService(IID_PPV_ARGS(&audioRender_)))) {
            fail("IAudioRenderClient");
            return;
        }
        if (FAILED(audioClient_->GetService(IID_PPV_ARGS(&audioVolume_)))) {
            fail("ISimpleAudioVolume");
            return;
        }
        audioClient_->GetService(IID_PPV_ARGS(&audioClock_));
        ringSize_ = static_cast<size_t>(deviceBufferFrames_) * bytesPerFrame_ * 8;
        ring_.assign(ringSize_, 0);
        ringRead_ = ringWrite_ = ringUsed_ = 0;
        audioReady_ = true;
        LRI("ffplayer: WASAPI 就绪 %u Hz / %u ch / buffer %u frames", mixFormat_->nSamplesPerSec,
            mixFormat_->nChannels, deviceBufferFrames_);
        char dbg[96];
        std::snprintf(dbg, sizeof(dbg), "WASAPI ready %u Hz %u ch buf=%u", mixFormat_->nSamplesPerSec,
                      mixFormat_->nChannels, deviceBufferFrames_);
        FfDbg(dbg);
    }

    void StopAudio(bool reset) {
        if (audioClient_ == nullptr) return;
        if (audioStarted_) {
            audioClient_->Stop();
            audioStarted_ = false;
        }
        if (reset) audioClient_->Reset();
        std::lock_guard<std::mutex> lock(ringMutex_);
        ringRead_ = ringWrite_ = ringUsed_ = 0;
    }

    void StartAudio() {
        if (audioClient_ == nullptr || audioStarted_) return;
        const HRESULT hr = audioClient_->Start();
        if (SUCCEEDED(hr)) {
            audioStarted_ = true;
            lastDevicePos_ = 0;
            RebaseAudioClock(clockMs_);
            LRI("ffplayer: WASAPI Start 成功（mark=%lldms）", clockMs_.load());
            FfDbg("WASAPI Start ok");
        } else {
            LRE("ffplayer: WASAPI Start 失败 hr=0x%08lX", static_cast<unsigned long>(hr));
            FfDbg("WASAPI Start FAILED");
        }
    }

    // 写设备（音频线程），不足补静音
    void PumpWasapi() {
        if (!audioReady_ || audioRender_ == nullptr || paused_.load()) return;
        UINT32 padding = 0;
        if (FAILED(audioClient_->GetCurrentPadding(&padding))) return;
        UINT32 avail = deviceBufferFrames_ >= padding ? deviceBufferFrames_ - padding : 0;
        if (avail == 0) return;
        BYTE* buffer = nullptr;
        if (FAILED(audioRender_->GetBuffer(avail, &buffer)) || buffer == nullptr) return;
        size_t written = 0;
        {
            std::lock_guard<std::mutex> lock(ringMutex_);
            size_t bytes = static_cast<size_t>(avail) * bytesPerFrame_;
            if (ringUsed_ < bytes) bytes = ringUsed_;
            const size_t bytesToWrite = bytes;
            size_t remaining = bytesToWrite;
            while (remaining > 0) {
                const size_t contiguous =
                    std::min(remaining, ringSize_ - (ringRead_ % ringSize_));
                std::memcpy(buffer + written, ring_.data() + (ringRead_ % ringSize_),
                            contiguous);
                ringRead_ = (ringRead_ + contiguous) % ringSize_;
                remaining -= contiguous;
                written += contiguous;
            }
            ringUsed_ -= bytesToWrite;
        }
        if (!dbgAudioPumped_ && written > 0) {
            dbgAudioPumped_ = true;
            FfDbg("WASAPI pumped audio bytes");
        }
        if (written < static_cast<size_t>(avail) * bytesPerFrame_)
            std::memset(buffer + written, 0, static_cast<size_t>(avail) * bytesPerFrame_ - written);
        audioRender_->ReleaseBuffer(avail, 0);
        ringCond_.notify_one();
        // 时钟
        UINT64 pos = 0, freq = deviceFrequency_;
        if (audioClock_ != nullptr && SUCCEEDED(audioClock_->GetPosition(&pos, &freq)) &&
            freq > 0) {
            deviceFrequency_ = freq;
            if (pos >= audioBaseDevicePos_)
                clockMs_ = audioBaseMediaMs_ +
                           static_cast<long long>((pos - audioBaseDevicePos_) * 1000 / freq);
        }
    }

    void PushRing(const uint8_t* data, size_t bytes) {
        std::unique_lock<std::mutex> lock(ringMutex_);
        ringCond_.wait_for(lock, std::chrono::milliseconds(50), [&] {
            return ringUsed_ + bytes <= ringSize_ || !running_.load();
        });
        size_t remaining = bytes;
        size_t offset = 0;
        while (remaining > 0) {
            const size_t space = ringSize_ - ringUsed_;
            if (space == 0) break;
            const size_t chunk = std::min(remaining, space);
            const size_t contiguous = std::min(chunk, ringSize_ - (ringWrite_ % ringSize_));
            std::memcpy(ring_.data() + (ringWrite_ % ringSize_), data + offset, contiguous);
            ringWrite_ = (ringWrite_ + contiguous) % ringSize_;
            ringUsed_ += contiguous;
            remaining -= contiguous;
            offset += contiguous;
        }
    }

    // ---------------- 音频线程 ----------------
    void AudioLoop() {
        const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        AVFrame* frame = av_frame_alloc();
        AVPacket* packet = av_packet_alloc();
        while (running_.load()) {
            if (audioVolume_ != nullptr) {
                const float vol = volume_.load();
                const bool mute = muted_.load();
                if (vol != lastAppliedVolume_) {
                    audioVolume_->SetMasterVolume(vol, nullptr);
                    lastAppliedVolume_ = vol;
                }
                if (mute != lastAppliedMute_) {
                    audioVolume_->SetMute(mute ? TRUE : FALSE, nullptr);
                    lastAppliedMute_ = mute;
                }
            }
            // WASAPI Start/Stop 统一在音频线程执行（UI 线程 Play/Pause 只改原子标志）
            if (!paused_.load() && audioReady_ && !audioRunning_) {
                RebaseAudioClock(clockMs_.load());
                StartAudio();
                audioRunning_ = audioStarted_;
            } else if ((paused_.load() || !audioReady_) && audioRunning_) {
                StopAudio(false);
                audioRunning_ = false;
            }
            if (paused_.load() || !audioReady_) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }
            if (resetAudio_.exchange(false)) {
                StopAudio(true);
                if (adec != nullptr) avcodec_flush_buffers(adec);
                RebaseAudioClock(clockMs_.load());
                StartAudio();
            }
            // 选新音轨
            const int wantedAudio = pendingAudio_.load();
            if (wantedAudio >= 0 && wantedAudio != audioIndex) {
                std::string err;
                StopAudio(true);
                if (OpenAudioDecoder(wantedAudio, err)) {
                    audioIndex = wantedAudio;
                    useAudioClock_ = true;
                    avcodec_flush_buffers(adec);
                    RebaseAudioClock(clockMs_.load());
                    StartAudio();
                }
            }
            // 解码几个包
            bool decoded = false;
            for (int i = 0; i < 4 && running_.load(); ++i) {
                bool has = false;
                {
                    std::lock_guard<std::mutex> lock(audioQueueMutex_);
                    if (!audioQueue_.empty()) {
                        AVPacket* src = audioQueue_.front();
                        audioQueue_.pop_front();
                        av_packet_move_ref(packet, src);
                        av_packet_free(&src);
                        has = true;
                        audioQueueCond_.notify_all();
                    }
                }
                if (!has) break;
                if (adec == nullptr) {
                    av_packet_unref(packet);
                    continue;
                }
                if (avcodec_send_packet(adec, packet) < 0) {
                    av_packet_unref(packet);
                    continue;
                }
                av_packet_unref(packet);
                while (avcodec_receive_frame(adec, frame) == 0) {
                    ConvertAndQueue(frame);
                    decoded = true;
                }
            }
            WaitForSingleObject(audioEvent_, decoded ? 0 : 8);
            PumpWasapi();
        }
        av_frame_free(&frame);
        av_packet_free(&packet);
        if (SUCCEEDED(co)) CoUninitialize();
    }

    void ConvertAndQueue(AVFrame* frame) {
        if (mixFormat_ == nullptr) return;
        if (swr_ == nullptr || swrRate_ != frame->sample_rate ||
            swrLayout_.nb_channels != frame->ch_layout.nb_channels) {
            if (swr_ != nullptr) swr_free(&swr_);
            AVChannelLayout inLayout{};
            if (av_channel_layout_copy(&inLayout, &frame->ch_layout) < 0) return;
            AVChannelLayout outLayout{};
            av_channel_layout_default(&outLayout, mixFormat_->nChannels);
            AVSampleFormat outFormat = AV_SAMPLE_FMT_S16;
            if (mixFormat_->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
                auto* ext = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(mixFormat_);
                if (ext->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)
                    outFormat = AV_SAMPLE_FMT_FLT;
            } else if (mixFormat_->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
                outFormat = AV_SAMPLE_FMT_FLT;
            }
            if (swr_alloc_set_opts2(&swr_, &outLayout, outFormat, mixFormat_->nSamplesPerSec,
                                    &inLayout, static_cast<AVSampleFormat>(frame->format),
                                    frame->sample_rate, 0, nullptr) < 0 ||
                swr_init(swr_) < 0) {
                swr_free(&swr_);
                swr_ = nullptr;
                av_channel_layout_uninit(&inLayout);
                av_channel_layout_uninit(&outLayout);
                return;
            }
            swrRate_ = frame->sample_rate;
            swrLayout_ = outLayout;
            swrFormat_ = outFormat;
            av_channel_layout_uninit(&inLayout);
        }
        const int outSamples = swr_get_out_samples(swr_, frame->nb_samples);
        if (outSamples <= 0) return;
        const int channels = mixFormat_->nChannels;
        const int bytesPerSample = (swrFormat_ == AV_SAMPLE_FMT_FLT) ? 4 : 2;
        std::vector<uint8_t> out(static_cast<size_t>(outSamples) * channels * bytesPerSample);
        uint8_t* outPtr[1] = {out.data()};
        const int converted = swr_convert(swr_, outPtr, outSamples,
                                          const_cast<const uint8_t**>(frame->extended_data),
                                          frame->nb_samples);
        if (converted > 0) {
            if (++dbgAudioFrames_ <= 2) FfDbg("audio frame decoded");
            const size_t bytes = static_cast<size_t>(converted) * channels * bytesPerSample;
            PushRing(out.data(), bytes);
        }
    }

    // ---------------- 视频/字幕 ----------------
    void PresentVideo() {
        if (videoHwnd == nullptr && !frameCb) return;
        int clientW = 0, clientH = 0;
        if (videoHwnd != nullptr) {
            RECT client{};
            GetClientRect(videoHwnd, &client);
            clientW = client.right - client.left;
            clientH = client.bottom - client.top;
            if (clientW <= 0 || clientH <= 0) return;
        }
        const long long clock = ClockNow();
        while (!videoFrames_.empty()) {
            AVFrame* frame = videoFrames_.front();
            const long long pts = FramePtsMs(frame, vTimeBase);
            if (pts >= 0 && pts > clock + 10) break;
            if (pts >= 0 && pts < clock - 300) {
                av_frame_free(&frame);
                videoFrames_.pop_front();
                continue;
            }
            RenderFrame(frame, clientW, clientH);
            if (!loggedFirstPresent_) {
                loggedFirstPresent_ = true;
                LRI("ffplayer: 首帧呈现 clock=%lldms pts=%lldms", clock,
                    FramePtsMs(frame, vTimeBase));
            }
            av_frame_free(&frame);
            videoFrames_.pop_front();
        }
    }

    void RenderFrame(AVFrame* frame, int clientW, int clientH) {
        if (frame->width <= 0 || frame->height <= 0) return;
        if (frameCb) {
            // 帧回调模式：按原生尺寸输出 BGRA，缩放/铺满由呈现面板处理
            const int w = frame->width;
            const int h = frame->height;
            if (sws_ == nullptr || swsW_ != w || swsH_ != h) {
                sws_freeContext(sws_);
                sws_ = sws_getContext(frame->width, frame->height,
                                      static_cast<AVPixelFormat>(frame->format),
                                      w, h, AV_PIX_FMT_BGRA, SWS_BILINEAR,
                                      nullptr, nullptr, nullptr);
                swsW_ = w;
                swsH_ = h;
                bgra_.resize(static_cast<size_t>(w) * h * 4);
            }
            if (sws_ == nullptr) return;
            uint8_t* dstData[4] = {bgra_.data(), nullptr, nullptr, nullptr};
            int dstStride[4] = {w * 4, 0, 0, 0};
            sws_scale(sws_, frame->data, frame->linesize, 0, frame->height,
                      dstData, dstStride);
            if (rotationCw_ == 0) {
                frameCb(bgra_.data(), w, h, w * 4);
                return;
            }
            // 按显示矩阵旋转 BGRA（90/270 输出宽高互换）
            const bool swapDims = rotationCw_ == 90 || rotationCw_ == 270;
            const int ow = swapDims ? h : w;
            const int oh = swapDims ? w : h;
            rotBgra_.resize(static_cast<size_t>(ow) * oh * 4);
            const uint8_t* src = bgra_.data();
            uint8_t* dst = rotBgra_.data();
            for (int y = 0; y < h; ++y) {
                const uint32_t* srow =
                    reinterpret_cast<const uint32_t*>(src + static_cast<size_t>(y) * w * 4);
                for (int x = 0; x < w; ++x) {
                    int dx = x, dy = y;
                    if (rotationCw_ == 90) {
                        dx = h - 1 - y;
                        dy = x;
                    } else if (rotationCw_ == 180) {
                        dx = w - 1 - x;
                        dy = h - 1 - y;
                    } else {   // 270
                        dx = y;
                        dy = w - 1 - x;
                    }
                    reinterpret_cast<uint32_t*>(dst + static_cast<size_t>(dy) * ow * 4)[dx] =
                        srow[x];
                }
            }
            frameCb(dst, ow, oh, ow * 4);
            return;
        }
        int maxHeight = maxHeight_.load();
        int targetH = clientH;
        int targetW = static_cast<int>(static_cast<long long>(frame->width) * targetH /
                                       frame->height);
        if (targetW > clientW) {
            targetW = clientW;
            targetH = static_cast<int>(static_cast<long long>(frame->height) * targetW /
                                       frame->width);
        }
        if (maxHeight > 0 && targetH > maxHeight) {
            targetH = maxHeight;
            targetW = static_cast<int>(static_cast<long long>(frame->width) * targetH /
                                       frame->height);
        }
        if (targetW <= 0 || targetH <= 0) return;
        if (sws_ == nullptr || swsW_ != targetW || swsH_ != targetH) {
            sws_freeContext(sws_);
            sws_ = sws_getContext(frame->width, frame->height,
                                  static_cast<AVPixelFormat>(frame->format), targetW, targetH,
                                  AV_PIX_FMT_BGRA, SWS_BILINEAR, nullptr, nullptr, nullptr);
            swsW_ = targetW;
            swsH_ = targetH;
            bgra_.resize(static_cast<size_t>(targetW) * targetH * 4);
            std::memset(&bitmapInfo_, 0, sizeof(bitmapInfo_));
            bitmapInfo_.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bitmapInfo_.bmiHeader.biWidth = targetW;
            bitmapInfo_.bmiHeader.biHeight = -targetH;   // 自上而下
            bitmapInfo_.bmiHeader.biPlanes = 1;
            bitmapInfo_.bmiHeader.biBitCount = 32;
            bitmapInfo_.bmiHeader.biCompression = BI_RGB;
        }
        if (sws_ == nullptr) return;
        uint8_t* dstData[4] = {bgra_.data(), nullptr, nullptr, nullptr};
        int dstStride[4] = {targetW * 4, 0, 0, 0};
        sws_scale(sws_, frame->data, frame->linesize, 0, frame->height, dstData, dstStride);

        HDC dc = GetDC(videoHwnd);
        if (dc == nullptr) return;
        RECT full{0, 0, clientW, clientH};
        HBRUSH black = CreateSolidBrush(RGB(0, 0, 0));
        FillRect(dc, &full, black);
        DeleteObject(black);
        const int x = (clientW - targetW) / 2;
        const int y = (clientH - targetH) / 2;
        SetStretchBltMode(dc, COLORONCOLOR);
        StretchDIBits(dc, x, y, targetW, targetH, 0, 0, targetW, targetH, bgra_.data(),
                      &bitmapInfo_, DIB_RGB_COLORS, SRCCOPY);
        ReleaseDC(videoHwnd, dc);
    }

    void DecodeSubtitle(AVPacket* packet) {
        if (sdec == nullptr) return;
        AVSubtitle subtitle{};
        int got = 0;
        const int ret = avcodec_decode_subtitle2(sdec, &subtitle, &got, packet);
        if (ret < 0 || got == 0) {
            avsubtitle_free(&subtitle);
            return;
        }
        const long long startMs =
            subtitle.pts != AV_NOPTS_VALUE ? subtitle.pts / 1000 : ClockNow();
        const long long endMs = startMs + static_cast<long long>(subtitle.end_display_time);
        std::string text;
        std::vector<BitmapCue> bitmaps;
        for (unsigned i = 0; i < subtitle.num_rects; ++i) {
            AVSubtitleRect* rect = subtitle.rects[i];
            if (rect == nullptr) continue;
            if (rect->ass != nullptr) {
                std::string piece = StripAssTags(rect->ass);
                if (!piece.empty()) {
                    if (!text.empty()) text += "\n";
                    text += piece;
                }
            } else if (rect->text != nullptr) {
                std::string piece = StripAssTags(rect->text);
                if (!piece.empty()) {
                    if (!text.empty()) text += "\n";
                    text += piece;
                }
            } else if (rect->data[0] != nullptr) {
                BitmapCue cue;
                if (RectToArgb(rect, cue.argb, cue.x, cue.y, cue.w, cue.h)) {
                    cue.startMs = startMs;
                    cue.endMs = endMs;
                    bitmaps.push_back(std::move(cue));
                }
            }
        }
        avsubtitle_free(&subtitle);

        std::lock_guard<std::mutex> lock(cuesMutex_);
        if (!text.empty()) {
            TextCue cue;
            cue.startMs = startMs;
            cue.endMs = endMs;
            cue.text = std::move(text);
            textCues_.push_back(std::move(cue));
        }
        for (auto& bitmap : bitmaps) bitmapCues_.push_back(std::move(bitmap));
        while (!textCues_.empty() && textCues_.front().endMs < startMs - kMaxCueSeconds * 1000)
            textCues_.pop_front();
        while (!bitmapCues_.empty() &&
               bitmapCues_.front().endMs < startMs - kMaxCueSeconds * 1000)
            bitmapCues_.pop_front();
    }

    // ---------------- 媒体线程 ----------------
    void SeekTo(long long targetMs) {
        if (fmt == nullptr) return;
        if (targetMs < 0) targetMs = 0;
        const int64_t targetUs = targetMs * 1000;
        if (avformat_seek_file(fmt, -1, INT64_MIN, targetUs, INT64_MAX,
                               AVSEEK_FLAG_BACKWARD) < 0 &&
            av_seek_frame(fmt, -1, targetUs, AVSEEK_FLAG_BACKWARD) < 0)
            return;
        if (vdec != nullptr) avcodec_flush_buffers(vdec);
        if (adec != nullptr) avcodec_flush_buffers(adec);
        if (sdec != nullptr) avcodec_flush_buffers(sdec);
        while (!videoFrames_.empty()) {
            AVFrame* frame = videoFrames_.front();
            av_frame_free(&frame);
            videoFrames_.pop_front();
        }
        {
            std::lock_guard<std::mutex> lock(audioQueueMutex_);
            for (AVPacket* packet : audioQueue_) av_packet_free(&packet);
            audioQueue_.clear();
        }
        {
            std::lock_guard<std::mutex> lock(cuesMutex_);
            textCues_.clear();
            bitmapCues_.clear();
        }
        clockMs_ = targetMs;
        RebaseWallClock(targetMs);
        RebaseAudioClock(targetMs);
        resetAudio_ = true;
        ended_ = false;
    }

    void MediaLoop() {
        AVPacket* packet = av_packet_alloc();
        AVFrame* frame = av_frame_alloc();
        int loopCount = 0;
        while (running_.load()) {
            ++loopCount;
            if (resumeRequest_.exchange(false)) {
                RebaseWallClock(clockMs_.load());
            }
            if (!paused_.load()) {
                clockMs_ = ClockNow();
            }
            const long long seekTarget = seekRequestMs_.exchange(-1);
            if (seekTarget >= 0) SeekTo(seekTarget);

            if (!paused_.load()) {
                if (useAudioClock_) {
                    clockMs_ = ClockNow();
                } else {
                    clockMs_ = ClockNow();
                }
            }
            // 字幕/音轨切换
            const int wantedSubtitle = pendingSubtitle_.load();
            if (wantedSubtitle != subtitleIndex) {
                subtitleIndex = wantedSubtitle;
                OpenSubtitleDecoder(subtitleIndex);
                std::lock_guard<std::mutex> lock(cuesMutex_);
                textCues_.clear();
                bitmapCues_.clear();
            }

            // 音频队列背压
            bool audioBlocked = false;
            {
                std::lock_guard<std::mutex> lock(audioQueueMutex_);
                audioBlocked = audioReady_ && audioQueue_.size() >= kMaxAudioQueue;
            }
            // 视频解码背压：队列领先时钟超过 250ms 时先呈现并等待，避免把整段
            // 视频瞬间解完（尾部覆盖队列、丢掉中间帧，表现为隔很久才跳一帧）
            bool videoAhead = false;
            if (videoIndex >= 0 && !videoFrames_.empty()) {
                // 用队尾（最新解出的帧）判断领先量；用队首会让队首永远停在
                // clock+250ms 附近并把真正要播的帧挤出队列。
                const long long backPts = FramePtsMs(videoFrames_.back(), vTimeBase);
                if (backPts >= 0 && backPts > ClockNow() + 250) videoAhead = true;
                if (videoFrames_.size() >= kMaxVideoFrames) videoAhead = true;
            }
            if (paused_.load()) {
                PresentVideo();
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }
            if (videoAhead) {
                PresentVideo();
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            if (!audioBlocked) {
                const int readResult = av_read_frame(fmt, packet);
                if (readResult >= 0) {
                    if (packet->stream_index == videoIndex) {
                        if (avcodec_send_packet(vdec, packet) == 0) {
                            while (avcodec_receive_frame(vdec, frame) == 0) {
                                if (!loggedFirstFrame_) {
                                    loggedFirstFrame_ = true;
                                    LRI("ffplayer: 首帧解码成功 %dx%d fmt=%d", frame->width,
                                        frame->height, frame->format);
                                }
                                AVFrame* copy = av_frame_clone(frame);
                                if (copy != nullptr) videoFrames_.push_back(copy);
                                if (videoFrames_.size() > kMaxVideoFrames) {
                                    AVFrame* old = videoFrames_.front();
                                    videoFrames_.pop_front();
                                    av_frame_free(&old);
                                }
                            }
                            av_frame_unref(frame);
                        }
                    } else if (packet->stream_index == audioIndex && audioIndex >= 0 &&
                               audioReady_) {
                        AVPacket* copy = av_packet_clone(packet);
                        if (copy != nullptr) {
                            std::lock_guard<std::mutex> lock(audioQueueMutex_);
                            audioQueue_.push_back(copy);
                            audioQueueCond_.notify_all();
                        }
                    } else if (packet->stream_index == subtitleIndex && subtitleIndex >= 0) {
                        DecodeSubtitle(packet);
                    }
                    av_packet_unref(packet);
                } else if (readResult == AVERROR_EOF) {
                    // EOF：等视频队列播完
                    if (videoFrames_.empty()) {
                        ended_ = true;
                        running_ = false;
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(30));
                } else {
                    static int readErrors = 0;
                    if (readErrors++ < 5) {
                        char buf[128] = {};
                        av_strerror(readResult, buf, sizeof(buf));
                        LRW("ffplayer: av_read_frame 失败：%s", buf);
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                }
            }

            PresentVideo();
            // 不在此处按空队列休眠：读取到音频等非视频包时也会走到这里，
            // 每次 3ms（Windows 定时器粒度 ~15ms）会把解复用节流到约 10 帧/秒。
        }
        av_packet_free(&packet);
        av_frame_free(&frame);
    }

    void Play() {
        if (fmt == nullptr) return;
        if (!running_) {
            running_ = true;
            paused_ = false;
            clockMs_ = 0;
            resumeRequest_ = true;
            mediaThread_ = std::thread([this] { MediaLoop(); });
            if (audioReady_) audioThread_ = std::thread([this] { AudioLoop(); });
        } else {
            // 只改原子标志：时钟重置与 WASAPI Start 分别由媒体/音频线程执行
            paused_ = false;
            resumeRequest_ = true;
        }
    }

    void Pause() {
        paused_ = true;   // 音频线程检测到后自行 StopAudio
    }

    void Close() {
        abort_ = true;
        running_ = false;
        audioQueueCond_.notify_all();
        ringCond_.notify_all();
        if (mediaThread_.joinable()) mediaThread_.join();
        if (audioThread_.joinable()) audioThread_.join();
        {
            std::lock_guard<std::mutex> lock(audioQueueMutex_);
            for (AVPacket* packet : audioQueue_) av_packet_free(&packet);
            audioQueue_.clear();
        }
        while (!videoFrames_.empty()) {
            AVFrame* frame = videoFrames_.front();
            av_frame_free(&frame);
            videoFrames_.pop_front();
        }
        if (sws_ != nullptr) sws_freeContext(sws_);
        sws_ = nullptr;
        if (swr_ != nullptr) swr_free(&swr_);
        swr_ = nullptr;
        if (sdec != nullptr) avcodec_free_context(&sdec);
        if (vdec != nullptr) avcodec_free_context(&vdec);
        if (adec != nullptr) avcodec_free_context(&adec);
        if (audioStarted_ && audioClient_ != nullptr) audioClient_->Stop();
        audioStarted_ = false;
        if (audioRender_ != nullptr) audioRender_->Release();
        audioRender_ = nullptr;
        if (audioVolume_ != nullptr) audioVolume_->Release();
        audioVolume_ = nullptr;
        if (audioClock_ != nullptr) audioClock_->Release();
        audioClock_ = nullptr;
        if (audioClient_ != nullptr) audioClient_->Release();
        audioClient_ = nullptr;
        if (device_ != nullptr) device_->Release();
        device_ = nullptr;
        if (deviceEnumerator_ != nullptr) deviceEnumerator_->Release();
        deviceEnumerator_ = nullptr;
        if (mixFormat_ != nullptr) CoTaskMemFree(mixFormat_);
        mixFormat_ = nullptr;
        if (audioEvent_ != nullptr) CloseHandle(audioEvent_);
        audioEvent_ = nullptr;
        if (fmt != nullptr) avformat_close_input(&fmt);
        fmt = nullptr;
        {
            std::lock_guard<std::mutex> lock(cuesMutex_);
            textCues_.clear();
            bitmapCues_.clear();
        }
    }

    IMMDevice* device_ = nullptr;
};

// ============================ 对外接口 ============================

FfPlayer::FfPlayer() : m_impl(std::make_unique<Impl>()) {}
FfPlayer::~FfPlayer() { Close(); }

bool FfPlayer::Open(const std::string& url, void* videoHwnd, std::string& err) {
    return m_impl->Open(url, videoHwnd, err);
}
void FfPlayer::Close() { m_impl->Close(); }
void FfPlayer::Abort() {
    m_impl->abort_ = true;
    m_impl->running_ = false;
    m_impl->audioQueueCond_.notify_all();
    m_impl->ringCond_.notify_all();
}
void FfPlayer::Play() { m_impl->Play(); }
void FfPlayer::Pause() { m_impl->Pause(); }
bool FfPlayer::IsPaused() const { return m_impl->paused_.load(); }

void FfPlayer::Seek(long long ms) {
    m_impl->seekRequestMs_ = ms < 0 ? 0 : ms;
}

void FfPlayer::SetFrameCallback(
    std::function<void(const std::uint8_t* bgra, int width, int height,
                       int stride)> callback) {
    m_impl->frameCb = std::move(callback);
}

void FfPlayer::SetVolume(float volume) {
    // 仅写原子值，由音频线程应用到 WASAPI（跨线程调用安全）
    m_impl->volume_ = std::clamp(volume, 0.0f, 1.0f);
}
void FfPlayer::SetMuted(bool muted) {
    m_impl->muted_ = muted;
}
void FfPlayer::SetMaxHeight(int px) { m_impl->maxHeight_ = px < 0 ? 0 : px; }
void FfPlayer::SetRate(double rate) {
    m_impl->rate_ = std::clamp(rate, 0.25, 4.0);
}
double FfPlayer::Rate() const { return m_impl->rate_.load(); }

std::vector<FfPlayer::Track> FfPlayer::AudioTracks() const {
    std::vector<Track> tracks;
    if (m_impl->fmt == nullptr) return tracks;
    for (unsigned i = 0; i < m_impl->fmt->nb_streams; ++i) {
        AVStream* stream = m_impl->fmt->streams[i];
        if (stream->codecpar == nullptr ||
            stream->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
            continue;
        Track track;
        track.streamIndex = static_cast<int>(i);
        std::string label;
        AVDictionaryEntry* lang = av_dict_get(stream->metadata, "language", nullptr, 0);
        AVDictionaryEntry* title = av_dict_get(stream->metadata, "title", nullptr, 0);
        if (title != nullptr && title->value != nullptr)
            label = title->value;
        else if (lang != nullptr && lang->value != nullptr)
            label = lang->value;
        if (label.empty()) label = avcodec_get_name(stream->codecpar->codec_id);
        const int channels = stream->codecpar->ch_layout.nb_channels;
        if (channels > 0) label += " · " + std::to_string(channels) + "ch";
        track.label = label;
        tracks.push_back(std::move(track));
    }
    return tracks;
}

std::vector<FfPlayer::Track> FfPlayer::SubtitleTracks() const {
    std::vector<Track> tracks;
    if (m_impl->fmt == nullptr) return tracks;
    for (unsigned i = 0; i < m_impl->fmt->nb_streams; ++i) {
        AVStream* stream = m_impl->fmt->streams[i];
        if (stream->codecpar == nullptr ||
            stream->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE)
            continue;
        Track track;
        track.streamIndex = static_cast<int>(i);
        std::string label;
        AVDictionaryEntry* lang = av_dict_get(stream->metadata, "language", nullptr, 0);
        AVDictionaryEntry* title = av_dict_get(stream->metadata, "title", nullptr, 0);
        if (title != nullptr && title->value != nullptr)
            label = title->value;
        else if (lang != nullptr && lang->value != nullptr)
            label = lang->value;
        if (label.empty()) label = avcodec_get_name(stream->codecpar->codec_id);
        track.label = label;
        tracks.push_back(std::move(track));
    }
    return tracks;
}

void FfPlayer::SelectAudio(int streamIndex) { m_impl->pendingAudio_ = streamIndex; }
void FfPlayer::SelectSubtitle(int streamIndex) {
    m_impl->pendingSubtitle_ = streamIndex;
}
int FfPlayer::CurrentAudio() const { return m_impl->audioIndex; }
int FfPlayer::CurrentSubtitle() const { return m_impl->subtitleIndex; }

long long FfPlayer::PositionMs() const {
    const long long pos = m_impl->ClockNow();
    if (m_impl->ended_.load() && m_impl->durationMs_.load() > 0)
        return std::min(pos, m_impl->durationMs_.load());
    return pos;
}
long long FfPlayer::DurationMs() const { return m_impl->durationMs_.load(); }
int FfPlayer::VideoWidth() const { return m_impl->videoW_; }
int FfPlayer::VideoHeight() const { return m_impl->videoH_; }
bool FfPlayer::HasVideo() const { return m_impl->videoIndex >= 0; }
bool FfPlayer::Ended() const { return m_impl->ended_.load(); }
bool FfPlayer::Failed() const { return m_impl->failed_.load(); }
std::string FfPlayer::Error() const { return m_impl->ErrorText(); }

void FfPlayer::SnapshotSubtitles(long long posMs, std::string& text,
                                 std::vector<BitmapCue>& bitmaps) const {
    std::lock_guard<std::mutex> lock(m_impl->cuesMutex_);
    for (const auto& cue : m_impl->textCues_) {
        if (posMs < cue.startMs || posMs >= cue.endMs) continue;
        if (!text.empty()) text += "\n";
        text += cue.text;
    }
    for (const auto& cue : m_impl->bitmapCues_) {
        if (posMs < cue.startMs || posMs >= cue.endMs) continue;
        bitmaps.push_back(cue);
    }
}

} // namespace linas

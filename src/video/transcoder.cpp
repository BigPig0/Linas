#include "transcoder.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

#include "log.h"

#ifdef LINAS_HAS_FFMPEG

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#endif

namespace fs = std::filesystem;

namespace linas {

// 转码队列高水位：两种模式（ffmpeg 转码 / 直通）的 Append 都用它做背压
constexpr size_t kHighWater = 4 * 1024 * 1024;    // 最多缓存 4MB，超过就让生产者等

#ifdef LINAS_HAS_FFMPEG

namespace {

std::string AvError(int code) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(code, buf, sizeof(buf));
    return buf;
}

/** 输出流（自定义 AVIO → 写进队列） */
struct Output {
    CTranscodeSession* self = nullptr;
    AVFormatContext*   mux = nullptr;
    AVIOContext*       io = nullptr;
    AVStream*          video = nullptr;
    AVStream*          audio = nullptr;
    AVCodecContext*    venc = nullptr;
    AVCodecContext*    aenc = nullptr;
    SwsContext*        sws = nullptr;
    SwrContext*        swr = nullptr;
    AVAudioFifo*       fifo = nullptr;
    int64_t            vPts = 0;
    int64_t            aPts = 0;
    int                outW = 0;
    int                outH = 0;
    int                frameRate = 30;
    std::vector<uint8_t> vbuf;
    std::vector<uint8_t> abuf;
};

} // namespace

#endif // LINAS_HAS_FFMPEG

/** AVIO 写回调需要访问私有方法 → 友元入口（必须在 linas 命名空间内声明） */
struct SessionAccess {
    static int Write(CTranscodeSession* self, const uint8_t* data, int size) {
        return self != nullptr ? self->Append(data, size) : -1;
    }
};

CTranscodeSession::~CTranscodeSession() {
    Cancel();
}

void CTranscodeSession::Start() {
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_running = true;
    }
    // 关键：线程持有一份 shared_ptr，避免请求结束（timer/响应释放）后对象被销毁
    std::shared_ptr<CTranscodeSession> self = shared_from_this();
    std::thread([self]() { self->Worker(); }).detach();
}

bool CTranscodeSession::Running() const {
    std::lock_guard<std::mutex> lock(m_stateMutex);
    return m_running;
}

void CTranscodeSession::Cancel() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_cancelled = true;
    }
    m_cv.notify_all();
    m_spaceCv.notify_all();
    std::lock_guard<std::mutex> lock(m_stateMutex);
    m_running = false;
}

CTranscodeSession::Chunk CTranscodeSession::Take(size_t maxBytes) {
    Chunk chunk;
    std::lock_guard<std::mutex> lock(m_mutex);
    while(!m_chunks.empty() && chunk.data.size() < maxBytes) {
        std::string& front = m_chunks.front();
        const size_t want = maxBytes - chunk.data.size();
        if(front.size() <= want) {
            chunk.data += front;
            m_queued -= front.size();
            m_chunks.pop_front();
        } else {
            chunk.data += front.substr(0, want);
            front.erase(0, want);
            m_queued -= want;
        }
    }
    if(m_chunks.empty() && m_finished) {
        chunk.finished = true;
        chunk.error = m_error;
    }
    m_spaceCv.notify_all();
    return chunk;
}

int CTranscodeSession::Append(const uint8_t* data, int size) {
    if(size <= 0)
        return 0;
    std::unique_lock<std::mutex> lock(m_mutex);
    // 背压：队列超过高水位就等消费者取走（或取消）
    m_spaceCv.wait(lock, [this]() {
        return m_cancelled || m_queued < kHighWater;
    });
    if(m_cancelled)
        return -EIO;
    m_chunks.emplace_back(reinterpret_cast<const char*>(data), static_cast<size_t>(size));
    m_queued += static_cast<size_t>(size);
    lock.unlock();
    m_cv.notify_all();
    return size;
}

void CTranscodeSession::Finish(const std::string& error) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if(!error.empty())
            m_error = error;
        m_finished = true;
    }
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        m_running = false;
    }
    m_cv.notify_all();
    m_spaceCv.notify_all();
}

#ifdef LINAS_HAS_FFMPEG

namespace {

int WriteCallback(void* opaque, const uint8_t* data, int size) {
    return SessionAccess::Write(static_cast<CTranscodeSession*>(opaque), data, size);
}

/** 选编码器：优先 libx264；找不到说明构建没带 x264 */
AVCodecContext* MakeVideoEncoder(const AVCodecParameters* src, int maxHeight, int bitrateKbps,
                                 int frameRate, bool globalHeader, int& outW, int& outH,
                                 std::string& error) {
    const AVCodec* codec = avcodec_find_encoder_by_name("libx264");
    if(codec == nullptr)
        codec = avcodec_find_encoder(AV_CODEC_ID_H264);
    if(codec == nullptr) {
        error = "构建未包含 H.264 编码器（libx264），无法在线转码";
        return nullptr;
    }
    int height = src->height;
    if(maxHeight > 0 && height > maxHeight)
        height = maxHeight;
    height &= ~1;                                   // 偶数
    if(height < 16)
        height = 16;
    int width = static_cast<int>(static_cast<int64_t>(src->width) * height / src->height);
    width &= ~1;
    if(width < 16)
        width = 16;

    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    if(ctx == nullptr) {
        error = "分配编码器失败";
        return nullptr;
    }
    ctx->width = width;
    ctx->height = height;
    ctx->time_base = AVRational{1, frameRate > 0 ? frameRate : 30};
    ctx->framerate = AVRational{frameRate > 0 ? frameRate : 30, 1};
    ctx->pix_fmt = AV_PIX_FMT_YUV420P;
    ctx->bit_rate = static_cast<int64_t>(std::max(200, bitrateKbps)) * 1000;
    ctx->rc_max_rate = ctx->bit_rate * 3 / 2;
    ctx->rc_buffer_size = static_cast<int>(ctx->bit_rate);
    ctx->gop_size = (frameRate > 0 ? frameRate : 30) * 2;
    ctx->max_b_frames = 0;
    ctx->thread_count = 0;                          // 自动
    if(globalHeader)
        ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;  // mp4 需要 avcC（SPS/PPS 放 extradata）
    av_opt_set(ctx->priv_data, "preset", "veryfast", 0);
    if(avcodec_open2(ctx, codec, nullptr) < 0) {
        error = "打开 H.264 编码器失败";
        avcodec_free_context(&ctx);
        return nullptr;
    }
    outW = width;
    outH = height;
    return ctx;
}

AVCodecContext* MakeAudioEncoder(int sampleRate, int bitrateKbps, bool globalHeader,
                                 std::string& error) {
    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if(codec == nullptr) {
        error = "构建未包含 AAC 编码器，无法转码音频（将只输出视频）";
        return nullptr;
    }
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    if(ctx == nullptr)
        return nullptr;
    ctx->sample_rate = sampleRate;
    ctx->sample_fmt = AV_SAMPLE_FMT_FLTP;
    av_channel_layout_default(&ctx->ch_layout, 2);
    ctx->bit_rate = static_cast<int64_t>(std::max(32, bitrateKbps)) * 1000;
    ctx->time_base = AVRational{1, sampleRate};
    ctx->thread_count = 1;
    if(globalHeader)
        ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;  // mp4 需要 AudioSpecificConfig
    if(avcodec_open2(ctx, codec, nullptr) < 0) {
        avcodec_free_context(&ctx);
        error = "打开 AAC 编码器失败";
        return nullptr;
    }
    return ctx;
}

} // namespace

#endif // LINAS_HAS_FFMPEG

std::string ProbeAudioCodecName(const std::string& path) {
#ifndef LINAS_HAS_FFMPEG
    (void)path;
    return std::string();
#else
    AVFormatContext* fmt = nullptr;
    if(avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0)
        return std::string();
    std::string name;
    const int idx = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    if(idx >= 0 && fmt->streams[idx]->codecpar != nullptr) {
        const char* n = avcodec_get_name(fmt->streams[idx]->codecpar->codec_id);
        name = n != nullptr ? n : "";
    }
    avformat_close_input(&fmt);
    return name;
#endif
}

std::vector<AudioTrackInfo> ProbeAudioTracks(const std::string& path) {
    std::vector<AudioTrackInfo> out;
#ifndef LINAS_HAS_FFMPEG
    (void)path;
    return out;
#else
    AVFormatContext* fmt = nullptr;
    if(avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0)
        return out;
    for(unsigned int i = 0; i < fmt->nb_streams; ++i) {
        AVStream* st = fmt->streams[i];
        if(st == nullptr || st->codecpar == nullptr
           || st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
            continue;
        AudioTrackInfo info;
        info.streamIndex = static_cast<int>(i);
        const char* codec = avcodec_get_name(st->codecpar->codec_id);
        info.codec = codec != nullptr ? codec : "";
        AVDictionaryEntry* lang = av_dict_get(st->metadata, "language", nullptr, 0);
        if(lang != nullptr && lang->value != nullptr)
            info.language = lang->value;
        AVDictionaryEntry* title = av_dict_get(st->metadata, "title", nullptr, 0);
        if(title != nullptr && title->value != nullptr)
            info.title = title->value;
        info.channels = st->codecpar->ch_layout.nb_channels;
        info.sampleRate = st->codecpar->sample_rate;
        static const char* const kBrowser[] = {"aac", "mp3", "opus", "vorbis", "flac"};
        for(const char* ok : kBrowser)
            if(info.codec == ok) {
                info.browserSupported = true;
                break;
            }
        out.push_back(std::move(info));
    }
    avformat_close_input(&fmt);
    return out;
#endif
}

std::vector<EmbeddedSubtitle> ProbeEmbeddedSubtitles(const std::string& path) {
    std::vector<EmbeddedSubtitle> out;
#ifndef LINAS_HAS_FFMPEG
    (void)path;
    return out;
#else
    AVFormatContext* fmt = nullptr;
    if(avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0)
        return out;
    for(unsigned i = 0; i < fmt->nb_streams; ++i) {
        AVStream* st = fmt->streams[i];
        if(st->codecpar == nullptr || st->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE)
            continue;
        EmbeddedSubtitle s;
        s.streamIndex = static_cast<int>(i);
        const char* cn = avcodec_get_name(st->codecpar->codec_id);
        s.codec = cn != nullptr ? cn : "";
        if(AVDictionaryEntry* e = av_dict_get(st->metadata, "language", nullptr, 0))
            s.language = e->value;
        if(AVDictionaryEntry* e = av_dict_get(st->metadata, "title", nullptr, 0))
            s.title = e->value;
        out.push_back(s);
    }
    avformat_close_input(&fmt);
    return out;
#endif
}

double ProbeDurationSeconds(const std::string& path) {
#ifndef LINAS_HAS_FFMPEG
    (void)path;
    return 0.0;
#else
    AVFormatContext* fmt = nullptr;
    if(avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0)
        return 0.0;
    double seconds = fmt->duration > 0 ? static_cast<double>(fmt->duration) / AV_TIME_BASE
                                       : 0.0;
    avformat_close_input(&fmt);
    return seconds;
#endif
}

namespace {

std::string VttTimestamp(int64_t ms) {
    if(ms < 0)
        ms = 0;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d.%03d",
                  static_cast<int>(ms / 3600000),
                  static_cast<int>((ms / 60000) % 60),
                  static_cast<int>((ms / 1000) % 60),
                  static_cast<int>(ms % 1000));
    return buf;
}

/** 去掉 ASS 内联样式 {\...}，转换 \N/\n 为换行、\h 为空格；
 *  ASS 矢量绘图特效（\p1 或 "m 12 34 l ..." 命令）整条丢弃。 */
std::string CleanSubtitleText(const std::string& text) {
    std::string plain;
    plain.reserve(text.size());
    bool inTag = false;
    bool drawing = false;
    for(size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if(c == '{') {
            inTag = true;
            continue;
        }
        if(c == '}') {
            inTag = false;
            continue;
        }
        if(inTag) {
            // \p1/\p2…（后续文本是矢量绘图，不是字幕文字）
            if(c == '\\' && i + 2 < text.size() && text[i + 1] == 'p'
               && text[i + 2] >= '1' && text[i + 2] <= '9')
                drawing = true;
            continue;
        }
        plain.push_back(c);
    }
    if(drawing)
        return std::string();
    std::string out;
    out.reserve(plain.size());
    for(size_t i = 0; i < plain.size(); ++i) {
        if(plain[i] == '\\' && i + 1 < plain.size()) {
            const char n = plain[i + 1];
            if(n == 'N' || n == 'n') {
                out.push_back('\n');
                ++i;
                continue;
            }
            if(n == 'h') {
                out.push_back(' ');
                ++i;
                continue;
            }
        }
        out.push_back(plain[i]);
    }
    // 无 \p 标记但整行就是绘图命令（"m 65 187.5 b ..."）也丢弃
    size_t l = 0;
    while(l < out.size() && out[l] == ' ')
        ++l;
    if(l + 1 < out.size()) {
        const char c0 = out[l];
        const bool cmd = (c0 == 'm' || c0 == 'n' || c0 == 'l' || c0 == 'b'
                          || c0 == 's' || c0 == 'p' || c0 == 'c');
        if(cmd && out[l + 1] == ' ') {
            size_t k = l + 2;
            if(k < out.size() && (out[k] == '-' || (out[k] >= '0' && out[k] <= '9')))
                return std::string();
        }
    }
    return out;
}

} // namespace

bool ExtractTextSubtitles(const std::string& path, std::map<int, std::string>& out,
                          std::string& error) {
    error.clear();
    out.clear();
#ifndef LINAS_HAS_FFMPEG
    (void)path;
    error = "构建未启用 ffmpeg";
    return false;
#else
    AVFormatContext* fmt = nullptr;
    if(avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0) {
        error = "无法打开视频文件";
        return false;
    }
    struct Track {
        AVStream*      st = nullptr;
        AVCodecContext* dec = nullptr;
    };
    std::map<int, Track> tracks;
    for(unsigned i = 0; i < fmt->nb_streams; ++i) {
        AVStream* st = fmt->streams[i];
        if(st->codecpar == nullptr || st->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE)
            continue;
        // 图形字幕无法转文本
        if(st->codecpar->codec_id == AV_CODEC_ID_HDMV_PGS_SUBTITLE
           || st->codecpar->codec_id == AV_CODEC_ID_DVD_SUBTITLE
           || st->codecpar->codec_id == AV_CODEC_ID_DVB_SUBTITLE)
            continue;
        const AVCodec* codec = avcodec_find_decoder(st->codecpar->codec_id);
        if(codec == nullptr)
            continue;
        AVCodecContext* ctx = avcodec_alloc_context3(codec);
        if(ctx == nullptr
           || avcodec_parameters_to_context(ctx, st->codecpar) < 0
           || avcodec_open2(ctx, codec, nullptr) < 0) {
            if(ctx != nullptr)
                avcodec_free_context(&ctx);
            continue;
        }
        tracks[static_cast<int>(i)] = Track{st, ctx};
        out[static_cast<int>(i)] = "WEBVTT\n\n";
    }
    if(tracks.empty()) {
        error = "没有可转换的文本字幕（可能只有图形字幕）";
        avformat_close_input(&fmt);
        return false;
    }
    AVPacket* pkt = av_packet_alloc();
    while(av_read_frame(fmt, pkt) >= 0) {
        auto it = tracks.find(pkt->stream_index);
        if(it != tracks.end()) {
            AVSubtitle sub;
            std::memset(&sub, 0, sizeof(sub));
            int got = 0;
            if(avcodec_decode_subtitle2(it->second.dec, &sub, &got, pkt) >= 0 && got) {
                const int64_t baseMs = pkt->pts != AV_NOPTS_VALUE
                    ? av_rescale_q(pkt->pts, it->second.st->time_base,
                                   AVRational{1, 1000})
                    : 0;
                std::string& vtt = out[pkt->stream_index];
                for(unsigned r = 0; r < sub.num_rects; ++r) {
                    AVSubtitleRect* rect = sub.rects[r];
                    if(rect == nullptr)
                        continue;
                    std::string text;
                    if(rect->ass != nullptr) {
                        // ASS 行格式：ReadOrder,Layer,Style,Name,ML,MR,MV,Effect,Text
                        std::string line(rect->ass);
                        size_t pos = 0;
                        int commas = 0;
                        while(pos < line.size() && commas < 8) {
                            if(line[pos] == ',')
                                ++commas;
                            ++pos;
                        }
                        text = pos < line.size() ? line.substr(pos) : std::string();
                    } else if(rect->text != nullptr) {
                        text = rect->text;
                    }
                    text = CleanSubtitleText(text);
                    if(text.empty())
                        continue;
                    const int64_t startMs = baseMs + sub.start_display_time;
                    int64_t endMs = baseMs + sub.end_display_time;
                    if(endMs <= startMs)
                        endMs = startMs + 2000;
                    vtt += VttTimestamp(startMs) + " --> " + VttTimestamp(endMs) + "\n";
                    vtt += text;
                    if(text.back() != '\n')
                        vtt += "\n";
                    vtt += "\n";
                }
                avsubtitle_free(&sub);
            }
        }
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    for(auto& kv : tracks) {
        if(kv.second.dec != nullptr)
            avcodec_free_context(&kv.second.dec);
    }
    avformat_close_input(&fmt);
    // 没解出内容的轨去掉
    for(auto it = out.begin(); it != out.end();) {
        if(it->second.size() <= 8)
            it = out.erase(it);
        else
            ++it;
    }
    if(out.empty()) {
        error = "没有可用的字幕内容";
        return false;
    }
    return true;
#endif
}

std::string ExtractEmbeddedSubtitleVtt(const std::string& path, int streamIndex,
                                       std::string& error) {
    error.clear();
    std::map<int, std::string> all;
    if(!ExtractTextSubtitles(path, all, error))
        return std::string();
    auto it = all.find(streamIndex);
    if(it == all.end()) {
        error = "该字幕轨不可用（图形字幕无法转换）";
        return std::string();
    }
    return it->second;
}

std::shared_ptr<CTranscodeSession> CTranscodeSession::Create(const std::string& source,
                                                             const Options& options,
                                                             std::string& error) {
    error.clear();
#ifndef LINAS_HAS_FFMPEG
    error = "构建未启用 ffmpeg，无法在线转码";
    (void)source;
    (void)options;
    return nullptr;
#else
    // 探测：能不能找到 H.264 编码器（决定 501 还是可以转）
    // 视频直通模式不重编码视频，只需要音频编码器，跳过该检查
    if(!options.copyVideo) {
        const AVCodec* probe = avcodec_find_encoder_by_name("libx264");
        if(probe == nullptr)
            probe = avcodec_find_encoder(AV_CODEC_ID_H264);
        if(probe == nullptr) {
            error = "构建未包含 H.264 编码器（libx264），无法在线转码";
            return nullptr;
        }
    }
    AVFormatContext* fmt = nullptr;
    if(avformat_open_input(&fmt, source.c_str(), nullptr, nullptr) < 0) {
        error = "无法打开源文件";
        return nullptr;
    }
    avformat_close_input(&fmt);

    auto session = std::shared_ptr<CTranscodeSession>(new CTranscodeSession());
    session->m_source = source;
    session->m_options = options;
    return session;
#endif
}

bool CTranscodeSession::RunToFile(const std::string& source, const std::string& output,
                                  const Options& options, std::string& error) {
    error.clear();
    auto session = Create(source, options, error);
    if(!session)
        return false;
    session->Start();

    const fs::path outPath(output);
    std::ofstream out(outPath, std::ios::binary | std::ios::trunc);
    if(!out.is_open()) {
        session->Cancel();
        error = "无法写入目标文件";
        return false;
    }

    bool ok = true;
    for(;;) {
        Chunk chunk = session->Take(1 << 20);
        if(!chunk.data.empty()) {
            out.write(chunk.data.data(), static_cast<std::streamsize>(chunk.data.size()));
            if(!out.good()) {
                session->Cancel();
                error = "写入目标文件失败（磁盘满？）";
                ok = false;
                break;
            }
        }
        if(chunk.finished) {
            if(!chunk.error.empty()) {
                error = chunk.error;
                ok = false;
            }
            break;
        }
        // Take() 不阻塞：短暂休眠等待编码线程产出下一段
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    out.close();
    if(!ok || !out.good()) {
        if(error.empty())
            error = "写入目标文件失败";
        std::error_code ec;
        fs::remove(outPath, ec);                  // 不留下半成品
        return false;
    }
    return true;
}

#ifdef LINAS_HAS_FFMPEG

void CTranscodeSession::Worker() {
    AVFormatContext* in = nullptr;
    Output out;
    out.self = this;
    AVFrame* vframe = nullptr;
    AVFrame* aframe = nullptr;
    AVPacket* packet = nullptr;
    std::string fatal;
    std::vector<AVPacket*> vPending;  // 直通模式：缺 dts 的前几个视频包（等回填）

    auto cleanup = [&]() {
        if(out.fifo != nullptr)
            av_audio_fifo_free(out.fifo);
        if(out.swr != nullptr)
            swr_free(&out.swr);
        if(out.sws != nullptr)
            sws_freeContext(out.sws);
        if(out.venc != nullptr)
            avcodec_free_context(&out.venc);
        if(out.aenc != nullptr)
            avcodec_free_context(&out.aenc);
        if(out.mux != nullptr) {
            if(out.mux->pb != nullptr)
                out.mux->pb = nullptr;           // 自定义 IO 不归 muxer 释放
            avformat_free_context(out.mux);
        }
        if(out.io != nullptr) {
            av_freep(&out.io->buffer);
            avio_context_free(&out.io);
        }
        if(vframe != nullptr)
            av_frame_free(&vframe);
        if(aframe != nullptr)
            av_frame_free(&aframe);
        if(packet != nullptr)
            av_packet_free(&packet);
        for(AVPacket* p : vPending)
            av_packet_free(&p);
        vPending.clear();
        if(in != nullptr)
            avformat_close_input(&in);
        Finish(fatal);
    };

    if(avformat_open_input(&in, m_source.c_str(), nullptr, nullptr) < 0) {
        fatal = "无法打开源文件";
        cleanup();
        return;
    }
    if(avformat_find_stream_info(in, nullptr) < 0) {
        fatal = "无法读取源文件流信息";
        cleanup();
        return;
    }
    const int vIndex = av_find_best_stream(in, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if(vIndex < 0) {
        fatal = "源文件没有视频流";
        cleanup();
        return;
    }
    int aIndex = m_options.audioStreamIndex;
    if(aIndex < 0 || aIndex >= static_cast<int>(in->nb_streams)
       || in->streams[aIndex]->codecpar == nullptr
       || in->streams[aIndex]->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
        aIndex = av_find_best_stream(in, AVMEDIA_TYPE_AUDIO, -1, -1, nullptr, 0);
    AVStream* vIn = in->streams[vIndex];
    AVRational fps = vIn->avg_frame_rate.num > 0 && vIn->avg_frame_rate.den > 0
                         ? vIn->avg_frame_rate : AVRational{30, 1};
    int frameRate = static_cast<int>(fps.num / (fps.den > 0 ? fps.den : 1));
    if(frameRate <= 0 || frameRate > 120)
        frameRate = 30;

    // 输出容器（fMP4，可直接渐进播放）
    if(avformat_alloc_output_context2(&out.mux, nullptr, "mp4", nullptr) < 0
       || out.mux == nullptr) {
        fatal = "创建 mp4 输出失败";
        cleanup();
        return;
    }
    out.mux->flags |= AVFMT_FLAG_CUSTOM_IO;
    av_opt_set(out.mux->priv_data, "movflags",
               "frag_keyframe+empty_moov+default_base_moof", 0);
    unsigned char* iobuf = static_cast<unsigned char*>(av_malloc(32768));
    out.io = avio_alloc_context(iobuf, 32768, 1, this, nullptr, WriteCallback, nullptr);
    if(out.io == nullptr) {
        av_free(iobuf);
        fatal = "创建输出 IO 失败";
        cleanup();
        return;
    }
    out.mux->pb = out.io;

    // 视频编码器（或直通复用源编码）
    if(m_options.copyVideo) {
        out.video = avformat_new_stream(out.mux, nullptr);
        if(out.video == nullptr
           || avcodec_parameters_copy(out.video->codecpar, vIn->codecpar) < 0) {
            fatal = "创建直通视频流失败";
            cleanup();
            return;
        }
        out.video->codecpar->codec_tag = 0;   // 默认交给 mp4 muxer 选标签
        // HEVC 必须用 hvc1（Edge/Chromium 平台解码器只认 out-of-band 参数集的 hvc1；
        // 默认的 hev1 会 MEDIA_ERR_SRC_NOT_SUPPORTED）；H.264 用 avc1
        if(vIn->codecpar->codec_id == AV_CODEC_ID_HEVC)
            out.video->codecpar->codec_tag = MKTAG('h', 'v', 'c', '1');
        else if(vIn->codecpar->codec_id == AV_CODEC_ID_H264)
            out.video->codecpar->codec_tag = MKTAG('a', 'v', 'c', '1');
        out.video->time_base = vIn->time_base;
        out.video->avg_frame_rate = vIn->avg_frame_rate;
        out.video->r_frame_rate = vIn->r_frame_rate;
        out.outW = vIn->codecpar->width;
        out.outH = vIn->codecpar->height;
        out.frameRate = frameRate;
    } else {
        std::string error;
        const bool globalHeader = (out.mux->oformat->flags & AVFMT_GLOBALHEADER) != 0;
        out.venc = MakeVideoEncoder(vIn->codecpar, m_options.maxHeight,
                                    m_options.videoBitrateKbps, frameRate, globalHeader,
                                    out.outW, out.outH, error);
        if(out.venc == nullptr) {
            fatal = error;
            cleanup();
            return;
        }
        out.video = avformat_new_stream(out.mux, nullptr);
        if(out.video == nullptr || avcodec_parameters_from_context(out.video->codecpar,
                                                                   out.venc) < 0) {
            fatal = "创建输出视频流失败";
            cleanup();
            return;
        }
        out.video->time_base = out.venc->time_base;
        out.frameRate = frameRate;
        out.sws = sws_getContext(vIn->codecpar->width, vIn->codecpar->height,
                                 static_cast<AVPixelFormat>(vIn->codecpar->format),
                                 out.outW, out.outH, AV_PIX_FMT_YUV420P, SWS_BILINEAR,
                                 nullptr, nullptr, nullptr);
        if(out.sws == nullptr) {
            fatal = "创建缩放器失败";
            cleanup();
            return;
        }
    }

    // 音频（可选；失败就只转视频）
    AVStream* aIn = aIndex >= 0 ? in->streams[aIndex] : nullptr;
    if(aIn != nullptr) {
        std::string audioError;
        out.aenc = MakeAudioEncoder(48000, m_options.audioBitrateKbps,
                                    (out.mux->oformat->flags & AVFMT_GLOBALHEADER) != 0,
                                    audioError);
        if(out.aenc != nullptr) {
            out.audio = avformat_new_stream(out.mux, nullptr);
            if(out.audio == nullptr
               || avcodec_parameters_from_context(out.audio->codecpar, out.aenc) < 0) {
                avcodec_free_context(&out.aenc);
                out.audio = nullptr;
            } else {
                out.audio->time_base = out.aenc->time_base;
                AVChannelLayout inLayout;
                if(aIn->codecpar->ch_layout.nb_channels > 0)
                    av_channel_layout_copy(&inLayout, &aIn->codecpar->ch_layout);
                else
                    av_channel_layout_default(&inLayout, 2);
                AVChannelLayout outLayout;
                av_channel_layout_default(&outLayout, 2);
                if(swr_alloc_set_opts2(&out.swr, &outLayout, AV_SAMPLE_FMT_FLTP, 48000,
                                       &inLayout,
                                       static_cast<AVSampleFormat>(aIn->codecpar->format),
                                       aIn->codecpar->sample_rate, 0, nullptr) < 0
                   || swr_init(out.swr) < 0) {
                    swr_free(&out.swr);
                    avcodec_free_context(&out.aenc);
                    out.aenc = nullptr;
                    out.audio = nullptr;
                }
                av_channel_layout_uninit(&inLayout);
                av_channel_layout_uninit(&outLayout);
            }
        } else {
            LINAS_WARN("在线转码：%s（只输出视频）", audioError.c_str());
        }
    }

    if(avformat_write_header(out.mux, nullptr) < 0) {
        fatal = "写 mp4 头失败";
        cleanup();
        return;
    }

    // 解码器（直通模式不需要视频解码器）
    AVCodecContext* vdec = nullptr;
    AVCodecContext* adec = nullptr;
    if(!m_options.copyVideo) {
        const AVCodec* vcodec = avcodec_find_decoder(vIn->codecpar->codec_id);
        if(vcodec != nullptr) {
            vdec = avcodec_alloc_context3(vcodec);
            if(vdec != nullptr && avcodec_parameters_to_context(vdec, vIn->codecpar) == 0) {
                vdec->thread_count = 0;   // 0 = 自动（本机 4 核）；默认 1 线程解 10bit HEVC 远低于实时
                vdec->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
                avcodec_open2(vdec, vcodec, nullptr);
            }
        }
    }
    if(aIn != nullptr) {
        const AVCodec* acodec = avcodec_find_decoder(aIn->codecpar->codec_id);
        if(acodec != nullptr) {
            adec = avcodec_alloc_context3(acodec);
            if(adec != nullptr && avcodec_parameters_to_context(adec, aIn->codecpar) == 0) {
                adec->thread_count = 0;
                avcodec_open2(adec, acodec, nullptr);
            }
        }
    }
    if(!m_options.copyVideo && vdec == nullptr) {
        fatal = "找不到视频解码器";
        if(adec != nullptr)
            avcodec_free_context(&adec);
        cleanup();
        return;
    }

    vframe = av_frame_alloc();
    aframe = av_frame_alloc();
    packet = av_packet_alloc();

    // 拖动/续播：从指定位置开始
    if(m_options.startSec > 0.5) {
        const int64_t ts = static_cast<int64_t>(m_options.startSec / av_q2d(vIn->time_base));
        av_seek_frame(in, vIndex, ts, AVSEEK_FLAG_BACKWARD);
    }

    auto encodeVideo = [&](AVFrame* frame) {
        if(out.venc == nullptr)
            return;
        if(avcodec_send_frame(out.venc, frame) < 0)
            return;
        AVPacket* pkt = av_packet_alloc();
        while(avcodec_receive_packet(out.venc, pkt) == 0) {
            av_packet_rescale_ts(pkt, out.venc->time_base, out.video->time_base);
            pkt->stream_index = out.video->index;
            av_interleaved_write_frame(out.mux, pkt);
            av_packet_unref(pkt);
        }
        av_packet_free(&pkt);
    };
    auto encodeAudio = [&](AVFrame* frame) {
        if(out.aenc == nullptr)
            return;
        if(avcodec_send_frame(out.aenc, frame) < 0)
            return;
        AVPacket* pkt = av_packet_alloc();
        while(avcodec_receive_packet(out.aenc, pkt) == 0) {
            av_packet_rescale_ts(pkt, out.aenc->time_base, out.audio->time_base);
            pkt->stream_index = out.audio->index;
            av_interleaved_write_frame(out.mux, pkt);
            av_packet_unref(pkt);
        }
        av_packet_free(&pkt);
    };

    AVFrame* rgb = nullptr;
    int64_t tsOffset = -1;      // 直通模式：seek 后的时间戳偏移（归零）
    int64_t lastDts = AV_NOPTS_VALUE;  // 输出 dts 单调基线
    int64_t vShift = 0;         // 回填负 dts 时对视频时间轴的整体平移
    bool sawVDts = false;       // 是否已见到带 dts 的视频包
    const int64_t tsStep = std::max<int64_t>(1, av_rescale_q(
        1, av_inv_q(vIn->avg_frame_rate.num > 0 ? vIn->avg_frame_rate
                                               : AVRational{30, 1}),
        out.video->time_base));
    while(true) {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if(m_cancelled)
                break;
        }
        const int ret = av_read_frame(in, packet);
        if(ret < 0)
            break;
        if(packet->stream_index == vIndex) {
            if(m_options.copyVideo) {
                // 视频直通：原样复用编码包，只做时间戳重定位
                av_packet_rescale_ts(packet, vIn->time_base, out.video->time_base);
                if(tsOffset < 0)
                    tsOffset = packet->dts != AV_NOPTS_VALUE ? packet->dts
                             : (packet->pts != AV_NOPTS_VALUE ? packet->pts : 0);
                if(tsOffset > 0) {
                    if(packet->dts != AV_NOPTS_VALUE) packet->dts -= tsOffset;
                    if(packet->pts != AV_NOPTS_VALUE) packet->pts -= tsOffset;
                }
                // mkv 前几包可能缺 dts（解复用器要积累足够包才能算出重排序 dts）：
                // 先缓冲，等第一个带 dts 的包到达后按帧间隔往回回填，
                // 整条视频时间轴（dts+pts）若出现负值则整体平移（保 ctts 不变）
                if(packet->dts == AV_NOPTS_VALUE) {
                    vPending.push_back(av_packet_clone(packet));
                    av_packet_unref(packet);
                    continue;
                }
                if(!sawVDts) {
                    sawVDts = true;
                    int64_t back = packet->dts;
                    std::vector<int64_t> dtsList;
                    for(size_t k = 0; k < vPending.size(); ++k) {
                        back -= tsStep;
                        dtsList.push_back(back);
                    }
                    std::reverse(dtsList.begin(), dtsList.end());
                    int64_t minD = packet->dts;
                    for(int64_t d : dtsList)
                        if(d < minD) minD = d;
                    if(minD < 0)
                        vShift = -minD;
                    for(size_t k = 0; k < vPending.size(); ++k) {
                        AVPacket* p = vPending[k];
                        p->dts = dtsList[k] + vShift;
                        p->pts += vShift;
                        if(lastDts != AV_NOPTS_VALUE && p->dts <= lastDts)
                            p->dts = lastDts + 1;
                        lastDts = p->dts;
                        p->stream_index = out.video->index;
                        av_interleaved_write_frame(out.mux, p);
                        av_packet_free(&p);
                    }
                    vPending.clear();
                    packet->dts += vShift;
                    packet->pts += vShift;
                    if(packet->dts <= lastDts)
                        packet->dts = lastDts + 1;
                    if(packet->pts < packet->dts)
                        packet->pts = packet->dts;
                    lastDts = packet->dts;
                    packet->stream_index = out.video->index;
                    av_interleaved_write_frame(out.mux, packet);
                } else {
                    // 后续包：真实 dts 序列直接透传（B 帧的 pts 回跳必须保留）
                    packet->dts += vShift;
                    packet->pts += vShift;
                    if(packet->dts == AV_NOPTS_VALUE || packet->dts <= lastDts)
                        packet->dts = lastDts + tsStep;   // 防御性单调兜底
                    if(packet->pts == AV_NOPTS_VALUE)
                        packet->pts = packet->dts;
                    lastDts = packet->dts;
                    packet->stream_index = out.video->index;
                    av_interleaved_write_frame(out.mux, packet);
                }
            } else if(avcodec_send_packet(vdec, packet) == 0) {
                while(avcodec_receive_frame(vdec, vframe) == 0) {
                    if(rgb == nullptr) {
                        rgb = av_frame_alloc();
                        rgb->format = AV_PIX_FMT_YUV420P;
                        rgb->width = out.outW;
                        rgb->height = out.outH;
                        av_frame_get_buffer(rgb, 0);
                    }
                    sws_scale(out.sws, vframe->data, vframe->linesize, 0,
                              vframe->height, rgb->data, rgb->linesize);
                    rgb->pts = out.vPts++;
                    encodeVideo(rgb);
                }
            }
        } else if(adec != nullptr && out.aenc != nullptr && packet->stream_index == aIndex) {
            if(avcodec_send_packet(adec, packet) == 0) {
                while(avcodec_receive_frame(adec, aframe) == 0) {
                    // 重采样到 48k 立体声 fltp
                    const int maxOut = static_cast<int>(av_rescale_rnd(
                        swr_get_delay(out.swr, aframe->sample_rate) + aframe->nb_samples,
                        48000, aframe->sample_rate, AV_ROUND_UP));
                    uint8_t* outBuf[2] = {nullptr, nullptr};
                    AVFrame* converted = av_frame_alloc();
                    converted->format = AV_SAMPLE_FMT_FLTP;
                    converted->sample_rate = 48000;
                    av_channel_layout_default(&converted->ch_layout, 2);
                    converted->nb_samples = maxOut;
                    if(av_frame_get_buffer(converted, 0) == 0) {
                        const int got = swr_convert(out.swr, converted->data, maxOut,
                                                    const_cast<const uint8_t**>(aframe->data),
                                                    aframe->nb_samples);
                        if(got > 0) {
                            converted->nb_samples = got;
                            if(out.fifo == nullptr)
                                out.fifo = av_audio_fifo_alloc(AV_SAMPLE_FMT_FLTP, 2, 4096);
                            if(out.fifo != nullptr)
                                av_audio_fifo_write(out.fifo, reinterpret_cast<void**>(
                                                                  converted->data), got);
                        }
                    }
                    (void)outBuf;
                    av_frame_free(&converted);

                    // AAC 编码器要求每次正好 frame_size 个样本：从 fifo 里切
                    if(out.fifo != nullptr && out.aenc != nullptr) {
                        while(av_audio_fifo_size(out.fifo) >= out.aenc->frame_size) {
                            AVFrame* chunk = av_frame_alloc();
                            chunk->format = AV_SAMPLE_FMT_FLTP;
                            chunk->sample_rate = 48000;
                            av_channel_layout_default(&chunk->ch_layout, 2);
                            chunk->nb_samples = out.aenc->frame_size;
                            if(av_frame_get_buffer(chunk, 0) != 0) {
                                av_frame_free(&chunk);
                                break;
                            }
                            if(av_audio_fifo_read(out.fifo,
                                                  reinterpret_cast<void**>(chunk->data),
                                                  out.aenc->frame_size) < 0) {
                                av_frame_free(&chunk);
                                break;
                            }
                            chunk->pts = out.aPts;
                            out.aPts += chunk->nb_samples;
                            encodeAudio(chunk);
                            av_frame_free(&chunk);
                        }
                    }
                }
            }
        }
        av_packet_unref(packet);
    }

    // 流结束仍未见到 dts（极罕见）：把缓冲的直通包按 pts 顺序直接写出
    if(m_options.copyVideo && !vPending.empty()) {
        int64_t seq = lastDts != AV_NOPTS_VALUE ? lastDts + tsStep : 0;
        for(AVPacket* p : vPending) {
            p->dts = seq;
            p->pts = seq;
            seq += tsStep;
            lastDts = p->dts;
            p->stream_index = out.video->index;
            av_interleaved_write_frame(out.mux, p);
            av_packet_free(&p);
        }
        vPending.clear();
    }

    // flush
    encodeVideo(nullptr);
    encodeAudio(nullptr);
    av_write_trailer(out.mux);

    if(adec != nullptr)
        avcodec_free_context(&adec);
    avcodec_free_context(&vdec);
    if(rgb != nullptr)
        av_frame_free(&rgb);
    cleanup();
}

#else // !LINAS_HAS_FFMPEG

void CTranscodeSession::Worker() {
    Finish("构建未启用 ffmpeg，无法在线转码");
}

#endif

} // namespace linas

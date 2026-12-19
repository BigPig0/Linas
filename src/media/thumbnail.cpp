#include "thumbnail.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <vector>

#include "config.h"
#include "log.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

/** shell 单引号转义（本地命令用，路径可能含空格/引号） */
std::string ShellQuote(const std::string& value) {
    std::string out = "'";
    for(char c : value) {
        if(c == '\'')
            out += "'\\''";
        else
            out += c;
    }
    out += "'";
    return out;
}

/**
 * ImageMagick 回退：HEIC/AVIF 等 ffmpeg 可能不支持的格式用 convert 生成缩略图。
 * 可执行文件名取 [Media] convertBin（默认 convert；留空 = 不使用）。
 */
bool GenerateWithConvert(const std::string& srcPath, const std::string& dstPath, int maxSize) {
    const std::string bin = CConfig::Get("Media", "convertBin", "convert");
    if(bin.empty())
        return false;

    const std::string size = std::to_string(maxSize);
    const std::string cmd =
        bin + " " + ShellQuote(srcPath + "[0]")
        + " -auto-orient -thumbnail \"" + size + "x" + size + ">\""
        + " -strip -quality 88 " + ShellQuote(dstPath) + " 2>/dev/null";
    const int rc = std::system(cmd.c_str());
    if(rc != 0) {
        static bool warned = false;
        if(!warned) {
            warned = true;
            LINAS_WARN("缩略图回退失败（%s 不可用？）：%s", bin.c_str(),
                       srcPath.c_str());
        }
        return false;
    }
    std::error_code ec;
    return fs::exists(dstPath, ec) && fs::file_size(dstPath, ec) > 0;
}

/**
 * 渐进式 JPEG 预览：ImageMagick convert -interlace Plane（即 progressive，
 * 边下载边从模糊到清晰）。独立于缩略图主链路：预览是「点开看图」的第一落点，
 * 转换失败（convert 不可用等）由调用方回退直发原图。
 */
bool GeneratePreviewWithConvert(const std::string& srcPath, const std::string& dstPath,
                                int maxSize, int quality) {
    const std::string bin = CConfig::Get("Media", "convertBin", "convert");
    if(bin.empty())
        return false;

    const std::string size = std::to_string(maxSize);
    // 先写同后缀临时文件再原子 rename：并发请求/清理不会读到半截预览
    const std::string tmpPath = dstPath.substr(0, dstPath.size() - 4) + ".tmp.jpg";
    const std::string cmd =
        bin + " " + ShellQuote(srcPath + "[0]")
        + " -auto-orient -thumbnail \"" + size + "x" + size + ">\""
        + " -interlace Plane -strip -quality " + std::to_string(quality)
        + " " + ShellQuote(tmpPath) + " 2>/dev/null";
    const int rc = std::system(cmd.c_str());
    if(rc != 0) {
        static bool warned = false;
        if(!warned) {
            warned = true;
            LINAS_WARN("预览生成失败（%s 不可用？）：%s", bin.c_str(), srcPath.c_str());
        }
        std::error_code rec;
        fs::remove(tmpPath, rec);
        return false;
    }
    std::error_code ec;
    if(!fs::exists(tmpPath, ec) || fs::file_size(tmpPath, ec) == 0) {
        fs::remove(tmpPath, ec);
        return false;
    }
    fs::rename(tmpPath, dstPath, ec);
    if(ec) {
        fs::remove(tmpPath, ec);
        return false;
    }
    return true;
}

} // namespace

bool CThumbnailer::GeneratePreview(const std::string& srcPath, const std::string& dstPath,
                                   int maxSize, int quality) {
    if(maxSize <= 0)
        maxSize = 2560;
    if(quality <= 0 || quality > 100)
        quality = 87;
    return GeneratePreviewWithConvert(srcPath, dstPath, maxSize, quality);
}

namespace {

/** 常见容器头（PNG/GIF/WebP）的尺寸解析；非这些格式返回 false */
bool HeaderDims(const unsigned char* head, size_t got, int& w, int& h) {
    if(got >= 24 && head[0] == 0x89 && head[1] == 'P' && head[2] == 'N' && head[3] == 'G') {
        w = (head[16] << 24) | (head[17] << 16) | (head[18] << 8) | head[19];
        h = (head[20] << 24) | (head[21] << 16) | (head[22] << 8) | head[23];
        return w > 0 && h > 0;
    }
    if(got >= 10 && head[0] == 'G' && head[1] == 'I' && head[2] == 'F') {
        w = head[6] | (head[7] << 8);
        h = head[8] | (head[9] << 8);
        return w > 0 && h > 0;
    }
    if(got >= 30 && head[0] == 'R' && head[1] == 'I' && head[2] == 'F' && head[3] == 'F'
       && head[8] == 'W' && head[9] == 'E' && head[10] == 'B' && head[11] == 'P') {
        if(head[12] == 'V' && head[13] == 'P' && head[14] == '8' && head[15] == 'X') {
            w = 1 + (head[24] | (head[25] << 8) | (head[26] << 16));
            h = 1 + (head[27] | (head[28] << 8) | (head[29] << 16));
            return true;
        }
        if(head[12] == 'V' && head[13] == 'P' && head[14] == '8' && head[15] == ' ') {
            w = (head[26] | (head[27] << 8)) & 0x3FFF;
            h = (head[28] | (head[29] << 8)) & 0x3FFF;
            return w > 0 && h > 0;
        }
        if(head[12] == 'V' && head[13] == 'P' && head[14] == '8' && head[15] == 'L') {
            const uint32_t bits = static_cast<uint32_t>(head[21])
                | (static_cast<uint32_t>(head[22]) << 8)
                | (static_cast<uint32_t>(head[23]) << 16)
                | (static_cast<uint32_t>(head[24]) << 24);
            w = static_cast<int>((bits & 0x3FFF) + 1);
            h = static_cast<int>(((bits >> 14) & 0x3FFF) + 1);
            return w > 0 && h > 0;
        }
        return false;
    }
    return false;
}

} // namespace

bool CThumbnailer::ProbeImageSizeFromBuffer(const unsigned char* d, size_t len, int& w, int& h) {
    w = 0; h = 0;
    if(d == nullptr || len < 2)
        return false;
    if(HeaderDims(d, len, w, h))
        return true;
    if(d[0] != 0xFF || d[1] != 0xD8)
        return false;
    // JPEG：在缓冲内逐段跳到 SOF（C0-CF，除 C4/C8/CC）
    size_t pos = 2;
    for(int guard = 0; guard < 1024 && pos + 2 <= len; ++guard) {
        if(d[pos] != 0xFF) { pos++; continue; }
        size_t mp = pos + 1;
        while(mp < len && d[mp] == 0xFF) mp++;
        if(mp >= len)
            return false;
        const unsigned char m = d[mp];
        if(m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) { pos = mp + 1; continue; }
        if(m == 0xD9 || m == 0xDA)
            return false;
        if(mp + 3 >= len)
            return false;
        const int seglen = (d[mp + 1] << 8) | d[mp + 2];
        if(seglen < 2)
            return false;
        const bool sof = (m >= 0xC0 && m <= 0xCF) && m != 0xC4 && m != 0xC8 && m != 0xCC;
        if(sof) {
            if(mp + 7 >= len)
                return false;
            h = (d[mp + 4] << 8) | d[mp + 5];
            w = (d[mp + 6] << 8) | d[mp + 7];
            return w > 0 && h > 0;
        }
        pos = mp + 1 + static_cast<size_t>(seglen);
    }
    return false;
}

bool CThumbnailer::ProbeImageSize(const std::string& path, int& w, int& h) {
    w = 0; h = 0;
    std::ifstream in(path, std::ios::binary);
    if(!in)
        return false;
    unsigned char head[32] = {0};
    in.read(reinterpret_cast<char*>(head), sizeof(head));
    const std::streamsize got = in.gcount();
    if(HeaderDims(head, static_cast<size_t>(got), w, h))
        return true;
    if(got < 2 || head[0] != 0xFF || head[1] != 0xD8)
        return false;
    // JPEG：逐段跳读（EXIF 等段可能超过 64KB，走流式 seek）
    in.clear();
    in.seekg(2);
    for(int guard = 0; guard < 1024 && in; ++guard) {
        int c = in.get();
        if(c != 0xFF)
            continue;
        int m = in.get();
        while(m == 0xFF)
            m = in.get();
        if(m < 0)
            break;
        if(m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7))
            continue;
        if(m == 0xD9 || m == 0xDA)
            break;
        unsigned char lb[2] = {0, 0};
        if(!in.read(reinterpret_cast<char*>(lb), 2))
            break;
        const int len = (lb[0] << 8) | lb[1];
        if(len < 2)
            break;
        const bool sof = (m >= 0xC0 && m <= 0xCF) && m != 0xC4 && m != 0xC8 && m != 0xCC;
        if(sof) {
            unsigned char b[5] = {0};
            if(!in.read(reinterpret_cast<char*>(b), 5))
                break;
            h = (b[1] << 8) | b[2];
            w = (b[3] << 8) | b[4];
            return w > 0 && h > 0;
        }
        in.seekg(len - 2, std::ios::cur);
    }
    return false;
}

} // namespace linas

#ifdef LINAS_HAS_FFMPEG

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/display.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

#include <cmath>
#include <cstdio>
#include <fstream>
#include <vector>

namespace linas {

namespace {

/** 角度归一化为顺时针 0/90/180/270 */
int NormalizeRotation(double deg) {
    int r = static_cast<int>(std::lround(deg / 90.0)) * 90;
    r %= 360;
    if(r < 0)
        r += 360;
    return r;
}

/** 顺时针旋转角度（0/90/180/270）：display matrix 返回逆时针角，取负 */
int DisplayMatrixRotation(const uint8_t* data, size_t size) {
    if(data == nullptr || size < 9 * sizeof(int32_t))
        return -1;
    const double ccw = av_display_rotation_get(reinterpret_cast<const int32_t*>(data));
    if(std::isnan(ccw))
        return -1;
    return NormalizeRotation(-ccw);
}

/** 取流的显示旋转：编码参数侧数据（MP4 矩阵）→ 老 rotate 元数据 → 解码帧侧数据 */
int StreamRotation(const AVStream* stream) {
    if(stream == nullptr)
        return 0;
    const AVCodecParameters* par = stream->codecpar;
    if(par != nullptr && par->coded_side_data != nullptr) {
        for(int i = 0; i < par->nb_coded_side_data; ++i) {
            const AVPacketSideData& sd = par->coded_side_data[i];
            if(sd.type == AV_PKT_DATA_DISPLAYMATRIX) {
                const int rot = DisplayMatrixRotation(sd.data, sd.size);
                if(rot >= 0)
                    return rot;
            }
        }
    }
    const AVDictionaryEntry* e = av_dict_get(stream->metadata, "rotate", nullptr, 0);
    if(e != nullptr && e->value != nullptr && e->value[0] != '\0')
        return NormalizeRotation(std::atof(e->value));
    return 0;
}

/**
 * 取出一帧（视频取指定位置，图片取该帧），并顺带输出容器时长与显示旋转角。
 *
 * 打开/解析容器只做一次：扫描视频时「探测时长 + 生成缩略图」共用，
 * 避免对大文件重复 avformat_open_input + find_stream_info。
 */
bool DecodeFirstFrame(const std::string& path, AVFrame* frame, int64_t atMs = 0,
                      int64_t* durationMs = nullptr, int coverPercent = 0,
                      int64_t fallbackMs = 0, int* rotationDeg = nullptr) {
    if(durationMs != nullptr)
        *durationMs = 0;
    if(rotationDeg != nullptr)
        *rotationDeg = 0;
    AVFormatContext* fmt = nullptr;
    if(avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0)
        return false;

    bool ok = false;
    AVCodecContext* dec = nullptr;

    do {
        if(avformat_find_stream_info(fmt, nullptr) < 0)
            break;

        int64_t duration = 0;
        if(fmt->duration > 0)
            duration = fmt->duration / (AV_TIME_BASE / 1000);
        if(durationMs != nullptr)
            *durationMs = duration;

        const AVCodec* codec = nullptr;
        int streamIndex = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
        if(streamIndex < 0 || codec == nullptr)
            break;

        AVStream* stream = fmt->streams[streamIndex];
        if(rotationDeg != nullptr)
            *rotationDeg = StreamRotation(stream);
        dec = avcodec_alloc_context3(codec);
        if(dec == nullptr)
            break;
        if(avcodec_parameters_to_context(dec, stream->codecpar) < 0)
            break;
        if(avcodec_open2(dec, codec, nullptr) < 0)
            break;

        AVPacket* packet = av_packet_alloc();
        if(packet == nullptr)
            break;

        // 取指定位置的一帧：显式 atMs 优先；否则按时长百分比
        // （片头多是黑屏/厂标，封面取 10% 处效果更好）；未知时长用 fallbackMs
        int64_t seekMs = atMs;
        if(seekMs <= 0) {
            if(coverPercent > 0 && duration > 0)
                seekMs = duration * coverPercent / 100;
            else if(duration <= 0)
                seekMs = fallbackMs;
        }
        if(seekMs > 0) {
            // av_seek_frame 的时间戳单位是「流时间基」（MKV 多为 1/1000，
            // MP4 常是 1/90000），不是毫秒 —— 原先直接传 seekMs*1000 会跳到文件尾，
            // 导致「取 10% 处封面」一直失败并回退到首帧。
            const int64_t ts = av_rescale_q(seekMs, AVRational{1, 1000}, stream->time_base);
            if(av_seek_frame(fmt, streamIndex, ts, AVSEEK_FLAG_BACKWARD) < 0) {
                // 兜底：按全局时间基（微秒）再试一次
                avformat_seek_file(fmt, -1, INT64_MIN, seekMs * 1000, INT64_MAX, 0);
            }
            avcodec_flush_buffers(dec);
        }

        while(av_read_frame(fmt, packet) >= 0) {
            if(packet->stream_index == streamIndex) {
                if(avcodec_send_packet(dec, packet) == 0
                   && avcodec_receive_frame(dec, frame) == 0) {
                    ok = true;
                    // 流侧没有旋转信息时看解码帧侧数据（部分图片 EXIF 方向走这里）
                    if(rotationDeg != nullptr && *rotationDeg == 0) {
                        const AVFrameSideData* fsd =
                            av_frame_get_side_data(frame, AV_FRAME_DATA_DISPLAYMATRIX);
                        if(fsd != nullptr) {
                            const int rot = DisplayMatrixRotation(fsd->data, fsd->size);
                            if(rot >= 0)
                                *rotationDeg = rot;
                        }
                    }
                    break;
                }
            }
            av_packet_unref(packet);
        }
        av_packet_free(&packet);
    } while(false);

    if(dec != nullptr)
        avcodec_free_context(&dec);
    if(fmt != nullptr)
        avformat_close_input(&fmt);
    return ok;
}

/** 把 RGB24 帧编码为 PNG 写入文件。 */
bool EncodePng(const AVFrame* rgb, int width, int height, const std::string& dstPath) {
    const AVCodec* encoder = avcodec_find_encoder(AV_CODEC_ID_PNG);
    if(encoder == nullptr)
        return false;

    AVCodecContext* enc = avcodec_alloc_context3(encoder);
    if(enc == nullptr)
        return false;
    enc->width = width;
    enc->height = height;
    enc->pix_fmt = AV_PIX_FMT_RGB24;
    enc->time_base = AVRational{1, 25};

    bool ok = false;
    AVPacket* packet = nullptr;
    if(avcodec_open2(enc, encoder, nullptr) == 0) {
        packet = av_packet_alloc();
        if(packet != nullptr && avcodec_send_frame(enc, const_cast<AVFrame*>(rgb)) == 0
           && avcodec_receive_packet(enc, packet) == 0) {
            // 原子写：先写临时文件再 rename（崩溃时不会留下半截 PNG 被当成有效缩略图）
            const std::string tmpPath = dstPath + ".tmp";
            {
                std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
                if(out)
                    ok = out.write(reinterpret_cast<const char*>(packet->data),
                                   packet->size).good();
                out.close();
            }
            if(ok) {
                std::error_code ec;
                fs::rename(tmpPath, dstPath, ec);
                if(ec) {
                    fs::remove(tmpPath, ec);       // 失败则清掉临时文件
                    ok = false;
                }
            } else {
                std::error_code ec;
                fs::remove(tmpPath, ec);
            }
        }
    }

    if(packet != nullptr)
        av_packet_free(&packet);
    avcodec_free_context(&enc);
    return ok;
}

} // namespace

namespace {

/** RGB24 按顺时针角度（90/180/270）旋转到新帧 */
void RotateRgb24(const AVFrame* src, int w, int h, int rotDeg, AVFrame* dst) {
    const int dw = dst->width, dh = dst->height;
    for(int y = 0; y < dh; ++y) {
        uint8_t* drow = dst->data[0] + y * dst->linesize[0];
        for(int x = 0; x < dw; ++x) {
            int sx, sy;
            if(rotDeg == 90) { sx = y; sy = h - 1 - x; }
            else if(rotDeg == 180) { sx = w - 1 - x; sy = h - 1 - y; }
            else { sx = w - 1 - y; sy = x; }        // 270 顺时针 = 逆时针 90
            const uint8_t* s = src->data[0] + sy * src->linesize[0] + sx * 3;
            uint8_t* d = drow + x * 3;
            d[0] = s[0]; d[1] = s[1]; d[2] = s[2];
        }
    }
}

/** 解码一帧 → 按显示方向旋转 + 等比缩放 → 编码 PNG（失败时回退 ImageMagick） */
bool RenderThumbnail(const std::string& srcPath, const std::string& dstPath, int maxSize,
                     int64_t atMs, int64_t* durationMs, int coverPercent,
                     int64_t fallbackMs) {
    if(maxSize <= 0)
        maxSize = 320;

    AVFrame* frame = av_frame_alloc();
    if(frame == nullptr)
        return false;

    bool ok = false;
    int rotation = 0;
    if(DecodeFirstFrame(srcPath, frame, atMs, durationMs, coverPercent, fallbackMs, &rotation)
       && frame->width > 0 && frame->height > 0) {
        const int srcW = frame->width;
        const int srcH = frame->height;
        // 显示方向宽高（旋转 90/270 时互换），缩略图按显示方向长边限幅
        const bool swap = (rotation == 90 || rotation == 270);
        const int outSrcW = swap ? srcH : srcW;
        const int outSrcH = swap ? srcW : srcH;
        double scale = static_cast<double>(maxSize) / (outSrcW > outSrcH ? outSrcW : outSrcH);
        if(scale > 1.0)
            scale = 1.0;
        int outW = outSrcW > 0 ? static_cast<int>(outSrcW * scale) : 1;
        int outH = outSrcH > 0 ? static_cast<int>(outSrcH * scale) : 1;
        if(outW < 1) outW = 1;
        if(outH < 1) outH = 1;
        // sws 输出为旋转前的原始方向尺寸
        const int rawW = swap ? outH : outW;
        const int rawH = swap ? outW : outH;

        SwsContext* sws = sws_getContext(srcW, srcH, static_cast<AVPixelFormat>(frame->format),
                                         rawW, rawH, AV_PIX_FMT_RGB24,
                                         SWS_BILINEAR, nullptr, nullptr, nullptr);
        if(sws != nullptr) {
            AVFrame* rgb = av_frame_alloc();
            if(rgb != nullptr) {
                rgb->format = AV_PIX_FMT_RGB24;
                rgb->width = rawW;
                rgb->height = rawH;
                if(av_frame_get_buffer(rgb, 32) == 0) {
                    sws_scale(sws, frame->data, frame->linesize, 0, srcH, rgb->data, rgb->linesize);
                    if(rotation != 0) {
                        AVFrame* rot = av_frame_alloc();
                        if(rot != nullptr) {
                            rot->format = AV_PIX_FMT_RGB24;
                            rot->width = outW;
                            rot->height = outH;
                            if(av_frame_get_buffer(rot, 32) == 0) {
                                RotateRgb24(rgb, rawW, rawH, rotation, rot);
                                ok = EncodePng(rot, outW, outH, dstPath);
                            }
                            av_frame_free(&rot);
                        }
                    } else {
                        ok = EncodePng(rgb, rawW, rawH, dstPath);
                    }
                }
                av_frame_free(&rgb);
            }
            sws_freeContext(sws);
        }
    }

    av_frame_free(&frame);
    if(ok)
        return true;
    // HEIC/AVIF 等容器 ffmpeg 可能无法解析 → 用 ImageMagick 回退
    return GenerateWithConvert(srcPath, dstPath, maxSize);
}

} // namespace

bool CThumbnailer::Generate(const std::string& srcPath, const std::string& dstPath, int maxSize,
                           int64_t atMs) {
    return RenderThumbnail(srcPath, dstPath, maxSize, atMs, nullptr, 0, 0);
}

bool CThumbnailer::GenerateWithDuration(const std::string& srcPath, const std::string& dstPath,
                                        int maxSize, int64_t* durationMs, int coverPercent,
                                        int64_t fallbackMs) {
    if(RenderThumbnail(srcPath, dstPath, maxSize, 0, durationMs, coverPercent, fallbackMs))
        return true;
    if(coverPercent <= 0)
        return false;
    // 少数文件按百分比 seek 失败（无索引/损坏）→ 退回首帧，保持旧行为
    return RenderThumbnail(srcPath, dstPath, maxSize, 0, durationMs, 0, 0);
}

int64_t CThumbnailer::ProbeDurationMs(const std::string& srcPath)
{
    AVFormatContext* fmt = nullptr;
    if(avformat_open_input(&fmt, srcPath.c_str(), nullptr, nullptr) < 0)
        return 0;
    int64_t ms = 0;
    if(avformat_find_stream_info(fmt, nullptr) >= 0 && fmt->duration > 0)
        ms = fmt->duration / (AV_TIME_BASE / 1000);       // AV_TIME_BASE = 1e6 → 毫秒
    avformat_close_input(&fmt);
    return ms;
}

} // namespace linas


#else // !LINAS_HAS_FFMPEG

namespace linas {

bool CThumbnailer::Generate(const std::string& srcPath, const std::string& dstPath, int maxSize,
                           int64_t atMs) {
    (void)atMs;
    if(maxSize <= 0)
        maxSize = 320;
    return GenerateWithConvert(srcPath, dstPath, maxSize);
}

bool CThumbnailer::GenerateWithDuration(const std::string& srcPath, const std::string& dstPath,
                                        int maxSize, int64_t* durationMs, int coverPercent,
                                        int64_t fallbackMs) {
    (void)coverPercent;
    (void)fallbackMs;
    if(durationMs != nullptr)
        *durationMs = 0;
    return Generate(srcPath, dstPath, maxSize);
}

int64_t CThumbnailer::ProbeDurationMs(const std::string&)
{
    return 0;
}

} // namespace linas

#endif

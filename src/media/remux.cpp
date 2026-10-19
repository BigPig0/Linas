#include "remux.h"

#include <filesystem>
#include <vector>
#include <system_error>

#include "log.h"

namespace fs = std::filesystem;

#ifdef LINAS_HAS_FFMPEG

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
}

namespace linas {

namespace {

/** 释放并关闭所有 ffmpeg 资源（局部 RAII 的轻量替代） */
struct RemuxContext {
    AVFormatContext* in = nullptr;
    AVFormatContext* out = nullptr;
    AVPacket*        packet = nullptr;

    ~RemuxContext() {
        if(packet != nullptr)
            av_packet_free(&packet);
        if(out != nullptr) {
            if(out->pb != nullptr)
                avio_closep(&out->pb);
            avformat_free_context(out);
        }
        if(in != nullptr)
            avformat_close_input(&in);
    }
};

} // namespace

std::string CVideoRemux::SuggestOutput(const std::string& src) {
    const fs::path path(src);
    const std::string stem = path.stem().string();
    const std::string dir = path.parent_path().string();
    // 优先 <主名>.mp4；已存在（或源本身是 mp4）则 <主名>.remux.mp4，仍冲突则追加序号。
    // 绝不覆盖已有文件（转封装是附加产物，不破坏源或既有文件）。
    std::string name = stem + ".mp4";
    if(path.extension() == ".mp4")
        name = stem + ".remux.mp4";
    std::error_code ec;
    fs::path candidate = fs::path(dir) / name;
    if(fs::exists(candidate, ec)) {
        const std::string base = stem + ".remux";
        name = base + ".mp4";
        for(int i = 2; fs::exists(fs::path(dir) / name, ec) && i < 1000; ++i)
            name = base + "-" + std::to_string(i) + ".mp4";
    }
    return (fs::path(dir) / name).string();
}

bool CVideoRemux::Run(const std::string& src, const std::string& dst, Result* result,
                      std::string& error) {
    error.clear();
    if(src.empty() || dst.empty()) {
        error = "源/目标路径不能为空";
        return false;
    }
    if(src == dst) {
        error = "源与目标相同";
        return false;
    }

    RemuxContext ctx;
    if(avformat_open_input(&ctx.in, src.c_str(), nullptr, nullptr) < 0) {
        error = "无法打开源文件（格式不支持或已损坏）";
        return false;
    }
    if(avformat_find_stream_info(ctx.in, nullptr) < 0) {
        error = "无法读取流信息";
        return false;
    }

    if(avformat_alloc_output_context2(&ctx.out, nullptr, "mp4", dst.c_str()) < 0
       || ctx.out == nullptr) {
        error = "无法创建 mp4 输出";
        return false;
    }

    int videoStreams = 0;
    int audioStreams = 0;
    std::vector<int> streamMap(ctx.in->nb_streams, -1);
    for(unsigned i = 0; i < ctx.in->nb_streams; ++i) {
        AVStream* inStream = ctx.in->streams[i];
        const AVMediaType type = inStream->codecpar->codec_type;
        if(type != AVMEDIA_TYPE_VIDEO && type != AVMEDIA_TYPE_AUDIO)
            continue;                              // 丢弃字幕/数据流（避免 mp4 不兼容）
        AVStream* outStream = avformat_new_stream(ctx.out, nullptr);
        if(outStream == nullptr) {
            error = "创建输出流失败";
            return false;
        }
        if(avcodec_parameters_copy(outStream->codecpar, inStream->codecpar) < 0) {
            error = "复制流参数失败";
            return false;
        }
        outStream->codecpar->codec_tag = 0;        // 由 mp4 muxer 决定
        outStream->time_base = inStream->time_base;
        streamMap[i] = outStream->index;
        if(type == AVMEDIA_TYPE_VIDEO)
            videoStreams++;
        else
            audioStreams++;
    }
    if(videoStreams == 0 && audioStreams == 0) {
        error = "源文件没有可复制的音视频流";
        return false;
    }

    if(avio_open(&ctx.out->pb, dst.c_str(), AVIO_FLAG_WRITE) < 0) {
        error = "无法写入目标文件";
        return false;
    }
    if(avformat_write_header(ctx.out, nullptr) < 0) {
        error = "写入 mp4 头失败（可能容器不兼容）";
        fs::remove(dst);
        return false;
    }

    ctx.packet = av_packet_alloc();
    if(ctx.packet == nullptr) {
        error = "分配 packet 失败";
        fs::remove(dst);
        return false;
    }

    while(av_read_frame(ctx.in, ctx.packet) >= 0) {
        const int index = ctx.packet->stream_index;
        if(index < 0 || index >= static_cast<int>(streamMap.size())
           || streamMap[static_cast<size_t>(index)] < 0) {
            av_packet_unref(ctx.packet);
            continue;
        }
        AVStream* inStream = ctx.in->streams[index];
        AVStream* outStream = ctx.out->streams[streamMap[static_cast<size_t>(index)]];
        av_packet_rescale_ts(ctx.packet, inStream->time_base, outStream->time_base);
        ctx.packet->stream_index = outStream->index;
        if(av_interleaved_write_frame(ctx.out, ctx.packet) < 0) {
            av_packet_unref(ctx.packet);
            error = "写入数据失败（磁盘满或容器不兼容）";
            av_write_trailer(ctx.out);
            fs::remove(dst);
            return false;
        }
        av_packet_unref(ctx.packet);
    }
    if(av_write_trailer(ctx.out) < 0) {
        error = "写入 mp4 尾失败";
        fs::remove(dst);
        return false;
    }

    if(result != nullptr) {
        std::error_code ec;
        result->inputBytes = static_cast<uint64_t>(fs::file_size(src, ec));
        result->videoStreams = videoStreams;
        result->audioStreams = audioStreams;
        result->durationMs = ctx.in->duration > 0
                                 ? ctx.in->duration / (AV_TIME_BASE / 1000) : 0;
    }
    return true;
}

} // namespace linas

#else // !LINAS_HAS_FFMPEG

namespace linas {

std::string CVideoRemux::SuggestOutput(const std::string& src) {
    const fs::path path(src);
    return (path.parent_path() / (path.stem().string() + ".mp4")).string();
}

bool CVideoRemux::Run(const std::string&, const std::string&, Result*, std::string& error) {
    error = "构建时未启用 ffmpeg，转封装不可用";
    return false;
}

} // namespace linas

#endif

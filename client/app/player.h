/**
 * @file player.h
 * @brief 内置视频播放器（Media Foundation MediaEngine + 本地 HTTPS 中继 + 自有控制条）
 *
 * 独立窗口、独立线程：主窗口不受解码/网络影响；支持续播、倍速、音量、
 * 字幕（服务端 WebVTT）、全屏与快捷键；播放进度按回调上报。
 */
#pragma once

#include <functional>
#include <memory>
#include <string>

namespace linas {

/** 播放请求 */
struct PlayerRequest {
    std::string streamUrl;     ///< 绝对 URL（http/https，含 ticket 查询串）
    std::string title;         ///< 窗口标题（剧集名/片名）
    std::string subtitleVtt;   ///< 外挂文本字幕（WebVTT，空 = 不用）
    long long startMs = 0;     ///< 续播位置
    long long durationMs = 0;  ///< 已知时长（0 = 由解码器探测）
    int audioStream = -1;      ///< 音轨流序号（-1 自动）
    int subtitleStream = -1;   ///< 内嵌字幕流序号（-1 关闭）
    int maxHeight = 0;         ///< 输出分辨率上限（0 原画）
    bool autoNext = true;      ///< 播完自动连播（对应 web「连播」勾选）
    bool hasNext = false;      ///< 是否存在下一集（控制「下一集」按钮可用性）
    std::function<void()> onNextEpisode;  ///< 用户要求播放下一集（连播/按钮）
};

/** 播放状态回报（每 4 秒 / 暂停 / 播完 / 关窗各一次） */
struct PlayerStatus {
    long long positionMs = 0;
    long long durationMs = 0;
    bool ended = false;   ///< 播放自然结束
    bool closed = false;  ///< 窗口已关闭（最后一次回调）
};

using PlayerStatusFn = std::function<void(const PlayerStatus&)>;

/** 打开独立播放器窗口（立即返回；窗口与播放线程自管）。 */
void PlayVideo(const PlayerRequest& req, PlayerStatusFn onStatus);

/** 本地流中继：将上游 http(s) 流转成 127.0.0.1 HTTP 供 FFmpeg 读取
 *  （直连受隧道/TLS 限制时回退；灯箱内嵌播放与独立播放器共用）。 */
class MediaRelay {
public:
    MediaRelay();
    ~MediaRelay();
    MediaRelay(const MediaRelay&) = delete;
    MediaRelay& operator=(const MediaRelay&) = delete;
    bool start(const std::string& upstreamUrl);
    std::string localUrl() const;
    void stop();
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace linas

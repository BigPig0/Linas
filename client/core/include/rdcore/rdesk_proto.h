#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace lrd {

/** `PeerInfo.displays` 里的一条显示器信息（官方 DisplayInfo 子集）。 */
struct DisplayInfo {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;
    bool online = true;
    double scale = 1.0;
    std::string name;
};

/**
 * 手工按 protobuf 线格式解析的 Message 子字段。
 *
 * 原因：nanopb 对 repeated 子消息（PeerInfo.displays）和 bytes 回调字段
 * （Clipboard.content、MultiClipboards.clipboards、AudioFrame.data）默认
 * 跳过，拿不到真实内容；这里只解析会话层需要的几个字段。
 */
namespace proto {

/** 从 `Message{login_response{peer_info}}` 原始字节解析 displays 与 current_display。 */
bool ParsePeerInfoDisplays(const std::string& payload, std::vector<DisplayInfo>& displays,
                           int& currentDisplay);

/**
 * 从 `Message{clipboard}` / `Message{multi_clipboards}` 里取文本剪贴板。
 * `format=Text`（缺省 0）；`compress=true` 时用 zstd 解压。没有文本条目返回 false。
 */
bool ParseClipboardText(const std::string& payload, std::string& text);

/** 从 `Message{audio_frame{data}}` 里取 Opus 包数据。 */
bool ParseAudioFrameData(const std::string& payload, std::string& data);

/**
 * 构造 Clipboard 文本消息（`Message.clipboard`，compress=false，format=Text）。
 * 内容长度不受旧 16KB 定长字段限制（content 已改为回调字段）。
 */
bool EncodeClipboardMessage(const std::string& text, std::string& out);

} // namespace proto
} // namespace lrd

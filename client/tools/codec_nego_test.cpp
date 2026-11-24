/**
 * codec-nego-test —— §5 编解码协商纯函数的轻量验证（assert，无测试框架）。
 *
 * 用例表（client_proto.md §5：候选 = 被控端能编 ∩ 本端能解，选优 H265>H264>VP8）：
 *   被控端可编            本端可解        → 选中
 *   h265                  h265            → H265
 *   h264                  h265+h264       → H264（被控端不会 h265）
 *   h264                  h265 only       → VP8（交集为空，兜底）
 *   无 encoding（老端）    h265+h264       → VP8（无能力信息，兜底）
 *   仅 vp8                仅 vp8          → VP8
 */
#include <cassert>
#include <cstdio>

#include "rdcore/rdesk_session.h"

using lrd::RdeskSession;

namespace {

RdeskSession::PeerInfo Peer(bool h265, bool h264, bool vp8, bool has = true) {
    RdeskSession::PeerInfo p;
    p.hasEncoding = has;
    p.encH265 = h265;
    p.encH264 = h264;
    p.encVp8 = vp8;
    return p;
}

} // namespace

int main() {
    const RdeskSession::DecoderCaps softVp8Only;                  // 默认：仅 VP8 兜底
    RdeskSession::DecoderCaps swH265H264;                         // 软解 h265+h264（ffmpeg）
    swH265H264.h265 = true;
    swH265H264.h264 = true;
    RdeskSession::DecoderCaps hwH265Only;                         // 硬解 h265（Windows hwaccel）
    hwH265Only.h265 = true;
    hwH265Only.vp8 = false;                                       // 极端场景：连软解 VP8 都不可用

    // 被控端 h265 + 本端可解 h265 → H265（最高优先）
    assert(RdeskSession::ChooseCodec(Peer(true, false, true), swH265H264)
           == RdeskSession::Codec::H265);
    // 被控端仅 h264 + 本端 h265/h264 → 交集只有 H264
    assert(RdeskSession::ChooseCodec(Peer(false, true, true), swH265H264)
           == RdeskSession::Codec::H264);
    // 被控端 h264 + 本端仅 h265 → 交集为空 → VP8 兜底
    assert(RdeskSession::ChooseCodec(Peer(false, true, true), hwH265Only)
           == RdeskSession::Codec::VP8);
    // 老被控端不下发 encoding（hasEncoding=false，全 false）→ VP8 兜底
    assert(RdeskSession::ChooseCodec(Peer(false, false, false, false), swH265H264)
           == RdeskSession::Codec::VP8);
    // 双方都只有 VP8 → VP8
    assert(RdeskSession::ChooseCodec(Peer(false, false, true), softVp8Only)
           == RdeskSession::Codec::VP8);
    // 被控端 av1（proto 有位但 §5 不优先）→ 仍按 H265/H264 走
    RdeskSession::PeerInfo av1Only = Peer(false, false, true);
    av1Only.encAv1 = true;
    assert(RdeskSession::ChooseCodec(av1Only, softVp8Only) == RdeskSession::Codec::VP8);

    std::printf("codec-nego-test: 6 cases passed\n");
    return 0;
}

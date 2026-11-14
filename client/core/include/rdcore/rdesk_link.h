#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace lrd {

/** BytesCodec 变长头分帧（hbb_common bytes_codec 移植；会话层与链路层共用） */
std::string FrameEncode(const std::string& payload);

/** RequestRelay → RelayResponse → 中继挂载 的结果 */
struct RdeskRelayResult {
    bool ok = false;
    std::string error;
    std::string uuid;                // 36 字符 RFC4122 v4
    std::string relayHost;
    uint16_t relayPort = 0;
    std::string version;             // 服务端版本标记（官方要求非空）
    std::vector<uint8_t> signedPk;   // 64B 签名 ‖ protobuf(IdPk{id,pk})——M2.2 校验用
};

/**
 * 远控主控端连接编排（阻塞式，调用方放后台线程）：
 *   WS 21118 /ws/id ──► RequestRelay{id,uuid,licence_key=服务器Key}
 *                ◄── RelayResponse{uuid,relay_server,version,pk}
 *   TCP relay_server ──► 首帧 RequestRelay{id:"",uuid,licence_key}（请求方侧）
 *   之后该 TCP 流 = 会话字节流（BytesCodec 帧，由会话层解析）。
 */
class RdeskLink {
public:
    /** 会话层收帧回调（每帧 = 一条 Message 的 protobuf 字节；空帧 = 通道关闭） */
    using FrameCb = std::function<void(const std::string& frame)>;

    /** 全流程挂上中继。signalingPort 通常 21118（WS 信令直连端口）。 */
    bool ConnectRelay(const std::string& signalingHost, uint16_t signalingPort,
                      const std::string& peerId, const std::string& serverKey,
                      int timeoutSec, RdeskRelayResult& out);

    /** 中继挂上后的会话收帧回调 */
    void OnFrame(FrameCb cb) { m_frameCb = std::move(cb); }

    /** 发送一条会话 Message（传入已完成 BytesCodec 编码的整帧字节） */
    bool SendFrame(const std::string& frame);

    /** 中继会话收帧泵：阻塞至多 timeoutMs；连接断开时返回 false */
    bool PumpSession(int timeoutMs);

    bool SessionReady() const { return m_relayFd >= 0; }

    void Close();

private:
    void CloseRelay();

    std::string m_licenceKey;    // 中继首帧随带的 Key（与信令一致）
    std::string m_relayHost;
    uint16_t m_relayPort = 0;
    int m_relayFd = -1;
    std::string m_relayBuf;      // 会话帧解析缓冲
    FrameCb m_frameCb;
};

} // namespace lrd

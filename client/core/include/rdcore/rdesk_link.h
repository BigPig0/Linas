#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "rdcore/ws_client.h"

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
 * 远控主控端连接编排（阻塞式，调用方放后台线程）——鉴权用 Linas 登录令牌，
 * 不再使用 RustDesk licence_key（key 仅保留给原生 RustDesk 客户端）：
 *   WS {prefix}/ws/id?token= ──► RequestRelay{id,uuid}
 *                       ◄── RelayResponse{uuid,relay_server,version,pk}
 *   WS {prefix}/ws/relay?token= ──► 首帧 RequestRelay{uuid}（id 空 = 请求方侧）
 *   之后该 WS = 会话字节流（服务端按块转发，BytesCodec 帧由会话层解析）。
 */
class RdeskLink {
public:
    /** 会话层收帧回调（每帧 = 一条 Message 的 protobuf 字节；空帧 = 通道关闭） */
    using FrameCb = std::function<void(const std::string& frame)>;

    /** 全流程挂上中继。signalingPrefix 形如 "" 或 "/linas"（部署前缀）；
     *  linasToken = 登录令牌（/ws/id、/ws/relay 升级鉴权用）。 */
    bool ConnectRelay(const std::string& signalingHost, uint16_t signalingPort,
                      const std::string& signalingPrefix,
                      const std::string& peerId, const std::string& linasToken,
                      int timeoutSec, bool tls, RdeskRelayResult& out);

    /** 中继挂上后的会话收帧回调 */
    void OnFrame(FrameCb cb) { m_frameCb = std::move(cb); }

    /** 发送一条会话 Message（传入已完成 BytesCodec 编码的整帧字节）。
     *  可从 UI 线程调用（Android 上收帧泵在后台线程）：内部加锁，保证一条帧
     *  的字节不会和泵线程的 test_delay/pong 交叉写入。 */
    bool SendFrame(const std::string& frame);

    /** 中继会话收帧泵：阻塞至多 timeoutMs；连接断开时返回 false */
    bool PumpSession(int timeoutMs);

    bool SessionReady() const { return m_relayWs.IsOpen(); }

    void Close();

private:
    void CloseRelay();

    WsClient m_relayWs;          // 中继腿（/ws/relay WS 桥）
    std::mutex m_txLock;         // 发送串行化（泵线程与 UI 输入线程共用此 WS）
    std::string m_relayBuf;      // 会话帧解析缓冲
    bool m_relayClosed = false;
    FrameCb m_frameCb;
};

} // namespace lrd

#pragma once

#include <cstdint>
#include <cstring>
#include <string>

#include <pb_encode.h>

#include "rendezvous.pb.h"

namespace linas::rdesk {

/** 整结构清零（nanopb *_init_default 只初始化 union 首个成员，未赋值字段会是栈垃圾）。 */
inline hbb_RendezvousMessage NewRendezvousMsg() {
    hbb_RendezvousMessage m;
    std::memset(&m, 0, sizeof(m));
    return m;
}

/** 编码 RendezvousMessage（缓冲按最大协商消息给足；nanopb 固定缓冲，无 malloc）。 */
inline std::string EncodeMsg(const hbb_RendezvousMessage& msg) {
    uint8_t buf[131072];
    pb_ostream_t out = pb_ostream_from_buffer(buf, sizeof(buf));
    if (!pb_encode(&out, hbb_RendezvousMessage_fields, &msg)) return {};
    return std::string(reinterpret_cast<const char*>(buf), out.bytes_written);
}

inline std::string EncodeRegisterPkResult(hbb_RegisterPkResponse_Result result,
                                          int32_t keepAlive = 0) {
    hbb_RendezvousMessage msg = NewRendezvousMsg();
    msg.which_payload = hbb_RendezvousMessage_register_pk_response_tag;
    msg.payload.register_pk_response.result = result;
    // keep_alive 非零时才编码；OK 应答填 keep_alive 使数据报非空，
    // 避免部分 NAT 丢弃 0 字节载荷的 UDP 包导致客户端收不到注册确认。
    msg.payload.register_pk_response.keep_alive = keepAlive;
    return EncodeMsg(msg);
}

inline std::string EncodeRegisterPeerResponse(bool requestPk) {
    hbb_RendezvousMessage msg = NewRendezvousMsg();
    msg.which_payload = hbb_RendezvousMessage_register_peer_response_tag;
    msg.payload.register_peer_response.request_pk = requestPk;
    return EncodeMsg(msg);
}

} // namespace linas::rdesk

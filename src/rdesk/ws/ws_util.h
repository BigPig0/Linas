#pragma once

#include <cstddef>
#include <string>

#include "rendezvous.pb.h"

namespace uvNetPlus { class CTcpSocket; }

namespace linas::rdesk {

/**
 * WS 服务端握手（RFC 6455，两个 WS 监听共用）。
 *
 * 从 buf 中查找完整 HTTP 升级请求：
 *   返回  1 = 升级完成（已回 101；leftover = 头部之后的剩余字节，调用方须交给帧层）
 *   返回  0 = 数据不全，继续等下次数据
 *   返回 -1 = 非升级请求（已回 400，调用方应关闭连接）
 */
int WsServerHandshake(std::string& buf, uvNetPlus::CTcpSocket& conn, std::string& leftover);

/** 解码一个 WS 二进制帧载荷 = RendezvousMessage protobuf。失败返回 false。 */
bool DecodeRendezvous(const char* data, size_t len, hbb_RendezvousMessage& msg);

} // namespace linas::rdesk

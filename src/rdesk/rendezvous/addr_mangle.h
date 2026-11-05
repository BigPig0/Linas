#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace linas::rdesk {

/**
 * AddrMangle 移植（hbb_common/src/lib.rs）。
 *
 * 动机（源码注释）：部分路由器/防火墙扫描包内容，发现属于自己 NAT 池的 IP 会干扰
 * 映射，因此打洞信令中的地址与微秒时间戳做算术混淆后再传输。
 *
 * IPv4 编码（u128 小端，裁掉末尾 0 字节）：
 *   tm   = (now_micros as u32) as u128
 *   ip   = u32::from_le_bytes(octets) as u128
 *   v    = ((ip + tm) << 49) | (tm << 17) | (port + (tm & 0xFFFF))
 * 解码：
 *   tm = (n >> 17) & 0xFFFFFFFF
 *   ip = ((n >> 49) - tm) as u32（小端 4 字节）
 *   port = (n & 0xFFFFFF) - (tm & 0xFFFF)
 *
 * IPv6：16 字节地址 + 2 字节小端端口（18B，无混淆）。
 */
std::vector<uint8_t> AddrMangleEncode(const std::string& ipv4OrV6, uint16_t port);

/** 解码混淆地址（IPv4 ≤16B / IPv6 18B）→ 点分 IP 字符串 + 端口 */
bool AddrMangleDecode(const uint8_t* data, size_t len, std::string& ipOut, uint16_t& portOut);

/** 解析 IPv4 字符串为主机序 u32（"1.2.3.4" → 依 octets 小端组合，与 Rust from_le_bytes 一致） */
bool ParseIpv4Host(const std::string& ip, uint32_t& out);

} // namespace linas::rdesk

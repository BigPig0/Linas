// RustDesk rendezvous 协议 golden test。
//
// 样例：办公机客户端真实发出的 84 字节 RegisterPk（UDP 21116 抓包）：
//   外层 field15 (register_pk) | 内层 id="95430236" uuid=36B pk=32B
// 验收：nanopb 解析字段逐项一致；重编码与原字节完全一致。

#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

#include <pb_decode.h>
#include <pb_encode.h>

#include "rendezvous.pb.h"

namespace {

const uint8_t kCapture[] = {
    0x7a, 0x52, 0x0a, 0x08, 0x39, 0x35, 0x34, 0x33, 0x30, 0x32, 0x33, 0x36, 0x12,
    0x24, 0x65, 0x30, 0x31, 0x31, 0x30, 0x63, 0x34, 0x33, 0x2d, 0x36, 0x33, 0x34,
    0x34, 0x2d, 0x34, 0x33, 0x32, 0x62, 0x2d, 0x62, 0x63, 0x65, 0x66, 0x2d, 0x64,
    0x30, 0x65, 0x33, 0x35, 0x38, 0x37, 0x30, 0x31, 0x64, 0x63, 0x64, 0x1a, 0x20,
    0x77, 0x91, 0xcc, 0xb9, 0xa7, 0xe8, 0xc5, 0xef, 0x66, 0xb9, 0x9b, 0x3a, 0x4e,
    0xba, 0xbb, 0x4d, 0xd3, 0x34, 0xe7, 0xb9, 0x68, 0x9c, 0x44, 0xaa, 0x6a, 0x32,
    0xbb, 0x01, 0x9b, 0x4a, 0xcd, 0xb0,
};
const size_t kCaptureLen = sizeof(kCapture);

int failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                 \
        }                                                               \
    } while (0)

} // namespace

int main() {
    // ---- 1. 解析真实抓包 ----
    hbb_RendezvousMessage msg = hbb_RendezvousMessage_init_default;
    pb_istream_t in = pb_istream_from_buffer(kCapture, kCaptureLen);
    CHECK(pb_decode(&in, hbb_RendezvousMessage_fields, &msg));
    CHECK(msg.which_payload == hbb_RendezvousMessage_register_pk_tag);

    const hbb_RegisterPk& rk = msg.payload.register_pk;
    CHECK(std::strcmp(rk.id, "95430236") == 0);
    CHECK(rk.uuid.size == 36);
    CHECK(std::memcmp(rk.uuid.bytes, "e0110c43-6344-432b-bcef-d0e358701dcd", 36) == 0);
    CHECK(rk.pk.size == 32);
    const uint8_t expectPk[32] = {
        0x77, 0x91, 0xcc, 0xb9, 0xa7, 0xe8, 0xc5, 0xef, 0x66, 0xb9, 0x9b, 0x3a,
        0x4e, 0xba, 0xbb, 0x4d, 0xd3, 0x34, 0xe7, 0xb9, 0x68, 0x9c, 0x44, 0xaa,
        0x6a, 0x32, 0xbb, 0x01, 0x9b, 0x4a, 0xcd, 0xb0,
    };
    CHECK(std::memcmp(rk.pk.bytes, expectPk, 32) == 0);

    // ---- 2. 重编码与原字节一致 ----
    uint8_t reencoded[128] = {0};
    pb_ostream_t out = pb_ostream_from_buffer(reencoded, sizeof(reencoded));
    CHECK(pb_encode(&out, hbb_RendezvousMessage_fields, &msg));
    CHECK(out.bytes_written == kCaptureLen);
    CHECK(std::memcmp(reencoded, kCapture, kCaptureLen) == 0);

    // ---- 3. 构造→编码→解析 往返（PunchHole 下发样例） ----
    hbb_RendezvousMessage ph = hbb_RendezvousMessage_init_zero;
    ph.which_payload = hbb_RendezvousMessage_punch_hole_tag;
    hbb_PunchHole& p = ph.payload.punch_hole;
    const uint8_t mangled[] = {0x12, 0x34, 0x56, 0x78, 0x9a};  // AddrMangle 样例
    std::memcpy(p.socket_addr.bytes, mangled, sizeof(mangled));
    p.socket_addr.size = sizeof(mangled);
    std::strcpy(p.relay_server, "127.0.0.1:21117");
    p.nat_type = hbb_NatType_SYMMETRIC;

    uint8_t phBuf[128] = {0};
    pb_ostream_t out2 = pb_ostream_from_buffer(phBuf, sizeof(phBuf));
    CHECK(pb_encode(&out2, hbb_RendezvousMessage_fields, &ph));
    CHECK(out2.bytes_written > 0);

    hbb_RendezvousMessage ph2 = hbb_RendezvousMessage_init_default;
    pb_istream_t in2 = pb_istream_from_buffer(phBuf, out2.bytes_written);
    CHECK(pb_decode(&in2, hbb_RendezvousMessage_fields, &ph2));
    CHECK(ph2.which_payload == hbb_RendezvousMessage_punch_hole_tag);
    CHECK(ph2.payload.punch_hole.socket_addr.size == sizeof(mangled));
    CHECK(std::memcmp(ph2.payload.punch_hole.socket_addr.bytes, mangled, sizeof(mangled)) == 0);
    CHECK(std::strcmp(ph2.payload.punch_hole.relay_server, "127.0.0.1:21117") == 0);
    CHECK(ph2.payload.punch_hole.nat_type == hbb_NatType_SYMMETRIC);

    if (failures == 0) {
        std::printf("rdesk golden test: PASS\n");
        return 0;
    }
    std::printf("rdesk golden test: %d FAIL\n", failures);
    return 1;
}

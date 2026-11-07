// P5 WS 信令/中继单元测试（轻量 assert，不引框架）。
//
// 覆盖：
//   1. DecodeRendezvous：84B 真实抓包（UDP RegisterPk）作为 WS 帧载荷同样可解
//   2. CRelayHub：配对 / 字节转发 / 断开清理 / 挂起超时语义

#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

#include "rendezvous.pb.h"
#include "relay/relay_hub.h"
#include "ws/ws_util.h"

using linas::rdesk::CRelayHub;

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

int failures = 0;
#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++failures;                                                 \
        }                                                               \
    } while (0)

/** 测试端点：记录收到的字节与关闭事件 */
struct TestEp {
    std::vector<std::string> received;
    bool closed = false;
    CRelayHub::Endpoint Make(std::string desc) {
        CRelayHub::Endpoint ep;
        auto* self = this;
        ep.send = [self](std::string_view d) { self->received.emplace_back(d); };
        ep.close = [self]() { self->closed = true; };
        ep.desc = std::move(desc);
        return ep;
    }
};

} // namespace

int main() {
    // ---- 1. DecodeRendezvous：golden 抓包 ----
    {
        hbb_RendezvousMessage msg = hbb_RendezvousMessage_init_default;
        CHECK(linas::rdesk::DecodeRendezvous(
            reinterpret_cast<const char*>(kCapture), sizeof(kCapture), msg));
        CHECK(msg.which_payload == hbb_RendezvousMessage_register_pk_tag);
        CHECK(std::string(msg.payload.register_pk.id) == "95430236");
        CHECK(msg.payload.register_pk.pk.size == 32);

        // 坏数据必须失败而不是崩溃
        hbb_RendezvousMessage bad = hbb_RendezvousMessage_init_default;
        CHECK(!linas::rdesk::DecodeRendezvous("\xff\xff\xff", 3, bad));
    }

    // ---- 2. RelayHub：配对 + 双向转发 ----
    {
        CRelayHub hub;
        TestEp req, peer;
        CHECK(!hub.Attach("u1", CRelayHub::Side::Requester, req.Make("A")));   // 挂起
        CHECK(!hub.Attach("u2", CRelayHub::Side::Requester, peer.Make("X")));  // 另一会话挂起
        CHECK(hub.Attach("u1", CRelayHub::Side::Peer, peer.Make("B")));        // 配对 u1

        hub.Route("u1", CRelayHub::Side::Requester, "hello");   // 主控端发出的字节 → 投给被控端
        hub.Route("u1", CRelayHub::Side::Peer, "world");        // 被控端发出的字节 → 投给主控端
        CHECK(peer.received.size() == 1 && peer.received[0] == "hello");
        CHECK(req.received.size() == 1 && req.received[0] == "world");

        // u2 仍挂起：Route 不投递、不崩溃
        hub.Route("u2", CRelayHub::Side::Requester, "lost");
        CHECK(peer.received.size() == 1);

        // 断开 B → A 被关闭，后续 Route 静默
        hub.Detach("u1", CRelayHub::Side::Peer);
        CHECK(req.closed);
        hub.Route("u1", CRelayHub::Side::Requester, "after-close");
        CHECK(req.received.size() == 1);
        CHECK(peer.received.size() == 1);
    }

    // ---- 3. RelayHub：同侧自动配对（网页端/部分原生被控端都可能是 id 空） ----
    {
        CRelayHub hub;
        TestEp first, second;
        const auto r1 = hub.Attach("u3", CRelayHub::Side::Requester, first.Make("first"));
        CHECK(!r1.paired);
        const auto r2 = hub.Attach("u3", CRelayHub::Side::Requester, second.Make("second"));
        CHECK(r2.paired);
        CHECK(r2.side == CRelayHub::Side::Peer);   // 新端点被自动放到对侧
        CHECK(!first.closed);
        CHECK(!second.closed);

        hub.Route("u3", CRelayHub::Side::Requester, "one");  // first → second
        hub.Route("u3", r2.side, "two");                     // second → first
        CHECK(first.received.size() == 1 && first.received[0] == "two");
        CHECK(second.received.size() == 1 && second.received[0] == "one");

        // 活动会话存在时，第三方接入被拒绝并关闭，不能顶掉正在远控的会话
        TestEp third;
        const auto r3 = hub.Attach("u3", CRelayHub::Side::Requester, third.Make("third"));
        CHECK(!r3.accepted);
        CHECK(!r3.paired);
        CHECK(third.closed);
        CHECK(!first.closed);
        CHECK(!second.closed);
    }

    // ---- 4. RelayHub：两侧同 uuid 才配对；对端断开关闭本端 ----
    {
        CRelayHub hub;
        TestEp a, b;
        CHECK(!hub.Attach("u4", CRelayHub::Side::Peer, a.Make("B-side")));
        CHECK(hub.Attach("u4", CRelayHub::Side::Requester, b.Make("A-side")));  // 配对成功返回 true
        hub.Detach("u4", CRelayHub::Side::Requester);
        CHECK(a.closed);
        CHECK(!b.closed);
    }

    // ---- 5. RelayHub：配对前到的字节积压，配对后补投给对端 ----
    {
        CRelayHub hub;
        TestEp peer, req;
        CHECK(!hub.Attach("u5", CRelayHub::Side::Peer, peer.Make("B-side")));   // 先挂起
        hub.Route("u5", CRelayHub::Side::Peer, "early-handshake");              // 未配对：积压
        const auto r1 = hub.Attach("u5", CRelayHub::Side::Requester, req.Make("A-side"));
        CHECK(r1.paired);
        CHECK(req.received.size() == 1 && req.received[0] == "early-handshake"); // 补投给新端点
        CHECK(peer.received.empty());

        hub.Route("u5", CRelayHub::Side::Requester, "late");
        CHECK(peer.received.size() == 1 && peer.received[0] == "late");          // 配对后正常转发
    }

    // ---- 6. RelayHub：同请求侧（网页+原生被控端都发 id 空）自动配对且积压补投 ----
    {
        CRelayHub hub;
        TestEp first, second;
        CHECK(!hub.Attach("u6", CRelayHub::Side::Requester, first.Make("first")));
        hub.Route("u6", CRelayHub::Side::Requester, "first-bytes");
        const auto r2 = hub.Attach("u6", CRelayHub::Side::Requester, second.Make("second"));
        CHECK(r2.paired);
        CHECK(r2.side == CRelayHub::Side::Peer);
        CHECK(second.received.size() == 1 && second.received[0] == "first-bytes");

        hub.Route("u6", CRelayHub::Side::Peer, "from-new");
        CHECK(first.received.size() == 1 && first.received[0] == "from-new");
    }

    if (failures == 0) {
        std::printf("rdesk_ws_test: ALL PASSED\n");
        return 0;
    }
    std::printf("rdesk_ws_test: %d FAILURES\n", failures);
    return 1;
}

/**
 * relay-smoke —— M2 Stage A/B 无头验收工具。
 *
 * 用法：
 *   Stage A：relay-smoke <wsHost> <wsPort> <linasToken> <peerId> <timeoutSec>
 *            （只验证 中继链路：信令→RelayResponse→挂载，打印被控端来帧）
 *   Stage B：relay-smoke <wsHost> <wsPort> <linasToken> <peerId> <timeoutSec>
 *                       <credHashB64|-> [typedPassword|-]
 *            （在链路上跑登录会话：Hash 质询 → LoginRequest → PeerInfo）
 *
 * credHashB64 = /api/rdesk/credentials 里该设备的 hash（base64，免密）；
 * 两者都为 "-" 时发送空密码登录（被控端应回密码错误）。
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "rdcore/log.h"
#include "rdcore/rdesk_link.h"
#include "rdcore/rdesk_session.h"
#include "rdcore/random.h"

int main(int argc, char** argv) {
    if (argc < 6) {
        std::fprintf(stderr,
                     "用法: relay-smoke <wsHost> <wsPort> <linasToken> <peerId> <timeoutSec> "
                     "[credHashB64|-] [typedPassword|-]\n");
        return 2;
    }
    const std::string wsHost = argv[1];
    const uint16_t wsPort = static_cast<uint16_t>(std::atoi(argv[2]));
    const std::string linasToken = argv[3];
    const std::string prefix = (argc > 8 && std::strcmp(argv[8], "-") != 0) ? argv[8] : "";
    const std::string peerId = argv[4];
    const int timeout = std::atoi(argv[5]);
    const std::string credHash = (argc > 6 && std::strcmp(argv[6], "-") != 0) ? argv[6] : "";
    const std::string typedPass = (argc > 7 && std::strcmp(argv[7], "-") != 0) ? argv[7] : "";

    lrd::RdeskLink link;
    lrd::RdeskRelayResult r;
    link.OnFrame([](const std::string& f) {
        if (f.empty()) std::printf("[link] 会话通道关闭\n");
    });
    if (!link.ConnectRelay(wsHost, wsPort, prefix, peerId, linasToken, timeout, false, r)) {
        std::fprintf(stderr, "连接失败: %s\n", r.error.c_str());
        return 1;
    }
    std::printf("[link] 中继已挂载: %s:%u uuid=%s version=%s signedPk=%zuB\n",
                r.relayHost.c_str(), r.relayPort, r.uuid.c_str(), r.version.c_str(),
                r.signedPk.size());

    // ---- Stage B：登录会话 ----
    lrd::RdeskSession session;
    session.OnStage([](lrd::RdeskSession::Stage st, const std::string& info) {
        using S = lrd::RdeskSession::Stage;
        const char* name = st == S::WaitHash       ? "WaitHash"
                           : st == S::LoggingIn    ? "LoggingIn"
                           : st == S::LoggedIn     ? "LoggedIn"
                           : st == S::Failed       ? "Failed"
                                                   : "Idle";
        std::printf("[session] %s %s\n", name, info.c_str());
    });
    int videoFrames = 0;
    session.OnVideo([&](const std::string&, bool key) {
        if (++videoFrames <= 3 || videoFrames % 100 == 0)
            std::printf("[session] 视频帧 #%d（key=%d）\n", videoFrames, (int)key);
    });

    // my_id：与 M0 同款 10 位随机
    const std::vector<uint8_t> rb = lrd::RandomBytes(4);
    uint32_t n = 0;
    for (auto b : rb) n = (n << 8) | b;
    const std::string myId = std::to_string(1000000000ull + (n % 9000000000ull));

    std::string err;
    if (!session.Start(link, peerId, credHash, typedPass, myId, err)) {
        std::fprintf(stderr, "会话启动失败: %s\n", err.c_str());
        return 1;
    }

    const std::time_t deadline = std::time(nullptr) + timeout;
    while (session.Pump(200) && std::time(nullptr) < deadline) {
        if (session.stage() == lrd::RdeskSession::Stage::LoggedIn &&
            videoFrames == 0 && std::time(nullptr) > deadline - timeout / 2) {
            // 已登录但无视频：说明解码子集未接（正常，M2 视频在 UI 层做）
        }
        if (session.stage() == lrd::RdeskSession::Stage::Failed) break;
    }
    std::printf("结束：stage=%d videoFrames=%d peerInfo=%s / %s / %s / %s\n",
                static_cast<int>(session.stage()), videoFrames,
                session.peerInfo().username.c_str(), session.peerInfo().hostname.c_str(),
                session.peerInfo().platform.c_str(), session.peerInfo().version.c_str());
    return session.stage() == lrd::RdeskSession::Stage::LoggedIn ? 0 : 1;
}

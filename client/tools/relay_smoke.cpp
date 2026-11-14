/**
 * relay-smoke —— M2 Stage A 无头验收工具。
 *
 * 用法：relay-smoke <wsHost> <wsPort> <serverKey> <peerId> [timeoutSec=20]
 *
 * 流程：登录不需要——直接走 WS 信令（21118 /ws/id）RequestRelay →
 * RelayResponse → TCP 中继挂载（首帧 RequestRelay{id:"",uuid,licence_key}），
 * 之后泵会话帧并打印（长度 + 前 48 字节 hex）。被控端配对后发来的
 * 第一帧通常是其 PublicKey 握手（Stage B 的解密实现输入）。
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "rdcore/log.h"
#include "rdcore/rdesk_link.h"

int main(int argc, char** argv) {
    if (argc < 5) {
        std::fprintf(stderr,
                     "用法: relay-smoke <wsHost> <wsPort> <serverKey> <peerId> [timeoutSec=20]\n");
        return 2;
    }
    const std::string wsHost = argv[1];
    const uint16_t wsPort = static_cast<uint16_t>(std::atoi(argv[2]));
    const std::string serverKey = argv[3];
    const std::string peerId = argv[4];
    const int timeout = argc > 5 ? std::atoi(argv[5]) : 20;

    lrd::RdeskLink link;
    lrd::RdeskRelayResult r;
    link.OnFrame([](const std::string& f) {
        if (f.empty()) {
            std::printf("[session] 通道关闭\n");
            return;
        }
        std::printf("[session] 收到会话帧 %zu 字节: ", f.size());
        for (size_t i = 0; i < f.size() && i < 48; ++i)
            std::printf("%02x", static_cast<unsigned char>(f[i]));
        std::printf("%s\n", f.size() > 48 ? "…" : "");
    });

    if (!link.ConnectRelay(wsHost, wsPort, peerId, serverKey, timeout, r)) {
        std::fprintf(stderr, "连接失败: %s\n", r.error.c_str());
        return 1;
    }
    std::printf("中继已挂载: %s:%u uuid=%s version=%s signedPk=%zuB\n",
                r.relayHost.c_str(), r.relayPort, r.uuid.c_str(), r.version.c_str(),
                r.signedPk.size());

    const std::time_t deadline = std::time(nullptr) + timeout;
    while (link.SessionReady() && std::time(nullptr) < deadline)
        link.PumpSession(200);
    link.Close();
    std::printf("结束\n");
    return 0;
}

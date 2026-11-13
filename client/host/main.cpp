/**
 * linas-host —— 被控端（M0：headless rendezvous 信令客户端）。
 *
 * 用法：linas-host [配置文件路径]     （默认 ./linas-host.conf）
 * 首次启动自动生成设备 ID / uuid / pk 并持久化到配置文件。
 * 信令确认后，管理页「发现」标签会出现本设备（30s 周期心跳保持在线）。
 */
#include <atomic>
#include <csignal>
#include <thread>

#include "rdcore/config.h"
#include "rdcore/log.h"
#include "rdcore/signaling_client.h"

namespace {
std::atomic<bool> g_stop{false};

void OnSignal(int) { g_stop = true; }
} // namespace

int main(int argc, char** argv) {
    std::signal(SIGINT, OnSignal);
    std::signal(SIGTERM, OnSignal);

    const char* confPath = argc > 1 ? argv[1] : "linas-host.conf";

    lrd::ClientConfig cfg;
    if (!cfg.LoadOrCreate(confPath)) {
        LRE("配置读写失败: %s", confPath);
        return 1;
    }
    LRI("设备 ID: %s   服务器: %s:%u   (配置: %s)", cfg.id.c_str(), cfg.serverHost.c_str(),
        cfg.serverPort, confPath);

    lrd::SignalingClient sig;
    sig.SetStateCallback([](lrd::SignalingState st, const std::string& info) {
        using lrd::SignalingState;
        switch (st) {
        case SignalingState::KeyConfirmed:
            LRI("key 已确认 —— 管理页「发现」标签应已出现本设备");
            break;
        case SignalingState::Error:
            LRE("信令错误: %s", info.c_str());
            break;
        default:
            LRDI("状态: %s", info.c_str());
            break;
        }
    });

    std::string err;
    lrd::SignalingConfig scfg;
    scfg.serverHost = cfg.serverHost;
    scfg.serverPort = cfg.serverPort;
    scfg.id = cfg.id;
    scfg.uuid = cfg.uuid;
    scfg.pk = cfg.pk;
    if (!sig.Start(scfg, err)) {
        LRE("信令启动失败: %s", err.c_str());
        return 1;
    }

    while (!g_stop) std::this_thread::sleep_for(std::chrono::milliseconds(200));

    sig.Stop();
    LRI("已退出");
    return 0;
}

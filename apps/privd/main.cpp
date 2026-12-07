/**
 * linas-privd —— Linas 特权助手（root，极小）。
 *
 * 只提供 mount/umount/mkfs/mdadm/smart/sleep/led 等必须 root 的动作，
 * 通过本机 unix socket 提供服务；不读业务配置、不连数据库、不监听 TCP。
 * 协议见 doc/privd.md。
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>

#include "application.h"
#include "log.h"
#include "priv_server.h"

namespace {

void PrintUsage(const char* program) {
    std::printf("%s —— Linas 特权助手（mount/umount/mkfs/mdadm/SMART/休眠/LED）\n", program);
    std::printf("用法: %s [选项]\n", program);
    std::printf("  --socket <路径>         unix 套接字（默认 /run/linas/priv.sock）\n");
    std::printf("  --socket-mode <八进制>  套接字权限（默认 0660）\n");
    std::printf("  --socket-group <组名>   套接字所属组（默认不改）\n");
    std::printf("  --allow-uid <uid>      允许连接的对端 uid（可重复；root 始终允许）\n");
    std::printf("  --allow-gid <gid>      允许连接的对端 gid（可重复）\n");
    std::printf("  --log-config <文件>    日志配置（默认 ./conf/uvlogplus.properties）\n");
    std::printf("  --allow-nonroot        仅测试：允许非 root 启动（特权动作会失败）\n");
    std::printf("  --help                 显示本帮助\n");
}

bool ParseInt(const char* text, int& out) {
    if(text == nullptr || *text == '\0')
        return false;
    char* end = nullptr;
    const long v = std::strtol(text, &end, 10);
    if(end == text || *end != '\0' || v < 0 || v > 65535)
        return false;
    out = static_cast<int>(v);
    return true;
}

} // namespace

int main(int argc, char** argv) {
    linas_win_init_console();
    linas::CPrivServer::Options options;
    std::string logConfig = "./conf/uvlogplus.properties";
    bool help = false;

    for(int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto need = [&](const char* name) -> const char* {
            if(i + 1 >= argc) {
                std::fprintf(stderr, "缺少参数: %s\n", name);
                return nullptr;
            }
            return argv[++i];
        };

        if(arg == "--socket") {
            const char* v = need("--socket");
            if(v == nullptr)
                return 2;
            options.socketPath = v;
        } else if(arg == "--socket-mode") {
            const char* v = need("--socket-mode");
            if(v == nullptr)
                return 2;
            char* end = nullptr;
            const long mode = std::strtol(v, &end, 8);
            if(end == v || *end != '\0' || mode < 0 || mode > 0777) {
                std::fprintf(stderr, "非法 --socket-mode: %s（八进制）\n", v);
                return 2;
            }
            options.socketMode = static_cast<uint32_t>(mode);
        } else if(arg == "--socket-group") {
            const char* v = need("--socket-group");
            if(v == nullptr)
                return 2;
            options.socketGroup = v;
        } else if(arg == "--allow-uid") {
            const char* v = need("--allow-uid");
            int uid = -1;
            if(v == nullptr || !ParseInt(v, uid)) {
                std::fprintf(stderr, "非法 --allow-uid\n");
                return 2;
            }
            options.allowUids.push_back(uid);
        } else if(arg == "--allow-gid") {
            const char* v = need("--allow-gid");
            int gid = -1;
            if(v == nullptr || !ParseInt(v, gid)) {
                std::fprintf(stderr, "非法 --allow-gid\n");
                return 2;
            }
            options.allowGids.push_back(gid);
        } else if(arg == "--log-config") {
            const char* v = need("--log-config");
            if(v == nullptr)
                return 2;
            logConfig = v;
        } else if(arg == "--allow-nonroot") {
            options.allowNonRoot = true;
        } else if(arg == "--help" || arg == "-h") {
            help = true;
        } else {
            std::fprintf(stderr, "未知参数: %s\n", arg.c_str());
            PrintUsage(argv[0]);
            return 2;
        }
    }

    if(help) {
        PrintUsage(argv[0]);
        return 0;
    }
    if(::geteuid() != 0 && !options.allowNonRoot) {
        std::fprintf(stderr, "linas-privd 必须以 root 运行（测试可用 --allow-nonroot）\n");
        return 1;
    }

    linas::CApplication app("linas-privd");
    // 不读业务配置：日志之外不依赖 linas.conf
    if(!app.Init("", logConfig, false))
        return 1;

    linas::CPrivServer server(app);
    std::string error;
    if(!server.Start(options, error)) {
        LINAS_ERROR("linas-privd 启动失败: %s", error.c_str());
        std::fprintf(stderr, "linas-privd 启动失败: %s\n", error.c_str());
        return 1;
    }
    return app.Run();
}

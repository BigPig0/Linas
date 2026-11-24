#pragma once

#include <cstdio>
#include <string>

namespace linas {

/** 各独立程序共用的命令行参数。 */
struct AppArgs {
    std::string config = "./conf/linas.conf";
    std::string logConfig = "./conf/uvlogplus.properties";
    bool        help = false;
    /** linas-share 专用：从 Samba passdb 导入系统账号 NT 哈希（需 root） */
    bool        importSambaUsers = false;
};

inline bool ParseArgs(int argc, char** argv, AppArgs& args) {
    for(int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if(arg == "--config" && i + 1 < argc)
            args.config = argv[++i];
        else if(arg == "--log-config" && i + 1 < argc)
            args.logConfig = argv[++i];
        else if(arg == "--import-samba-users")
            args.importSambaUsers = true;
        else if(arg == "--help" || arg == "-h")
            args.help = true;
        else
            return false;
    }
    return true;
}

inline void PrintUsage(const char* program, const char* description) {
    std::printf("%s —— %s\n", program, description);
    std::printf("用法: %s [--config <文件>] [--log-config <文件>] [--help]\n", program);
}

} // namespace linas

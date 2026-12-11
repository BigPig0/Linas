#pragma once

#include <cstdio>
#include <cstdlib>
#include <string>

namespace linas {

/** 用户级配置目录：~/.linas（部署/升级不覆盖，含 linas.conf 与日志配置）。 */
inline std::string DefaultConfigDir() {
    const char* home = std::getenv("HOME");
    if(home && *home)
        return std::string(home) + "/.linas";
    return std::string(".linas");
}

/** 各独立程序共用的命令行参数。默认配置在 ~/.linas 下（可用参数覆盖）。 */
struct AppArgs {
    std::string config = DefaultConfigDir() + "/linas.conf";
    std::string logConfig = DefaultConfigDir() + "/uvlogplus.properties";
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

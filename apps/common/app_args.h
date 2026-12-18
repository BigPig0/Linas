#pragma once

#include <cstdio>
#include <cstdlib>
#include <string>

#ifndef LINAS_SHARE_DEFAULT_SERVICE
#define LINAS_SHARE_DEFAULT_SERVICE "all"
#endif
#ifndef LINAS_SHARE_APP_NAME
#define LINAS_SHARE_APP_NAME "linas-share"
#endif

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
    /** SMB 可从 Samba passdb 导入系统账号 NT 哈希（需 root） */
    bool        importSambaUsers = false;
    /** 共享服务掩码：all/ftp/sftp/smb/webdav 的逗号分隔组合 */
    std::string service = LINAS_SHARE_DEFAULT_SERVICE;
};

inline bool ParseArgs(int argc, char** argv, AppArgs& args) {
    for(int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if(arg == "--config" && i + 1 < argc)
            args.config = argv[++i];
        else if(arg == "--log-config" && i + 1 < argc)
            args.logConfig = argv[++i];
        else if(arg == "--service" && i + 1 < argc)
            args.service = argv[++i];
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
    std::printf("用法: %s [--service ftp,sftp,smb,webdav,all] [--help]\n", program);
    std::printf("配置默认读取 %s，日志默认读取 %s；\n", DefaultConfigDir().c_str(), DefaultConfigDir().c_str());
    std::printf("  --config/--log-config 仅用于特殊部署覆盖。\n");
}

} // namespace linas

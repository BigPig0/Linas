#include "app_args.h"
#include "linas.h"
#include "share_manager.h"

int main(int argc, char** argv) {
    linas::AppArgs args;
    if(!linas::ParseArgs(argc, argv, args) || args.help) {
        linas::PrintUsage(argv[0], "SMB2 服务（独立进程，root 运行；系统账号 + Linas 账号）");
        return args.help ? 0 : 2;
    }

    linas::CApplication app("linas-smb");
    // 不启用通知（避免 root 在切换 fsuid 前额外打开/创建数据库）
    if(!app.Init(args.config, args.logConfig, false))
        return 1;

    // 只加载 auth + share；不加载 storage（避免重复的磁盘/健康采样）。
    // share 模块进入 SMB-only 模式：只监听 SMB，不启动 FTP/SFTP/WebDAV/发现。
    app.AddModules("auth,share");
    if(auto* share = dynamic_cast<linas::CShareManager*>(app.FindModule("share")))
        share->SetSmbOnly(true);
    return app.Run();
}

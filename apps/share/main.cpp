#include "app_args.h"
#include "linas.h"

int main(int argc, char** argv) {
    linas::AppArgs args;
    if(!linas::ParseArgs(argc, argv, args) || args.help) {
        linas::PrintUsage(argv[0], "文件共享服务（FTP + WebDAV + SFTP + SMB）");
        return args.help ? 0 : 2;
    }

    linas::CApplication app("linas-share");
    if(!app.Init(args.config, args.logConfig))
        return 1;

    // storage：硬配额校验（写入前按卷配额判定）
    app.AddModulesFromConfig("auth,storage,share");
    return app.Run();
}

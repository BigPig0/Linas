#include <memory>

#include "app_args.h"
#include "auth_manager.h"
#include "linas.h"
#include "share_manager.h"

int main(int argc, char** argv) {
    linas::AppArgs args;
    if(!linas::ParseArgs(argc, argv, args) || args.help) {
        linas::PrintUsage(argv[0], "文件共享服务（FTP 服务端）");
        return args.help ? 0 : 2;
    }

    linas::CApplication app("linas-share");
    if(!app.Init(args.config, args.logConfig))
        return 1;

    app.AddModule(std::make_unique<linas::CAuthManager>());
    app.AddModule(std::make_unique<linas::CShareManager>());
    return app.Run();
}

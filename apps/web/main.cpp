#include "app_args.h"
#include "linas.h"

int main(int argc, char** argv) {
    linas::AppArgs args;
    if(!linas::ParseArgs(argc, argv, args) || args.help) {
        linas::PrintUsage(argv[0], "Web 管理服务（REST API + 静态前端 + WebSocket）");
        return args.help ? 0 : 2;
    }

    linas::CApplication app("linas-web");
    if(!app.Init(args.config, args.logConfig))
        return 1;

    app.AddModulesFromConfig("storage,auth,media,video,backup,webapi");
    return app.Run();
}

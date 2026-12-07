#include "app_args.h"
#include "linas.h"

int main(int argc, char** argv) {
    linas_win_init_console();
    linas::AppArgs args;
    if(!linas::ParseArgs(argc, argv, args) || args.help) {
        linas::PrintUsage(argv[0], "远程桌面服务（RustDesk 信令/中继/精简 API）");
        return args.help ? 0 : 2;
    }

    linas::CApplication app("linas-rdesk");
    if(!app.Init(args.config, args.logConfig))
        return 1;

    app.AddModulesFromConfig("rdesk");
    return app.Run();
}

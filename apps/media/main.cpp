#include "app_args.h"
#include "linas.h"

int main(int argc, char** argv) {
    linas_win_init_console();
    linas::AppArgs args;
    if(!linas::ParseArgs(argc, argv, args) || args.help) {
        linas::PrintUsage(argv[0], "媒体库服务（扫描并索引照片/视频）");
        return args.help ? 0 : 2;
    }

    linas::CApplication app("linas-media");
    if(!app.Init(args.config, args.logConfig))
        return 1;

    app.AddModulesFromConfig("media");
    return app.Run();
}

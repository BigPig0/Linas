#include <memory>

#include "app_args.h"
#include "linas.h"
#include "storage_manager.h"

int main(int argc, char** argv) {
    linas::AppArgs args;
    if(!linas::ParseArgs(argc, argv, args) || args.help) {
        linas::PrintUsage(argv[0], "存储管理服务（磁盘发现与存储池/卷管理）");
        return args.help ? 0 : 2;
    }

    linas::CApplication app("linas-storage");
    if(!app.Init(args.config, args.logConfig))
        return 1;

    app.AddModule(std::make_unique<linas::CStorageManager>());
    return app.Run();
}

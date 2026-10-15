#include <memory>

#include "api_server.h"
#include "app_args.h"
#include "auth_manager.h"
#include "linas.h"
#include "media_library.h"
#include "storage_manager.h"

int main(int argc, char** argv) {
    linas::AppArgs args;
    if(!linas::ParseArgs(argc, argv, args) || args.help) {
        linas::PrintUsage(argv[0], "Web 管理服务（REST API）");
        return args.help ? 0 : 2;
    }

    linas::CApplication app("linas-web");
    if(!app.Init(args.config, args.logConfig))
        return 1;

    app.AddModule(std::make_unique<linas::CStorageManager>());
    app.AddModule(std::make_unique<linas::CAuthManager>());
    app.AddModule(std::make_unique<linas::CMediaLibrary>());
    app.AddModule(std::make_unique<linas::CApiServer>());
    return app.Run();
}

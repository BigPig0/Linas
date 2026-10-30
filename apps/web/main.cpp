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

    // share 以嵌入式模式加载：只提供共享配置与认证，不监听 FTP/SFTP/SMB；
    // WebDAV 由 webapi 挂到同一个 HTTP 端口（/dav）。
    app.AddModulesFromConfig("storage,auth,media,video,backup,share,mount,webapi");
    return app.Run();
}

#include "app_args.h"
#include "linas.h"

int main(int argc, char** argv) {
    linas_win_init_console();
    linas::AppArgs args;
    if(!linas::ParseArgs(argc, argv, args) || args.help) {
        linas::PrintUsage(argv[0], "Web 管理服务（REST API + 静态前端 + WebSocket + RustDesk 服务端）");
        return args.help ? 0 : 2;
    }

    linas::CApplication app("linas-web");
    if(!app.Init(args.config, args.logConfig))
        return 1;

    // share 以嵌入式模式加载：只提供共享配置与认证，不监听 FTP/SFTP/SMB；
    // WebDAV 由 webapi 挂到同一个 HTTP 端口（/dav）。
    // rdesk（RustDesk 信令/中继/API）与 web 同进程：单服务、单数据库连接。
    // 独立进程形态（linas-rdesk）仍可单独运行（配置 modules=rdesk），二者互斥——
    // 信令/中继端口只有一份。
    app.AddModulesFromConfig("storage,fs,sync,auth,media,video,backup,share,mount,download,rdesk,priv,webapi");
    return app.Run();
}

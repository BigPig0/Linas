/**
 * linas-client —— 主控端（M0：xamlui 烟囱工程）。
 *
 * 展示本机 ID / 服务器地址（来自与 linas-host 共用的配置格式）。
 * 信令客户端由 linas-host 进程承载；本窗口是后续「设备列表 / 会话页」的底座。
 */
#include <xamlui.h>

#include "rdcore/config.h"
#include "rdcore/log.h"

using namespace xamlui;

namespace {
std::string g_confPath = "linas-host.conf";
}

class ClientApp : public Application {
protected:
    std::shared_ptr<Window> createMainWindow() override {
        lrd::ClientConfig cfg;
        cfg.LoadOrCreate(g_confPath);

        auto window = std::make_shared<Window>();
        window->setTitle("Linas 客户端");
        window->setSize({420, 300});
        window->setStartupLocation(WindowStartupLocation::CenterScreen);
        window->setBackground(Color::fromRgb(0xF3F4F6));

        auto panel = std::make_shared<StackPanel>();
        panel->setOrientation(Orientation::Vertical);
        panel->setMargin(Thickness(24.0f));
        panel->setSpacing(12);

        auto title = std::make_shared<TextBlock>("Linas 客户端");
        title->setFontSize(22);
        panel->add(title);

        auto idLine = std::make_shared<TextBlock>(
            "本机 ID:  " + (cfg.id.empty() ? "(未配置)" : cfg.id));
        idLine->setFontSize(14);
        panel->add(idLine);

        auto serverLine = std::make_shared<TextBlock>(
            "信令服务器:  " + cfg.serverHost + ":" + std::to_string(cfg.serverPort));
        serverLine->setFontSize(14);
        panel->add(serverLine);

        auto tip = std::make_shared<TextBlock>(
            "信令服务运行于 linas-host 进程；本窗口为主控端底座\n"
            "（M1 将在这里实现登录与设备列表）");
        tip->setFontSize(12);
        panel->add(tip);

        window->setContent(std::static_pointer_cast<Element>(panel));
        return window;
    }
};

int main(int argc, char** argv) {
    if (argc > 1) g_confPath = argv[1];
    ClientApp app;
    return app.run();
}

/**
 * @file main.cpp
 * @brief linas-client —— Linas 全功能客户端主应用（M1 客户端基座）。
 *
 * 登录视图（/api/login + token 持久化）⇄ 应用壳（NavigationView 侧边导航 +
 * 模块页占位 + 功能权限探测）。各业务模块（远控/文件/媒体/下载/共享）在
 * 后续里程碑逐个挂载；REST 调用与 www/app.js（管理页）同源同语义。
 *
 * 网络调用在后台线程执行，结果经 Dispatcher 回投 UI 线程。
 */
#include <xamlui.h>

#include <core/Dispatcher.h>

#include <memory>
#include <thread>

#include <rdcore/config.h>
#include <rdcore/linas_api.h>
#include <rdcore/log.h>

using namespace xamlui;

namespace {

constexpr const char* kConfigPath = "linas-client.conf";

struct ModuleEntry {
    std::string title;
    std::string tag;
    std::string probePath;   // 探测路径：403 = 无权限，隐藏入口
    std::string hint;
};

std::vector<ModuleEntry> Modules() {
    return {
        {"远程桌面", "rdesk", "/api/rdesk/peers", "设备列表与远控会话（M2，信令已打通）"},
        {"文件", "files", "/api/files/roots", "浏览 / 上传 / 下载 / 分享链接（M5）"},
        {"媒体", "media", "/api/media/albums", "相册与视频播放（M6）"},
        {"下载", "download", "/api/downloads", "离线下载任务管理（M6）"},
        {"共享", "shares", "/api/shares", "分享链接管理（M6）"},
    };
}

std::shared_ptr<TextBlock> makeText(const std::string& text, float size,
                                    Color color = Color::fromRgb(0x1F1F1F)) {
    auto tb = std::make_shared<TextBlock>(text);
    tb->setFontSize(size);
    tb->setForeground(color);
    return tb;
}

std::shared_ptr<TextBlock> makeMuted(const std::string& text, float size = 12) {
    auto tb = makeText(text, size, Color::fromRgb(0x8A8A8A));
    tb->setTextWrapping(render::TextWrapping::Wrap);
    return tb;
}

} // namespace

class ClientApp : public Application {
protected:
    std::shared_ptr<Window> createMainWindow() override {
        m_cfg.LoadOrCreate(kConfigPath);

        auto window = std::make_shared<Window>();
        window->setTitle("Linas 客户端");
        window->setSize({560, 420});
        window->setStartupLocation(WindowStartupLocation::CenterScreen);
        window->setBackground(Color::fromRgb(0xF3F4F6));
        m_window = window;

        showLogin();
        return window;
    }

private:
    // ============================================
    // 登录视图
    // ============================================
    void showLogin() {
        m_window->setTitle("Linas 客户端 — 登录");

        auto root = std::make_shared<Grid>();
        root->columns({GridLength::Star(1)});
        root->rows({GridLength::Star(1)});

        auto panel = std::make_shared<StackPanel>();
        panel->setOrientation(Orientation::Vertical);
        panel->setSpacing(10);
        panel->setMargin(Thickness(24.0f));
        panel->setHorizontalAlignment(HorizontalAlignment::Center);
        panel->setVerticalAlignment(VerticalAlignment::Center);
        panel->setWidth(320);
        Grid::setRow(panel.get(), 0);
        root->add(panel);

        panel->add(makeText("Linas 客户端", 24, Color::fromRgb(0x0071FF)));
        panel->add(makeMuted("登录到 Linas 服务端（账号与管理页一致）", 13));

        auto serverLabel = makeMuted("服务器地址", 12);
        panel->add(serverLabel);
        m_serverBox = std::make_shared<TextBox>();
        m_serverBox->setText(m_cfg.serverUrl);
        m_serverBox->setPlaceholderText("http://192.168.2.150:8001/linas");
        panel->add(m_serverBox);

        auto userLabel = makeMuted("用户名", 12);
        panel->add(userLabel);
        m_userBox = std::make_shared<TextBox>();
        m_userBox->setText(m_cfg.username);
        m_userBox->setPlaceholderText("admin");
        panel->add(m_userBox);

        auto passLabel = makeMuted("密码", 12);
        panel->add(passLabel);
        m_passBox = std::make_shared<PasswordBox>();
        m_passBox->setPlaceholderText("密码");
        panel->add(m_passBox);

        m_loginBtn = std::make_shared<Button>("登  录");
        m_loginBtn->setWidth(320);
        m_loginBtn->setHeight(36);
        m_loginBtn->Click += [this](Object&, EventArgs&) { doLogin(); };
        panel->add(m_loginBtn);

        m_loginStatus = std::make_shared<TextBlock>("");
        m_loginStatus->setFontSize(12);
        m_loginStatus->setTextWrapping(render::TextWrapping::Wrap);
        panel->add(m_loginStatus);

        panel->add(makeMuted("M1 提示：远控信令已由 linas-host 打通；"
                             "文件/媒体/下载等模块页面将在后续里程碑挂载。", 11));

        m_window->setContent(std::static_pointer_cast<Element>(root));
    }

    void doLogin() {
        const std::string url = m_serverBox->text();
        const std::string user = m_userBox->text();
        const std::string pass = m_passBox->password();
        if (url.empty() || user.empty()) {
            m_loginStatus->setForeground(Color::fromRgb(0xD93025));
            m_loginStatus->setText("请填写服务器地址与用户名");
            return;
        }
        m_loginBtn->setIsEnabled(false);
        m_loginStatus->setForeground(Color::fromRgb(0x5F6368));
        m_loginStatus->setText("登录中…");

        // 后台线程执行 HTTP；结果回投 UI 线程
        std::thread([this, url, user, pass] {
            lrd::LinasApi api(url);
            const lrd::LoginResult r = api.login(user, pass);
            Dispatcher::instance().beginInvoke([this, url, r] {
                m_loginBtn->setIsEnabled(true);
                if (!r.ok) {
                    m_loginStatus->setForeground(Color::fromRgb(0xD93025));
                    m_loginStatus->setText(r.error);
                    return;
                }
                m_cfg.serverUrl = url;
                m_cfg.token = r.token;
                m_cfg.username = r.username;
                if (!m_cfg.Save(kConfigPath))
                    LRW("配置保存失败: %s", kConfigPath);
                enterShell(url, r.token, r.username, r.role);
            });
        }).detach();
    }

    // ============================================
    // 应用壳（NavigationView 侧边导航 + 模块页）
    // ============================================
    void enterShell(const std::string& baseUrl, const std::string& token,
                    const std::string& username, const std::string& role) {
        m_baseUrl = baseUrl;
        m_token = token;

        m_window->setTitle("Linas 客户端 — " + username +
                           (role.empty() ? "" : "（" + role + "）"));

        auto root = std::make_shared<Grid>();
        root->columns({GridLength::Pixel(280), GridLength::Star(1)});
        root->rows({GridLength::Star(1)});

        m_navView = std::make_shared<NavigationView>();
        m_navView->setPaneDisplayMode(NavigationViewPaneDisplayMode::Left);
        m_navView->setIsPaneOpen(true);
        m_navView->setIsPaneToggleButtonVisible(false);
        m_navView->setIsBackButtonVisible(false);
        m_navView->setHeader("Linas");
        m_navView->setOpenPaneLength(280);
        Grid::setColumn(m_navView.get(), 0);
        root->add(m_navView);

        m_contentScroll = std::make_shared<ScrollViewer>();
        m_contentScroll->setVerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        m_contentScroll->setBackground(Color::fromRgb(0xFAFAFA));
        Grid::setColumn(m_contentScroll.get(), 1);
        root->add(m_contentScroll);

        for (const auto& m : Modules()) {
            auto item = std::make_shared<NavigationViewItem>();
            item->setContent(std::make_shared<String>(m.title));
            item->setTag(m.tag);
            m_navView->addMenuItem(item);
            m_menuItems.push_back({m.tag, item});
        }
        auto logoutItem = std::make_shared<NavigationViewItem>();
        logoutItem->setContent(std::make_shared<String>("退出登录"));
        logoutItem->setTag("__logout");
        m_navView->addMenuItem(logoutItem);

        m_navView->SelectionChanged += [this](Object&, EventArgs&) {
            auto* item = m_navView->selectedItem();
            if (!item) return;
            const std::string tag = item->tag();
            if (tag == "__logout") {
                doLogout();
                return;
            }
            showModule(tag);
        };

        // 默认页
        showModule(Modules().front().tag);
        probePermissions();

        m_window->setContent(std::static_pointer_cast<Element>(root));
    }

    void showModule(const std::string& tag) {
        const ModuleEntry* entry = nullptr;
        for (const auto& m : Modules())
            if (m.tag == tag) entry = &m;
        if (!entry) return;

        auto page = std::make_shared<StackPanel>();
        page->setOrientation(Orientation::Vertical);
        page->setSpacing(12);
        page->setMargin(Thickness(24.0f));

        page->add(makeText(entry->title, 24));
        page->add(makeMuted(entry->hint, 13));

        auto status = std::make_shared<TextBlock>("权限检测中…");
        status->setFontSize(13);
        status->setForeground(Color::fromRgb(0x5F6368));
        page->add(status);

        m_contentScroll->setContent(std::static_pointer_cast<Element>(page));

        // 探测模块权限（403 = 无权限）
        const std::string url = m_baseUrl, token = m_token, path = entry->probePath;
        std::thread([page, status, url, token, path] {
            lrd::HttpClient client(url);
            client.setToken(token);
            const lrd::HttpResponse resp = client.get(path);
            Dispatcher::instance().beginInvoke([page, status, resp] {
                std::string text;
                Color color = Color::fromRgb(0x5F6368);
                if (!resp.error.empty()) {
                    text = "无法访问服务器：" + resp.error;
                    color = Color::fromRgb(0xD93025);
                } else if (resp.status == 403) {
                    text = "当前账号无此模块权限";
                    color = Color::fromRgb(0xD93025);
                } else {
                    text = "模块建设中（见规划里程碑）。REST 通道已打通（HTTP " +
                           std::to_string(resp.status) + "）";
                }
                status->setText(text);
                status->setForeground(color);
            });
        }).detach();
    }

    void probePermissions() {
        // 后台探测各模块权限，403 的入口在导航里隐藏
        const std::string url = m_baseUrl, token = m_token;
        std::thread([this, url, token] {
            lrd::HttpClient client(url);
            client.setToken(token);
            for (const auto& m : Modules()) {
                const lrd::HttpResponse resp = client.get(m.probePath);
                if (resp.error.empty() && resp.status == 403) {
                    Dispatcher::instance().beginInvoke([this, tag = m.tag] {
                        for (auto& [t, item] : m_menuItems)
                            if (t == tag) item->setVisibility(Visibility::Collapsed);
                    });
                }
                if (!m_running) break;
            }
        }).detach();
    }

    void doLogout() {
        const std::string url = m_baseUrl, token = m_token;
        std::thread([url, token] {
            lrd::LinasApi api(url);
            api.setToken(token);
            api.logout();
        }).detach();
        m_cfg.token.clear();
        if (!m_cfg.Save(kConfigPath)) LRW("配置保存失败: %s", kConfigPath);
        m_menuItems.clear();
        showLogin();
    }

    // ============================================
    // 状态
    // ============================================
    lrd::ClientConfig m_cfg;
    std::shared_ptr<Window> m_window;

    // 登录视图控件
    std::shared_ptr<TextBox> m_serverBox;
    std::shared_ptr<TextBox> m_userBox;
    std::shared_ptr<PasswordBox> m_passBox;
    std::shared_ptr<Button> m_loginBtn;
    std::shared_ptr<TextBlock> m_loginStatus;

    // 壳视图控件
    std::string m_baseUrl;
    std::string m_token;
    std::atomic<bool> m_running{true};
    std::shared_ptr<NavigationView> m_navView;
    std::shared_ptr<ScrollViewer> m_contentScroll;
    std::vector<std::pair<std::string, std::shared_ptr<NavigationViewItem>>> m_menuItems;
};

int main(int argc, char** argv) {
    ClientApp app;
    return app.run();
}

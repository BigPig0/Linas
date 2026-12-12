/**
 * @file main.cpp
 * @brief linas-client —— Linas 全功能客户端主应用。
 *
 * 登录视图（/api/login + token 持久化）⇄ 应用壳（NavigationView 侧边导航，
 * 页面实现见 pages.cpp：概览/文件/共享/媒体/视频/音乐/下载/远控/系统）。
 * 网络调用在后台线程执行，结果经 Dispatcher 回投 UI 线程。
 */
#include <xamlui.h>

#include <core/Dispatcher.h>

#include <atomic>
#include <memory>
#include <thread>

#include <rdcore/config.h>
#include <rdcore/linas_api.h>
#include <rdcore/log.h>

#include "shell.h"

using namespace xamlui;

namespace {

const std::string kConfigPath = lrd::ClientConfig::DefaultPath();

struct NavEntry {
    std::string title, tag, probePath;
};

std::vector<NavEntry> NavEntries() {
    return {
        {"概览", "dashboard", "/api/system"},
        {"文件", "files", "/api/files/roots"},
        {"回收站", "trash", "/api/trash/all"},
        {"共享", "shares", "/api/shares"},
        {"媒体", "media", "/api/media/libs"},
        {"视频", "video", "/api/videos"},
        {"音乐", "music", "/api/videos/albums"},
        {"下载", "download", "/api/downloads"},
        {"同步", "sync", "/api/sync/v1/devices"},
        {"远程桌面", "rdesk", "/api/rdesk/peers"},
    };
}

} // namespace

class ClientApp : public Application {
protected:
    std::shared_ptr<Window> createMainWindow() override {
        m_cfg.LoadOrCreate(kConfigPath);

        auto window = std::make_shared<Window>();
        window->setTitle("Linas 客户端");
        window->setSize({900, 640});
        window->setStartupLocation(WindowStartupLocation::CenterScreen);
        window->setBackground(Color::fromRgb(0xF3F4F6));
        m_ctx.window = window;

        // 登录态：
        //   自动登录开启 + token 有效 → 直接进壳；
        //   token 失效但记住了密码 → 显示登录页并自动提交一次；
        //   其余 → 登录页（预填服务器/用户名/密码）。
        if (m_cfg.autoLogin && !m_cfg.token.empty()) {
            linas::ShellCtx::RunAsync([this] {
                lrd::LinasApi api(m_cfg.serverUrl);
                api.setToken(m_cfg.token);
                std::string ticket;
                const bool ok = api.ticket(ticket);
                Dispatcher::instance().beginInvoke([this, ok] {
                    if (ok) enterShell(m_cfg.serverUrl, m_cfg.token,
                                       m_cfg.username, m_cfg.role);
                    else {
                        m_cfg.token.clear();
                        if (!m_cfg.Save(kConfigPath)) LRW("配置保存失败: %s", kConfigPath.c_str());
                        showLogin(m_cfg.password.empty() ? "登录已过期，请重新登录" : "");
                        if (!m_cfg.password.empty()) doLogin();   // 用记住的密码自动重登
                    }
                });
            });
            return window;
        }

        showLogin();
        if (m_cfg.autoLogin && !m_cfg.password.empty()) doLogin();   // 记住密码 → 直接尝试
        return window;
    }

private:
    // ============================================
    // 登录视图
    // ============================================
    void showLogin(const std::string& err = {}) {
        if (!m_ctx.window) return;
        m_ctx.window->setTitle("Linas 客户端 — 登录");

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

        panel->add(linas::MakeText("Linas 客户端", 24, Color::fromRgb(0x0071FF)));
        panel->add(linas::MakeMuted("登录到 Linas 服务端（账号与管理页一致）", 13));

        auto serverLabel = linas::MakeMuted("服务器地址", 12);
        panel->add(serverLabel);
        m_serverBox = std::make_shared<TextBox>();
        m_serverBox->setText(m_cfg.serverUrl);
        m_serverBox->setPlaceholderText("https://主机:端口/linas");
        panel->add(m_serverBox);

        auto userLabel = linas::MakeMuted("用户名", 12);
        panel->add(userLabel);
        m_userBox = std::make_shared<TextBox>();
        m_userBox->setText(m_cfg.username);
        m_userBox->setPlaceholderText("admin");
        panel->add(m_userBox);

        auto passLabel = linas::MakeMuted("密码", 12);
        panel->add(passLabel);
        m_passBox = std::make_shared<PasswordBox>();
        m_passBox->setPlaceholderText("密码");
        if (m_cfg.rememberPassword && !m_cfg.password.empty())
            m_passBox->setPassword(m_cfg.password);
        m_passBox->KeyDown += [this](Object&, KeyEventArgs& e) {
            if (e.key() == Key::Return) doLogin();
        };
        panel->add(m_passBox);

        // 记住密码 / 自动登录
        auto opts = std::make_shared<StackPanel>();
        opts->setOrientation(Orientation::Horizontal);
        opts->setSpacing(16);
        m_rememberBox = std::make_shared<CheckBox>();
        m_rememberBox->setContent(std::make_shared<String>("记住密码"));
        m_rememberBox->setIsChecked(m_cfg.rememberPassword);
        opts->add(m_rememberBox);
        m_autoBox = std::make_shared<CheckBox>();
        m_autoBox->setContent(std::make_shared<String>("自动登录"));
        m_autoBox->setIsChecked(m_cfg.autoLogin);
        opts->add(m_autoBox);
        panel->add(opts);

        m_loginBtn = std::make_shared<Button>("登  录");
        m_loginBtn->setWidth(320);
        m_loginBtn->setHeight(36);
        m_loginBtn->Click += [this](Object&, EventArgs&) { doLogin(); };
        panel->add(m_loginBtn);

        m_loginStatus = std::make_shared<TextBlock>("");
        m_loginStatus->setFontSize(12);
        m_loginStatus->setTextWrapping(render::TextWrapping::Wrap);
        panel->add(m_loginStatus);

        panel->add(linas::MakeMuted("服务器地址可填 http(s)://主机:端口/linas；"
                                    "勾选自动登录后，下次启动将直接进入。", 11));

        if (!err.empty()) {
            m_loginStatus->setForeground(Color::fromRgb(0xD93025));
            m_loginStatus->setText(err);
        }
        m_ctx.window->setContent(std::static_pointer_cast<Element>(root));

        // 窗口显示后把焦点放到服务器地址框（避免首次点击被窗口激活吞掉）
        m_ctx.window->Loaded += [this](Object&, EventArgs&) {
            m_ctx.window->activate();
            if (m_serverBox) m_serverBox->focus();
        };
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
        const bool remember = m_rememberBox && m_rememberBox->isChecked().value_or(false);
        const bool autoLogin = m_autoBox && m_autoBox->isChecked().value_or(false);
        // 每次尝试都持久化服务器/账号与勾选项（地址填错也不会丢）
        m_cfg.serverUrl = url;
        m_cfg.username = user;
        m_cfg.rememberPassword = remember;
        m_cfg.autoLogin = autoLogin;
        m_cfg.password = remember ? pass : "";
        if (!m_cfg.Save(kConfigPath)) LRW("配置保存失败: %s", kConfigPath.c_str());

        m_loginBtn->setIsEnabled(false);
        m_loginStatus->setForeground(Color::fromRgb(0x5F6368));
        m_loginStatus->setText("登录中…");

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
                m_cfg.role = r.role;
                if (!m_cfg.Save(kConfigPath))
                    LRW("配置保存失败: %s", kConfigPath.c_str());
                enterShell(url, r.token, r.username, r.role);
            });
        }).detach();
    }

    // ============================================
    // 应用壳
    // ============================================
    void enterShell(const std::string& baseUrl, const std::string& token,
                    const std::string& username, const std::string& role) {
        m_ctx.baseUrl = baseUrl;
        m_ctx.token = token;
        m_ctx.username = username;
        m_ctx.role = role;

        m_ctx.window->setTitle("Linas 客户端 — " + username +
                               (role.empty() ? "" : "（" + role + "）"));

        auto root = std::make_shared<Grid>();
        root->columns({GridLength::Pixel(220), GridLength::Star(1)});
        root->rows({GridLength::Star(1)});

        m_ctx.navView = std::make_shared<NavigationView>();
        m_ctx.navView->setPaneDisplayMode(NavigationViewPaneDisplayMode::Left);
        m_ctx.navView->setIsPaneOpen(true);
        m_ctx.navView->setIsPaneToggleButtonVisible(false);
        m_ctx.navView->setIsBackButtonVisible(false);
        m_ctx.navView->setHeader("Linas");
        m_ctx.navView->setOpenPaneLength(220);
        Grid::setColumn(m_ctx.navView.get(), 0);
        root->add(m_ctx.navView);

        m_ctx.content = std::make_shared<ScrollViewer>();
        m_ctx.content->setVerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        m_ctx.content->setBackground(Color::fromRgb(0xFAFAFA));
        Grid::setColumn(m_ctx.content.get(), 1);
        root->add(m_ctx.content);

        for (const auto& e : NavEntries()) {
            auto item = std::make_shared<NavigationViewItem>();
            item->setContent(std::make_shared<String>(e.title));
            item->setTag(e.tag);
            m_ctx.navView->addMenuItem(item);
            m_menuItems.push_back({e.tag, item});
        }
        auto logoutItem = std::make_shared<NavigationViewItem>();
        logoutItem->setContent(std::make_shared<String>("退出登录"));
        logoutItem->setTag("__logout");
        m_ctx.navView->addMenuItem(logoutItem);

        m_ctx.navView->SelectionChanged += [this](Object&, EventArgs&) {
            auto* item = m_ctx.navView->selectedItem();
            if (!item) return;
            const std::string tag = item->tag();
            if (tag == "__logout") {
                doLogout();
                return;
            }
            // 内置 Settings 项（xamlui 创建，tag 固定为 "Settings"）
            if (tag == "Settings" || item == m_ctx.navView->settingsItem()) {
                linas::ShowSystem(m_ctx);
                return;
            }
            showModule(tag);
        };

        // 模板应用后把内置 Settings 项本地化（item 在 onApplyTemplate 里创建）
        m_ctx.navView->Loaded += [this](Object&, EventArgs&) {
            if (auto* st = m_ctx.navView->settingsItem())
                st->setContent(std::make_shared<String>("设置"));
        };

        // 设置页：切换服务器 / 退出登录
        m_ctx.onServerChange = [this](const std::string& serverUrl) {
            m_cfg.token.clear();
            m_cfg.serverUrl = serverUrl;
            if (!m_cfg.Save(kConfigPath)) LRW("配置保存失败: %s", kConfigPath.c_str());
            m_menuItems.clear();
            m_ctx.rdeskKeep.reset();
            showLogin("服务器地址已更新，请重新登录");
        };
        m_ctx.onLogout = [this] { doLogout(); };

        // 默认显示概览
        linas::ShowDashboard(m_ctx);
        probePermissions();

        m_ctx.window->setContent(std::static_pointer_cast<Element>(root));
    }

    void showModule(const std::string& tag) {
        if (tag == "dashboard") linas::ShowDashboard(m_ctx);
        else if (tag == "files") linas::ShowFiles(m_ctx);
        else if (tag == "trash") linas::ShowTrash(m_ctx);
        else if (tag == "shares") linas::ShowShares(m_ctx);
        else if (tag == "media") linas::ShowMedia(m_ctx);
        else if (tag == "video") linas::ShowVideos(m_ctx);
        else if (tag == "music") linas::ShowMusic(m_ctx);
        else if (tag == "download") linas::ShowDownloads(m_ctx);
        else if (tag == "sync") linas::ShowSync(m_ctx);
        else if (tag == "rdesk") linas::ShowRdesk(m_ctx);
    }

    void probePermissions() {
        // 后台探测各模块权限，403 的入口在导航里隐藏
        const std::string baseUrl = m_ctx.baseUrl, token = m_ctx.token;
        std::thread([this, baseUrl, token] {
            lrd::HttpClient client(baseUrl);
            client.setToken(token);
            for (const auto& e : NavEntries()) {
                const lrd::HttpResponse resp = client.get(e.probePath);
                if (resp.error.empty() && resp.status == 403) {
                    Dispatcher::instance().beginInvoke([this, tag = e.tag] {
                        for (auto& [t, item] : m_menuItems)
                            if (t == tag) item->setVisibility(Visibility::Collapsed);
                    });
                }
            }
        }).detach();
    }

    void doLogout() {
        const std::string baseUrl = m_ctx.baseUrl, token = m_ctx.token;
        std::thread([baseUrl, token] {
            lrd::LinasApi api(baseUrl);
            api.setToken(token);
            api.logout();
        }).detach();
        m_cfg.token.clear();
        if (!m_cfg.Save(kConfigPath)) LRW("配置保存失败: %s", kConfigPath.c_str());
        m_menuItems.clear();
        // 结束远控会话；文件/下载页持有者保留（其异步回调以裸 this 引用，
        // 提前释放会悬空；定时器会因页面已切走而自动停止）。
        m_ctx.rdeskKeep.reset();
        showLogin();
    }

    // ============================================
    // 状态
    // ============================================
    lrd::ClientConfig m_cfg;
    linas::ShellCtx m_ctx;

    // 登录视图控件
    std::shared_ptr<TextBox> m_serverBox;
    std::shared_ptr<TextBox> m_userBox;
    std::shared_ptr<PasswordBox> m_passBox;
    std::shared_ptr<CheckBox> m_rememberBox;
    std::shared_ptr<CheckBox> m_autoBox;
    std::shared_ptr<Button> m_loginBtn;
    std::shared_ptr<TextBlock> m_loginStatus;

    // 壳导航条目（tag → item，权限探测隐藏用）
    std::vector<std::pair<std::string, std::shared_ptr<NavigationViewItem>>> m_menuItems;
};

int main(int argc, char** argv) {
    ClientApp app;
    return app.run();
}

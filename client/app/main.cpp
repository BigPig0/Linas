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
#include <core/Logger.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <thread>

#include <rdcore/config.h>
#include <rdcore/linas_api.h>
#include <rdcore/log.h>

#ifdef _WIN32
#include <windows.h>
#endif

#include "shell.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

using namespace xamlui;

namespace {

const std::string kConfigPath = lrd::ClientConfig::DefaultPath();

struct NavEntry {
    std::string title, tag, probePath, glyph;
};

struct NavGroup {
    std::string title;
    std::vector<NavEntry> items;
};

/** 左侧导航（与 web 管理页一致：媒体 / 文件与工具 / 系统 三组） */
std::vector<NavGroup> NavGroups() {
    return {
        {"媒体",
         {
             {"首页", "dashboard", "/api/system", "\uE80F"},
             {"影视", "video", "/api/videos", "\uE714"},
             {"音乐", "music", "/api/videos/albums", "\uE8D6"},
             {"相册", "media", "/api/media/libs", "\uE8B9"},
         }},
        {"文件与工具",
         {
             {"文件", "files", "/api/files/roots", "\uE8B7"},
             {"聚合", "mounts", "/api/mounts", "\uE753"},
             {"BT下载", "download", "/api/downloads", "\uE896"},
             {"同步", "sync", "/api/sync/v1/devices", "\uE895"},
             {"备份", "backup", "/api/backup/tasks", "\uE74E"},
         }},
        {"系统",
         {
             {"共享", "shares", "/api/shares", "\uE72D"},
             {"远程桌面", "rdesk", "/api/rdesk/peers", "\uE7F4"},
             {"用户", "users", "/api/users", "\uE716"},
             {"系统", "system", "/api/system", "\uE950"},
             {"设置", "settings", "/api/permissions", "\uE713"},
             {"审计", "audit", "/api/audit?limit=200", "\uE72E"},
         }},
    };
}

std::string NavTitle(const std::string& tag) {
    for (const auto& g : NavGroups())
        for (const auto& e : g.items)
            if (e.tag == tag) return e.title;
    return tag;
}

} // namespace

class ClientApp : public Application {
protected:
    std::shared_ptr<Window> createMainWindow() override {
        m_cfg.LoadOrCreate(kConfigPath);
        // 旧配置首次升级：把当前保存的服务器/用户名补进历史
        if (m_cfg.serverHistory.empty() && !m_cfg.serverUrl.empty())
            AddHistory(m_cfg.serverHistory, m_cfg.serverUrl);
        if (m_cfg.userHistory.empty() && !m_cfg.username.empty())
            AddHistory(m_cfg.userHistory, m_cfg.username);

        auto window = std::make_shared<Window>();
        window->setTitle("Linas 客户端");
        window->setSize({1280, 820});
        window->setStartupLocation(WindowStartupLocation::CenterScreen);
        window->setTopmost(false);   // 普通窗口，不置顶
        window->setBackground(Color::fromRgb(0xF3F4F6));
        m_ctx.window = window;

        // 关窗兜底：正常退出流程若 3 秒内未结束，强制终止进程，避免残留
        window->Closed += [](Object&, EventArgs&) {
            std::thread([] {
                std::this_thread::sleep_for(std::chrono::seconds(3));
                std::_Exit(0);
            }).detach();
        };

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
    static void AddHistory(std::vector<std::string>& list, const std::string& value) {
        if (value.empty()) return;
        list.erase(std::remove(list.begin(), list.end(), value), list.end());
        list.insert(list.begin(), value);
        if (list.size() > 8) list.resize(8);
    }

    void showLogin(const std::string& err = {}) {
        if (!m_ctx.window) return;
        ++m_loginSeq;   // 作废旧登录回调
        m_loginBusy = false;
        m_ctx.window->setTitle("Linas 客户端 — 登录");

        auto root = std::make_shared<Grid>();
        root->columns({GridLength::Star(1)});
        root->rows({GridLength::Star(1)});
        m_loginRoot_ = root;
        m_histAnchor_.reset();
        m_histPopup_.reset();
        m_histList_.reset();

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

        m_cancelBtn = std::make_shared<Button>("取消登录");
        m_cancelBtn->setWidth(320);
        m_cancelBtn->setHeight(36);
        m_cancelBtn->setVisibility(Visibility::Collapsed);
        m_cancelBtn->Click += [this](Object&, EventArgs&) { cancelLogin(); };
        panel->add(m_cancelBtn);

        // ---- 历史输入下拉（服务器地址 / 用户名；点击输入框弹出）----
        m_histPopup_ = std::make_shared<Border>();
        m_histPopup_->setBackground(Color::fromRgb(0xFFFFFF));
        m_histPopup_->setBorderBrush(Color::fromRgb(0xD1D5DB));
        m_histPopup_->setBorderThickness(Thickness(1.0f));
        m_histPopup_->setCornerRadius(8.0f);
        m_histPopup_->setPadding(Thickness(4.0f));
        m_histPopup_->setHorizontalAlignment(HorizontalAlignment::Left);
        m_histPopup_->setVerticalAlignment(VerticalAlignment::Top);
        m_histPopup_->setVisibility(Visibility::Collapsed);
        auto histScroll = std::make_shared<ScrollViewer>();
        histScroll->setVerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        histScroll->setHorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
        histScroll->setMaxHeight(240.0f);
        m_histList_ = std::make_shared<StackPanel>();
        m_histList_->setOrientation(Orientation::Vertical);
        m_histList_->setSpacing(2.0f);
        histScroll->setContent(std::static_pointer_cast<Element>(m_histList_));
        m_histPopup_->setChild(std::static_pointer_cast<Element>(histScroll));
        root->add(std::static_pointer_cast<Element>(m_histPopup_));

        // TextBox 自身 onMouseDown 不取焦点（PasswordBox 会），点击显式 focus 并弹历史
        m_serverBox->MouseDown += [this](Object&, MouseEventArgs&) {
            if (m_serverBox) m_serverBox->focus();
            ShowHistory(true);
        };
        m_userBox->MouseDown += [this](Object&, MouseEventArgs&) {
            if (m_userBox) m_userBox->focus();
            ShowHistory(false);
        };
        // 点击输入框与下拉以外区域时收起
        root->PreviewMouseDown += [this, rootPtr = root.get()](Object&, MouseEventArgs& e) {
            if (!m_histPopup_ || m_histPopup_->visibility() != Visibility::Visible) return;
            const Point p = e.getPosition(rootPtr);
            auto inside = [&](const std::shared_ptr<FrameworkElement>& el) {
                if (!el) return false;
                const Point o = el->transformToElement(Point(0.0f, 0.0f), rootPtr);
                return p.x >= o.x && p.x <= o.x + el->actualWidth() && p.y >= o.y &&
                       p.y <= o.y + el->actualHeight();
            };
            if (inside(m_serverBox) || inside(m_userBox) || inside(m_histPopup_)) return;
            HideHistory();
        };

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

    void setLoginBusy(bool busy) {
        m_loginBusy = busy;
        if (m_loginBtn) m_loginBtn->setIsEnabled(!busy);
        if (m_cancelBtn)
            m_cancelBtn->setVisibility(busy ? Visibility::Visible : Visibility::Collapsed);
    }

    void cancelLogin() {
        if (!m_loginBusy) return;
        ++m_loginSeq;   // 后台登录结果回来时不再生效
        setLoginBusy(false);
        if (m_loginStatus) {
            m_loginStatus->setForeground(Color::fromRgb(0x5F6368));
            m_loginStatus->setText("已取消登录");
        }
    }

    void HideHistory() {
        if (m_histPopup_) m_histPopup_->setVisibility(Visibility::Collapsed);
        m_histAnchor_.reset();
    }

    void PositionHistoryPopup() {
        if (!m_histPopup_ || !m_loginRoot_) return;
        auto box = m_histAnchor_.lock();
        if (!box) return;
        const Point p = box->transformToElement(Point(0.0f, 0.0f), m_loginRoot_.get());
        const float w = box->actualWidth() > 40.0f ? box->actualWidth() : 320.0f;
        m_histPopup_->setWidth(w);
        m_histPopup_->setMargin(Thickness(p.x, p.y + box->actualHeight() + 2.0f, 0.0f, 0.0f));
    }

    void ShowHistory(bool server) {
        if (!m_histPopup_ || !m_histList_) return;
        auto box = server ? m_serverBox : m_userBox;
        if (!box) return;
        const auto& list = server ? m_cfg.serverHistory : m_cfg.userHistory;
        if (list.empty()) {
            HideHistory();
            return;
        }
        m_histAnchor_ = box;
        m_histList_->clear();
        for (const auto& value : list) {
            auto row = std::make_shared<Border>();
            row->setBackground(Color::fromRgb(0xFFFFFF));
            row->setCornerRadius(6.0f);
            row->setPadding(Thickness(8.0f, 3.0f, 4.0f, 3.0f));
            row->setHorizontalAlignment(HorizontalAlignment::Stretch);
            auto grid = std::make_shared<Grid>();
            grid->columns({GridLength::Star(1), GridLength::Auto});
            grid->setColumnSpacing(6.0f);
            auto txt = linas::MakeText(value, 13, Color::fromRgb(0x1F2937));
            txt->setVerticalAlignment(VerticalAlignment::Center);
            txt->setTextWrapping(render::TextWrapping::NoWrap);
            txt->setTextTrimming(render::TextTrimming::CharacterEllipsis);
            Grid::setColumn(txt.get(), 0);
            grid->add(std::static_pointer_cast<Element>(txt));
            // 圆形背景的删除小按钮
            auto del = std::make_shared<Button>("×");
            del->setWidth(22);
            del->setHeight(22);
            del->setCornerRadius(11.0f);
            del->setPadding(Thickness(0.0f));
            del->setBackground(Color::fromRgb(0xE5E7EB));
            del->setHorizontalAlignment(HorizontalAlignment::Right);
            del->setVerticalAlignment(VerticalAlignment::Center);
            Grid::setColumn(del.get(), 1);
            del->Click += [this, value, server](Object&, EventArgs&) {
                auto& vec = server ? m_cfg.serverHistory : m_cfg.userHistory;
                vec.erase(std::remove(vec.begin(), vec.end(), value), vec.end());
                if (!m_cfg.Save(kConfigPath))
                    LRW("配置保存失败: %s", kConfigPath.c_str());
                ShowHistory(server);
                auto box = server ? m_serverBox : m_userBox;
                if (box) box->focus();
            };
            grid->add(std::static_pointer_cast<Element>(del));
            row->setChild(std::static_pointer_cast<Element>(grid));
            row->MouseEnter += [row](Object&, MouseEventArgs&) {
                row->setBackground(Color::fromRgb(0xF3F4F6));
            };
            row->MouseLeave += [row](Object&, MouseEventArgs&) {
                row->setBackground(Color::fromRgb(0xFFFFFF));
            };
            row->MouseDown += [this, box, value, server](Object&, MouseEventArgs&) {
                if (box) {
                    box->setText(value);
                    box->focus();
                    box->setCaretIndex(static_cast<std::int32_t>(value.size()));
                }
                (void)server;
                HideHistory();
            };
            m_histList_->add(std::static_pointer_cast<Element>(row));
        }
        PositionHistoryPopup();
        m_histPopup_->setVisibility(Visibility::Visible);
    }

    void doLogin() {
        if (m_loginBusy) return;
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
        // 每次尝试都持久化服务器/账号与勾选项（地址填错也不会丢）；同时记入历史
        m_cfg.serverUrl = url;
        m_cfg.username = user;
        AddHistory(m_cfg.serverHistory, url);
        AddHistory(m_cfg.userHistory, user);
        m_cfg.rememberPassword = remember;
        m_cfg.autoLogin = autoLogin;
        m_cfg.password = remember ? pass : "";
        if (!m_cfg.Save(kConfigPath)) LRW("配置保存失败: %s", kConfigPath.c_str());

        HideHistory();
        const int seq = ++m_loginSeq;
        setLoginBusy(true);
        m_loginStatus->setForeground(Color::fromRgb(0x5F6368));
        m_loginStatus->setText("登录中…");

        std::thread([this, url, user, pass, seq] {
            lrd::LinasApi api(url);
            const lrd::LoginResult r = api.login(user, pass);
            Dispatcher::instance().beginInvoke([this, url, r, seq] {
                if (seq != m_loginSeq) return;   // 已取消或被新登录取代
                setLoginBusy(false);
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
        m_pages.clear();
        m_shownTag.clear();
        m_ctx.content.reset();

        m_ctx.window->setTitle("Linas 客户端 — " + username +
                               (role.empty() ? "" : "（" + role + "）"));

        auto root = std::make_shared<Grid>();
        root->columns({GridLength::Pixel(220), GridLength::Star(1)});
        root->rows({GridLength::Star(1)});
        m_root = root;

        // ---- 左侧导航（对照 web 管理页：品牌 + 三组 + 底部状态/退出）----
        auto side = std::make_shared<Border>();
        side->setBackground(Color::fromRgb(0xFFFFFF));
        side->setBorderBrush(Color::fromRgb(0xE5E7EB));
        side->setBorderThickness(Thickness(0.0f, 0.0f, 1.0f, 0.0f));
        Grid::setColumn(side.get(), 0);
        root->add(std::static_pointer_cast<Element>(side));

        auto sideGrid = std::make_shared<Grid>();
        sideGrid->rows({GridLength::Auto, GridLength::Star(1), GridLength::Auto});
        side->setChild(std::static_pointer_cast<Element>(sideGrid));

        // 品牌行
        auto brand = std::make_shared<StackPanel>();
        brand->setOrientation(Orientation::Horizontal);
        brand->setSpacing(10);
        brand->setMargin(Thickness(16.0f, 16.0f, 16.0f, 10.0f));
        auto logo = std::make_shared<Border>();
        logo->setBackground(Color::fromRgb(0x2563EB));
        logo->setCornerRadius(8.0f);
        logo->setWidth(32);
        logo->setHeight(32);
        auto logoText = linas::MakeText("L", 18, Color::fromRgb(0xFFFFFF));
        logoText->setHorizontalAlignment(HorizontalAlignment::Center);
        logoText->setVerticalAlignment(VerticalAlignment::Center);
        logo->setChild(std::static_pointer_cast<Element>(logoText));
        brand->add(std::static_pointer_cast<Element>(logo));
        m_brandRow = brand;
        m_brandName = linas::MakeText("Linas", 20);
        m_brandName->setVerticalAlignment(VerticalAlignment::Center);
        brand->add(std::static_pointer_cast<Element>(m_brandName));
        Grid::setRow(brand.get(), 0);
        sideGrid->add(std::static_pointer_cast<Element>(brand));

        // 分组导航（可滚动）
        auto navScroll = std::make_shared<ScrollViewer>();
        navScroll->setVerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        auto groups = std::make_shared<StackPanel>();
        groups->setOrientation(Orientation::Vertical);
        navScroll->setContent(std::static_pointer_cast<Element>(groups));
        Grid::setRow(navScroll.get(), 1);
        sideGrid->add(std::static_pointer_cast<Element>(navScroll));

        m_navItems.clear();
        for (const auto& g : NavGroups()) {
            auto title = linas::MakeMuted(g.title, 12);
            title->setMargin(Thickness(18.0f, 14.0f, 14.0f, 4.0f));
            m_navGroupTitles.push_back(title);
            groups->add(std::static_pointer_cast<Element>(title));
            for (const auto& e : g.items) {
                auto box = std::make_shared<Border>();
                box->setBackground(Color::fromRgb(0xFFFFFF));
                box->setCornerRadius(8.0f);
                box->setHeight(36);
                box->setMargin(Thickness(8.0f, 2.0f, 8.0f, 2.0f));
                box->setPadding(Thickness(12.0f, 0.0f, 12.0f, 0.0f));
                auto row = std::make_shared<StackPanel>();
                row->setOrientation(Orientation::Horizontal);
                row->setSpacing(10);
                row->setVerticalAlignment(VerticalAlignment::Center);
                auto icon = std::make_shared<FontIcon>();
                icon->setGlyph(e.glyph);
                icon->setFontSize(16);
                icon->setIconForeground(Color::fromRgb(0x4B5563));
                icon->setVerticalAlignment(VerticalAlignment::Center);
                row->add(std::static_pointer_cast<Element>(icon));
                auto label = linas::MakeText(e.title, 14);
                label->setForeground(Color::fromRgb(0x374151));
                label->setVerticalAlignment(VerticalAlignment::Center);
                row->add(std::static_pointer_cast<Element>(label));
                box->setChild(std::static_pointer_cast<Element>(row));

                box->setToolTip(e.title);   // 收起侧栏时悬浮显示名称
                const std::string tag = e.tag;
                box->MouseDown += [this, tag](Object&, MouseEventArgs&) { selectNav(tag); };
                box->MouseEnter += [this, tag](Object&, MouseEventArgs&) { hoverNav(tag, true); };
                box->MouseLeave += [this, tag](Object&, MouseEventArgs&) { hoverNav(tag, false); };
                groups->add(std::static_pointer_cast<Element>(box));
                m_navItems.push_back({tag, box, row, icon, label});
            }
        }

        // 底部：登录状态 + WS 状态 + 退出登录
        auto foot = std::make_shared<StackPanel>();
        foot->setOrientation(Orientation::Vertical);
        foot->setSpacing(2);
        foot->setMargin(Thickness(16.0f, 8.0f, 16.0f, 14.0f));
        const std::string roleText =
            role == "admin" ? std::string("管理员") : (role.empty() ? std::string("用户") : role);
        m_sideStatus = linas::MakeMuted("已登录（" + roleText + "）", 12);
        foot->add(std::static_pointer_cast<Element>(m_sideStatus));
        m_wsStatus = linas::MakeMuted("WS 已连接", 12);
        foot->add(std::static_pointer_cast<Element>(m_wsStatus));

        m_logoutBtn = std::make_shared<Button>();
        auto logoutBtn = m_logoutBtn;
        logoutBtn->setHeight(36);
        logoutBtn->setHorizontalAlignment(HorizontalAlignment::Stretch);
        logoutBtn->setMargin(Thickness(0.0f, 8.0f, 0.0f, 0.0f));
        auto logoutContent = std::make_shared<StackPanel>();
        logoutContent->setOrientation(Orientation::Horizontal);
        logoutContent->setSpacing(8);
        logoutContent->setHorizontalAlignment(HorizontalAlignment::Center);
        auto power = std::make_shared<FontIcon>();
        power->setGlyph("\uE7E8");
        power->setFontSize(14);
        power->setVerticalAlignment(VerticalAlignment::Center);
        logoutContent->add(std::static_pointer_cast<Element>(power));
        m_logoutText = linas::MakeText("退出登录", 14);
        m_logoutText->setVerticalAlignment(VerticalAlignment::Center);
        logoutContent->add(std::static_pointer_cast<Element>(m_logoutText));
        logoutBtn->setContent(std::static_pointer_cast<Object>(logoutContent));
        logoutBtn->setToolTip("退出登录");
        logoutBtn->Click += [this](Object&, EventArgs&) { doLogout(); };
        foot->add(std::static_pointer_cast<Element>(logoutBtn));
        Grid::setRow(foot.get(), 2);
        sideGrid->add(std::static_pointer_cast<Element>(foot));

        // ---- 内容区：顶部栏（标题 + 刷新） + 页面 ----
        auto main = std::make_shared<Grid>();
        main->rows({GridLength::Pixel(48), GridLength::Star(1)});
        Grid::setColumn(main.get(), 1);
        root->add(std::static_pointer_cast<Element>(main));

        auto topbarBorder = std::make_shared<Border>();
        topbarBorder->setBackground(Color::fromRgb(0xFFFFFF));
        topbarBorder->setBorderBrush(Color::fromRgb(0xE5E7EB));
        topbarBorder->setBorderThickness(Thickness(0.0f, 0.0f, 0.0f, 1.0f));
        auto topbar = std::make_shared<Grid>();
        topbar->columns({GridLength::Auto, GridLength::Star(1), GridLength::Auto});
        topbar->setColumnSpacing(10);
        topbar->setMargin(Thickness(24.0f, 0.0f, 24.0f, 0.0f));

        auto hamburger = std::make_shared<Button>();
        hamburger->setWidth(40);
        hamburger->setHeight(32);
        {
            auto hIcon = std::make_shared<FontIcon>();
            hIcon->setGlyph("\uE700");
            hIcon->setFontSize(16);
            hamburger->setContent(std::static_pointer_cast<Object>(hIcon));
        }
        hamburger->setToolTip("收起/展开侧栏");
        hamburger->Click += [this](Object&, EventArgs&) { ToggleNav(); };
        Grid::setColumn(hamburger.get(), 0);
        topbar->add(std::static_pointer_cast<Element>(hamburger));

        m_topTitle = linas::MakeText("首页", 16);
        m_topTitle->setVerticalAlignment(VerticalAlignment::Center);
        Grid::setColumn(m_topTitle.get(), 1);
        topbar->add(std::static_pointer_cast<Element>(m_topTitle));

        auto topRefresh = std::make_shared<Button>("刷新");
        topRefresh->Click += [this](Object&, EventArgs&) {
            if (!m_activeTag.empty()) showModule(m_activeTag, true);
        };
        Grid::setColumn(topRefresh.get(), 2);
        topbar->add(std::static_pointer_cast<Element>(topRefresh));
        topbarBorder->setChild(std::static_pointer_cast<Element>(topbar));
        Grid::setRow(topbarBorder.get(), 0);
        main->add(std::static_pointer_cast<Element>(topbarBorder));

        // 右侧内容区：每个导航页各自持有一个常驻 ScrollViewer（只切显隐、不重建），
        // 保留滚动位置、表单/筛选/加载数据等页面状态。
        m_pageHost = std::make_shared<Grid>();
        m_pageHost->setBackground(Color::fromRgb(0xFAFAFA));
        Grid::setRow(m_pageHost.get(), 1);
        main->add(std::static_pointer_cast<Element>(m_pageHost));

        // 设置页回调：切换服务器 / 退出登录
        m_ctx.onServerChange = [this](const std::string& serverUrl) {
            m_cfg.token.clear();
            m_cfg.serverUrl = serverUrl;
            if (!m_cfg.Save(kConfigPath)) LRW("配置保存失败: %s", kConfigPath.c_str());
            m_navItems.clear();
            m_ctx.rdeskKeep.reset();
            showLogin("服务器地址已更新，请重新登录");
        };
        m_ctx.onLogout = [this] { doLogout(); };
        m_ctx.onNavigate = [this](const std::string& tag) { selectNav(tag); };

        m_ctx.window->setContent(std::static_pointer_cast<Element>(root));
        // 调试：LINAS_CLIENT_START_TAB 可指定启动页（默认首页）
        const char* startTab = std::getenv("LINAS_CLIENT_START_TAB");
        selectNav(startTab != nullptr && *startTab != '\0' ? startTab : "dashboard");
        if (m_cfg.navCollapsed) ToggleNav();   // 恢复上次的侧栏状态
        probePermissions();
    }

    /** 选中导航项：高亮 + 切换页面 */
    void selectNav(const std::string& tag) {
        m_activeTag = tag;
        if (m_topTitle) m_topTitle->setText(NavTitle(tag));
        for (auto& it : m_navItems) {
            const bool active = it.tag == tag;
            it.box->setBackground(Color::fromRgb(active ? 0xE8F0FE : 0xFFFFFF));
            it.label->setForeground(Color::fromRgb(active ? 0x2563EB : 0x374151));
            it.icon->setIconForeground(Color::fromRgb(active ? 0x2563EB : 0x4B5563));
        }
        showModule(tag);
    }

    /** 伸缩侧栏（对齐 web：展开 220 / 收起 64，仅保留图标） */
    void ToggleNav() {
        m_navCollapsed = !m_navCollapsed;
        m_cfg.navCollapsed = m_navCollapsed;
        m_cfg.Save(kConfigPath);
        if (m_root) {
            auto& cols = m_root->columnDefinitions();
            if (!cols.empty())
                cols[0].width = GridLength::Pixel(m_navCollapsed ? 64.0f : 220.0f);
            m_root->invalidateMeasure();
        }
        const auto vis = m_navCollapsed ? Visibility::Collapsed : Visibility::Visible;
        if (m_brandName) m_brandName->setVisibility(vis);
        if (m_brandRow) {
            m_brandRow->setMargin(Thickness(m_navCollapsed ? 0.0f : 16.0f,
                                            m_navCollapsed ? 16.0f : 16.0f,
                                            m_navCollapsed ? 0.0f : 16.0f, 10.0f));
            m_brandRow->setHorizontalAlignment(m_navCollapsed ? HorizontalAlignment::Center
                                                              : HorizontalAlignment::Left);
        }
        for (auto& t : m_navGroupTitles) t->setVisibility(vis);
        if (m_sideStatus) m_sideStatus->setVisibility(vis);
        if (m_wsStatus) m_wsStatus->setVisibility(vis);
        if (m_logoutText) m_logoutText->setVisibility(vis);
        for (auto& it : m_navItems) {
            it.label->setVisibility(vis);
            it.box->setPadding(Thickness(m_navCollapsed ? 0.0f : 12.0f, 0.0f,
                                         m_navCollapsed ? 0.0f : 12.0f, 0.0f));
            it.row->setHorizontalAlignment(m_navCollapsed ? HorizontalAlignment::Center
                                                          : HorizontalAlignment::Left);
        }
        // 退出按钮：收起时只留电源图标（方形按钮居中），避免文字挤在 32px 宽里
        if (m_logoutBtn) {
            m_logoutBtn->setHorizontalAlignment(HorizontalAlignment::Center);
            m_logoutBtn->setWidth(m_navCollapsed ? 40.0f : 188.0f);
            m_logoutBtn->setHeight(36);
            m_logoutBtn->setPadding(Thickness(0.0f));
            m_logoutBtn->invalidateMeasure();
        }
    }

    /** 悬停浅灰背景（选中项不覆盖） */
    void hoverNav(const std::string& tag, bool on) {
        if (tag == m_activeTag) return;
        for (auto& it : m_navItems) {
            if (it.tag != tag) continue;
            it.box->setBackground(Color::fromRgb(on ? 0xF3F4F6 : 0xFFFFFF));
            return;
        }
    }

    struct PageSlot {
        std::shared_ptr<ScrollViewer> scroll;
        bool built = false;
    };

    /** 切换页面：首次进入构建一次，之后只切显隐，保留各页滚动位置与状态；force=顶部刷新重建当前页 */
    void showModule(const std::string& tag, bool force = false) {
        if (!m_pageHost || tag.empty()) return;
        auto existing = m_pages.find(tag);
        if (!force && existing != m_pages.end() && existing->second.built) {
            if (m_shownTag != tag) {
                auto prev = m_pages.find(m_shownTag);
                if (prev != m_pages.end() && prev->second.scroll)
                    prev->second.scroll->setVisibility(Visibility::Collapsed);
                m_shownTag = tag;
                m_ctx.content = existing->second.scroll;
                existing->second.scroll->setVisibility(Visibility::Visible);
                linas::OnMediaPageVisible(tag == "media");
            }
            return;
        }
        if (!m_shownTag.empty() && m_shownTag != tag) {
            auto prev = m_pages.find(m_shownTag);
            if (prev != m_pages.end() && prev->second.scroll)
                prev->second.scroll->setVisibility(Visibility::Collapsed);
        }
        auto& slot = m_pages[tag];
        if (!slot.scroll) {
            slot.scroll = std::make_shared<ScrollViewer>();
            slot.scroll->setVerticalScrollBarVisibility(ScrollBarVisibility::Auto);
            slot.scroll->setHorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
            slot.scroll->setBackground(Color::fromRgb(0xFAFAFA));
            slot.scroll->setVisibility(Visibility::Collapsed);
            m_pageHost->add(std::static_pointer_cast<Element>(slot.scroll));
        }
        if (force) {
            slot.scroll->setVerticalOffset(0.0f);
            slot.scroll->setHorizontalOffset(0.0f);
            slot.built = false;
        }
        m_ctx.content = slot.scroll;
        m_shownTag = tag;
        slot.scroll->setVisibility(Visibility::Visible);
        if (tag == "dashboard") linas::ShowDashboard(m_ctx);
        else if (tag == "video") linas::ShowVideos(m_ctx);
        else if (tag == "music") linas::ShowMusic(m_ctx);
        else if (tag == "media") linas::ShowMedia(m_ctx);
        else if (tag == "files") linas::ShowFiles(m_ctx);
        else if (tag == "mounts") linas::ShowMounts(m_ctx);
        else if (tag == "download") linas::ShowDownloads(m_ctx);
        else if (tag == "sync") linas::ShowSync(m_ctx);
        else if (tag == "backup") linas::ShowBackup(m_ctx);
        else if (tag == "shares") linas::ShowShares(m_ctx);
        else if (tag == "rdesk") linas::ShowRdesk(m_ctx);
        else if (tag == "users") linas::ShowUsers(m_ctx);
        else if (tag == "system" || tag == "settings") linas::ShowSystem(m_ctx);
        else if (tag == "audit") linas::ShowAudit(m_ctx);
        slot.built = true;
        linas::OnMediaPageVisible(tag == "media");
    }

    void probePermissions() {
        // 后台探测各模块权限，403 的入口在导航里隐藏
        const std::string baseUrl = m_ctx.baseUrl, token = m_ctx.token;
        std::thread([this, baseUrl, token] {
            lrd::HttpClient client(baseUrl);
            client.setToken(token);
            for (const auto& g : NavGroups()) {
                for (const auto& e : g.items) {
                    const lrd::HttpResponse resp = client.get(e.probePath);
                    if (resp.error.empty() && resp.status == 403) {
                        Dispatcher::instance().beginInvoke([this, tag = e.tag] {
                            for (auto& it : m_navItems)
                                if (it.tag == tag)
                                    it.box->setVisibility(Visibility::Collapsed);
                        });
                    }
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
        m_navItems.clear();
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
    std::shared_ptr<Button> m_loginBtn, m_cancelBtn;
    std::shared_ptr<TextBlock> m_loginStatus;
    std::shared_ptr<Grid> m_loginRoot_;
    std::shared_ptr<Border> m_histPopup_;
    std::shared_ptr<StackPanel> m_histList_;
    std::weak_ptr<TextBox> m_histAnchor_;
    int m_loginSeq = 0;
    bool m_loginBusy = false;

    // 壳导航（自定义侧栏，对照 web 管理页）
    struct NavItemWidget {
        std::string tag;
        std::shared_ptr<Border> box;
        std::shared_ptr<StackPanel> row;
        std::shared_ptr<FontIcon> icon;
        std::shared_ptr<TextBlock> label;
    };
    std::map<std::string, PageSlot> m_pages;
    std::shared_ptr<Grid> m_pageHost;
    std::string m_shownTag;
    std::vector<NavItemWidget> m_navItems;
    std::string m_activeTag;
    bool m_navCollapsed = false;
    std::shared_ptr<Grid> m_root;
    std::shared_ptr<TextBlock> m_brandName;
    std::shared_ptr<StackPanel> m_brandRow;
    std::vector<std::shared_ptr<TextBlock>> m_navGroupTitles;
    std::shared_ptr<Button> m_logoutBtn;
    std::shared_ptr<TextBlock> m_logoutText;
    std::shared_ptr<TextBlock> m_topTitle;
    std::shared_ptr<TextBlock> m_sideStatus;
    std::shared_ptr<TextBlock> m_wsStatus;
};

int main(int argc, char** argv) {
#ifdef _WIN32
    // 调试用：LINAS_CLIENT_CONSOLE=1 时附加控制台输出日志（默认纯 GUI）
    if (std::getenv("LINAS_CLIENT_CONSOLE") != nullptr) {
        if (::AllocConsole()) {
            std::freopen("CONOUT$", "w", stdout);
            std::freopen("CONOUT$", "w", stderr);
        }
    }
#endif
    if (std::getenv("LINAS_VIDEO_LOG") != nullptr) {
        const char* base = std::getenv("TEMP");
        xamlui::Logger::instance().initWithFile(
            std::string(base ? base : ".") + "/linas_xamlui.log");
        xamlui::Logger::instance().setLevel(xamlui::LogLevel::Trace);
    }
#ifdef _WIN32
    // 内嵌视频 SwapChainPanel 硬件直呈依赖 WUC 合成器，只有 D2D 后端提供（同 Aquila）
    if (!xamlui::render::hasRenderFactory()) {
        xamlui::InitParams params;
        params.renderBackend = xamlui::RenderBackend::D2D;
        xamlui::initial(params);
    }
#endif
    ClientApp app;
    const int rc = app.run();
    // 兜底：跳过可能卡住的静态析构/第三方清理，确保进程彻底退出
    std::_Exit(rc);
    return rc;
}

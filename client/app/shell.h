#pragma once

#include <functional>
#include <memory>
#include <string>

#include <xamlui.h>

#include <rdcore/linas_api.h>

namespace linas {

/** 应用壳共享上下文（登录态 + 服务器地址 + UI 件引用） */
struct ShellCtx {
    std::string baseUrl;
    std::string token;
    std::string username;
    std::string role;

    std::shared_ptr<xamlui::Window> window;
    std::shared_ptr<xamlui::NavigationView> navView;
    std::shared_ptr<xamlui::ScrollViewer> content;

    /** 远控会话持有者（类型擦除；切页不销毁会话，供 ShowRdesk 使用） */
    std::shared_ptr<void> rdeskKeep;

    /** 文件浏览状态持有者（类型擦除；切页保留共享/路径/控件引用） */
    std::shared_ptr<void> filesKeep;

    /** 下载任务页持有者（类型擦除；自动刷新定时器随页面存活） */
    std::shared_ptr<void> downloadsKeep;

    /** 设置页回调：切换服务器（清登录态并用新地址回到登录页） */
    std::function<void(const std::string& serverUrl)> onServerChange;
    /** 设置页回调：退出登录 */
    std::function<void()> onLogout;
    /** 页面内跳转回调（首页模块卡片等）：切到指定导航 tag */
    std::function<void(const std::string& tag)> onNavigate;

    lrd::LinasApi api() const {
        lrd::LinasApi a(baseUrl);
        a.setToken(token);
        return a;
    }
    /** 后台线程执行 task（完成通知由 task 内部经 Dispatcher 回投） */
    static void RunAsync(std::function<void()> task) {
        std::thread([task] { task(); }).detach();
    }
    /** 后台线程执行 work，完成后回 UI 线程执行 done */
    static void RunAsync(std::function<void()> work, std::function<void()> done) {
        std::thread([work, done] {
            work();
            xamlui::Dispatcher::instance().beginInvoke(done);
        }).detach();
    }
};

// —— 模块页面（pages.cpp）——
void ShowDashboard(ShellCtx& ctx);
void ShowFiles(ShellCtx& ctx);
void ShowTrash(ShellCtx& ctx);
void ShowShares(ShellCtx& ctx);
void ShowMedia(ShellCtx& ctx);
/** 当前页是否为相册页（供窗口层叠加控件如右侧时间轴显隐） */
void OnMediaPageVisible(bool visible);
void ShowVideos(ShellCtx& ctx);
void ShowMusic(ShellCtx& ctx);
void ShowDownloads(ShellCtx& ctx);
void ShowSync(ShellCtx& ctx);
void ShowBackup(ShellCtx& ctx);
void ShowMounts(ShellCtx& ctx);
void ShowRdesk(ShellCtx& ctx);
void ShowSystem(ShellCtx& ctx);
void ShowAudit(ShellCtx& ctx);
void ShowUsers(ShellCtx& ctx);
void ShowDisks(ShellCtx& ctx);

// —— 通用小件（pages.cpp 提供）——
std::shared_ptr<xamlui::TextBlock> MakeText(const std::string& text, float size,
                                            xamlui::Color color =
                                                xamlui::Color::fromRgb(0x1F1F1F));
std::shared_ptr<xamlui::TextBlock> MakeMuted(const std::string& text, float size = 12);
std::shared_ptr<xamlui::StackPanel> MakePage(const std::string& title,
                                             const std::string& desc = {},
                                             std::shared_ptr<xamlui::TextBlock>* statusOut = nullptr);

} // namespace linas

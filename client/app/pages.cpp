/**
 * @file pages.cpp
 * @brief Linas 客户端各业务模块页面（M1.5：既有模块在客户端落地）。
 *
 * API 与管理页 www/app.js 同源同语义；网络调用后台线程 + Dispatcher 回投。
 * 覆盖：概览 / 文件（浏览·下载·建目录·删除）/ 共享 / 媒体图库 / 视频 / 音乐 /
 * 下载任务 / 远控（设备列表，会话 UI 属 M2）/ 系统。
 */
#include "shell.h"
#include "player.h"
#include "ffplayer.h"

#include <rdcore/rdesk_link.h>
#include <rdcore/rdesk_session.h>
#include <rdcore/random.h>
#include <rdcore/path_util.h>
#include <rdcore/config.h>

#include "host_agent.h"
#include "video_decoder.h"

#include <fstream>

#include <core/DispatcherQueueTimer.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <mutex>
#include <set>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <map>
#include <thread>

#include <cJSON.h>

#include <core/Dispatcher.h>

#ifdef _WIN32
#include <commdlg.h>  // GetOpenFileName（相册页「上传」选文件）
#include <windows.h>
#include <objbase.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#ifdef small
#undef small   // rpcndr.h 把 small 定义成 char，会污染业务标识符
#endif
#endif

#include <rdcore/log.h>
#include <rdcore/sync_engine.h>

using namespace xamlui;

namespace linas {

// ============ 通用小件 ============

static void VideoDbg(const std::string& msg) {
    static const bool on = std::getenv("LINAS_VIDEO_LOG") != nullptr;
    if (!on) return;
    const char* base = std::getenv("TEMP");
    const std::string path = std::string(base ? base : ".") + "/linas_video.log";
    std::FILE* f = std::fopen(path.c_str(), "ab");
    if (!f) return;
    std::fprintf(f, "%s\n", msg.c_str());
    std::fclose(f);
}

std::shared_ptr<TextBlock> MakeText(const std::string& text, float size, Color color) {
    auto tb = std::make_shared<TextBlock>(text);
    tb->setFontSize(size);
    tb->setForeground(color);
    return tb;
}

std::shared_ptr<TextBlock> MakeMuted(const std::string& text, float size) {
    auto tb = MakeText(text, size, Color::fromRgb(0x8A8A8A));
    tb->setTextWrapping(render::TextWrapping::Wrap);
    return tb;
}

std::shared_ptr<StackPanel> MakePage(const std::string& title, const std::string& desc,
                                     std::shared_ptr<TextBlock>* statusOut) {
    auto page = std::make_shared<StackPanel>();
    page->setOrientation(Orientation::Vertical);
    page->setSpacing(10);
    page->setMargin(Thickness(24.0f));
    page->add(MakeText(title, 24));
    if (!desc.empty()) page->add(MakeMuted(desc, 13));
    if (statusOut) {
        auto status = std::make_shared<TextBlock>("加载中…");
        status->setFontSize(13);
        status->setForeground(Color::fromRgb(0x5F6368));
        page->add(status);
        *statusOut = status;
    }
    return page;
}

namespace {

std::string HumanSize(long long n) {
    const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    double v = static_cast<double>(n);
    int u = 0;
    while (v >= 1024 && u < 4) { v /= 1024; ++u; }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f %s", v, units[u]);
    return buf;
}

std::string TimeStr(long long t) {
    if (t <= 0) return "-";
    std::time_t tt = t;
    std::tm tmBuf{};
    lrd::LocalTime(&tt, &tmBuf);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &tmBuf);
    return buf;
}

std::string RowText(const std::string& s, size_t width) {
    return s.size() > width ? s.substr(0, width) + "…" : s;
}

std::shared_ptr<Border> MakeRow(std::shared_ptr<StackPanel> row) {
    auto border = std::make_shared<Border>();
    border->setBackground(Color::fromRgb(0xFFFFFF));
    border->setPadding(Thickness(10.0f, 6.0f, 10.0f, 6.0f));
    border->setMargin(Thickness(0.0f, 0.0f, 0.0f, 4.0f));
    border->setCornerRadius(6.0f);
    border->setChild(row);
    return border;
}

std::shared_ptr<Button> MakeBtn(const std::string& text, std::function<void()> onClick) {
    auto btn = std::make_shared<Button>(text);
    btn->setPadding(Thickness(8.0f, 2.0f, 8.0f, 2.0f));
    btn->Click += [onClick](Object&, EventArgs&) { onClick(); };
    return btn;
}

std::shared_ptr<TextBlock> MakeFixedText(const std::string& s, float width, float size,
                                         Color color = Color::fromRgb(0x1F1F1F)) {
    auto tb = std::make_shared<TextBlock>(s);
    tb->setWidth(width);
    tb->setFontSize(size);
    tb->setForeground(color);
    return tb;
}

std::string HomeDir() {
    const char* h = std::getenv("HOME");
#ifdef _WIN32
    if (!h || !*h) h = std::getenv("USERPROFILE");
#endif
    return (h && *h) ? h : ".";
}

/** 目标文件已存在时追加 " (n)"，避免静默覆盖 */
std::string UniqueSavePath(const std::string& dir, const std::string& name) {
    std::string candidate = dir + "/" + name;
    if (!lrd::PathExistsUtf8(candidate)) return candidate;
    const size_t dot = name.find_last_of('.');
    const std::string stem = dot == std::string::npos ? name : name.substr(0, dot);
    const std::string ext = dot == std::string::npos ? std::string() : name.substr(dot);
    for (int i = 1; i < 1000; ++i) {
        candidate = dir + "/" + stem + " (" + std::to_string(i) + ")" + ext;
        if (!lrd::PathExistsUtf8(candidate)) return candidate;
    }
    return dir + "/" + name;
}

/** 状态文本：设置 + 颜色 */
void SetStatus(const std::shared_ptr<TextBlock>& status, const std::string& text,
               bool error = false) {
    status->setText(text);
    status->setForeground(error ? Color::fromRgb(0xD93025) : Color::fromRgb(0x5F6368));
}

/** 异步取 JSON（GET），回调回 UI 线程（resp 可能错误） */
void AsyncGet(ShellCtx& ctx, const std::string& path,
              std::function<void(const lrd::HttpResponse&)> onResp) {
    auto resp = std::make_shared<lrd::HttpResponse>();
    const auto url = ctx.baseUrl, token = ctx.token;
    ShellCtx::RunAsync([resp, url, token, path] {
        lrd::HttpClient client(url);
        client.setToken(token);
        *resp = client.get(path);
    }, [resp, onResp] { onResp(*resp); });
}

/** 异步 POST JSON */
void AsyncPost(ShellCtx& ctx, const std::string& path, const std::string& body,
               std::function<void(const lrd::HttpResponse&)> onResp) {
    auto resp = std::make_shared<lrd::HttpResponse>();
    const auto url = ctx.baseUrl, token = ctx.token, b = body;
    ShellCtx::RunAsync([resp, url, token, path, b] {
        lrd::HttpClient client(url);
        client.setToken(token);
        *resp = client.postJson(path, b);
    }, [resp, onResp] { onResp(*resp); });
}

/** 异步 DELETE */
void AsyncDelete(ShellCtx& ctx, const std::string& path,
                 std::function<void(const lrd::HttpResponse&)> onResp) {
    auto resp = std::make_shared<lrd::HttpResponse>();
    const auto url = ctx.baseUrl, token = ctx.token;
    ShellCtx::RunAsync([resp, url, token, path] {
        lrd::HttpClient client(url);
        client.setToken(token);
        *resp = client.request("DELETE", path);
    }, [resp, onResp] { onResp(*resp); });
}

std::string JsonStr(const cJSON* obj, const char* key, const char* fb = "") {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return (cJSON_IsString(v) && v->valuestring) ? v->valuestring : fb;
}
long long JsonInt(const cJSON* obj, const char* key, long long fb = 0) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsNumber(v) ? static_cast<long long>(v->valuedouble) : fb;
}
bool JsonBool(const cJSON* obj, const char* key) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsBool(v) ? cJSON_IsTrue(v) : cJSON_IsNumber(v) && v->valuedouble != 0;
}

} // namespace

// ============ 概览 ============

void ShowDashboard(ShellCtx& ctx) {
    auto page = std::make_shared<StackPanel>();
    page->setOrientation(Orientation::Vertical);
    page->setSpacing(16);
    page->setMargin(Thickness(28.0f, 20.0f, 28.0f, 24.0f));

    // ---- Hero ----
    auto hero = std::make_shared<Border>();
    hero->setBackground(Color::fromRgb(0xEEF2FF));
    hero->setCornerRadius(16.0f);
    hero->setPadding(Thickness(28.0f, 24.0f, 28.0f, 24.0f));
    auto heroGrid = std::make_shared<Grid>();
    heroGrid->columns({GridLength::Star(1), GridLength::Auto});
    heroGrid->setColumnSpacing(20);

    auto copy = std::make_shared<StackPanel>();
    copy->setOrientation(Orientation::Vertical);
    copy->setSpacing(10);
    copy->add(MakeText("LINAS · 个人云", 12, Color::fromRgb(0x2563EB)));
    auto greetText = MakeText("你好", 30);
    copy->add(std::static_pointer_cast<Element>(greetText));
    copy->add(MakeMuted("媒体、文件与共享都在一个地方。今天想先看点什么？", 14));

    auto actions = std::make_shared<StackPanel>();
    actions->setOrientation(Orientation::Horizontal);
    actions->setSpacing(10);
    auto mkJump = [&ctx](const std::string& text, const std::string& tag, bool primary) {
        auto btn = std::make_shared<Button>(text);
        btn->setHeight(34);
        if (primary) {
            btn->setBackground(Color::fromRgb(0x2563EB));
            btn->setForeground(Color::fromRgb(0xFFFFFF));
        }
        btn->Click += [&ctx, tag](Object&, EventArgs&) {
            if (ctx.onNavigate) ctx.onNavigate(tag);
        };
        return btn;
    };
    actions->add(std::static_pointer_cast<Element>(mkJump("打开影视", "video", true)));
    actions->add(std::static_pointer_cast<Element>(mkJump("浏览文件", "files", false)));
    actions->add(std::static_pointer_cast<Element>(mkJump("打开相册", "media", false)));
    copy->add(std::static_pointer_cast<Element>(actions));
    Grid::setColumn(copy.get(), 0);
    heroGrid->add(std::static_pointer_cast<Element>(copy));

    auto sideBox = std::make_shared<StackPanel>();
    sideBox->setOrientation(Orientation::Vertical);
    sideBox->setSpacing(6);
    sideBox->setHorizontalAlignment(HorizontalAlignment::Right);
    auto healthChip = MakeText("● 运行正常", 13, Color::fromRgb(0x16A34A));
    healthChip->setHorizontalAlignment(HorizontalAlignment::Right);
    sideBox->add(std::static_pointer_cast<Element>(healthChip));
    auto healthNote = MakeMuted("", 11);
    healthNote->setTextWrapping(render::TextWrapping::Wrap);
    healthNote->setWidth(240);
    sideBox->add(std::static_pointer_cast<Element>(healthNote));
    auto metaText = MakeMuted("", 12);
    metaText->setHorizontalAlignment(HorizontalAlignment::Right);
    sideBox->add(std::static_pointer_cast<Element>(metaText));
    Grid::setColumn(sideBox.get(), 1);
    heroGrid->add(std::static_pointer_cast<Element>(sideBox));
    hero->setChild(std::static_pointer_cast<Element>(heroGrid));
    page->add(std::static_pointer_cast<Element>(hero));

    // ---- 4 个统计卡 ----
    auto statGrid = std::make_shared<Grid>();
    statGrid->columns({GridLength::Pixel(220), GridLength::Pixel(220),
                       GridLength::Pixel(220), GridLength::Pixel(220)});
    statGrid->setColumnSpacing(12);
    auto mkStat = [](const std::string& label, const std::string& small,
                     std::shared_ptr<TextBlock>* valueOut) {
        auto box = std::make_shared<Border>();
        box->setBackground(Color::fromRgb(0xFFFFFF));
        box->setCornerRadius(12.0f);
        box->setPadding(Thickness(16.0f));
        auto p = std::make_shared<StackPanel>();
        p->setOrientation(Orientation::Vertical);
        p->setSpacing(4);
        p->add(std::static_pointer_cast<Element>(MakeMuted(label, 12)));
        auto value = MakeText("-", 26);
        p->add(std::static_pointer_cast<Element>(value));
        p->add(std::static_pointer_cast<Element>(MakeMuted(small, 11)));
        box->setChild(std::static_pointer_cast<Element>(p));
        if (valueOut != nullptr) *valueOut = value;
        return box;
    };
    std::shared_ptr<TextBlock> mediaValue, sharesValue, healthValue, uptimeValue;
    std::shared_ptr<Border> mediaCard = mkStat("媒体条目", "照片与视频索引", &mediaValue);
    std::shared_ptr<Border> sharesCard = mkStat("共享", "FTP · SMB · SFTP · WebDAV", &sharesValue);
    std::shared_ptr<Border> healthCard = mkStat("健康状态", "运行正常", &healthValue);
    std::shared_ptr<Border> uptimeCard = mkStat("运行时间", "当前进程", &uptimeValue);
    Grid::setColumn(mediaCard.get(), 0);
    Grid::setColumn(sharesCard.get(), 1);
    Grid::setColumn(healthCard.get(), 2);
    Grid::setColumn(uptimeCard.get(), 3);
    statGrid->add(std::static_pointer_cast<Element>(mediaCard));
    statGrid->add(std::static_pointer_cast<Element>(sharesCard));
    statGrid->add(std::static_pointer_cast<Element>(healthCard));
    statGrid->add(std::static_pointer_cast<Element>(uptimeCard));
    page->add(std::static_pointer_cast<Element>(statGrid));

    // ---- 模块卡片区 ----
    auto mkModuleCard = [&ctx](const std::string& tag, const std::string& kicker,
                               const std::string& title, const std::string& desc) {
        auto box = std::make_shared<Border>();
        box->setBackground(Color::fromRgb(0xFFFFFF));
        box->setCornerRadius(12.0f);
        box->setPadding(Thickness(16.0f, 14.0f, 16.0f, 14.0f));
        auto p = std::make_shared<StackPanel>();
        p->setOrientation(Orientation::Vertical);
        p->setSpacing(6);
        p->add(std::static_pointer_cast<Element>(MakeText(kicker, 11,
                                                          Color::fromRgb(0x2563EB))));
        p->add(std::static_pointer_cast<Element>(MakeText(title, 16)));
        auto line = std::make_shared<Grid>();
        line->columns({GridLength::Star(1), GridLength::Auto});
        auto descText = MakeMuted(desc, 12);
        descText->setTextWrapping(render::TextWrapping::Wrap);
        line->add(std::static_pointer_cast<Element>(descText));
        auto arrow = MakeText("→", 15, Color::fromRgb(0x9CA3AF));
        Grid::setColumn(arrow.get(), 1);
        line->add(std::static_pointer_cast<Element>(arrow));
        p->add(std::static_pointer_cast<Element>(line));
        box->setChild(std::static_pointer_cast<Element>(p));
        // 悬停/按下反馈（Border 无原生按钮态，手动着色） + 点击跳转
        box->MouseEnter += [box](Object&, MouseEventArgs&) {
            box->setBackground(Color::fromRgb(0xF5F7FB));
        };
        box->MouseLeave += [box](Object&, MouseEventArgs&) {
            box->setBackground(Color::fromRgb(0xFFFFFF));
        };
        box->MouseDown += [&ctx, tag, box](Object&, MouseEventArgs&) {
            box->setBackground(Color::fromRgb(0xE8EEF9));
            if (ctx.onNavigate) ctx.onNavigate(tag);   // 与侧栏一致：按下即跳转
        };
        box->MouseUp += [box](Object&, MouseEventArgs&) {
            box->setBackground(Color::fromRgb(0xF5F7FB));
        };
        return box;
    };
    auto mkSection = [page](const std::string& title, const std::string& right,
                            const std::vector<std::shared_ptr<Border>>& cards) {
        auto head = std::make_shared<Grid>();
        head->columns({GridLength::Star(1), GridLength::Auto});
        head->add(std::static_pointer_cast<Element>(MakeText(title, 20)));
        auto r = MakeMuted(right, 12);
        r->setHorizontalAlignment(HorizontalAlignment::Right);
        Grid::setColumn(r.get(), 1);
        head->add(std::static_pointer_cast<Element>(r));
        page->add(std::static_pointer_cast<Element>(head));
        auto g = std::make_shared<Grid>();
        const float cardW = cards.size() >= 4 ? 220.0f : 300.0f;
        for (size_t i = 0; i < cards.size(); ++i)
            g->columnDefinitions().push_back({GridLength::Pixel(cardW)});
        g->setColumnSpacing(12);
        for (size_t i = 0; i < cards.size(); ++i) {
            Grid::setColumn(cards[i].get(), static_cast<int>(i));
            g->add(std::static_pointer_cast<Element>(cards[i]));
        }
        page->add(std::static_pointer_cast<Element>(g));
    };

    auto mediaDesc = std::make_shared<std::string>("按时间与地点浏览");
    mkSection("媒体", "内容与收藏",
              {mkModuleCard("media", "PHOTOS", "相册", *mediaDesc),
               mkModuleCard("video", "FILM", "影视", "电影、剧集、继续观看与刮削"),
               mkModuleCard("music", "AUDIO", "音乐", "本机音乐库与专辑封面")});
    mkSection("文件与系统", "日常操作",
              {mkModuleCard("files", "FILES", "文件", "我的网盘、本地文件夹与回收站"),
               mkModuleCard("mounts", "CLOUD", "聚合", "WebDAV、阿里云盘、百度、115 等外站"),
               mkModuleCard("shares", "SHARE", "共享", "FTP · SMB · SFTP · WebDAV"),
               mkModuleCard("rdesk", "REMOTE", "远程桌面", "远控设备、地址簿与连接")});
    if (ctx.role == "admin") {
        mkSection("管理", "仅管理员",
                  {mkModuleCard("users", "USERS", "用户", "账号、角色与两步验证"),
                   mkModuleCard("system", "SYSTEM", "系统", "日志、磁盘与运行状态"),
                   mkModuleCard("settings", "SETTINGS", "设置", "站点配置、端口与外观主题"),
                   mkModuleCard("audit", "AUDIT", "审计", "登录与管理操作记录")});
    }

    ctx.content->setContent(std::static_pointer_cast<Element>(page));

    // ---- 拉取真实数据回填 ----
    ShellCtx::RunAsync([&ctx, mediaValue, sharesValue, healthValue, uptimeValue,
                        greetText, healthChip, healthNote, metaText] {
        lrd::LinasApi api = ctx.api();
        std::string sysRaw, healthStatus = "-";
        std::vector<std::string> issues;
        std::vector<lrd::LinasApi::ShareInfo> shares;
        const bool sysOk = api.systemJson(sysRaw);
        api.health(healthStatus, issues);
        api.shares(shares);
        std::string result = "";
        cJSON* sys = sysOk ? cJSON_Parse(sysRaw.c_str()) : nullptr;
        long long mediaCount = -1;
        long long uptimeSec = 0;
        std::string appName = "linas-web", version = "", user = ctx.username;
        if (sys != nullptr) {
            appName = JsonStr(sys, "app");
            version = JsonStr(sys, "version");
            const std::string su = JsonStr(sys, "user");
            if (!su.empty()) user = su;
            uptimeSec = JsonInt(sys, "uptime");
            cJSON* rt = cJSON_GetObjectItemCaseSensitive(sys, "runtime");
            if (rt != nullptr) mediaCount = JsonInt(rt, "media", -1);
            cJSON_Delete(sys);
        }
        std::string uptimeText;
        if (uptimeSec < 60) uptimeText = std::to_string(uptimeSec) + " 秒";
        else if (uptimeSec < 3600) uptimeText = std::to_string(uptimeSec / 60) + " 分钟";
        else if (uptimeSec < 86400) uptimeText = std::to_string(uptimeSec / 3600) + " 小时";
        else uptimeText = std::to_string(uptimeSec / 86400) + " 天";
        const std::time_t now = std::time(nullptr);
        const long long hour = static_cast<long long>(std::localtime(&now)->tm_hour);
        const std::string greet = hour < 6 ? "夜深了" : hour < 12 ? "早上好"
                                 : hour < 18 ? "下午好" : "晚上好";
        int ftp = 0, smb = 0, sftp = 0, webdav = 0;
        for (const auto& s : shares) {
            if (s.protocol == "ftp") ++ftp;
            else if (s.protocol == "smb") ++smb;
            else if (s.protocol == "sftp") ++sftp;
            else if (s.protocol == "webdav") ++webdav;
        }
        const std::string protoText = "FTP " + std::to_string(ftp) + " · SMB " +
            std::to_string(smb) + " · SFTP " + std::to_string(sftp) + " · WebDAV " +
            std::to_string(webdav);
        std::string issuesText;
        for (const auto& i : issues) issuesText += (issuesText.empty() ? "" : "；") + i;
        const bool healthy = healthStatus == "ok";
        const std::string healthLabel = healthy ? "运行正常"
            : healthStatus == "degraded" ? "部分降级"
            : (healthStatus.empty() || healthStatus == "-" ? "未知" : healthStatus);

        Dispatcher::instance().beginInvoke(
            [greet, user, version, appName, mediaValue, sharesValue, healthValue,
             uptimeValue, greetText, healthChip, healthNote, metaText,
             mediaCount, sharesCount = shares.size(), protoText, healthLabel, healthy,
             issuesText, uptimeText] {
                greetText->setText(greet + "，" + user);
                mediaValue->setText(mediaCount >= 0 ? std::to_string(mediaCount) : "-");
                sharesValue->setText(std::to_string(sharesCount));
                healthValue->setText(healthy ? "正常" : "注意");
                healthValue->setForeground(healthy ? Color::fromRgb(0x16A34A)
                                                   : Color::fromRgb(0xD97706));
                uptimeValue->setText(uptimeText);
                healthChip->setText("● " + healthLabel);
                healthChip->setForeground(healthy ? Color::fromRgb(0x16A34A)
                                                  : Color::fromRgb(0xD97706));
                healthNote->setText(issuesText);
                metaText->setText(appName + " v" + version + " · 已运行 " + uptimeText);
                (void)protoText;
            });
    });
}
// ============ 文件 ============

namespace {

class FileBrowser : public std::enable_shared_from_this<FileBrowser> {
public:
    explicit FileBrowser(ShellCtx& ctx) : ctx_(ctx) {}

    /** 取当前会话共用的浏览器实例（切页保留共享/路径，避免重建后丢状态） */
    static std::shared_ptr<FileBrowser> GetOrCreate(ShellCtx& ctx) {
        auto browser = std::static_pointer_cast<FileBrowser>(ctx.filesKeep);
        if (!browser) {
            browser = std::make_shared<FileBrowser>(ctx);
            ctx.filesKeep = browser;
        }
        return browser;
    }

    std::shared_ptr<Element> Build() {
        auto page = std::make_shared<StackPanel>();
        page->setOrientation(Orientation::Vertical);
        page->setSpacing(12);
        page->setMargin(Thickness(24.0f));

        // ---- drive-head：位置（左）+ 操作（右）----
        auto head = std::make_shared<Grid>();
        head->columns({GridLength::Star(1), GridLength::Auto});
        head->setColumnSpacing(12);

        auto title = std::make_shared<StackPanel>();
        title->setOrientation(Orientation::Horizontal);
        title->setSpacing(10);
        rootGlyph_ = std::make_shared<FontIcon>();
        rootGlyph_->setGlyph("\uE8B7");
        rootGlyph_->setFontSize(20);
        title->add(rootGlyph_);
        locBox_ = std::make_shared<ComboBox>();
        locBox_->setWidth(220);
        suppressLoc_ = true;
        locBox_->SelectionChanged += [this](Object&, EventArgs&) {
            if (suppressLoc_) return;
            const int idx = locBox_ ? locBox_->selectedIndex() : -1;
            if (idx < 0) return;
            if (static_cast<size_t>(idx) >= roots_.size()) {
                // 最后一项：收藏夹
                favMode_ = true;
                path_.clear();
                selected_.clear();
                Load();
                return;
            }
            const std::string key = roots_[static_cast<size_t>(idx)].key;
            const bool wasFav = favMode_;
            favMode_ = false;
            if (!wasFav && key == share_ && path_.empty()) return;
            share_ = key;
            path_.clear();
            selected_.clear();
            pendingDelete_.clear();
            Load();
        };
        title->add(locBox_);
        kindLabel_ = MakeMuted("", 12);
        kindLabel_->setVerticalAlignment(VerticalAlignment::Center);
        title->add(kindLabel_);
        Grid::setColumn(title.get(), 0);
        head->add(std::static_pointer_cast<Element>(title));

        auto actions = std::make_shared<StackPanel>();
        actions->setOrientation(Orientation::Horizontal);
        actions->setSpacing(6);
        headActions_ = actions;
        upBox_ = std::make_shared<TextBox>();
        upBox_->setPlaceholderText("本地上传文件路径");
        upBox_->setWidth(190);
        actions->add(upBox_);
        actions->add(MakeBtn("上传", [this] { Upload(); }));
        mkBox_ = std::make_shared<TextBox>();
        mkBox_->setPlaceholderText("新建文件夹名");
        mkBox_->setWidth(120);
        actions->add(mkBox_);
        actions->add(MakeBtn("＋ 新建文件夹", [this] { Mkdir(); }));
        auto reindexBtn = MakeBtn("重建索引", [this] {
            if (ctx_.role != "admin") {
                SetStatus(status_, "仅管理员可重建索引", true);
                return;
            }
            const std::string share = share_;
            auto ok = std::make_shared<bool>(false);
            auto err = std::make_shared<std::string>();
            SetStatus(status_, "正在重建索引…");
            ShellCtx::RunAsync([this, share, ok, err] {
                lrd::LinasApi api = ctx_.api();
                *ok = api.fsReindex(share, *err);
            }, [this, self = shared_from_this(), ok, err] {
                if (*ok) SetStatus(status_, "索引重建完成");
                else SetStatus(status_, "重建索引失败：" + *err, true);
            });
        });
        actions->add(reindexBtn);
        Grid::setColumn(actions.get(), 1);
        head->add(std::static_pointer_cast<Element>(actions));
        page->add(std::static_pointer_cast<Element>(head));

        // ---- drive-bar：上一级 + 面包屑（左）/ 搜索 + 排序 + 刷新（右）----
        auto bar = std::make_shared<Grid>();
        bar->columns({GridLength::Auto, GridLength::Star(1), GridLength::Auto});
        bar->setColumnSpacing(8);
        upBtn_ = MakeBtn("↑", [this] { GoUp(); });
        upBtn_->setWidth(40);
        upBtn_->setHeight(30);
        Grid::setColumn(upBtn_.get(), 0);
        bar->add(upBtn_);

        crumbs_ = std::make_shared<StackPanel>();
        crumbs_->setOrientation(Orientation::Horizontal);
        crumbs_->setSpacing(2);
        crumbs_->setVerticalAlignment(VerticalAlignment::Center);
        Grid::setColumn(crumbs_.get(), 1);
        bar->add(crumbs_);

        auto tools = std::make_shared<StackPanel>();
        tools->setOrientation(Orientation::Horizontal);
        tools->setSpacing(6);
        searchBox_ = std::make_shared<TextBox>();
        searchBox_->setPlaceholderText("搜索文件名");
        searchBox_->setWidth(160);
        searchBox_->KeyDown += [this](Object&, KeyEventArgs& e) {
            if (e.key() != xamlui::Key::Return) return;
            if (searchBox_->text().empty()) Load();
            else Search();
        };
        tools->add(searchBox_);
        tools->add(MakeBtn("搜索", [this] {
            if (searchBox_ && searchBox_->text().empty()) Load();
            else Search();
        }));
        sortBox_ = std::make_shared<ComboBox>();
        sortBox_->setWidth(110);
        for (const char* s : {"名称 ↑", "名称 ↓", "时间 ↓", "时间 ↑", "大小 ↓", "大小 ↑"})
            sortBox_->addItem(s);
        sortBox_->setSelectedIndex(0);
        sortBox_->SelectionChanged += [this](Object&, EventArgs&) { Load(); };
        tools->add(sortBox_);
        viewBtn_ = MakeBtn("网格", [this] {
            view_ = view_ == "list" ? "grid" : "list";
            if (viewBtn_)
                viewBtn_->setContent(std::make_shared<String>(
                    view_ == "list" ? "网格" : "列表"));
            RenderCurrent();
        });
        viewBtn_->setToolTip("切换列表/网格视图");
        tools->add(viewBtn_);
        refreshBtn_ = MakeBtn("刷新", [this] { Load(); });
        tools->add(refreshBtn_);
        Grid::setColumn(tools.get(), 2);
        bar->add(tools);
        page->add(std::static_pointer_cast<Element>(bar));

        // ---- 状态行 ----
        status_ = std::make_shared<TextBlock>("加载中…");
        status_->setFontSize(12);
        status_->setForeground(Color::fromRgb(0x5F6368));
        page->add(status_);

        // ---- 批量操作条 ----
        batchBar_ = std::make_shared<StackPanel>();
        batchBar_->setOrientation(Orientation::Horizontal);
        batchBar_->setSpacing(8);
        batchInfo_ = MakeMuted("已选 0 项", 12);
        batchInfo_->setVerticalAlignment(VerticalAlignment::Center);
        batchBar_->add(std::static_pointer_cast<Element>(batchInfo_));
        batchBar_->add(std::static_pointer_cast<Element>(
            MakeBtn("下载", [this] { BatchDownload(); })));
        batchBar_->add(std::static_pointer_cast<Element>(
            MakeBtn("收藏", [this] { BatchFavorite(); })));
        batchBar_->add(std::static_pointer_cast<Element>(
            MakeBtn("取消选择", [this] { ClearSelection(); })));
        batchBar_->setVisibility(Visibility::Collapsed);
        page->add(std::static_pointer_cast<Element>(batchBar_));

        // ---- 表头（与数据行同样的内边距，保证列对齐）----
        {
            auto headerBorder = std::make_shared<Border>();
            headerBorder->setPadding(Thickness(12.0f, 6.0f, 12.0f, 6.0f));
            selAllBox_ = MakeBtn("☐", [this] {
                if (selected_.size() == entries_.size() && !entries_.empty())
                    SelectAll(false);
                else
                    SelectAll(true);
            });
            selAllBox_->setWidth(28);
            selAllBox_->setHeight(26);
            selAllBox_->setPadding(Thickness(2.0f, 0.0f, 2.0f, 0.0f));
            selAllBox_->setToolTip("全选 / 全不选");
            headerBorder->setChild(std::static_pointer_cast<Element>(MakeRowGrid(
                {selAllBox_,
                 MakeMuted("名称", 12),
                 MakeFixedText("大小", 90, 12, Color::fromRgb(0x9CA3AF)),
                 MakeFixedText("修改时间", 150, 12, Color::fromRgb(0x9CA3AF)),
                 MakeFixedText("操作", 360, 12, Color::fromRgb(0x9CA3AF))})));
            headerBorder_ = headerBorder;
            page->add(std::static_pointer_cast<Element>(headerBorder));
        }

        list_ = std::make_shared<StackPanel>();
        list_->setOrientation(Orientation::Vertical);
        list_->setSpacing(2);
        auto scroll = std::make_shared<ScrollViewer>();
        scroll->setVerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        scroll->setHeight(430);
        scroll->setContent(std::static_pointer_cast<Element>(list_));
        page->add(scroll);

        dlStatus_ = MakeMuted("", 12);
        page->add(dlStatus_);

        LoadRoots();
        return std::static_pointer_cast<Element>(page);
    }

    /** 表格行：选择 28 / 名称 * / 大小 90 / 修改时间 150 / 操作 360 */
    static std::shared_ptr<Grid> MakeRowGrid(
        std::initializer_list<std::shared_ptr<Element>> cells) {
        auto grid = std::make_shared<Grid>();
        grid->columns({GridLength::Pixel(28), GridLength::Star(1),
                       GridLength::Pixel(90), GridLength::Pixel(150),
                       GridLength::Pixel(360)});
        grid->setColumnSpacing(8);
        int col = 0;
        for (const auto& cell : cells) {
            if (!cell) continue;
            Grid::setColumn(cell.get(), col);
            grid->add(cell);
            ++col;
        }
        return grid;
    }

    std::string SortValue() const {
        static const char* kSorts[] = {"name_asc", "name_desc", "mtime_desc",
                                       "mtime_asc", "size_desc", "size_asc"};
        int idx = sortBox_ ? sortBox_->selectedIndex() : 0;
        if (idx < 0 || idx > 5) idx = 0;
        return kSorts[idx];
    }

    /** 位置下拉 + 面包屑 + 标题栏副标题 */
    void UpdateHead() {
        const lrd::LinasApi::FileRoot* cur = nullptr;
        for (const auto& r : roots_)
            if (r.key == share_) cur = &r;
        if (rootGlyph_)
            rootGlyph_->setGlyph(favMode_ ? "\uE734"
                                : (cur != nullptr && cur->kind == "private"
                                       ? "\uE72E" : "\uE8B7"));
        if (kindLabel_) {
            std::string sub;
            if (favMode_) sub = "我的收藏与本地文件";
            else if (share_ == "@private" && path_ == "@trash") sub = "回收站";
            else if (cur != nullptr)
                sub = cur->kind == "private" ? "我的网盘"
                    : (cur->kind.empty() ? "" : "本地文件夹");
            kindLabel_->setText(sub);
        }
        if (locBox_ && locBox_->itemCount() != roots_.size() + 1) {
            suppressLoc_ = true;
            locBox_->clearItems();
            for (const auto& r : roots_) {
                const std::string label = r.label.empty() ? r.key : r.label;
                locBox_->addItem(label);
            }
            locBox_->addItem("收藏夹");
            suppressLoc_ = false;
        }
        if (locBox_) {
            suppressLoc_ = true;
            if (favMode_) {
                locBox_->setSelectedIndex(static_cast<int>(roots_.size()));
            } else {
                for (size_t i = 0; i < roots_.size(); ++i)
                    if (roots_[i].key == share_)
                        locBox_->setSelectedIndex(static_cast<int>(i));
            }
            suppressLoc_ = false;
        }
        if (headActions_)
            headActions_->setVisibility((favMode_ || IsTrash()) ? Visibility::Collapsed
                                                               : Visibility::Visible);
        if (viewBtn_)
            viewBtn_->setVisibility((favMode_ || IsTrash()) ? Visibility::Collapsed
                                                            : Visibility::Visible);
        if (!crumbs_) return;
        crumbs_->clear();
        const std::string rootLabel =
            cur == nullptr || cur->label.empty() ? share_ : cur->label;
        auto addCrumb = [this](const std::string& text, const std::string& target) {
            auto btn = MakeBtn(RowText(text, 18), [this, target] {
                if (target == path_) return;
                path_ = target;
                pendingDelete_.clear();
                selected_.clear();
                Load();
            });
            btn->setHeight(26);
            crumbs_->add(btn);
        };
        if (favMode_) {
            crumbs_->add(std::static_pointer_cast<Element>(MakeText("收藏夹", 13)));
            return;
        }
        addCrumb(rootLabel, "");
        std::string acc;
        size_t pos = 0;
        while (pos <= path_.size()) {
            const size_t slash = path_.find('/', pos);
            const std::string seg = slash == std::string::npos
                                        ? path_.substr(pos)
                                        : path_.substr(pos, slash - pos);
            if (!seg.empty()) {
                acc = acc.empty() ? seg : acc + "/" + seg;
                crumbs_->add(MakeMuted("›", 12));
                addCrumb(seg == "@trash" ? std::string("回收站") : seg, acc);
            }
            if (slash == std::string::npos) break;
            pos = slash + 1;
        }
    }

    bool IsTrash() const { return share_ == "@private" && path_ == "@trash"; }

    bool IsFavorite(const std::string& share, const std::string& rel) const {
        return favorites_.count(share + "|" + rel) != 0;
    }

    std::shared_ptr<StackPanel> MakeNameCell(const lrd::LinasApi::FileEntry& e,
                                             const std::string& share) {
        auto cell = std::make_shared<StackPanel>();
        cell->setOrientation(Orientation::Horizontal);
        cell->setSpacing(6);
        auto icon = std::make_shared<FontIcon>();
        icon->setGlyph(e.isDir ? "\uE8B7" : "\uE8A5");
        icon->setFontSize(14);
        cell->add(icon);
        if (IsFavorite(share, e.path)) {
            auto star = MakeText("★", 12, Color::fromRgb(0xF59E0B));
            cell->add(std::static_pointer_cast<Element>(star));
        }
        auto name = MakeText(e.name, 13);
        name->setWidth(210);   // 与 web 表格一致：超长省略，不侵入下一列
        name->setTextWrapping(render::TextWrapping::NoWrap);
        name->setTextTrimming(render::TextTrimming::CharacterEllipsis);
        cell->add(name);
        return cell;
    }

    std::shared_ptr<StackPanel> MakeActsCell(const lrd::LinasApi::FileEntry& e,
                                             const std::string& share) {
        auto cell = std::make_shared<StackPanel>();
        cell->setOrientation(Orientation::Horizontal);
        cell->setSpacing(4);
        if (e.isDir) {
            cell->add(MakeBtn("打开", [this, e] { OpenDirPath(e.path); }));
            cell->add(MakeBtn("下载", [this, e, share] { DownloadZip(e.name, share, e.path); }));
        } else {
            cell->add(MakeBtn("下载", [this, e, share] { Download(e, share); }));
        }
        cell->add(MakeBtn("详情", [this, e, share] { ShowDetail(e.name, e.path, share); }));
        const bool fav = IsFavorite(share, e.path);
        cell->add(MakeBtn(fav ? "取消" : "收藏", [this, e, share, fav] {
            ToggleFavorite(share, e.path, !fav);
        }));
        if (writable_ && !IsTrash()) {
            cell->add(MakeBtn("重命名", [this, e, share, cell] {
                BeginRename(e, share, cell);
            }));
            cell->add(MakeBtn("删除", [this, e, share] { Delete(e, share); }));
        }
        return cell;
    }

    void OpenDirPath(const std::string& rel) {
        favMode_ = false;
        path_ = rel;
        pendingDelete_.clear();
        selected_.clear();
        Load();
    }

    void ToggleFavorite(const std::string& share, const std::string& rel, bool fav) {
        auto ok = std::make_shared<bool>(false);
        auto err = std::make_shared<std::string>();
        SetStatus(dlStatus_, fav ? "收藏中…" : "取消收藏中…");
        ShellCtx::RunAsync([this, share, rel, fav, ok, err] {
            lrd::LinasApi api = ctx_.api();
            std::vector<std::string> tags;
            *ok = api.fileFavorite(share, rel, fav, tags, *err);
        }, [this, self = shared_from_this(), share, rel, fav, ok, err] {
            if (!*ok) {
                SetStatus(dlStatus_, "收藏操作失败：" + *err, true);
                return;
            }
            if (fav) favorites_.insert(share + "|" + rel);
            else favorites_.erase(share + "|" + rel);
            SetStatus(dlStatus_, fav ? "已收藏：" + rel : "已取消收藏：" + rel);
            Load();
        });
    }

    void RenderRoots() {
        UpdateHead();
    }

    void LoadRoots() {
        SetStatus(status_, "读取位置…");
        ShellCtx::RunAsync([this, self = shared_from_this()] {
            lrd::LinasApi api = ctx_.api();
            api.fileRoots(roots_);
        }, [this, self = shared_from_this()] {
            if (roots_.empty()) {
                SetStatus(status_, "没有可用位置（或读取位置失败）", true);
                return;
            }
            bool found = false;
            for (const auto& r : roots_) found = found || r.key == share_;
            if (!found) {
                share_ = roots_.front().key;
                path_.clear();
            }
            Load();
        });
    }

    void Load() {
        if (favMode_) {
            LoadFavorites();
            return;
        }
        if (IsTrash()) {
            LoadTrash();
            return;
        }
        SetStatus(status_, "加载中…");
        if (share_.empty()) {
            SetStatus(status_, "没有可用位置");
            list_->clear();
            return;
        }
        auto entries = std::make_shared<std::vector<lrd::LinasApi::FileEntry>>();
        auto writable = std::make_shared<bool>(false);
        auto err = std::make_shared<std::string>();
        auto favs = std::make_shared<std::vector<lrd::LinasApi::FileFavorite>>();
        const std::string share = share_, rel = path_;
        const std::string sort = SortValue();
        ShellCtx::RunAsync(
            [this, entries, writable, err, favs, share, rel, sort,
             self = shared_from_this()] {
                lrd::LinasApi api = ctx_.api();
                api.fileList(share, rel, *entries, *writable, *err, sort);
                if (err->empty()) {
                    std::string fe;
                    api.fileFavorites(*favs, fe);
                }
            },
            [this, entries, writable, err, favs, share, rel,
             self = shared_from_this()] {
                if (share != share_ || rel != path_ || favMode_) return;
                entries_ = *entries;
                writable_ = *writable;
                err_ = *err;
                favorites_.clear();
                for (const auto& f : *favs)
                    favorites_.insert(f.root + "|" + f.path);
                const std::string key = share + "|" + rel;
                if (selKey_ != key) {
                    selected_.clear();
                    selKey_ = key;
                }
                UpdateHead();
                RenderCurrent();
            });
    }

    void RenderCurrent() {
        if (!list_) return;
        UpdateHead();
        if (headerBorder_)
            headerBorder_->setVisibility(view_ == "list" ? Visibility::Visible
                                                         : Visibility::Collapsed);
        list_->clear();
        rowChecks_.clear();
        if (!err_.empty()) {
            SetStatus(status_, err_, true);
            list_->add(MakeMuted(err_, 13));
            UpdateBatchBar();
            return;
        }
        if (view_ == "grid") {
            SetStatus(status_, std::to_string(entries_.size()) + " 项" +
                                    (writable_ ? " · 可写" : " · 只读"));
            RenderGrid();
            UpdateBatchBar();
            return;
        }
        SetStatus(status_, std::to_string(entries_.size()) + " 项" +
                                (writable_ ? " · 可写" : " · 只读"));
        if (entries_.empty() && !(share_ == "@private" && path_.empty())) {
            list_->add(MakeMuted(
                "这里还是空的" +
                    std::string(writable_ ? "，点右上角「上传」添加文件" : "（只读位置）"),
                13));
            UpdateBatchBar();
            return;
        }
        if (share_ == "@private" && path_.empty()) {
            auto trashName = std::make_shared<StackPanel>();
            trashName->setOrientation(Orientation::Horizontal);
            trashName->setSpacing(6);
            auto ticon = std::make_shared<FontIcon>();
            ticon->setGlyph("\uE74D");
            ticon->setFontSize(14);
            trashName->add(std::static_pointer_cast<Element>(ticon));
            trashName->add(std::static_pointer_cast<Element>(MakeText("回收站", 13)));
            auto trashGrid = MakeRowGrid({
                MakeFixedText("", 28, 12),
                trashName,
                MakeFixedText("—", 90, 13, Color::fromRgb(0x5F6368)),
                MakeFixedText("—", 150, 13, Color::fromRgb(0x5F6368)),
                MakeBtn("打开", [this] { OpenDirPath("@trash"); })});
            auto trashBorder = std::make_shared<Border>();
            trashBorder->setBackground(Color::fromRgb(0xFFFFFF));
            trashBorder->setPadding(Thickness(12.0f, 6.0f, 12.0f, 6.0f));
            trashBorder->setCornerRadius(6.0f);
            trashBorder->setChild(std::static_pointer_cast<Element>(trashGrid));
            list_->add(std::static_pointer_cast<Element>(trashBorder));
        }
        const std::string share = share_;
        for (const auto& e : entries_) {
            const std::string rel = e.path;
            const bool checked = selected_.count(rel) != 0;
            auto cb = MakeBtn(checked ? "☑" : "☐", [] {});
            cb->setWidth(28);
            cb->setHeight(26);
            cb->setPadding(Thickness(2.0f, 0.0f, 2.0f, 0.0f));
            cb->Click += [this, rel, weak = std::weak_ptr<Button>(cb)](
                             Object&, EventArgs&) {
                if (selected_.count(rel) != 0) {
                    selected_.erase(rel);
                    if (auto b = weak.lock())
                        b->setContent(std::make_shared<String>("☐"));
                } else {
                    selected_.insert(rel);
                    if (auto b = weak.lock())
                        b->setContent(std::make_shared<String>("☑"));
                }
                UpdateBatchBar();
            };
            rowChecks_.push_back({rel, cb});
            auto grid = MakeRowGrid({
                cb,
                MakeNameCell(e, share),
                MakeFixedText(e.isDir ? "—" : HumanSize(e.size), 90, 13,
                              Color::fromRgb(0x5F6368)),
                MakeFixedText(TimeStr(e.mtime), 150, 13, Color::fromRgb(0x5F6368)),
                MakeActsCell(e, share)});
            auto border = std::make_shared<Border>();
            border->setBackground(Color::fromRgb(0xFFFFFF));
            border->setPadding(Thickness(12.0f, 6.0f, 12.0f, 6.0f));
            border->setCornerRadius(6.0f);
            border->setChild(std::static_pointer_cast<Element>(grid));
            list_->add(std::static_pointer_cast<Element>(border));
        }
        UpdateBatchBar();
    }

    void RenderGrid() {
        auto grid = std::make_shared<Grid>();
        constexpr int kCols = 5;
        const int totalCards =
            static_cast<int>(entries_.size()) +
            ((share_ == "@private" && path_.empty()) ? 1 : 0);
        const int rows = (totalCards + kCols - 1) / kCols;
        for (int c = 0; c < kCols; ++c)
            grid->columnDefinitions().push_back({GridLength::Pixel(164)});
        for (int r = 0; r < rows; ++r)
            grid->rowDefinitions().push_back({GridLength::Pixel(160)});
        grid->setColumnSpacing(8);
        grid->setRowSpacing(8);
        int cell = 0;
        auto addCard = [&](const std::string& name, const std::string& sub,
                           const std::string& glyph, std::function<void()> onClick) {
            auto card = std::make_shared<StackPanel>();
            card->setOrientation(Orientation::Vertical);
            card->setSpacing(3);
            card->setWidth(156);
            auto frame = std::make_shared<Border>();
            frame->setWidth(156);
            frame->setHeight(105);
            frame->setCornerRadius(8.0f);
            frame->setBackground(Color::fromRgb(0xF3F4F6));
            auto icon = std::make_shared<FontIcon>();
            icon->setGlyph(glyph);
            icon->setFontSize(38);
            icon->setHorizontalAlignment(HorizontalAlignment::Center);
            icon->setVerticalAlignment(VerticalAlignment::Center);
            frame->setChild(std::static_pointer_cast<Element>(icon));
            card->add(std::static_pointer_cast<Element>(frame));
            auto cap = MakeText(name, 12);
            cap->setWidth(156);
            cap->setTextWrapping(render::TextWrapping::NoWrap);
            cap->setTextTrimming(render::TextTrimming::CharacterEllipsis);
            card->add(std::static_pointer_cast<Element>(cap));
            auto meta = MakeMuted(sub, 10);
            meta->setWidth(156);
            card->add(std::static_pointer_cast<Element>(meta));
            card->MouseDown += [onClick](Object&, MouseEventArgs&) { onClick(); };
            Grid::setColumn(card.get(), cell % kCols);
            Grid::setRow(card.get(), cell / kCols);
            grid->add(std::static_pointer_cast<Element>(card));
            ++cell;
        };
        if (share_ == "@private" && path_.empty()) {
            addCard("回收站", "已删除的文件与文件夹", "\uE74D",
                    [this] { OpenDirPath("@trash"); });
        }
        const std::string share = share_;
        for (const auto& e : entries_) {
            const std::string name = e.name;
            const std::string path = e.path;
            if (e.isDir) {
                addCard(name, "目录", "\uE8B7",
                        [this, path] { OpenDirPath(path); });
            } else {
                addCard(name, HumanSize(e.size), "\uE8A5",
                        [this, name, path, share] { ShowDetail(name, path, share); });
            }
        }
        list_->add(std::static_pointer_cast<Element>(grid));
    }

    void ClearSelection() {
        selected_.clear();
        for (auto& item : rowChecks_)
            if (auto cb = item.second.lock())
                cb->setContent(std::make_shared<String>("☐"));
        if (selAllBox_)
            selAllBox_->setContent(std::make_shared<String>("☐"));
        UpdateBatchBar();
    }

    void SelectAll(bool on) {
        selected_.clear();
        if (on) {
            for (const auto& e : entries_) selected_.insert(e.path);
        }
        for (auto& item : rowChecks_) {
            if (auto cb = item.second.lock())
                cb->setContent(std::make_shared<String>(on ? "☑" : "☐"));
        }
        UpdateBatchBar();
    }

    void UpdateBatchBar() {
        const size_t count = selected_.size();
        const bool show = count > 0 && view_ == "list" && !favMode_ && !IsTrash();
        if (batchBar_) {
            batchBar_->setVisibility(show ? Visibility::Visible : Visibility::Collapsed);
        }
        if (batchInfo_)
            batchInfo_->setText("已选 " + std::to_string(count) + " 项");
        if (selAllBox_ && !entries_.empty() && view_ == "list" && !favMode_ &&
            !IsTrash()) {
            selAllBox_->setContent(std::make_shared<String>(
                count == entries_.size() ? "☑" : "☐"));
        }
    }

    void BatchDownload() {
        if (selected_.empty()) return;
        const std::string share = share_;
        const std::string dir = HomeDir() + "/Downloads";
        lrd::MakeDirsUtf8(dir);
        struct Job {
            std::string rel, name;
            bool isDir = false;
        };
        auto jobs = std::make_shared<std::vector<Job>>();
        for (const auto& e : entries_) {
            if (selected_.count(e.path) != 0)
                jobs->push_back({e.path, e.name, e.isDir});
        }
        if (jobs->empty()) return;
        SetStatus(dlStatus_, "批量下载 " + std::to_string(jobs->size()) + " 项…");
        auto okCount = std::make_shared<int>(0);
        auto err = std::make_shared<std::string>();
        ShellCtx::RunAsync(
            [this, jobs, share, dir, okCount, err] {
                lrd::LinasApi api = ctx_.api();
                for (const auto& job : *jobs) {
                    const std::string save = UniqueSavePath(
                        dir, job.isDir ? job.name + ".zip" : job.name);
                    size_t size = 0;
                    std::string e;
                    const bool ok = job.isDir
                        ? api.fileZipDownload(share, job.rel, save, &size, e)
                        : api.fileDownload(share, job.rel, save, &size, e);
                    if (ok) ++*okCount;
                    else *err += (err->empty() ? "" : "；") + job.rel + "：" + e;
                }
            },
            [this, okCount, err, jobs, dir] {
                if (err->empty()) {
                    SetStatus(dlStatus_, "批量下载完成 " + std::to_string(*okCount) +
                                              " 项 → " + dir);
                } else {
                    SetStatus(dlStatus_, "批量下载完成 " + std::to_string(*okCount) +
                                              " / " + std::to_string(jobs->size()) +
                                              " 项；失败：" + *err, true);
                }
            });
    }

    void BatchFavorite() {
        if (selected_.empty()) return;
        const std::string share = share_;
        auto paths = std::make_shared<std::vector<std::string>>(selected_.begin(),
                                                                selected_.end());
        auto okCount = std::make_shared<int>(0);
        SetStatus(dlStatus_, "批量收藏 " + std::to_string(paths->size()) + " 项…");
        ShellCtx::RunAsync(
            [this, paths, share, okCount] {
                lrd::LinasApi api = ctx_.api();
                std::vector<std::string> tags;
                for (const auto& rel : *paths) {
                    std::string e;
                    if (api.fileFavorite(share, rel, true, tags, e)) ++*okCount;
                }
            },
            [this, okCount, self = shared_from_this(), paths] {
                SetStatus(dlStatus_, "已收藏 " + std::to_string(*okCount) + " / " +
                                          std::to_string(paths->size()) + " 项");
                ClearSelection();
                Load();
            });
    }

    void LoadFavorites() {
        SetStatus(status_, "读取收藏夹…");
        auto favs = std::make_shared<std::vector<lrd::LinasApi::FileFavorite>>();
        auto err = std::make_shared<std::string>();
        ShellCtx::RunAsync(
            [this, favs, err, self = shared_from_this()] {
                lrd::LinasApi api = ctx_.api();
                api.fileFavorites(*favs, *err);
            },
            [this, favs, err, self = shared_from_this()] {
                if (!favMode_) return;
                favEntries_ = *favs;
                favErr_ = *err;
                RenderFavorites();
            });
    }

    std::string ShareKeyOf(const std::string& root) const {
        for (const auto& r : roots_)
            if (r.key == root) return r.key;
        if (root.rfind("mount:", 0) == 0) return root;
        return root.empty() ? std::string("@private") : root;
    }

    void RenderFavorites() {
        UpdateHead();
        if (headerBorder_)
            headerBorder_->setVisibility(Visibility::Collapsed);
        if (batchBar_) batchBar_->setVisibility(Visibility::Collapsed);
        list_->clear();
        if (!favErr_.empty()) {
            SetStatus(status_, favErr_, true);
            list_->add(MakeMuted(favErr_, 13));
            return;
        }
        SetStatus(status_, "收藏夹 · " + std::to_string(favEntries_.size()) + " 项");
        if (favEntries_.empty()) {
            list_->add(MakeMuted("还没有收藏任何文件", 13));
            return;
        }
        for (const auto& f : favEntries_) {
            const std::string shareKey = ShareKeyOf(f.root);
            auto nameCell = std::make_shared<StackPanel>();
            nameCell->setOrientation(Orientation::Vertical);
            nameCell->setSpacing(2);
            auto nameRow = std::make_shared<StackPanel>();
            nameRow->setOrientation(Orientation::Horizontal);
            nameRow->setSpacing(6);
            auto icon = std::make_shared<FontIcon>();
            icon->setGlyph(f.isDir ? "\uE8B7" : "\uE8A5");
            icon->setFontSize(14);
            nameRow->add(std::static_pointer_cast<Element>(icon));
            nameRow->add(std::static_pointer_cast<Element>(
                MakeText(f.name.empty() ? f.path : f.name, 13)));
            nameCell->add(std::static_pointer_cast<Element>(nameRow));
            std::string loc = shareKey + " / " + f.path;
            if (!f.tags.empty()) {
                loc += "　标签：" ;
                for (size_t i = 0; i < f.tags.size(); ++i)
                    loc += (i == 0 ? "" : " / ") + f.tags[i];
            }
            nameCell->add(std::static_pointer_cast<Element>(MakeMuted(loc, 11)));
            auto acts = std::make_shared<StackPanel>();
            acts->setOrientation(Orientation::Horizontal);
            acts->setSpacing(4);
            if (f.isDir) {
                acts->add(MakeBtn("打开", [this, shareKey, path = f.path] {
                    favMode_ = false;
                    share_ = shareKey;
                    path_ = path;
                    selected_.clear();
                    Load();
                }));
            } else {
                lrd::LinasApi::FileEntry entry;
                entry.name = f.name;
                entry.path = f.path;
                entry.isDir = false;
                entry.size = f.size;
                acts->add(MakeBtn("下载", [this, entry, shareKey] {
                    Download(entry, shareKey);
                }));
            }
            acts->add(MakeBtn("详情", [this, f, shareKey] {
                ShowDetail(f.name, f.path, shareKey);
            }));
            acts->add(MakeBtn("取消收藏", [this, f, shareKey] {
                ToggleFavorite(shareKey, f.path, false);
            }));
            auto grid = MakeRowGrid({
                MakeFixedText("", 28, 12),
                nameCell,
                MakeFixedText(f.isDir ? "—" : HumanSize(f.size), 90, 13,
                              Color::fromRgb(0x5F6368)),
                MakeFixedText(TimeStr(f.mtime), 150, 13, Color::fromRgb(0x5F6368)),
                acts});
            auto border = std::make_shared<Border>();
            border->setBackground(Color::fromRgb(0xFFFFFF));
            border->setPadding(Thickness(12.0f, 6.0f, 12.0f, 6.0f));
            border->setCornerRadius(6.0f);
            border->setChild(std::static_pointer_cast<Element>(grid));
            list_->add(std::static_pointer_cast<Element>(border));
        }
    }

    void LoadTrash() {
        SetStatus(status_, "读取回收站…");
        auto rows = std::make_shared<std::vector<std::map<std::string, std::string>>>();
        auto enabled = std::make_shared<bool>(true);
        ShellCtx::RunAsync(
            [this, rows, enabled, self = shared_from_this()] {
                lrd::LinasApi api = ctx_.api();
                api.trashRows(*rows, *enabled);
            },
            [this, rows, enabled, self = shared_from_this()] {
                if (!IsTrash()) return;
                trashRows_ = *rows;
                trashEnabled_ = *enabled;
                RenderTrash();
            });
    }

    void RenderTrash() {
        UpdateHead();
        if (headerBorder_)
            headerBorder_->setVisibility(Visibility::Collapsed);
        if (batchBar_) batchBar_->setVisibility(Visibility::Collapsed);
        list_->clear();
        if (!trashEnabled_) {
            SetStatus(status_, "回收站未启用", true);
            list_->add(MakeMuted("回收站功能未启用", 13));
            return;
        }
        SetStatus(status_, "回收站 · " + std::to_string(trashRows_.size()) + " 项");
        if (trashRows_.empty()) {
            list_->add(MakeMuted("回收站为空", 13));
            return;
        }
        for (const auto& row : trashRows_) {
            const std::string share = row.count("share") && !row.at("share").empty()
                                          ? row.at("share") : std::string("@private");
            const std::string id = row.count("id") ? row.at("id") : "";
            const std::string path = row.count("path") ? row.at("path") : "";
            const bool isDir = row.count("isDir") && row.at("isDir") == "true";
            long long size = 0;
            if (row.count("size")) size = std::atoll(row.at("size").c_str());
            const std::string ts = row.count("ts") ? row.at("ts") : "";
            auto line = std::make_shared<StackPanel>();
            line->setOrientation(Orientation::Horizontal);
            line->setSpacing(12);
            auto pathCell = MakeText(path, 13);
            pathCell->setWidth(360);
            pathCell->setTextWrapping(render::TextWrapping::NoWrap);
            pathCell->setTextTrimming(render::TextTrimming::CharacterEllipsis);
            line->add(std::static_pointer_cast<Element>(pathCell));
            line->add(MakeFixedText(isDir ? "目录" : "文件", 60, 12,
                                    Color::fromRgb(0x5F6368)));
            line->add(MakeFixedText(isDir ? "—" : HumanSize(size), 90, 12,
                                    Color::fromRgb(0x5F6368)));
            line->add(MakeFixedText(ts.empty() ? "—" : ts, 150, 12,
                                    Color::fromRgb(0x5F6368)));
            if (!id.empty()) {
                line->add(MakeBtn("还原", [this, share, id] {
                    ShellCtx::RunAsync([this, share, id] {
                        lrd::LinasApi api = ctx_.api();
                        std::string e;
                        api.trashRestore(share, id, e);
                    }, [this, self = shared_from_this()] { Load(); });
                }));
                line->add(MakeBtn("彻底删除", [this, share, id] {
                    ShellCtx::RunAsync([this, share, id] {
                        lrd::LinasApi api = ctx_.api();
                        std::string e;
                        api.trashPurgeOne(share, id, e);
                    }, [this, self = shared_from_this()] { Load(); });
                }));
            }
            list_->add(MakeRow(line));
        }
    }

    void ShowDetail(const std::string& name, const std::string& rel,
                    const std::string& share) {
        auto detail = std::make_shared<lrd::LinasApi::FileDetail>();
        auto err = std::make_shared<std::string>();
        ShellCtx::RunAsync(
            [this, detail, err, share, rel] {
                lrd::LinasApi api = ctx_.api();
                api.fileDetail(share, rel, *detail, *err);
            },
            [this, detail, err, name, rel, share,
             self = shared_from_this()] {
                if (!ctx_.window) return;
                auto rootGrid = std::dynamic_pointer_cast<Grid>(
                    ctx_.window->content());
                if (!rootGrid) return;
                auto overlay = std::make_shared<Grid>();
                overlay->setBackground(Color::fromArgb(0x8C000000));
                Grid::setColumnSpan(overlay.get(), 2);
                auto card = std::make_shared<Border>();
                card->setBackground(Color::fromRgb(0xFFFFFF));
                card->setCornerRadius(12.0f);
                card->setPadding(Thickness(18.0f));
                card->setMinWidth(520.0f);
                card->setMaxWidth(680.0f);
                card->setHorizontalAlignment(HorizontalAlignment::Center);
                card->setVerticalAlignment(VerticalAlignment::Center);
                auto stack = std::make_shared<StackPanel>();
                stack->setOrientation(Orientation::Vertical);
                stack->setSpacing(8);
                auto head = std::make_shared<Grid>();
                head->columns({GridLength::Star(1), GridLength::Auto});
                auto title = MakeText(
                    detail->name.empty() ? name : detail->name, 17);
                Grid::setColumn(title.get(), 0);
                head->add(std::static_pointer_cast<Element>(title));
                std::weak_ptr<Grid> weakOverlay = overlay;
                auto close = MakeBtn("✕", [this, weakOverlay] {
                    if (auto ov = weakOverlay.lock()) {
                        if (auto root = std::dynamic_pointer_cast<Grid>(
                                ctx_.window ? ctx_.window->content() : nullptr))
                            root->remove(ov.get());
                    }
                });
                Grid::setColumn(close.get(), 1);
                head->add(std::static_pointer_cast<Element>(close));
                stack->add(std::static_pointer_cast<Element>(head));
                if (!err->empty()) {
                    stack->add(std::static_pointer_cast<Element>(
                        MakeMuted("读取详情失败：" + *err, 12)));
                } else {
                    auto addField = [&](const std::string& key,
                                        const std::string& value) {
                        stack->add(std::static_pointer_cast<Element>(MakeMuted(
                            key + "：" + value, 12)));
                    };
                    addField("路径", detail->path.empty() ? rel : detail->path);
                    addField("位置", detail->share.empty() ? share : detail->share);
                    addField("类型", detail->isDir ? "目录" : "文件");
                    addField("大小", detail->isDir ? "—" : HumanSize(detail->size));
                    addField("修改时间", TimeStr(detail->mtime));
                    addField("版本", std::to_string(detail->version) + "（历史 " +
                                         std::to_string(detail->versionCount) + " 个）");
                    if (!detail->hash.empty())
                        addField("哈希", detail->hash);
                    addField("收藏", detail->favorite ? "是" : "否");
                }
                card->setChild(std::static_pointer_cast<Element>(stack));
                overlay->add(std::static_pointer_cast<Element>(card));
                if (!detail->isDir && !err->empty()) {
                    // 占位保持返回类型一致
                }
                rootGrid->add(std::static_pointer_cast<Element>(overlay));
            });
    }

    void GoUp() {
        const size_t slash = path_.rfind('/');
        path_ = slash == std::string::npos ? "" : path_.substr(0, slash);
        selected_.clear();
        pendingDelete_.clear();
        Load();
    }

    void Search() {
        const std::string q = searchBox_->text();
        if (q.empty()) return;
        SetStatus(status_, "搜索中…");
        ShellCtx::RunAsync([this, q, self = shared_from_this()] {
            lrd::LinasApi api = ctx_.api();
            std::vector<std::map<std::string, std::string>> rows;
            api.fileSearch(q, rows);
            Dispatcher::instance().beginInvoke([this, self, list = list_, status = status_, rows, q] {
                list->clear();
                status->setText("搜索 \"" + q + "\"：命中 " + std::to_string(rows.size()) + " 项");
                status->setForeground(Color::fromRgb(0x5F6368));
                for (const auto& row : rows) {
                    auto line = std::make_shared<StackPanel>();
                    line->setOrientation(Orientation::Horizontal);
                    line->setSpacing(10);
                    const std::string share = row.count("share") ? row.at("share") : "";
                    const std::string path = row.count("path") ? row.at("path") : "";
                    line->add(MakeFixedText(RowText(share, 14), 130, 12, Color::fromRgb(0x5F6368)));
                    line->add(MakeFixedText(RowText(path, 40), 320, 13));
                    line->add(MakeBtn("打开所在目录", [this, share, path] {
                        share_ = share;
                        const size_t slash = path.rfind('/');
                        path_ = slash == std::string::npos ? "" : path.substr(0, slash);
                        Load();
                    }));
                    list->add(MakeRow(line));
                }
                if (rows.empty()) {
                    auto none = std::make_shared<TextBlock>("无匹配结果");
                    none->setFontSize(13);
                    none->setForeground(Color::fromRgb(0x8A8A8A));
                    list->add(none);
                }
            });
        });
    }

    void Mkdir() {
        const std::string name = mkBox_->text();
        if (name.empty()) {
            SetStatus(status_, "请输入目录名", true);
            return;
        }
        if (!writable_) {
            SetStatus(status_, "当前位置不可写", true);
            return;
        }
        const std::string share = share_;
        const std::string rel = path_.empty() ? name : path_ + "/" + name;
        mkBox_->setText("");
        ShellCtx::RunAsync([this, share, rel, self = shared_from_this()] {
            lrd::LinasApi api = ctx_.api();
            if (!api.fileMkdir(share, rel))
                Dispatcher::instance().beginInvoke([this, self = shared_from_this(), rel] {
                    SetStatus(status_, "新建目录失败：" + rel, true);
                });
        }, [this, self = shared_from_this()] { Load(); });
    }

    /** 行内重命名：把该行换成 输入框 + 确定/取消 */
    void BeginRename(const lrd::LinasApi::FileEntry& e, const std::string& share,
                     const std::shared_ptr<StackPanel>& row) {
        row->clear();
        auto box = std::make_shared<TextBox>();
        box->setText(e.name);
        box->setWidth(240);
        row->add(box);
        row->add(MakeBtn("确定", [this, e, share, box] { ApplyRename(e, share, box->text()); }));
        row->add(MakeBtn("取消", [this] { Load(); }));
        row->add(MakeFixedText("重命名：" + e.name, 220, 12, Color::fromRgb(0x8A8A8A)));
        pendingDelete_.clear();
    }

    void ApplyRename(const lrd::LinasApi::FileEntry& e, const std::string& share,
                     const std::string& newName) {
        if (newName.empty() || newName == e.name) {
            Load();
            return;
        }
        const std::string rel = e.path;
        ShellCtx::RunAsync([this, share, rel, newName, self = shared_from_this()] {
            lrd::LinasApi api = ctx_.api();
            api.fileRename(share, rel, newName);
        }, [this, self = shared_from_this()] { Load(); });
    }

    void Delete(const lrd::LinasApi::FileEntry& e, const std::string& share) {
        if (!writable_) return;
        // 两段式确认：第一次点击置为「确认删除」，同一路径再次点击才执行
        if (pendingDelete_ != e.path) {
            pendingDelete_ = e.path;
            SetStatus(status_, "再点一次「删除」确认删除 " + e.name, true);
            return;
        }
        pendingDelete_.clear();
        const std::string rel = e.path;
        ShellCtx::RunAsync([this, share, rel, self = shared_from_this()] {
            lrd::LinasApi api = ctx_.api();
            api.fileDelete(share, rel);
        }, [this, self = shared_from_this()] { Load(); });
    }

    /** 上传本地文件到当前目录（无系统文件对话框，直接填路径） */
    void Upload() {
        const std::string local = upBox_->text();
        if (local.empty()) {
            SetStatus(status_, "请填写本地文件路径", true);
            return;
        }
        if (share_.empty() || !writable_) {
            SetStatus(status_, "当前位置不可写", true);
            return;
        }
        const std::string share = share_;
        const std::string name = lrd::BaseNameUtf8(local);
        const std::string rel = path_.empty() ? name : path_ + "/" + name;
        auto ok = std::make_shared<bool>(false);
        auto size = std::make_shared<size_t>(0);
        auto err = std::make_shared<std::string>();
        SetStatus(dlStatus_, "上传中：" + local + " → " + rel);
        // 进度：每 ~256KB 或完成时投递一次 UI 更新
        auto status = dlStatus_;
        auto shown = std::make_shared<long long>(-1);
        auto progress = [status, shown](size_t done, size_t total) {
            if (total > 0 && done < total && done - static_cast<size_t>(*shown) < 262144)
                return;
            *shown = static_cast<long long>(done);
            Dispatcher::instance().beginInvoke([status, done, total] {
                const int pct = total > 0 ? static_cast<int>(done * 100 / total) : 0;
                SetStatus(status, "上传中 " + std::to_string(pct) + "%（" +
                                      HumanSize(static_cast<long long>(done)) + " / " +
                                      HumanSize(static_cast<long long>(total)) + "）");
            });
        };
        ShellCtx::RunAsync([this, share, rel, local, ok, size, err, progress,
                            self = shared_from_this()] {
            lrd::LinasApi api = ctx_.api();
            *ok = api.fileUpload(share, rel, local, size.get(), *err, progress);
        }, [this, share, rel, ok, size, err, self = shared_from_this()] {
            if (*ok) {
                SetStatus(dlStatus_, "上传完成：" + rel + "（" +
                                          HumanSize(static_cast<long long>(*size)) + "）");
                if (share == share_) Load();
            } else {
                SetStatus(dlStatus_, "上传失败：" + *err, true);
            }
        });
    }

    void Download(const lrd::LinasApi::FileEntry& e, const std::string& share) {
        const std::string dir = HomeDir() + "/Downloads";
        lrd::MakeDirsUtf8(dir);
        const std::string savePath = UniqueSavePath(dir, e.name);
        SetStatus(dlStatus_, "下载中：" + e.name + " → " + savePath);
        auto status = dlStatus_;
        auto shown = std::make_shared<long long>(-1);
        auto progress = [status, shown](size_t done, size_t total) {
            if (total > 0 && done < total && done - static_cast<size_t>(*shown) < 262144)
                return;
            *shown = static_cast<long long>(done);
            Dispatcher::instance().beginInvoke([status, done, total] {
                std::string text = "下载中";
                if (total > 0)
                    text += " " + std::to_string(done * 100 / total) + "%";
                text += "（" + HumanSize(static_cast<long long>(done));
                if (total > 0) text += " / " + HumanSize(static_cast<long long>(total));
                text += "）";
                SetStatus(status, text);
            });
        };
        ShellCtx::RunAsync([this, e, share, savePath, status, progress,
                            self = shared_from_this()] {
            lrd::LinasApi api = ctx_.api();
            size_t size = 0;
            std::string err;
            api.fileDownload(share, e.path, savePath, &size, err, progress);
            Dispatcher::instance().beginInvoke([status, savePath, size, err] {
                SetStatus(status, err.empty()
                    ? "下载完成：" + savePath + "（" + HumanSize(static_cast<long long>(size)) + "）"
                    : "下载失败：" + err, !err.empty());
            });
        });
    }

    void DownloadZip(const std::string& name, const std::string& share,
                     const std::string& rel) {
        const std::string dir = HomeDir() + "/Downloads";
        lrd::MakeDirsUtf8(dir);
        const std::string savePath = UniqueSavePath(dir, name + ".zip");
        SetStatus(dlStatus_, "打包下载：" + name + " → " + savePath);
        auto status = dlStatus_;
        ShellCtx::RunAsync(
            [this, share, rel, savePath, status] {
                lrd::LinasApi api = ctx_.api();
                size_t size = 0;
                std::string err;
                api.fileZipDownload(share, rel, savePath, &size, err);
                Dispatcher::instance().beginInvoke([status, savePath, size, err] {
                    SetStatus(status,
                              err.empty()
                                  ? "下载完成：" + savePath + "（" +
                                        HumanSize(static_cast<long long>(size)) + "）"
                                  : "下载失败：" + err,
                              !err.empty());
                });
            },
            [] {});
    }

    ShellCtx& ctx_;
    std::string share_;
    std::string path_;
    bool writable_ = false;
    bool favMode_ = false;
    std::string view_ = "list";
    std::string pendingDelete_;          // 待确认删除的相对路径
    std::string selKey_;
    std::string err_;
    bool suppressLoc_ = false;
    bool suppressSel_ = false;
    std::vector<lrd::LinasApi::FileRoot> roots_;
    std::vector<lrd::LinasApi::FileEntry> entries_;
    std::vector<lrd::LinasApi::FileFavorite> favEntries_;
    std::string favErr_;
    std::vector<std::map<std::string, std::string>> trashRows_;
    bool trashEnabled_ = true;
    std::set<std::string> favorites_;
    std::set<std::string> selected_;
    std::vector<std::pair<std::string, std::weak_ptr<Button>>> rowChecks_;

    std::shared_ptr<StackPanel> rootsRow_;
    std::shared_ptr<Button> upBtn_;
    std::shared_ptr<Button> refreshBtn_;
    std::shared_ptr<Button> viewBtn_;
    std::shared_ptr<TextBlock> pathLabel_;
    std::shared_ptr<FontIcon> rootGlyph_;
    std::shared_ptr<TextBlock> kindLabel_;
    std::shared_ptr<ComboBox> locBox_;
    std::shared_ptr<ComboBox> sortBox_;
    std::shared_ptr<StackPanel> crumbs_;
    std::shared_ptr<TextBox> mkBox_;
    std::shared_ptr<TextBox> upBox_;
    std::shared_ptr<TextBox> searchBox_;
    std::shared_ptr<TextBlock> status_;
    std::shared_ptr<StackPanel> list_;
    std::shared_ptr<TextBlock> dlStatus_;
    std::shared_ptr<StackPanel> batchBar_;
    std::shared_ptr<TextBlock> batchInfo_;
    std::shared_ptr<Button> selAllBox_;
    std::shared_ptr<Border> headerBorder_;
    std::shared_ptr<StackPanel> headActions_;
};

} // namespace

void ShowFiles(ShellCtx& ctx) {
    auto browser = FileBrowser::GetOrCreate(ctx);
    ctx.content->setContent(browser->Build());
}

// ============ 共享 ============

void ShowShares(ShellCtx& ctx) {
    std::shared_ptr<TextBlock> status;
    auto page = MakePage("共享", "SMB/WebDAV/FTP 等共享清单（在此新建/删除）", &status);
    auto body = std::make_shared<StackPanel>();
    body->setOrientation(Orientation::Vertical);
    page->add(body);
    ctx.content->setContent(std::static_pointer_cast<Element>(page));

    // 新建共享：名称 + 协议 + 路径
    auto form = std::make_shared<StackPanel>();
    form->setOrientation(Orientation::Horizontal);
    form->setSpacing(8);
    auto nameBox = std::make_shared<TextBox>();
    nameBox->setPlaceholderText("共享名");
    nameBox->setWidth(110);
    form->add(nameBox);
    auto protoBox = std::make_shared<ComboBox>();
    protoBox->setWidth(100);
    for (const char* p : {"webdav", "smb", "ftp", "sftp"}) protoBox->addItem(p);
    protoBox->setSelectedIndex(0);
    form->add(protoBox);
    auto pathBox = std::make_shared<TextBox>();
    pathBox->setPlaceholderText("目录绝对路径（如 D:\\Photos）");
    pathBox->setWidth(270);
    form->add(pathBox);
    form->add(MakeBtn("新建共享", [&ctx, nameBox, protoBox, pathBox, status] {
        const std::string name = nameBox->text();
        const std::string path = pathBox->text();
        const int pi = protoBox->selectedIndex();
        const std::string proto = pi == 1 ? "smb" : pi == 2 ? "ftp" : pi == 3 ? "sftp" : "webdav";
        if (name.empty() || path.empty()) {
            SetStatus(status, "请填写共享名与目录路径", true);
            return;
        }
        SetStatus(status, "创建中…");
        ShellCtx::RunAsync([&ctx, name, proto, path] {
            lrd::LinasApi api = ctx.api();
            std::string err;
            api.shareCreate(name, proto, path, err);
        }, [&ctx, status, name] {
            SetStatus(status, "已创建共享：" + name);
            linas::ShowShares(ctx);   // 重建页面刷新列表
        });
    }));
    page->add(form);

    auto load = std::make_shared<std::function<void()>>();
    *load = [&ctx, body, status] {
        SetStatus(status, "读取共享…");
        ShellCtx::RunAsync([&ctx, body, status] {
            lrd::LinasApi api = ctx.api();
            std::vector<lrd::LinasApi::ShareInfo> shares;
            const bool ok = api.shares(shares);
            Dispatcher::instance().beginInvoke([body, status, shares, ok, &ctx] {
                body->clear();
                SetStatus(status, ok ? (std::to_string(shares.size()) + " 个共享") : "读取共享失败",
                          !ok);
                if (!ok) return;
                if (shares.empty()) {
                    body->add(MakeMuted("暂无共享", 13));
                    return;
                }
                for (const auto& s : shares) {
                    auto row = std::make_shared<StackPanel>();
                    row->setOrientation(Orientation::Horizontal);
                    row->setSpacing(12);
                    row->add(MakeFixedText(s.name, 160, 13));
                    row->add(MakeFixedText(s.protocol, 90, 13, Color::fromRgb(0x5F6368)));
                    row->add(MakeFixedText(RowText(s.path, 40), 300, 13,
                                           Color::fromRgb(0x5F6368)));
                    row->add(MakeBtn("删除", [&ctx, name = s.name, status] {
                        SetStatus(status, "删除中…");
                        ShellCtx::RunAsync([&ctx, name] {
                            lrd::LinasApi api = ctx.api();
                            std::string err;
                            api.shareDelete(name, err);
                        }, [&ctx, name, status] {
                            SetStatus(status, "已删除共享：" + name);
                            linas::ShowShares(ctx);
                        });
                    }));
                    body->add(MakeRow(row));
                }
            });
        });
    };
    (*load)();
}

// ============ 媒体图库 ============

namespace {

std::string MediaDurationText(long long ms) {
    if (ms <= 0) return "-";
    const long long sec = ms / 1000;
    char buf[32];
    if (sec >= 3600)
        std::snprintf(buf, sizeof(buf), "%lld:%02lld:%02lld", sec / 3600,
                      (sec % 3600) / 60, sec % 60);
    else
        std::snprintf(buf, sizeof(buf), "%lld:%02lld", sec / 60, sec % 60);
    return buf;
}

/** 缩略图本地缓存目录（按 thumb 路径哈希命名，重复访问直接命中） */
std::string MediaThumbCacheDir() {
    const std::string dir = HomeDir() + "/.linas-media-thumbs";
    lrd::MakeDirsUtf8(dir);
    return dir;
}

/** 拉取一张缩略图并落盘缓存，返回本地路径（失败返回空）；优先命中本地缓存 */
std::string FetchThumb(lrd::LinasApi& api, const std::string& ticket,
                       const lrd::LinasApi::MediaItem& m) {
    if (m.thumb.empty()) return {};
    const std::string ext = m.format.empty() ? "img" : m.format;
    char name[96];
    std::snprintf(name, sizeof(name), "%016llx.%s",
                  static_cast<unsigned long long>(std::hash<std::string>{}(m.thumb)),
                  ext.c_str());
    const std::string path = MediaThumbCacheDir() + "/" + name;
    std::error_code ec;
    if (std::filesystem::exists(lrd::FsPath(path), ec) &&
        std::filesystem::file_size(lrd::FsPath(path), ec) > 0)
        return path;   // 缓存命中：不重复下载
    std::string bytes;
    std::string err;
    if (!api.mediaThumb(m.thumb, ticket, bytes, err) || bytes.empty()) return {};
    std::FILE* f = lrd::OpenFileUtf8(path, "wb");
    if (f == nullptr) return {};
    std::fwrite(bytes.data(), 1, bytes.size(), f);
    std::fclose(f);
    return path;
}

/** 原图缓存目录（查看大图时按路径哈希缓存） */
std::string MediaFileCacheDir() {
    const std::string dir = HomeDir() + "/.linas-media-files";
    lrd::MakeDirsUtf8(dir);
    return dir;
}

/** 拉取原图并落盘缓存，返回本地路径（失败返回空） */
std::string FetchMediaFile(lrd::LinasApi& api, const std::string& ticket,
                           const std::string& path, const std::string& format) {
    if (path.empty()) return {};
    std::string ext = format.empty() ? std::string("img") : format;
    char name[128];
    std::snprintf(name, sizeof(name), "%016llx.%s",
                  static_cast<unsigned long long>(std::hash<std::string>{}(path)),
                  ext.c_str());
    const std::string local = MediaFileCacheDir() + "/" + name;
    std::error_code ec;
    if (std::filesystem::exists(lrd::FsPath(local), ec) &&
        std::filesystem::file_size(lrd::FsPath(local), ec) > 0)
        return local;
    std::string bytes, err;
    if (!api.mediaFile(path, ticket, bytes, err) || bytes.empty()) return {};
    std::FILE* f = lrd::OpenFileUtf8(local, "wb");
    if (f == nullptr) return {};
    std::fwrite(bytes.data(), 1, bytes.size(), f);
    std::fclose(f);
    return local;
}

/** 取缩略图（按 coverThumb 路径直接下载缓存） */
std::string FetchThumbPath(lrd::LinasApi& api, const std::string& ticket,
                           const std::string& thumbPath) {
    if (thumbPath.empty()) return {};
    lrd::LinasApi::MediaItem tmp;
    tmp.thumb = thumbPath;
    tmp.format = "jpg";
    return FetchThumb(api, ticket, tmp);
}

std::string UrlEnc(const std::string& s) {
    std::string o;
    char buf[8];
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
            o.push_back(static_cast<char>(c));
        else {
            std::snprintf(buf, sizeof(buf), "%%%02X", c);
            o += buf;
        }
    }
    return o;
}

/** 预览图缓存目录（服务端 2560px JPEG，web 灯箱同款） */
std::string MediaPreviewCacheDir() {
    const std::string dir = HomeDir() + "/.linas-media-previews";
    lrd::MakeDirsUtf8(dir);
    return dir;
}

bool CacheFileUsable(const std::string& p) {
    if (p.empty()) return false;
    std::error_code ec;
    return std::filesystem::exists(lrd::FsPath(p), ec) &&
           std::filesystem::file_size(lrd::FsPath(p), ec) > 0;
}

/** 缩略图本地缓存路径（不检查存在） */
std::string ThumbCachePathOf(const lrd::LinasApi::MediaItem& m) {
    if (m.thumb.empty()) return {};
    const std::string ext = m.format.empty() ? "img" : m.format;
    char name[96];
    std::snprintf(name, sizeof(name), "%016llx.%s",
                  static_cast<unsigned long long>(std::hash<std::string>{}(m.thumb)),
                  ext.c_str());
    return MediaThumbCacheDir() + "/" + name;
}

/** 预览图本地缓存路径（键含 mtime/size，原图变更自动失效；不检查存在） */
std::string PreviewCachePathOf(const std::string& path, long long mtime,
                               long long size) {
    if (path.empty()) return {};
    char name[160];
    std::snprintf(name, sizeof(name), "%016llx-%lld-%lld.jpg",
                  static_cast<unsigned long long>(std::hash<std::string>{}(path)),
                  mtime, size);
    return MediaPreviewCacheDir() + "/" + name;
}

/** 全局 ticket 缓存（同一客户端同一登录态；5 分钟刷新），去掉每张图前的往返 */
std::string CachedApiTicket(lrd::LinasApi& api) {
    static std::mutex s_mtx;
    static std::string s_ticket;
    static std::chrono::steady_clock::time_point s_at{};
    {
        std::lock_guard<std::mutex> lk(s_mtx);
        if (!s_ticket.empty() &&
            std::chrono::steady_clock::now() - s_at < std::chrono::seconds(300))
            return s_ticket;
    }
    std::string t;
    if (!api.ticket(t)) return {};
    std::lock_guard<std::mutex> lk(s_mtx);
    s_ticket = t;
    s_at = std::chrono::steady_clock::now();
    return t;
}

/** 缩略图加载器：缓存命中立即按优先级解码显示；未命中进有界 8 worker 队列并发取图
 *  （worker 复用 ticket），支持优先级（越小越先）与预取（只落盘、不占 UI 解码）。
 *  灯箱胶卷用 owner/key 打上优先级，切换条目时 reprioritize 重排队列。 */
struct ThumbApplyScheduler {
    struct PendingDecode {
        std::weak_ptr<Image> img;
        std::string path;
        int priority = 100;
        const void* owner = nullptr;
        std::string key;
    };
    struct FetchJob {
        std::weak_ptr<Image> img;
        lrd::LinasApi::MediaItem item;
        std::string baseUrl;
        std::string token;
        int priority = 100;
        const void* owner = nullptr;
        std::string key;
    };
    // —— UI 解码队列：定时按优先级逐张回填 ——
    std::deque<PendingDecode> decodeQ;
    std::mutex uiMtx;
    std::shared_ptr<DispatcherQueueTimer> timer;
    // —— 跨线程：有界 8 worker 并发取图（ticket 复用） ——
    std::mutex mtx;
    std::deque<FetchJob> fetchQ;
    int workers = 0;
    static constexpr int kMaxWorkers = 8;

    void request(std::weak_ptr<Image> img, const lrd::LinasApi::MediaItem& item,
                 const std::string& baseUrl, const std::string& token,
                 int priority = 100, const void* owner = nullptr,
                 std::string key = {}) {
        if (key.empty()) key = item.path;
        const std::string cached = ThumbCachePathOf(item);
        if (CacheFileUsable(cached)) {
            pushDecode(std::move(img), cached, priority, owner, std::move(key));
            return;
        }
        bool spawn = false;
        {
            std::lock_guard<std::mutex> lk(mtx);
            // 同 owner/key 的预取任务已排队：复用它并升级为目标图 + 更高优先级
            if (owner != nullptr) {
                for (auto& j : fetchQ) {
                    if (j.owner != owner || j.key != key) continue;
                    j.img = img;
                    if (priority < j.priority) j.priority = priority;
                    return;
                }
            }
            fetchQ.push_back({std::move(img), item, baseUrl, token, priority, owner,
                              std::move(key)});
            if (workers < kMaxWorkers) {
                ++workers;
                spawn = true;
            }
        }
        if (spawn) {
            std::thread([this] { workerLoop(); }).detach();
        }
    }

    /** 预取缩略图到本地缓存（不创建 Image、不占 UI 解码）；已有同 key 任务则忽略 */
    void prefetch(const lrd::LinasApi::MediaItem& item, const std::string& baseUrl,
                  const std::string& token, int priority, const void* owner,
                  const std::string& key) {
        if (CacheFileUsable(ThumbCachePathOf(item))) return;
        bool spawn = false;
        {
            std::lock_guard<std::mutex> lk(mtx);
            for (const auto& j : fetchQ)
                if (j.owner == owner && j.key == key) return;
            fetchQ.push_back({{}, item, baseUrl, token, priority, owner, key});
            if (workers < kMaxWorkers) {
                ++workers;
                spawn = true;
            }
        }
        if (spawn) {
            std::thread([this] { workerLoop(); }).detach();
        }
    }

    /** 按 owner 重算排队任务优先级（灯箱切换条目后越靠近选中越优先） */
    void reprioritize(const void* owner, const std::function<int(const std::string&)>& fn) {
        {
            std::lock_guard<std::mutex> lk(uiMtx);
            for (auto& j : decodeQ)
                if (j.owner == owner) j.priority = fn(j.key);
        }
        std::lock_guard<std::mutex> lk(mtx);
        for (auto& j : fetchQ)
            if (j.owner == owner) j.priority = fn(j.key);
    }

    void pushDecode(std::weak_ptr<Image> img, std::string path, int priority = 100,
                    const void* owner = nullptr, std::string key = {}) {
        {
            std::lock_guard<std::mutex> lk(uiMtx);
            decodeQ.push_back(
                {std::move(img), std::move(path), priority, owner, std::move(key)});
        }
        // pushDecode 可能在 worker 线程：定时器创建/启动 marshal 回 UI 线程
        Dispatcher::instance().beginInvoke([this] {
            ensureTimer();
            if (timer) timer->start();
        });
    }
    void ensureTimer() {
        if (timer) return;
        timer = Dispatcher::instance().createTimer(std::chrono::milliseconds(10));
        timer->Tick += [this](Object&, EventArgs&) { tick(); };
    }
    void tick() {
        std::shared_ptr<Image> target;
        std::string path;
        bool empty = false;
        {
            std::lock_guard<std::mutex> lk(uiMtx);
            while (!decodeQ.empty()) {
                size_t best = 0;
                for (size_t i = 1; i < decodeQ.size(); ++i)
                    if (decodeQ[i].priority < decodeQ[best].priority) best = i;
                PendingDecode job = std::move(decodeQ[best]);
                decodeQ.erase(decodeQ.begin() + static_cast<std::ptrdiff_t>(best));
                target = job.img.lock();
                if (target) {
                    path = std::move(job.path);
                    break;
                }
            }
            empty = decodeQ.empty();
        }
        if (target) {
            target->loadFromFile(path);
            target->invalidateVisual();   // xamlui Image::loadFromFile 不自动失效，需显式重绘
        }
        if (empty && timer) timer->stop();
    }
    void workerLoop() {
        for (;;) {
            FetchJob job;
            {
                std::lock_guard<std::mutex> lk(mtx);
                if (fetchQ.empty()) {
                    --workers;
                    return;
                }
                size_t best = 0;
                for (size_t i = 1; i < fetchQ.size(); ++i)
                    if (fetchQ[i].priority < fetchQ[best].priority) best = i;
                job = std::move(fetchQ[best]);
                fetchQ.erase(fetchQ.begin() + static_cast<std::ptrdiff_t>(best));
            }
            lrd::LinasApi api(job.baseUrl);
            api.setToken(job.token);
            std::string ticket = CachedApiTicket(api);
            if (ticket.empty()) api.ticket(ticket);
            const std::string path = FetchThumb(api, ticket, job.item);
            if (!path.empty() && !job.img.expired())
                pushDecode(job.img, path, job.priority, job.owner, std::move(job.key));
        }
    }
};

/** 单例故意堆上不析构：避免静态退出时销毁线程/引用（xamlui 退出析构顺序坑） */
ThumbApplyScheduler& ThumbScheduler() {
    static ThumbApplyScheduler* s = new ThumbApplyScheduler();
    return *s;
}

/** 拉取服务端预览图并落盘缓存，返回本地路径（失败返回空）；优先命中本地缓存。
 *  未生成时服务端会现场生成后再返回（连接内等待），无需客户端重试。 */
std::string FetchPreview(lrd::LinasApi& api, const std::string& ticket,
                         const std::string& path, long long mtime = 0,
                         long long size = 0) {
    if (path.empty()) return {};
    char name[160];
    std::snprintf(name, sizeof(name), "%016llx-%lld-%lld.jpg",
                  static_cast<unsigned long long>(std::hash<std::string>{}(path)),
                  mtime, size);
    const std::string local = MediaPreviewCacheDir() + "/" + name;
    std::error_code ec;
    if (std::filesystem::exists(lrd::FsPath(local), ec) &&
        std::filesystem::file_size(lrd::FsPath(local), ec) > 0)
        return local;   // 缓存命中
    const auto resp = api.get("/api/media/preview?src=" + UrlEnc(path) +
                              "&ticket=" + UrlEnc(ticket));
    if (!resp.ok() || resp.body.empty()) return {};
    std::FILE* f = lrd::OpenFileUtf8(local, "wb");
    if (f == nullptr) return {};
    std::fwrite(resp.body.data(), 1, resp.body.size(), f);
    std::fclose(f);
    return local;
}

} // namespace

/** 单页分组灯箱数据源：全部图片按分组计数/起点铺满时间线，条目按需分页取回 */
struct LbGroupSrc {
    std::string key, label;
    int count = 0;
    std::vector<lrd::LinasApi::MediaItem> seed;
};
struct LbSource {
    bool grouped = false;
    std::string by, order;
    std::vector<LbGroupSrc> groups;
};

/** 相册灯箱（对齐 web：顶栏缩放工具 + 左侧胶卷缩略图 + 滚轮/拖动切换 + 邻图预取） */
class MediaLightbox : public std::enable_shared_from_this<MediaLightbox> {
public:
    MediaLightbox(ShellCtx& ctx, std::vector<lrd::LinasApi::MediaItem> items,
                  int index, std::function<void()> onClose,
                  std::function<void(const lrd::LinasApi::MediaItem&, bool)> onFav,
                  LbSource source = {})
        : ctx_(ctx), items_(std::move(items)), index_(index),
          onClose_(std::move(onClose)), onFav_(std::move(onFav)),
          source_(std::move(source)) {}

    void Show() {
        if (source_.grouped) InitGrouped();
        if (items_.empty()) return;
        if (index_ < 0) index_ = 0;
        if (index_ >= static_cast<int>(items_.size()))
            index_ = static_cast<int>(items_.size()) - 1;
        overlay_ = std::make_shared<Grid>();
        overlay_->setBackground(Color::fromArgb(0xF20B0C0E));
        Grid::setColumnSpan(overlay_.get(), 2);

        // ---- 顶栏：标题 + 缩放工具/收藏/关闭（同 web .lb-top）----
        auto top = std::make_shared<Grid>();
        top->columns({GridLength::Star(1), GridLength::Auto});
        top->setColumnSpacing(8);
        top->setVerticalAlignment(VerticalAlignment::Top);
        top->setMargin(Thickness(110.0f, 10.0f, 14.0f, 0.0f));
        title_ = MakeText("", 13, Color::fromRgb(0xCFD3D8));
        title_->setTextWrapping(render::TextWrapping::NoWrap);
        title_->setTextTrimming(render::TextTrimming::CharacterEllipsis);
        title_->setVerticalAlignment(VerticalAlignment::Center);
        Grid::setColumn(title_.get(), 0);
        top->add(std::static_pointer_cast<Element>(title_));
        auto tools = std::make_shared<StackPanel>();
        tools->setOrientation(Orientation::Horizontal);
        tools->setSpacing(6);
        auto addTool = [&tools](const std::string& text, float w,
                                std::function<void()> onClick) {
            auto b = MakeBtn(text, std::move(onClick));
            if (w > 0) b->setWidth(w);
            tools->add(std::static_pointer_cast<Element>(b));
        };
        addTool("−", 30.0f, [self = shared_from_this()] { self->ZoomStep(1.0f / 1.25f); });
        pct_ = MakeFixedText("100%", 46.0f, 12, Color::fromRgb(0xE6EAEE));
        pct_->setTextAlignment(render::TextAlignment::Center);
        pct_->setVerticalAlignment(VerticalAlignment::Center);
        tools->add(std::static_pointer_cast<Element>(pct_));
        addTool("+", 30.0f, [self = shared_from_this()] { self->ZoomStep(1.25f); });
        addTool("铺满", 0.0f, [self = shared_from_this()] { self->ApplyFit(); });
        addTool("100%", 0.0f, [self = shared_from_this()] { self->ZoomTo(1.0f); });
        starBtn_ = MakeBtn("☆", [self = shared_from_this()] { self->ToggleFav(); });
        starBtn_->setWidth(30);
        tools->add(std::static_pointer_cast<Element>(starBtn_));
        addTool("✕", 30.0f, [self = shared_from_this()] { self->Close(); });
        Grid::setColumn(tools.get(), 1);
        top->add(std::static_pointer_cast<Element>(tools));
        overlay_->add(std::static_pointer_cast<Element>(top));

        // ---- 中区：舞台 + 底部说明/视频控制条（宿主根栅格高度不可靠，避免底端对齐）----
        auto mid = std::make_shared<Grid>();
        mid->rows({GridLength::Star(1), GridLength::Auto});
        mid->setHorizontalAlignment(HorizontalAlignment::Stretch);
        mid->setVerticalAlignment(VerticalAlignment::Stretch);
        mid->setMargin(Thickness(100.0f, 50.0f, 36.0f, 12.0f));

        // ---- 舞台：铺满/缩放/平移区（同 web .lb-stage）----
        stage_ = std::make_shared<ScrollViewer>();
        stage_->setHorizontalScrollBarVisibility(ScrollBarVisibility::Auto);
        stage_->setVerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        // 舞台鼠标交互挂在图片/内容元素上（不再挂 ScrollViewer，避免抢滚动条点击/拖动）
        stage_->KeyDown += [self = shared_from_this()](Object&, KeyEventArgs& e) {
            self->OnKey(e);
        };
        // 布局尺寸确定/变化后按真实视口重铺满（首帧不再用兜底小视口，进入灯箱即铺满）
        stage_->SizeChanged += [self = shared_from_this()](Object&, SizeChangedEventArgs&) {
            if (self->stageKind_ >= 0 && !self->stageFile_.empty()) {
                self->ShowStageImage(self->stageFile_, self->stageKind_);
            } else if (self->videoPanel_ && self->natW_ > 0.0f && self->natH_ > 0.0f) {
                if (self->scale_ <= self->ComputeFit() + 0.05f) {
                    self->scale_ = self->ComputeFit();
                    self->ApplyVideoLayout();
                    self->UpdatePct();
                }
            }
        };
        Grid::setRow(stage_.get(), 0);
        mid->add(std::static_pointer_cast<Element>(stage_));

        // ---- 底部说明 + 视频控制条（进度/时间/音量/暂停/停止）----
        auto bottomBar = std::make_shared<Border>();
        bottomBar->setBackground(Color::fromArgb(0x14000000));
        auto bStack = std::make_shared<StackPanel>();
        bStack->setOrientation(Orientation::Vertical);
        bStack->setSpacing(2.0f);
        bStack->setPadding(Thickness(4.0f, 2.0f, 4.0f, 2.0f));
        caption_ = std::make_shared<TextBlock>("");
        caption_->setFontSize(13);
        caption_->setForeground(Color::fromRgb(0xFFFFFF));
        caption_->setTextAlignment(render::TextAlignment::Center);
        caption_->setVerticalAlignment(VerticalAlignment::Center);
        bStack->add(std::static_pointer_cast<Element>(caption_));

        auto makeSlider = [](float width, bool stretch, float thumbSize,
                             std::shared_ptr<Grid>& track,
                             std::shared_ptr<Border>& fill,
                             std::shared_ptr<Border>& thumb) {
            track = std::make_shared<Grid>();
            track->setHeight(18.0f);
            if (width > 0.0f) track->setWidth(width);
            track->setHorizontalAlignment(stretch ? HorizontalAlignment::Stretch
                                                  : HorizontalAlignment::Left);
            track->setVerticalAlignment(VerticalAlignment::Center);
            track->setBackground(Color::fromArgb(0x01000000));
            auto bg = std::make_shared<Border>();
            bg->setHeight(4.0f);
            bg->setCornerRadius(2.0f);
            bg->setBackground(Color::fromArgb(0x55FFFFFF));
            bg->setHorizontalAlignment(HorizontalAlignment::Stretch);
            bg->setVerticalAlignment(VerticalAlignment::Center);
            track->add(std::static_pointer_cast<Element>(bg));
            fill = std::make_shared<Border>();
            fill->setHeight(4.0f);
            fill->setWidth(0.0f);
            fill->setCornerRadius(2.0f);
            fill->setBackground(Color::fromRgb(0x4F8CFF));
            fill->setHorizontalAlignment(HorizontalAlignment::Left);
            fill->setVerticalAlignment(VerticalAlignment::Center);
            track->add(std::static_pointer_cast<Element>(fill));
            thumb = std::make_shared<Border>();
            thumb->setWidth(thumbSize);
            thumb->setHeight(thumbSize);
            thumb->setCornerRadius(thumbSize * 0.5f);
            thumb->setBackground(Color::fromRgb(0xFFFFFF));
            thumb->setHorizontalAlignment(HorizontalAlignment::Left);
            thumb->setVerticalAlignment(VerticalAlignment::Center);
            track->add(std::static_pointer_cast<Element>(thumb));
        };

        videoCtlRow_ = std::make_shared<Grid>();
        videoCtlRow_->columns({GridLength::Auto, GridLength::Star(1), GridLength::Auto,
                               GridLength::Auto, GridLength::Auto, GridLength::Auto});
        videoCtlRow_->setColumnSpacing(8.0f);
        videoCtlRow_->setVisibility(Visibility::Collapsed);

        videoPauseBtn_ = MakeBtn("⏸", [self = shared_from_this()] {
            if (self->videoFf_ && self->videoOpenDone_ &&
                self->videoOpenDone_->load()) {
                if (self->videoFf_->IsPaused())
                    self->videoFf_->Play();
                else
                    self->videoFf_->Pause();
                self->videoPauseBtn_->setContent(std::make_shared<String>(
                    self->videoFf_->IsPaused() ? "▶" : "⏸"));
            }
        });
        videoPauseBtn_->setWidth(30);
        videoPauseBtn_->setHeight(22);
        Grid::setColumn(videoPauseBtn_.get(), 0);
        videoCtlRow_->add(std::static_pointer_cast<Element>(videoPauseBtn_));

        makeSlider(0.0f, true, 12.0f, progTrack_, progFill_, progThumb_);
        progTrack_->MouseDown += [this](Object&, MouseEventArgs& e) {
            if (!videoFf_ || !videoOpenDone_ || !videoOpenDone_->load()) return;
            videoSeeking_ = true;
            progTrack_->captureMouse();
            ScrubProgress(e.getPosition(progTrack_.get()).x, true);
        };
        progTrack_->MouseMove += [this](Object&, MouseEventArgs& e) {
            if (videoSeeking_) ScrubProgress(e.getPosition(progTrack_.get()).x, false);
        };
        progTrack_->MouseUp += [this](Object&, MouseEventArgs& e) {
            if (!videoSeeking_) return;
            videoSeeking_ = false;
            progTrack_->releaseMouse();
            ScrubProgress(e.getPosition(progTrack_.get()).x, true);
        };
        progTrack_->SizeChanged += [this](Object&, SizeChangedEventArgs&) {
            if (!videoSeeking_) UpdateVideoProgress();
        };
        Grid::setColumn(progTrack_.get(), 1);
        videoCtlRow_->add(std::static_pointer_cast<Element>(progTrack_));

        videoTimeText_ = MakeText("00:00 / 00:00", 11, Color::fromRgb(0xCFD3D8));
        videoTimeText_->setWidth(92);
        videoTimeText_->setTextAlignment(render::TextAlignment::Center);
        videoTimeText_->setVerticalAlignment(VerticalAlignment::Center);
        Grid::setColumn(videoTimeText_.get(), 2);
        videoCtlRow_->add(std::static_pointer_cast<Element>(videoTimeText_));

        videoVolBtn_ = MakeBtn("🔊", [self = shared_from_this()] {
            self->videoMuted_ = !self->videoMuted_;
            if (self->videoFf_) {
                self->videoFf_->SetMuted(self->videoMuted_);
                self->videoFf_->SetVolume(self->videoVolume_);
            }
            self->UpdateVolumeUi();
        });
        videoVolBtn_->setWidth(28);
        videoVolBtn_->setHeight(22);
        Grid::setColumn(videoVolBtn_.get(), 3);
        videoCtlRow_->add(std::static_pointer_cast<Element>(videoVolBtn_));

        makeSlider(80.0f, false, 10.0f, volTrack_, volFill_, volThumb_);
        volTrack_->MouseDown += [this](Object&, MouseEventArgs& e) {
            videoVolDragging_ = true;
            volTrack_->captureMouse();
            ScrubVolume(e.getPosition(volTrack_.get()).x);
        };
        volTrack_->MouseMove += [this](Object&, MouseEventArgs& e) {
            if (videoVolDragging_) ScrubVolume(e.getPosition(volTrack_.get()).x);
        };
        volTrack_->MouseUp += [this](Object&, MouseEventArgs& e) {
            if (!videoVolDragging_) return;
            videoVolDragging_ = false;
            volTrack_->releaseMouse();
            ScrubVolume(e.getPosition(volTrack_.get()).x);
        };
        volTrack_->SizeChanged += [this](Object&, SizeChangedEventArgs&) {
            UpdateVolumeUi();
        };
        Grid::setColumn(volTrack_.get(), 4);
        videoCtlRow_->add(std::static_pointer_cast<Element>(volTrack_));

        videoStopBtn_ = MakeBtn("■", [self = shared_from_this()] {
            self->StopInlineVideo();
            if (self->videoPlayBtn_)
                self->videoPlayBtn_->setVisibility(Visibility::Visible);
            self->UpdateVideoProgress();
            self->UpdatePct();
        });
        videoStopBtn_->setWidth(30);
        videoStopBtn_->setHeight(22);
        Grid::setColumn(videoStopBtn_.get(), 5);
        videoCtlRow_->add(std::static_pointer_cast<Element>(videoStopBtn_));
        bStack->add(std::static_pointer_cast<Element>(videoCtlRow_));

        bottomBar->setChild(std::static_pointer_cast<Element>(bStack));
        Grid::setRow(bottomBar.get(), 1);
        mid->add(std::static_pointer_cast<Element>(bottomBar));
        overlay_->add(std::static_pointer_cast<Element>(mid));

        // ---- 左侧胶卷缩略图（同 web .lb-strip）----
        auto strip = std::make_shared<Grid>();
        strip->rows({GridLength::Auto, GridLength::Star(1), GridLength::Auto});
        strip->setWidth(84);
        strip->setHorizontalAlignment(HorizontalAlignment::Left);
        strip->setVerticalAlignment(VerticalAlignment::Stretch);
        strip->setMargin(Thickness(10.0f, 50.0f, 0.0f, 60.0f));
        auto stripPrev = MakeBtn("▲", [self = shared_from_this()] { self->Go(self->index_ - 1); });
        stripPrev->setWidth(72);
        stripPrev->setHeight(28);
        stripPrev->setHorizontalAlignment(HorizontalAlignment::Center);
        strip->add(std::static_pointer_cast<Element>(stripPrev));
        stripScroll_ = std::make_shared<ScrollViewer>();
        stripScroll_->setWidth(72);
        stripScroll_->setHorizontalAlignment(HorizontalAlignment::Center);
        stripScroll_->setVerticalScrollBarVisibility(ScrollBarVisibility::Hidden);
        stripScroll_->KeyDown += [self = shared_from_this()](Object&, KeyEventArgs& e) {
            self->OnKey(e);
        };
        // 胶卷格数随可视高度自适应（窗口尺寸确定/变化后重排）
        stripScroll_->SizeChanged += [self = shared_from_this()](Object&,
                                                                 SizeChangedEventArgs&) {
            if (!self->items_.empty()) self->RenderStrip();
        };
        BuildStrip();
        Grid::setRow(stripScroll_.get(), 1);
        strip->add(std::static_pointer_cast<Element>(stripScroll_));
        auto stripNext = MakeBtn("▼", [self = shared_from_this()] { self->Go(self->index_ + 1); });
        stripNext->setWidth(72);
        stripNext->setHeight(28);
        stripNext->setHorizontalAlignment(HorizontalAlignment::Center);
        Grid::setRow(stripNext.get(), 2);
        strip->add(std::static_pointer_cast<Element>(stripNext));
        overlay_->add(std::static_pointer_cast<Element>(strip));
        BuildLbRail();

        // ---- 滚轮：Ctrl=缩放，普通=切换条目（同 web，胶卷栏不被滚走）----
        overlay_->PreviewMouseWheel += [self = shared_from_this()](Object&,
                                                                   MouseWheelEventArgs& e) {
#ifdef _WIN32
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
#else
            const bool ctrl = false;
#endif
            if (ctrl && self->hasImg_)
                self->ZoomStep(e.delta() > 0 ? 1.25f : 1.0f / 1.25f);
            else
                self->Go(self->index_ + (e.delta() < 0 ? 1 : -1));
            e.setHandled(true);
        };
        overlay_->KeyDown += [self = shared_from_this()](Object&, KeyEventArgs& e) {
            self->OnKey(e);
        };

        auto rootGrid =
            std::dynamic_pointer_cast<Grid>(ctx_.window ? ctx_.window->content()
                                                        : nullptr);
        if (!rootGrid) return;
        rootGrid->add(std::static_pointer_cast<Element>(overlay_));
        Render();
        // 首帧布局完成后重新居中胶卷 / 标尺位置，并按真实视口重铺大图（进入灯箱铺满）
        {
            std::weak_ptr<MediaLightbox> weak = shared_from_this();
            xamlui::Dispatcher::instance().beginInvoke([weak] {
                if (auto self = weak.lock()) {
                    self->RenderStrip();
                    self->UpdateLbRail();
                    if (self->stageKind_ >= 0 && !self->stageFile_.empty())
                        self->ShowStageImage(self->stageFile_, self->stageKind_);
                }
            });
        }
        FocusManager::setFocus(stage_.get());
    }

    void Close() {
        ++gen_;
        liveGen_->store(gen_);
        if (lbRailDrag_) {
            lbRailDrag_ = false;
            if (lbRailTrack_) lbRailTrack_->releaseMouse();
        }
        StopInlineVideo();
        if (overlay_) {
            if (auto root =
                    std::dynamic_pointer_cast<Grid>(ctx_.window->content())) {
                root->remove(overlay_.get());
            }
            overlay_ = nullptr;
        }
        auto cb = onClose_;
        onClose_ = nullptr;
        if (cb) cb();
    }

private:
    ShellCtx& ctx_;
    std::vector<lrd::LinasApi::MediaItem> items_;
    int index_ = 0;
    int gen_ = 0;
    bool hasImg_ = false;
    float natW_ = 0.0f, natH_ = 0.0f;
    float scale_ = 1.0f, scaleShown_ = 0.0f;
    Size vpShown_{};
    float imgW_ = 0.0f, imgH_ = 0.0f;
    bool pressed_ = false, panMode_ = false, onImage_ = false;
    float px_ = 0.0f, py_ = 0.0f, sox_ = 0.0f, soy_ = 0.0f;
    float dragX_ = 0.0f, dragY_ = 0.0f;
    std::chrono::steady_clock::time_point pressT_{};
    std::shared_ptr<Grid> overlay_;
    std::shared_ptr<ScrollViewer> stage_, stripScroll_;
    std::shared_ptr<StackPanel> stripBody_;
    std::map<int, std::shared_ptr<Border>> stripCells_;
    std::map<int, std::weak_ptr<Image>> stripImgs_;
    std::map<int, bool> stripCellPh_;   // 该缓存格是否由未加载占位条目创建
    int stripFrom_ = -1, stripTo_ = -1;
    // 单页分组懒加载（时间线覆盖全部图片，条目按组/页取回）
    struct LbSec {
        std::string key, label;
        int start = 0, count = 0, loaded = 0;
        bool loading = false, done = false;
    };
    LbSource source_;
    bool grouped_ = false;
    std::vector<LbSec> lbSecs_;
    std::vector<char> loaded_;
    int stageWaitingIdx_ = -1;
    std::shared_ptr<Grid> lbRail_, lbRailTrack_;
    std::shared_ptr<Border> lbThumb_, lbTip_;
    std::shared_ptr<TextBlock> lbTipText_;
    std::shared_ptr<DispatcherQueueTimer> lbTipTimer_;
    std::vector<std::pair<int, std::string>> lbGroups_;   // (起始下标, 月份标签)
    std::vector<std::shared_ptr<Border>> lbTicks_, lbTickBars_;
    bool lbTipHover_ = false;
    bool lbRailDrag_ = false;
    int lbLastScrubIdx_ = -1;
    std::chrono::steady_clock::time_point lbLastScrubAt_{};
    // 内嵌视频（SwapChainPanel 帧呈现，嵌入大图布局；缩放/铺满与图片一致）
    std::shared_ptr<SwapChainPanel> videoPanel_;
    std::shared_ptr<Grid> videoLayout_;
    std::weak_ptr<Image> videoCoverImg_;
    std::shared_ptr<FfPlayer> videoFf_;
    std::shared_ptr<Button> videoPauseBtn_, videoStopBtn_, videoPlayBtn_, videoVolBtn_;
    std::shared_ptr<Grid> videoCtlRow_, progTrack_, volTrack_;
    std::shared_ptr<Border> progFill_, progThumb_, volFill_, volThumb_;
    std::shared_ptr<TextBlock> videoTimeText_;
    bool videoSeeking_ = false;
    bool videoVolDragging_ = false;
    bool videoMuted_ = false;
    float videoVolume_ = 1.0f;
    std::chrono::steady_clock::time_point videoLastSeek_{};
    // 帧缓冲：解码线程只写最新帧，UI 定时器按 ~30fps 呈现（跳帧合并，不积压事件）
    std::mutex videoFrameMtx_;
    std::vector<std::uint8_t> videoFrameBgra_, videoPresentBuf_;
    int videoFrameW_ = 0, videoFrameH_ = 0, videoFrameStride_ = 0;
    bool videoFramePending_ = false;
    // 视频打开/切换取消：UI 与后台打开线程通过这两个标记协调关闭时机
    std::shared_ptr<std::atomic<bool>> videoCancel_, videoOpenDone_;
    std::shared_ptr<MediaRelay> videoRelay_;
    std::shared_ptr<DispatcherQueueTimer> videoPresentTimer_;
    bool videoHasFrame_ = false;
    int videoPresentW_ = 0, videoPresentH_ = 0, videoPresentStride_ = 0;
#ifdef _WIN32
    // 内嵌视频直呈：D3D11 复合交换链挂到 SwapChainPanel（Aquila 同款；软件帧回退）
    Microsoft::WRL::ComPtr<ID3D11Device> d3dDevice_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3dContext_;
    Microsoft::WRL::ComPtr<IDXGIFactory2> dxgiFactory_;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> dxgiChain_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> dxgiUpload_;
    unsigned dxgiW_ = 0, dxgiH_ = 0;
    bool dxgiAttached_ = false, dxgiFailed_ = false;
    int dxgiAttachTries_ = 0;
#endif
    std::shared_ptr<TextBlock> title_, caption_, pct_;
    std::shared_ptr<Button> starBtn_;
    std::shared_ptr<Image> stageImg_;
    int stageKind_ = -1;
    std::string stageFile_;      // -1 空 / 0 缩略图·封面 / 1 预览图
    std::set<int> prefetched_;
    std::shared_ptr<std::atomic<int>> liveGen_ =
        std::make_shared<std::atomic<int>>(0);
    int prefetchedGen_ = 0;
    std::function<void()> onClose_;
    std::function<void(const lrd::LinasApi::MediaItem&, bool)> onFav_;

    const lrd::LinasApi::MediaItem& Cur() const {
        return items_[static_cast<size_t>(index_)];
    }
    bool IsPlaceholder(int k) const {
        return grouped_ &&
               (k < 0 || k >= static_cast<int>(loaded_.size()) || !loaded_[static_cast<size_t>(k)]);
    }
    void InitGrouped() {
        grouped_ = true;
        lbSecs_.clear();
        int acc = 0;
        for (auto& g : source_.groups) {
            LbSec s;
            s.key = g.key;
            s.label = g.label.empty() ? g.key : g.label;
            s.start = acc;
            s.count = std::max(0, g.count);
            s.loaded = std::min(static_cast<int>(g.seed.size()), s.count);
            s.done = s.loaded >= s.count;
            lbSecs_.push_back(s);
            acc += s.count;
        }
        items_.assign(static_cast<size_t>(std::max(0, acc)), lrd::LinasApi::MediaItem{});
        loaded_.assign(static_cast<size_t>(std::max(0, acc)), 0);
        for (size_t si = 0; si < source_.groups.size(); ++si) {
            auto& seed = source_.groups[si].seed;
            const int n = std::min(static_cast<int>(seed.size()), lbSecs_[si].loaded);
            for (int i = 0; i < n; ++i) {
                const int k = lbSecs_[si].start + i;
                items_[static_cast<size_t>(k)] = seed[static_cast<size_t>(i)];
                loaded_[static_cast<size_t>(k)] = 1;
            }
        }
        source_.groups.clear();
        source_.groups.shrink_to_fit();
    }

    static lrd::LinasApi::MediaQuery LbQueryFor(const std::string& by,
                                                const std::string& order,
                                                const std::string& key, int offset,
                                                int limit) {
        lrd::LinasApi::MediaQuery mq;
        mq.order = order;
        mq.limit = limit;
        mq.offset = offset;
        if (by == "date" || by == "day") {
            mq.album = key;
        } else if (by == "place") {
            if (key.find(',') != std::string::npos)
                mq.place = key;
            else
                mq.city = key;
        } else if (by == "type") {
            mq.kind = key == "1" ? "image" : key == "2" ? "video" : key == "3" ? "audio" : "";
        } else if (by == "format") {
            mq.format = key;
        } else if (by == "path") {
            mq.dir = key;
        } else if (by == "person") {
            mq.person = std::atoll(key.c_str());
        } else if (by == "object" || by == "scene" || by == "label") {
            mq.ai = by + ":" + key;
        }
        return mq;
    }

    /** 确保下标 k 所在分组分页已取回（未加载时后台取一页，500/页） */
    void EnsureIndex(int k) {
        if (!grouped_ || k < 0 || k >= static_cast<int>(items_.size()) || !IsPlaceholder(k))
            return;
        int si = -1;
        for (int i = 0; i < static_cast<int>(lbSecs_.size()); ++i)
            if (k >= lbSecs_[static_cast<size_t>(i)].start &&
                k < lbSecs_[static_cast<size_t>(i)].start +
                        lbSecs_[static_cast<size_t>(i)].count) {
                si = i;
                break;
            }
        if (si < 0) return;
        auto& s = lbSecs_[static_cast<size_t>(si)];
        if (s.loading || s.done) return;
        s.loading = true;
        const int offset = s.loaded;
        int want = std::min(500, std::max(60, k - s.start - offset + 1));
        if (offset + want > s.count) want = s.count - offset;
        if (want <= 0) {
            s.done = true;
            s.loading = false;
            return;
        }
        const std::string baseUrl = ctx_.baseUrl;
        const std::string token = ctx_.token;
        const std::string by = source_.by, order = source_.order, key = s.key;
        std::weak_ptr<MediaLightbox> weak = shared_from_this();
        ShellCtx::RunAsync(
            [weak, baseUrl, token, by, order, key, offset, want, si] {
                lrd::LinasApi api(baseUrl);
                api.setToken(token);
                std::vector<lrd::LinasApi::MediaItem> list;
                int total = 0;
                std::string e;
                const bool ok = api.mediaQuery(
                    LbQueryFor(by, order, key, offset, want), list, total, e);
                xamlui::Dispatcher::instance().beginInvoke(
                    [weak, ok, list, si, offset, want] {
                        auto p = weak.lock();
                        if (!p || !p->overlay_ || !p->grouped_) return;
                        if (si < 0 || si >= static_cast<int>(p->lbSecs_.size())) return;
                        auto& sec = p->lbSecs_[static_cast<size_t>(si)];
                        sec.loading = false;
                        if (!ok) {
                            sec.done = true;
                            return;
                        }
                        const int n = static_cast<int>(list.size());
                        for (int i = 0; i < n && offset + i < sec.count; ++i) {
                            const int k = sec.start + offset + i;
                            if (k >= 0 && k < static_cast<int>(p->items_.size())) {
                                p->items_[static_cast<size_t>(k)] =
                                    std::move(list[static_cast<size_t>(i)]);
                                p->loaded_[static_cast<size_t>(k)] = 1;
                            }
                        }
                        sec.loaded += n;
                        if (n < want || sec.loaded >= sec.count) sec.done = true;
                        p->OnLbDataLoaded();
                    });
            },
            [] {});
    }

    /** 分页到达：重建占位胶卷格；若舞台正等当前项则重绘当前项 */
    void OnLbDataLoaded() {
        for (auto it = stripCellPh_.begin(); it != stripCellPh_.end();) {
            if (it->second && !IsPlaceholder(it->first)) {
                if (stripCells_.erase(it->first) > 0) stripImgs_.erase(it->first);
                it = stripCellPh_.erase(it);
            } else {
                ++it;
            }
        }
        if (stageWaitingIdx_ == index_ && !IsPlaceholder(index_)) {
            stageWaitingIdx_ = -1;
            Render();
        } else {
            UpdateCaption();
            RenderStrip();
        }
    }

    /** 舞台可视区尺寸（未布局时按控件/窗口估算） */
    Size StageViewport() const {
        float w = stage_ ? stage_->viewportWidth() : 0.0f;
        float h = stage_ ? stage_->viewportHeight() : 0.0f;
        if ((w <= 1.0f || h <= 1.0f) && stage_) {
            w = stage_->actualWidth();
            h = stage_->actualHeight();
        }
        return {w > 50.0f ? w : 50.0f, h > 50.0f ? h : 50.0f};
    }

    float ComputeFit() const {
        if (natW_ <= 0.0f || natH_ <= 0.0f) return 1.0f;
        const Size vp = StageViewport();
        const float f = std::min(vp.width / natW_, vp.height / natH_);
        return f > 0.0f ? f : 1.0f;
    }

    void ZoomStep(float factor) { ZoomTo(scale_ * factor); }

    void ZoomTo(float s) {
        if (!hasImg_ || natW_ <= 0.0f) return;
        scale_ = std::min(std::max(s, 0.05f), 8.0f);
        ApplyZoomLayout();
        UpdatePct();
    }

    void ApplyFit() { ZoomTo(ComputeFit()); }

    /** 按当前 scale_ 调整舞台图片尺寸并保持视觉中心 */
    void ApplyZoomLayout() {
        if (videoPanel_ && !stageImg_) {   // 视频子布局：面板随缩放比例变化
            ApplyVideoLayout();
            return;
        }
        if (!stageImg_) return;
        const Size vp = StageViewport();
        const float oldScale = scaleShown_;
        const Size oldVp = vpShown_;
        imgW_ = natW_ * scale_;
        imgH_ = natH_ * scale_;
        stageImg_->setWidth(imgW_);
        stageImg_->setHeight(imgH_);
        if (oldScale > 0.0f && oldVp.width > 1.0f &&
            (scale_ > oldScale + 1e-4f || scale_ < oldScale - 1e-4f)) {
            const float k = scale_ / oldScale;
            const float nx = (stage_->horizontalOffset() + oldVp.width * 0.5f) * k -
                             vp.width * 0.5f;
            const float ny = (stage_->verticalOffset() + oldVp.height * 0.5f) * k -
                             vp.height * 0.5f;
            stage_->changeView(nx > 0.0f ? nx : 0.0f, ny > 0.0f ? ny : 0.0f);
        } else if (scale_ <= ComputeFit() + 1e-4f) {
            stage_->changeView(0.0f, 0.0f);
        }
        scaleShown_ = scale_;
        vpShown_ = vp;
    }

    void UpdatePct() {
        if (!pct_) return;
        if (!hasImg_) {
            pct_->setText("封面");
            return;
        }
        const int pct = static_cast<int>(scale_ * 100.0f + 0.5f);
        pct_->setText(std::to_string(pct) + "%");
    }

    void OnKey(KeyEventArgs& e) {
        switch (e.key()) {
        case Key::Escape:
            Close();
            break;
        case Key::Left:
        case Key::Up:
            Go(index_ - 1);
            break;
        case Key::Right:
        case Key::Down:
            Go(index_ + 1);
            break;
        case Key::D0:
            ApplyFit();
            break;
        default:
            return;
        }
        e.setHandled(true);
    }

    void OnStagePressed(MouseEventArgs& e) {
        const Point p = e.getPosition(stage_.get());
        pressed_ = true;
        panMode_ = false;
        // 仅当按在图片矩形内才参与交互（黑边区域点击/拖动不切换、不缩放）
        {
            const float cx = p.x + stage_->horizontalOffset();
            const float cy = p.y + stage_->verticalOffset();
            onImage_ = hasImg_ && cx >= 0.0f && cx <= imgW_ && cy >= 0.0f &&
                       cy <= imgH_;
        }
        panMode_ = onImage_ && hasImg_ && scale_ > ComputeFit() + 1e-3f;
        px_ = p.x;
        py_ = p.y;
        sox_ = stage_->horizontalOffset();
        soy_ = stage_->verticalOffset();
        dragX_ = dragY_ = 0.0f;
        pressT_ = std::chrono::steady_clock::now();
    }

    void OnStageMoved(MouseEventArgs& e) {
        if (!pressed_ || !onImage_) return;
        const Point p = e.getPosition(stage_.get());
        dragX_ = p.x - px_;
        dragY_ = p.y - py_;
        if (panMode_)
            stage_->changeView(sox_ - dragX_, soy_ - dragY_);
    }

    void OnStageReleased(MouseEventArgs& e) {
        if (!pressed_) return;
        pressed_ = false;
        if (!onImage_) return;
        const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - pressT_)
                                 .count();
        if (panMode_) return;
        const float adx = dragX_ < 0 ? -dragX_ : dragX_;
        const float ady = dragY_ < 0 ? -dragY_ : dragY_;
        if (ady > 120.0f && ady > adx * 1.5f && ms < 700) {
            Close();
            return;
        }
        if (adx > 80.0f && adx > ady * 1.2f && ms < 700) {
            Go(index_ + (dragX_ < 0 ? 1 : -1));
            return;
        }
        if (adx < 5.0f && ady < 5.0f) {
            // 单击图片：未放大→放大约 2.5 倍，已放大→还原铺满（同 web）
            const Point p = e.getPosition(stage_.get());
            const float cx = p.x + stage_->horizontalOffset();
            const float cy = p.y + stage_->verticalOffset();
            if (cx < 0.0f || cx > imgW_ || cy < 0.0f || cy > imgH_) return;
            if (scale_ > ComputeFit() + 1e-3f)
                ApplyFit();
            else
                ZoomTo(std::max(1.0f, ComputeFit() * 2.5f));
        }
    }

    void Go(int index) {
        if (items_.empty()) return;
        if (index < 0) index = 0;
        if (index >= static_cast<int>(items_.size()))
            index = static_cast<int>(items_.size()) - 1;
        if (index == index_) return;
        index_ = index;
        Render();
        FocusManager::setFocus(stage_.get());
    }

    void ToggleFav() {
        if (items_.empty() || IsPlaceholder(index_)) return;
        auto& item = items_[static_cast<size_t>(index_)];
        item.favorite = !item.favorite;
        UpdateCaption();
        if (onFav_) onFav_(item, item.favorite);
    }

    void UpdateCaption() {
        if (items_.empty()) return;
        const auto& f = Cur();
        if (IsPlaceholder(index_)) {
            if (title_) title_->setText("加载中…");
            if (caption_)
                caption_->setText("加载中…（" + std::to_string(index_ + 1) + "/" +
                                  std::to_string(items_.size()) + "）");
            if (starBtn_) starBtn_->setContent(std::make_shared<String>("☆"));
            return;
        }
        if (title_) title_->setText(f.name.empty() ? f.path : f.name);
        if (caption_) {
            std::string text = f.name + " · " + (f.format.empty() ? "?" : f.format) +
                               " · " + HumanSize(f.size);
            if (f.durationMs > 0) text += " · " + MediaDurationText(f.durationMs);
            text += "（" + std::to_string(index_ + 1) + "/" +
                    std::to_string(items_.size()) + "）";
            caption_->setText(text);
        }
        if (starBtn_)
            starBtn_->setContent(std::make_shared<String>(f.favorite ? "★" : "☆"));
    }

    /** 当前条目后台预取邻图（±1/±2：缩略图+预览图，落盘缓存后切换零等待） */
    void PrefetchAround() {
        const int n = static_cast<int>(items_.size());
        std::vector<int> todo;
        for (int d = 1; d <= 2; ++d)
            for (const int i : {index_ - d, index_ + d}) {
                if (i < 0 || i >= n || !prefetched_.insert(i).second) continue;
                if (IsPlaceholder(i)) {
                    EnsureIndex(i);
                    continue;
                }
                todo.push_back(i);
            }
        if (todo.empty()) return;
        const std::string baseUrl = ctx_.baseUrl;
        const std::string token = ctx_.token;
        const auto items = items_;
        ShellCtx::RunAsync([baseUrl, token, todo, items] {
            lrd::LinasApi api(baseUrl);
            api.setToken(token);
            std::string ticket;
            ticket = CachedApiTicket(api);
            for (const int i : todo) {
                const auto& m = items[static_cast<size_t>(i)];
                if (m.kind == "video" || m.kind == "audio") {
                    FetchThumb(api, ticket, m);
                    continue;
                }
                FetchThumb(api, ticket, m);
                FetchPreview(api, ticket, m.path, m.mtime, m.size);
            }
        }, [] {});
    }

    /** 胶卷缩略格（固定槽位用；后台取一张缩略图回填；点击不切换，仅上下按钮生效） */
    std::shared_ptr<Border> MakeStripCell(int k) {
        if (k < 0 || k >= static_cast<int>(items_.size())) return nullptr;
        if (IsPlaceholder(k)) {
            EnsureIndex(k);
            auto cell = std::make_shared<Border>();
            cell->setWidth(72);
            cell->setHeight(58);
            cell->setCornerRadius(6.0f);
            cell->setBackground(Color::fromRgb(0x23262B));
            auto dot = MakeText("·", 14, Color::fromRgb(0x6B7280));
            dot->setHorizontalAlignment(HorizontalAlignment::Center);
            dot->setVerticalAlignment(VerticalAlignment::Center);
            cell->setChild(std::static_pointer_cast<Element>(dot));
            stripCellPh_[k] = true;
            return cell;
        }
        stripCellPh_[k] = false;
        const auto& m = items_[static_cast<size_t>(k)];
        auto cell = std::make_shared<Border>();
        cell->setWidth(72);
        cell->setHeight(58);
        cell->setCornerRadius(6.0f);
        cell->setBackground(Color::fromRgb(0x23262B));
        cell->setClipToBounds(true);
        auto img = std::make_shared<Image>();
        img->setWidth(72);
        img->setHeight(58);
        img->setStretch(Stretch::UniformToFill);
        if (m.kind == "video" || m.kind == "audio") {
            auto box = std::make_shared<Grid>();
            box->add(std::static_pointer_cast<Element>(img));
            auto badge = std::make_shared<Border>();
            badge->setBackground(Color::fromArgb(0x99000000));
            badge->setCornerRadius(10.0f);
            badge->setWidth(20);
            badge->setHeight(20);
            badge->setHorizontalAlignment(HorizontalAlignment::Center);
            badge->setVerticalAlignment(VerticalAlignment::Center);
            auto glyph = MakeText(m.kind == "video" ? "▶" : "♪", 10,
                                  Color::fromRgb(0xFFFFFF));
            glyph->setTextAlignment(render::TextAlignment::Center);
            glyph->setHorizontalAlignment(HorizontalAlignment::Center);
            glyph->setVerticalAlignment(VerticalAlignment::Center);
            badge->setChild(std::static_pointer_cast<Element>(glyph));
            box->add(std::static_pointer_cast<Element>(badge));
            cell->setChild(std::static_pointer_cast<Element>(box));
        } else {
            cell->setChild(std::static_pointer_cast<Element>(img));
        }
        const std::string key = "lb:" + std::to_string(k);
        ThumbScheduler().request(img, m, ctx_.baseUrl, ctx_.token, std::abs(k - index_),
                                 this, key);
        return cell;
    }

    void BuildStrip() {
        stripBody_ = std::make_shared<StackPanel>();
        stripBody_->setOrientation(Orientation::Vertical);
        stripBody_->setSpacing(4);
        stripScroll_->setContent(std::static_pointer_cast<Element>(stripBody_));
    }

    /** 固定槽位胶卷：格数按可视高度铺满（奇数格），选中项永远居中，数量不足时上下留空，
     *  整体上下居中；切换时只换格内容不滚动 */
    void RenderStrip() {
        if (!stripBody_ || items_.empty()) return;
        constexpr float kCellH = 58.0f;
        constexpr float kGap = 4.0f;
        const float vh = stripScroll_ ? stripScroll_->viewportHeight() : 0.0f;
        int slots = 5;
        if (vh > 1.0f) {
            slots = static_cast<int>((vh + kGap) / (kCellH + kGap));
            if (slots < 1) slots = 1;
            if (slots % 2 == 0) ++slots;   // 奇数格，选中项落在正中间
            if (slots > 61) slots = 61;
        }
        const int kHalf = slots / 2;
        const int total = static_cast<int>(items_.size());
        // 回收离当前太远的格子（±(半屏+8) 之外），避免缓存无限增长
        for (auto it = stripCells_.begin(); it != stripCells_.end();) {
            if (it->first < index_ - kHalf - 8 || it->first > index_ + kHalf + 8)
                it = stripCells_.erase(it);
            else
                ++it;
        }
        // 选中项优先、越近越优先：切换后重排所有排队中的胶卷缩略图任务
        ThumbScheduler().reprioritize(this, [this](const std::string& key) {
            if (key.size() > 3 && key.compare(0, 3, "lb:") == 0) {
                try {
                    return std::abs(std::stoi(key.substr(3)) - index_);
                } catch (...) {
                }
            }
            return 100000;
        });
        // 预加载：可视槽位外再各预取 4 张（候选超出未取到盘的缩略图，保持窗口始终充满）
        for (int d = kHalf + 1; d <= kHalf + 4; ++d)
            for (const int k : {index_ - d, index_ + d})
                if (k >= 0 && k < total) {
                    if (IsPlaceholder(k)) {
                        EnsureIndex(k);
                        continue;
                    }
                    ThumbScheduler().prefetch(items_[static_cast<size_t>(k)], ctx_.baseUrl,
                                              ctx_.token, 50 + d, this,
                                              "lb:" + std::to_string(k));
                }
        // 整列不足一屏时上下居中
        const float bodyH = static_cast<float>(slots) * (kCellH + kGap) - kGap;
        const float pad = vh > bodyH ? (vh - bodyH) * 0.5f : 0.0f;
        stripBody_->setMargin(Thickness(0.0f, pad, 0.0f, 0.0f));
        stripBody_->clear();
        for (int s = -kHalf; s <= kHalf; ++s) {
            const int k = index_ + s;
            if (k < 0 || k >= total) {
                // 数量不足：空槽占位（保持格子位置固定）
                auto blank = std::make_shared<Border>();
                blank->setWidth(72);
                blank->setHeight(58);
                blank->setBackground(Color::fromArgb(0x00000000));
                stripBody_->add(std::static_pointer_cast<Element>(blank));
                continue;
            }
            auto& cell = stripCells_[k];
            if (!cell) {
                cell = MakeStripCell(k);
                if (cell && IsPlaceholder(k)) EnsureIndex(k);
            }
            if (!cell) continue;
            if (s == 0) {
                cell->setBorderBrush(Color::fromRgb(0x4F8CFF));
                cell->setBorderThickness(Thickness(2.0f, 2.0f, 2.0f, 2.0f));
            } else {
                cell->setBorderThickness(Thickness(0.0f, 0.0f, 0.0f, 0.0f));
            }
            stripBody_->add(std::static_pointer_cast<Element>(cell));
        }
    }

    /** 灯箱右侧标尺（对齐相册页标尺）：滚动条式滑块 + 按月分组刻度 + 分组名 tip；点击/拖动定位 */
    void BuildLbRail() {
        lbRail_ = std::make_shared<Grid>();
        lbRail_->setWidth(26);
        lbRail_->setHorizontalAlignment(HorizontalAlignment::Right);
        lbRail_->setVerticalAlignment(VerticalAlignment::Stretch);
        // 让位到原生滚动条左侧（舞台右边距 36 + 滚动条宽 12 + 间隙 2）
        // 标尺贴窗口右缘（距右 4..30）；舞台滚动条在舞台右缘（距右 36..48），中间留 6px 不重叠
        lbRail_->setMargin(Thickness(0.0f, 50.0f, 4.0f, 60.0f));
        lbRailTrack_ = std::make_shared<Grid>();
        lbRailTrack_->setHorizontalAlignment(HorizontalAlignment::Stretch);
        lbRailTrack_->setVerticalAlignment(VerticalAlignment::Stretch);
        auto line = std::make_shared<Border>();
        line->setWidth(3);
        line->setCornerRadius(1.5f);
        line->setBackground(Color::fromArgb(0x44FFFFFF));
        line->setHorizontalAlignment(HorizontalAlignment::Center);
        line->setVerticalAlignment(VerticalAlignment::Stretch);
        lbRailTrack_->add(std::static_pointer_cast<Element>(line));
        lbGroups_.clear();
        if (grouped_) {
            // 单页进入：时间线覆盖全部分组（计数/起点来自分组清单，未加载条目也占位）
            for (const auto& s : lbSecs_)
                if (s.count > 0) lbGroups_.push_back({s.start, s.label});
        } else {
            for (int k = 0; k < static_cast<int>(items_.size()); ++k) {
                const auto& m = items_[static_cast<size_t>(k)];
                const long long ts = m.taken > 0 ? m.taken : m.mtime;
                std::string key = "未知";
                if (ts > 0) {
                    const std::time_t t = static_cast<std::time_t>(ts);
                    std::tm tmv{};
#ifdef _WIN32
                    localtime_s(&tmv, &t);
#else
                    localtime_r(&t, &tmv);
#endif
                    char buf[16];
                    std::snprintf(buf, sizeof(buf), "%04d-%02d", tmv.tm_year + 1900,
                                  tmv.tm_mon + 1);
                    key = buf;
                }
                if (lbGroups_.empty() || lbGroups_.back().second != key)
                    lbGroups_.push_back({k, key});
            }
        }
        lbTicks_.clear();
        lbTickBars_.clear();
        const int gn = static_cast<int>(lbGroups_.size());
        for (int gi = 0; gi < gn; ++gi) {
            const int start = lbGroups_[static_cast<size_t>(gi)].first;
            auto tickHit = std::make_shared<Border>();
            tickHit->setWidth(22);
            tickHit->setHeight(14);
            tickHit->setBackground(Color::fromArgb(0x01000000));
            tickHit->setHorizontalAlignment(HorizontalAlignment::Center);
            tickHit->setVerticalAlignment(VerticalAlignment::Top);
            auto bar = std::make_shared<Border>();
            bar->setWidth(12);
            bar->setHeight(2);
            bar->setCornerRadius(1.0f);
            bar->setBackground(Color::fromArgb(0x99FFFFFF));
            bar->setHorizontalAlignment(HorizontalAlignment::Center);
            bar->setVerticalAlignment(VerticalAlignment::Center);
            tickHit->setChild(std::static_pointer_cast<Element>(bar));
            const int startIdx = start;
            tickHit->MouseDown += [this, startIdx](Object&, MouseEventArgs& e) {
                e.setHandled(true);
                Go(startIdx);
            };
            const int giIdx = gi;
            tickHit->MouseEnter += [this, giIdx](Object&, MouseEventArgs&) {
                lbTipHover_ = true;
                ShowLbTipForGroup(giIdx);
            };
            tickHit->MouseLeave += [this](Object&, MouseEventArgs&) {
                lbTipHover_ = false;
                HideLbTip();
            };
            lbRailTrack_->add(std::static_pointer_cast<Element>(tickHit));
            lbTicks_.push_back(tickHit);
            lbTickBars_.push_back(bar);
        }
        // 游标：同 web .lb-rail-thumb 蓝色圆球（14×14，2px 深色描边，指示当前位置）
        lbThumb_ = std::make_shared<Border>();
        lbThumb_->setWidth(14);
        lbThumb_->setHeight(14);
        lbThumb_->setCornerRadius(7.0f);
        lbThumb_->setBackground(Color::fromRgb(0x4F8CFF));
        lbThumb_->setBorderBrush(Color::fromRgb(0x0B0C0E));
        lbThumb_->setBorderThickness(Thickness(2.0f, 2.0f, 2.0f, 2.0f));
        lbThumb_->setHorizontalAlignment(HorizontalAlignment::Center);
        lbThumb_->setVerticalAlignment(VerticalAlignment::Top);
        lbRailTrack_->add(std::static_pointer_cast<Element>(lbThumb_));
        lbRail_->add(std::static_pointer_cast<Element>(lbRailTrack_));
        // 分组名 tip（左侧浮出，自动收起）
        lbTip_ = std::make_shared<Border>();
        lbTip_->setBackground(Color::fromArgb(0xDD111827));
        lbTip_->setCornerRadius(8.0f);
        lbTip_->setPadding(Thickness(10.0f, 5.0f, 10.0f, 5.0f));
        lbTip_->setHorizontalAlignment(HorizontalAlignment::Right);
        lbTip_->setVerticalAlignment(VerticalAlignment::Top);
        lbTip_->setMargin(Thickness(0.0f, 0.0f, 34.0f, 0.0f));
        lbTip_->setVisibility(Visibility::Collapsed);
        lbTipText_ = MakeText("", 12, Color::fromRgb(0xFFFFFF));
        lbTip_->setChild(lbTipText_);
        lbRail_->add(std::static_pointer_cast<Element>(lbTip_));
        lbRailTrack_->MouseDown += [this](Object&, MouseEventArgs& e) {
            lbRailDrag_ = true;
            lbRailTrack_->captureMouse();
            lbLastScrubIdx_ = -1;
            lbLastScrubAt_ = std::chrono::steady_clock::time_point{};
            SeekLbRail(e.getPosition(lbRailTrack_.get()).y, true);
        };
        lbRailTrack_->MouseMove += [this](Object&, MouseEventArgs& e) {
            if (lbRailDrag_) SeekLbRail(e.getPosition(lbRailTrack_.get()).y, false);
        };
        lbRailTrack_->MouseUp += [this](Object&, MouseEventArgs& e) {
            if (!lbRailDrag_) return;
            lbRailDrag_ = false;
            lbRailTrack_->releaseMouse();   // 必须释放捕获，否则后续所有点击都被轨道吞掉
            SeekLbRail(e.getPosition(lbRailTrack_.get()).y, true);
        };
        overlay_->add(std::static_pointer_cast<Element>(lbRail_));
        lbTipTimer_ =
            Dispatcher::instance().createTimer(std::chrono::milliseconds(1200));
        if (lbTipTimer_) {
            lbTipTimer_->setIsRepeating(false);
            lbTipTimer_->Tick += [this](Object&, EventArgs&) {
                if (!lbTipHover_) HideLbTip();
            };
        }
    }

    void HideLbTip() {
        if (lbTip_) lbTip_->setVisibility(Visibility::Collapsed);
    }

    void PositionLbTip(float frac, const std::string& text) {
        if (!lbTip_ || !lbTipText_) return;
        lbTipText_->setText(text);
        const float H = lbRailTrack_ ? lbRailTrack_->actualHeight() : 0.0f;
        float top = frac * H - 12.0f;
        if (top < 0.0f) top = 0.0f;
        lbTip_->setMargin(Thickness(0.0f, top, 34.0f, 0.0f));
        lbTip_->setVisibility(Visibility::Visible);
        if (lbTipTimer_) lbTipTimer_->start();
    }

    void ShowLbTipForGroup(int gi) {
        if (!lbTip_ || gi < 0 || gi >= static_cast<int>(lbGroups_.size())) return;
        const int n = std::max(1, static_cast<int>(items_.size()));
        const float frac =
            n > 1 ? static_cast<float>(lbGroups_[static_cast<size_t>(gi)].first) /
                        static_cast<float>(n - 1)
                  : 0.0f;
        PositionLbTip(std::min(std::max(frac, 0.0f), 1.0f),
                      lbGroups_[static_cast<size_t>(gi)].second);
    }

    void UpdateLbRail() {
        if (!lbRail_ || lbGroups_.empty()) return;
        const float H = lbRailTrack_ ? lbRailTrack_->actualHeight() : 0.0f;
        if (H <= 10.0f) return;
        const int n = static_cast<int>(items_.size());
        const float denom = n > 1 ? static_cast<float>(n - 1) : 1.0f;
        for (size_t gi = 0; gi < lbTicks_.size(); ++gi) {
            const float frac = std::min(
                std::max(static_cast<float>(lbGroups_[gi].first) / denom, 0.0f),
                1.0f);
            if (lbTicks_[gi])
                lbTicks_[gi]->setMargin(Thickness(0.0f, frac * H - 7.0f, 0.0f, 0.0f));
            const bool past = lbGroups_[gi].first <= index_;
            if (gi < lbTickBars_.size() && lbTickBars_[gi])
                lbTickBars_[gi]->setBackground(past ? Color::fromArgb(0xFF4F8CFF)
                                                    : Color::fromArgb(0x99FFFFFF));
        }
        float tfrac = n > 1 ? static_cast<float>(index_) / denom : 0.0f;
        tfrac = std::min(std::max(tfrac, 0.0f), 1.0f);
        if (lbThumb_) {
            const float radius = 7.0f;
            float top = tfrac * H - radius;
            if (top < 0.0f) top = 0.0f;
            if (top > H - radius * 2.0f) top = std::max(0.0f, H - radius * 2.0f);
            lbThumb_->setMargin(Thickness(0.0f, top, 0.0f, 0.0f));
        }
        if (!lbTipHover_) {
            int gi = 0;
            for (size_t k = 0; k < lbGroups_.size(); ++k)
                if (lbGroups_[k].first <= index_) gi = static_cast<int>(k);
            const std::string label = lbGroups_[static_cast<size_t>(gi)].second;
            PositionLbTip(tfrac, label + " ·（" + std::to_string(index_ + 1) +
                                       "/" + std::to_string(std::max(1, n)) +
                                       "）");
        }
    }

    void SeekLbRail(float y, bool immediate) {
        if (!lbRailTrack_) return;
        const float H = lbRailTrack_->actualHeight();
        if (H <= 10.0f) return;
        const int n = static_cast<int>(items_.size());
        if (n <= 0) return;
        const float frac = std::min(std::max(y / H, 0.0f), 1.0f);
        const int idx = static_cast<int>(
            frac * static_cast<float>(std::max(0, n - 1)) + 0.5f);
        if (!immediate) {
            if (idx == lbLastScrubIdx_) return;
            const auto now = std::chrono::steady_clock::now();
            const long long ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - lbLastScrubAt_)
                    .count();
            if (ms < 110) return;
            lbLastScrubIdx_ = idx;
            lbLastScrubAt_ = now;
        }
        if (idx != index_)
            Go(idx);
        else
            UpdateLbRail();
    }

    /** 视频/音频：用内置播放器窗口打开原文件（对齐 web 灯箱内嵌播放） */
    void OpenInPlayer(const lrd::LinasApi::MediaItem& item) {
        const std::string baseUrl = ctx_.baseUrl;
        const std::string token = ctx_.token;
        ShellCtx::RunAsync([baseUrl, token, item] {
            lrd::LinasApi api(baseUrl);
            api.setToken(token);
            std::string ticket;
            ticket = CachedApiTicket(api);
            PlayerRequest req;
            req.streamUrl = baseUrl + "/api/media/file?path=" + UrlEnc(item.path) +
                            "&ticket=" + UrlEnc(ticket);
            req.title = item.name;
            PlayVideo(req, {});
        }, [] {});
    }

    void SetVideoControlsVisible(bool on) {
        if (videoCtlRow_)
            videoCtlRow_->setVisibility(on ? Visibility::Visible : Visibility::Collapsed);
    }

    static std::string FmtVideoTime(long long ms) {
        if (ms < 0) ms = 0;
        const long long sec = ms / 1000;
        char buf[32];
        if (sec >= 3600)
            std::snprintf(buf, sizeof(buf), "%lld:%02lld:%02lld", sec / 3600,
                          (sec % 3600) / 60, sec % 60);
        else
            std::snprintf(buf, sizeof(buf), "%02lld:%02lld", sec / 60, sec % 60);
        return buf;
    }

    static void LayoutSlider(Grid* track, Border* fill, Border* thumb, float frac,
                             float fallbackW) {
        if (!track || !fill || !thumb) return;
        float W = track->actualWidth();
        if (W <= 1.0f) W = fallbackW;
        frac = std::min(std::max(frac, 0.0f), 1.0f);
        fill->setWidth(frac * W);
        const float th = thumb->width() > 1.0f ? thumb->width() : 12.0f;
        float left = frac * W - th * 0.5f;
        if (left < 0.0f) left = 0.0f;
        if (left > W - th) left = std::max(0.0f, W - th);
        thumb->setMargin(Thickness(left, 0.0f, 0.0f, 0.0f));
    }

    void UpdateVideoProgress() {
        if (!progTrack_ || videoSeeking_) return;
        long long dur = 0, pos = 0;
        if (videoFf_ && videoOpenDone_ && videoOpenDone_->load()) {
            dur = videoFf_->DurationMs();
            pos = videoFf_->PositionMs();
        }
        if (dur < 0) dur = 0;
        if (pos < 0) pos = 0;
        if (pos > dur && dur > 0) pos = dur;
        const float frac = dur > 0 ? static_cast<float>(pos) / static_cast<float>(dur) : 0.0f;
        LayoutSlider(progTrack_.get(), progFill_.get(), progThumb_.get(), frac, 200.0f);
        if (videoTimeText_)
            videoTimeText_->setText(FmtVideoTime(pos) + " / " + FmtVideoTime(dur));
    }

    void ScrubProgress(float x, bool commit) {
        if (!progTrack_ || !videoFf_) return;
        const float W = progTrack_->actualWidth() > 1.0f ? progTrack_->actualWidth() : 200.0f;
        const float frac = std::min(std::max(x / W, 0.0f), 1.0f);
        LayoutSlider(progTrack_.get(), progFill_.get(), progThumb_.get(), frac, 200.0f);
        const long long dur = std::max(0LL, videoFf_->DurationMs());
        const long long pos = static_cast<long long>(frac * static_cast<float>(dur));
        if (videoTimeText_)
            videoTimeText_->setText(FmtVideoTime(pos) + " / " + FmtVideoTime(dur));
        const auto now = std::chrono::steady_clock::now();
        const long long ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - videoLastSeek_).count();
        if (!commit && ms < 120) return;
        videoLastSeek_ = now;
        videoFf_->Seek(pos);
        if (videoFf_->IsPaused()) {
            videoFf_->Play();
            if (videoPauseBtn_) videoPauseBtn_->setContent(std::make_shared<String>("⏸"));
        }
    }

    void UpdateVolumeUi() {
        if (videoVolBtn_)
            videoVolBtn_->setContent(std::make_shared<String>(
                (videoMuted_ || videoVolume_ <= 0.001f) ? "🔇" : (videoVolume_ < 0.5f ? "🔈" : "🔊")));
        LayoutSlider(volTrack_.get(), volFill_.get(), volThumb_.get(), videoVolume_, 80.0f);
    }

    void ScrubVolume(float x) {
        if (!volTrack_) return;
        const float W = volTrack_->actualWidth() > 1.0f ? volTrack_->actualWidth() : 80.0f;
        videoVolume_ = std::min(std::max(x / W, 0.0f), 1.0f);
        if (videoVolume_ > 0.0f) videoMuted_ = false;
        if (videoFf_) {
            videoFf_->SetVolume(videoVolume_);
            videoFf_->SetMuted(videoMuted_);
        }
        UpdateVolumeUi();
    }

    /** 灯箱视频封面更新（后台取到缩略图后垫底显示） */
    void SetVideoCover(const std::string& file) {
        if (auto img = videoCoverImg_.lock()) {
            img->loadFromFile(file);
            img->invalidateVisual();
        }
    }

    static std::pair<float, float> CachedVideoSize(const std::string& path) {
        static std::mutex m;
        static std::map<std::string, std::pair<float, float>> cache;
        std::lock_guard<std::mutex> lk(m);
        auto it = cache.find(path);
        return it == cache.end() ? std::pair<float, float>{0.0f, 0.0f} : it->second;
    }

    static void StoreVideoSize(const std::string& path, float w, float h) {
        static std::mutex m;
        static std::map<std::string, std::pair<float, float>> cache;
        std::lock_guard<std::mutex> lk(m);
        cache[path] = {w, h};
    }

    /** 后台探测视频显示尺寸（含旋转方向），让缩放百分比与铺满以视频原生尺寸为准 */
    void ProbeVideoSize(const lrd::LinasApi::MediaItem& item) {
        const std::string baseUrl = ctx_.baseUrl;
        const std::string token = ctx_.token;
        const std::string path = item.path;
        const int gen = gen_;
        std::weak_ptr<MediaLightbox> weak = shared_from_this();
        ShellCtx::RunAsync([weak, baseUrl, token, path, gen] {
#ifdef _WIN32
            const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#endif
            lrd::LinasApi api(baseUrl);
            api.setToken(token);
            std::string ticket = CachedApiTicket(api);
            if (ticket.empty()) api.ticket(ticket);
            const std::string url = baseUrl + "/api/media/file?path=" + UrlEnc(path) +
                                    "&ticket=" + UrlEnc(ticket);
            auto ff = std::make_shared<FfPlayer>();
            std::string err;
            bool ok = ff->Open(url, nullptr, err);
            std::shared_ptr<MediaRelay> relay;
            if (!ok) {
                ff->Close();
                relay = std::make_shared<MediaRelay>();
                if (relay->start(url)) ok = ff->Open(relay->localUrl(), nullptr, err);
            }
            const int w = ok ? ff->VideoWidth() : 0;
            const int h = ok ? ff->VideoHeight() : 0;
            ff->Close();
            if (relay) relay->stop();
#ifdef _WIN32
            if (SUCCEEDED(co)) CoUninitialize();
#endif
            if (w <= 0 || h <= 0) return;
            StoreVideoSize(path, static_cast<float>(w), static_cast<float>(h));
            xamlui::Dispatcher::instance().beginInvoke([weak, gen, w, h] {
                auto p = weak.lock();
                if (!p || gen != p->gen_ || !p->videoPanel_ || p->videoFf_) return;
                p->natW_ = static_cast<float>(w);
                p->natH_ = static_cast<float>(h);
                p->scale_ = p->ComputeFit();
                p->ApplyVideoLayout();
                p->UpdatePct();
            });
        }, [] {});
    }

    /** 视频子布局：封面垫底 + 中央播放按钮 + SwapChainPanel 帧呈现；
     *  布局尺寸与图片一致（natW×natH×scale 居中，默认按视口铺满） */
    void BuildVideoLayout(const lrd::LinasApi::MediaItem& item) {
        videoLayout_ = std::make_shared<Grid>();
        videoLayout_->setBackground(Color::fromRgb(0x000000));
        videoLayout_->setClipToBounds(true);
        videoLayout_->setHorizontalAlignment(HorizontalAlignment::Center);
        videoLayout_->setVerticalAlignment(VerticalAlignment::Center);
        auto cover = std::make_shared<Image>();
        cover->setStretch(Stretch::UniformToFill);
        cover->setHorizontalAlignment(HorizontalAlignment::Stretch);
        cover->setVerticalAlignment(VerticalAlignment::Stretch);
        videoCoverImg_ = cover;
        videoLayout_->add(std::static_pointer_cast<Element>(cover));
        videoPanel_ = std::make_shared<SwapChainPanel>();
        videoPanel_->setHorizontalAlignment(HorizontalAlignment::Stretch);
        videoPanel_->setVerticalAlignment(VerticalAlignment::Stretch);
        videoPanel_->setContentStretch(Stretch::UniformToFill);
        videoPanel_->setVisibility(Visibility::Collapsed);
        videoLayout_->add(std::static_pointer_cast<Element>(videoPanel_));
        videoPanel_->MouseDown += [self = shared_from_this()](Object&,
                                                              MouseEventArgs&) {
            if (self->videoFf_ && self->videoOpenDone_ &&
                self->videoOpenDone_->load()) {
                if (self->videoFf_->IsPaused())
                    self->videoFf_->Play();
                else
                    self->videoFf_->Pause();
                if (self->videoPauseBtn_)
                    self->videoPauseBtn_->setContent(std::make_shared<String>(
                        self->videoFf_->IsPaused() ? "▶" : "⏸"));
            }
        };
        // 播放按钮居中：点击开始内嵌播放并隐藏
        videoPlayBtn_ = MakeBtn("▶", [self = shared_from_this(), item] {
            if (self->videoPlayBtn_)
                self->videoPlayBtn_->setVisibility(Visibility::Collapsed);
            self->StartInlineVideo(item);
        });
        videoPlayBtn_->setWidth(64);
        videoPlayBtn_->setHeight(64);
        videoPlayBtn_->setCornerRadius(32.0f);
        videoPlayBtn_->setHorizontalAlignment(HorizontalAlignment::Center);
        videoPlayBtn_->setVerticalAlignment(VerticalAlignment::Center);
        videoLayout_->add(std::static_pointer_cast<Element>(videoPlayBtn_));
        stage_->setContent(std::static_pointer_cast<Element>(videoLayout_));
        // 封面垫底（预览图/缩略图缓存）；未缓存时先按 16:9 占位，后台补取预览图
        const std::string pvPath = PreviewCachePathOf(item.path, item.mtime, item.size);
        const std::string thPath = ThumbCachePathOf(item);
        std::string coverFile;
        if (CacheFileUsable(pvPath))
            coverFile = pvPath;
        else if (CacheFileUsable(thPath))
            coverFile = thPath;
        if (!coverFile.empty()) {
            if (auto img = videoCoverImg_.lock()) {
                img->loadFromFile(coverFile);
                const Size nat = img->naturalSize();
                if (!nat.isEmpty()) {
                    natW_ = nat.width;
                    natH_ = nat.height;
                }
            }
        }
        if (natW_ <= 0.0f || natH_ <= 0.0f) {
            natW_ = 1280.0f;
            natH_ = 720.0f;
        }
        if (item.kind == "video") {
            const auto dims = CachedVideoSize(item.path);
            if (dims.first > 0.0f && dims.second > 0.0f) {
                natW_ = dims.first;
                natH_ = dims.second;
            } else {
                ProbeVideoSize(item);
            }
        }
        hasImg_ = true;
        stageImg_ = nullptr;
        stageKind_ = -1;
        scale_ = ComputeFit();
        scaleShown_ = 0.0f;
        ApplyVideoLayout();
        UpdatePct();
        if (coverFile.empty()) {
            std::weak_ptr<MediaLightbox> weak = shared_from_this();
            const std::string baseUrl = ctx_.baseUrl;
            const std::string token = ctx_.token;
            const auto itemCopy = item;
            ShellCtx::RunAsync([baseUrl, token, itemCopy, weak] {
                lrd::LinasApi api(baseUrl);
                api.setToken(token);
                std::string ticket = CachedApiTicket(api);
                if (ticket.empty()) api.ticket(ticket);
                const std::string file = FetchThumb(api, ticket, itemCopy);
                if (file.empty()) return;
                xamlui::Dispatcher::instance().beginInvoke([weak, file] {
                    if (auto p = weak.lock()) p->SetVideoCover(file);
                });
            }, [] {});
        }
        SetVideoControlsVisible(true);
        if (videoPauseBtn_)
            videoPauseBtn_->setContent(std::make_shared<String>("⏸"));
        UpdateVideoProgress();
        UpdateVolumeUi();
    }

    /** 大图区域内嵌播放：FfPlayer 帧回调 → SwapChainPanel，缩放/铺满与图片一致 */
    void StartInlineVideo(const lrd::LinasApi::MediaItem& item) {
        StopInlineVideo();
        if (!videoPanel_) return;
        // 呈现定时器在 UI 线程启动（解码线程不触碰 UI 对象）
        EnsureVideoPresentTimer();
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        auto openDone = std::make_shared<std::atomic<bool>>(false);
        videoCancel_ = cancel;
        videoOpenDone_ = openDone;
        auto ff = std::make_shared<FfPlayer>();
        videoFf_ = ff;
        ff->SetVolume(videoVolume_);
        ff->SetMuted(videoMuted_);
        auto relay = std::make_shared<MediaRelay>();
        videoRelay_ = relay;
        std::weak_ptr<MediaLightbox> weak = shared_from_this();
        const int gen = gen_;
        ff->SetFrameCallback(
            [weak, cancel](const std::uint8_t* bgra, int w, int h, int stride) {
                if (cancel->load()) return;
                auto self = weak.lock();
                if (!self) return;
                // 解码线程：只拷贝最新帧（跳帧合并），呈现交给 UI 定时器
                std::lock_guard<std::mutex> lk(self->videoFrameMtx_);
                self->videoFrameW_ = w;
                self->videoFrameH_ = h;
                self->videoFrameStride_ = stride;
                const size_t bytes = static_cast<size_t>(stride) * h;
                if (self->videoFrameBgra_.size() != bytes)
                    self->videoFrameBgra_.resize(bytes);
                std::memcpy(self->videoFrameBgra_.data(), bgra, bytes);
                self->videoFramePending_ = true;
            });
        const std::string baseUrl = ctx_.baseUrl;
        const std::string token = ctx_.token;
        const std::string path = item.path;
        ShellCtx::RunAsync([weak, ff, relay, cancel, openDone, baseUrl, token, path, gen] {
            // WASAPI 需要本线程 COM 公寓；线程保持存活到播放结束（切走/关闭后收尾）
#ifdef _WIN32
            const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#endif
            lrd::LinasApi api(baseUrl);
            api.setToken(token);
            std::string ticket = CachedApiTicket(api);
            if (ticket.empty()) api.ticket(ticket);
            std::string err;
            const std::string url = baseUrl + "/api/media/file?path=" +
                                    UrlEnc(path) + "&ticket=" + UrlEnc(ticket);
            bool ok = false;
            // 先直连；失败则与独立播放器一致走本地中继（隧道/TLS 受限场景）
            VideoDbg("open begin " + path);
            if (!cancel->load()) ok = ff->Open(url, nullptr, err);
            VideoDbg("open direct ok=" + std::to_string((int)ok) + " err=" + err);
            if (!ok && !cancel->load()) {
                ff->Close();
                if (relay->start(url)) {
                    std::string relayErr;
                    ok = ff->Open(relay->localUrl(), nullptr, relayErr);
                    if (!ok) err = relayErr;
                }
            }
            if (ok && !cancel->load()) ff->Play();
            VideoDbg(std::string("play started ok=") + std::to_string((int)ok) +
                     " vw=" + std::to_string(ff->VideoWidth()) +
                     " vh=" + std::to_string(ff->VideoHeight()));
            openDone->store(true);
            if (ok && !cancel->load()) {
                // 播放期间保持公寓线程存活；StopInlineVideo 置 cancel 后由本线程 Close
                while (!cancel->load())
                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                ff->Close();
                relay->stop();
#ifdef _WIN32
                if (SUCCEEDED(co)) CoUninitialize();
#endif
                return;
            }
            // 已被切换/关闭（或打开失败）：由本线程收尾释放，避免与 UI 线程并发 Close
            ff->Close();
            relay->stop();
            if (!ok && !cancel->load()) {
                xamlui::Dispatcher::instance().beginInvoke([weak, gen, err, ff] {
                    if (auto p = weak.lock()) {
                        if (gen != p->gen_ || p->videoFf_ != ff) return;
                        if (p->caption_) p->caption_->setText("播放失败：" + err);
                        p->StopInlineVideo();
                        if (p->videoPlayBtn_)
                            p->videoPlayBtn_->setVisibility(Visibility::Visible);
                    }
                });
            }
#ifdef _WIN32
            if (SUCCEEDED(co)) CoUninitialize();
#endif
        }, [] {});
    }

    void StopInlineVideo() {
        if (videoCancel_) videoCancel_->store(true);
        if (videoPresentTimer_) videoPresentTimer_->stop();
        const bool openDone = videoOpenDone_ && videoOpenDone_->load();
        if (videoFf_) {
            auto ff = std::move(videoFf_);
            videoFf_.reset();
            // Open 尚未返回时置中断标记；Close 统一由后台公寓线程收尾（避免跨线程并发 Close）
            if (!openDone) ff->Abort();
        }
        if (videoRelay_) videoRelay_.reset();   // 后台线程收尾 stop
        {
            std::lock_guard<std::mutex> lk(videoFrameMtx_);
            videoFramePending_ = false;
            videoFrameBgra_.clear();
        }
        if (videoSeeking_) {
            videoSeeking_ = false;
            if (progTrack_) progTrack_->releaseMouse();
        }
        if (videoVolDragging_) {
            videoVolDragging_ = false;
            if (volTrack_) volTrack_->releaseMouse();
        }
        videoCancel_.reset();
        videoOpenDone_.reset();
        videoHasFrame_ = false;
        ResetVideoPresenter();
        // 保留布局/播放按钮（切条目时由 Render 统一释放），仅清画面并收回封面态
        if (videoPanel_) {
            videoPanel_->clearSoftwareFrame();
            videoPanel_->setVisibility(Visibility::Collapsed);
        }
        UpdateVideoProgress();
    }

#ifdef _WIN32
    bool EnsureVideoD3d() {
        if (d3dDevice_) return true;
        if (dxgiFailed_) return false;
        Microsoft::WRL::ComPtr<IDXGIFactory1> f1;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&f1))) || !f1 ||
            FAILED(f1.As(&dxgiFactory_)) || !dxgiFactory_) {
            dxgiFailed_ = true;
            return false;
        }
        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0,
                                             D3D_FEATURE_LEVEL_10_1,
                                             D3D_FEATURE_LEVEL_9_3};
        D3D_FEATURE_LEVEL got{};
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                     levels, 3, D3D11_SDK_VERSION, &d3dDevice_, &got,
                                     &d3dContext_))) {
            dxgiFailed_ = true;
            return false;
        }
        return true;
    }

    bool EnsureVideoSwapChain(unsigned w, unsigned h) {
        if (!videoPanel_ || dxgiFailed_) return false;
        if (!EnsureVideoD3d()) return false;
        if (dxgiChain_ && w == dxgiW_ && h == dxgiH_) {
            if (dxgiAttached_) return true;
            if (videoPanel_->attachSwapChain(dxgiChain_.Get())) {
                dxgiAttached_ = true;
                return true;
            }
            if (++dxgiAttachTries_ >= 120) dxgiFailed_ = true;   // 上限定格回退软件帧
            return false;
        }
        if (dxgiChain_) {
            if (dxgiAttached_ && videoPanel_) videoPanel_->attachSwapChain(nullptr);
            dxgiChain_.Reset();
            dxgiUpload_.Reset();
            dxgiAttached_ = false;
            dxgiAttachTries_ = 0;
        }
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Width = w;
        desc.Height = h;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.Stereo = FALSE;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.Scaling = DXGI_SCALING_STRETCH;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
        if (FAILED(dxgiFactory_->CreateSwapChainForComposition(d3dDevice_.Get(), &desc,
                                                               nullptr, &dxgiChain_))) {
            dxgiChain_.Reset();
            dxgiFailed_ = true;
            return false;
        }
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        if (FAILED(d3dDevice_->CreateTexture2D(&td, nullptr, &dxgiUpload_))) {
            dxgiChain_.Reset();
            dxgiUpload_.Reset();
            dxgiFailed_ = true;
            return false;
        }
        dxgiW_ = w;
        dxgiH_ = h;
        auto* dbgWin = videoPanel_->ownerWindow();
        VideoDbg(std::string("attach pre win=") + std::to_string(dbgWin != nullptr) +
                 " comp=" + std::to_string(dbgWin && dbgWin->compositor() != nullptr) +
                 " target=" + std::to_string(dbgWin && dbgWin->compositionTarget() != nullptr));
        if (!videoPanel_->attachSwapChain(dxgiChain_.Get())) {
            VideoDbg("attach failed try=" + std::to_string(dxgiAttachTries_));
            return false;
        }
        dxgiAttached_ = true;
        VideoDbg("attach ok " + std::to_string(w) + "x" + std::to_string(h));
        return true;
    }

    bool PresentVideoFrame(const std::uint8_t* bgra, int w, int h, int stride) {
        if (!bgra || w <= 0 || h <= 0 || stride <= 0) return false;
        if (!EnsureVideoSwapChain(static_cast<unsigned>(w), static_cast<unsigned>(h)))
            return false;
        if (!dxgiChain_ || !dxgiUpload_ || !d3dContext_) return false;
        Microsoft::WRL::ComPtr<ID3D11Texture2D> back;
        if (FAILED(dxgiChain_->GetBuffer(0, IID_PPV_ARGS(&back))) || !back)
            return false;
        d3dContext_->UpdateSubresource(dxgiUpload_.Get(), 0, nullptr, bgra,
                                       static_cast<UINT>(stride), 0);
        d3dContext_->CopyResource(back.Get(), dxgiUpload_.Get());
        // 同步 Present(1,0) 由 vsync 节流：Present(0,0) 在 WUC 下会跳帧呈 PPT 感
        return SUCCEEDED(dxgiChain_->Present(1, 0));
    }

    void ResetVideoPresenter() {
        if (dxgiAttached_ && videoPanel_) videoPanel_->attachSwapChain(nullptr);
        dxgiAttached_ = false;
        dxgiChain_.Reset();
        dxgiUpload_.Reset();
        dxgiW_ = dxgiH_ = 0;
        dxgiAttachTries_ = 0;
        dxgiFailed_ = false;
    }
#else
    bool PresentVideoFrame(const std::uint8_t*, int, int, int) { return false; }
    void ResetVideoPresenter() {}
#endif

    void EnsureVideoPresentTimer() {
        if (videoPresentTimer_) {
            videoPresentTimer_->start();
            return;
        }
        videoPresentTimer_ =
            Dispatcher::instance().createTimer(std::chrono::milliseconds(33));
        if (videoPresentTimer_) {
            videoPresentTimer_->setIsRepeating(true);
            videoPresentTimer_->Tick += [weak = std::weak_ptr<MediaLightbox>(
                                             shared_from_this())](Object&,
                                                                  EventArgs&) {
                if (auto self = weak.lock()) {
                    self->UpdateVideoProgress();
                    self->PresentPendingVideo();
                }
            };
            videoPresentTimer_->start();
        }
    }

    /** UI 线程呈现最新帧：限速 ~30fps、跳帧合并，避免解码线程直接打满渲染 */
    void PresentPendingVideo() {
        if (!videoPanel_ || !videoFf_) return;
        static int dbgTicks = 0;
        if (++dbgTicks <= 5 || dbgTicks % 30 == 0)
            VideoDbg("tick=" + std::to_string(dbgTicks) +
                     " vis=" + std::to_string((int)videoPanel_->visibility()));
        int w = 0, h = 0, stride = 0;
        bool haveNew = false;
        {
            std::lock_guard<std::mutex> lk(videoFrameMtx_);
            if (videoFramePending_ && !videoFrameBgra_.empty()) {
                w = videoFrameW_;
                h = videoFrameH_;
                stride = videoFrameStride_;
                if (w <= 0 || h <= 0 || stride <= 0) return;
                const size_t bytes = static_cast<size_t>(stride) * h;
                if (videoFrameBgra_.size() < bytes) return;
                // 拷到 UI 独占缓冲再呈现，避免持有指针期间解码线程重分配
                videoPresentBuf_.resize(bytes);
                std::memcpy(videoPresentBuf_.data(), videoFrameBgra_.data(), bytes);
                videoFramePending_ = false;
                haveNew = true;
            }
        }
        if (!haveNew) {
#ifdef _WIN32
            // 交换链待挂接：用上一帧重试 attach；已直呈/已回退则等下一帧
            if (!videoHasFrame_ || dxgiAttached_ || dxgiFailed_) return;
            w = videoPresentW_;
            h = videoPresentH_;
            stride = videoPresentStride_;
#else
            return;
#endif
        } else {
            videoHasFrame_ = true;
            videoPresentW_ = w;
            videoPresentH_ = h;
            videoPresentStride_ = stride;
        }
        if (videoPanel_->visibility() == Visibility::Collapsed) {
            videoPanel_->setVisibility(Visibility::Visible);
            if (videoPlayBtn_)
                videoPlayBtn_->setVisibility(Visibility::Collapsed);
            natW_ = static_cast<float>(w);
            natH_ = static_cast<float>(h);
            hasImg_ = true;
            scale_ = ComputeFit();
            ApplyVideoLayout();
            UpdatePct();
        }
#ifdef _WIN32
        {
            const bool hwOk = PresentVideoFrame(videoPresentBuf_.data(), w, h, stride);
            static int dbgP = 0;
            if (++dbgP <= 5 || dbgP % 30 == 0)
                VideoDbg("present=" + std::to_string((int)hwOk) +
                         " attach=" + std::to_string((int)dxgiAttached_) +
                         " failed=" + std::to_string((int)dxgiFailed_) + " " +
                         std::to_string(w) + "x" + std::to_string(h));
            if (!hwOk && dxgiFailed_)
                videoPanel_->presentSoftwareFrame(videoPresentBuf_.data(), w, h, stride);
        }
#else
        videoPanel_->presentSoftwareFrame(videoPresentBuf_.data(), w, h, stride);
#endif
    }

    /** 视频布局参与缩放/铺满：容器/封面/面板统一按 natW×natH×scale 尺寸（与图片一致） */
    void ApplyVideoLayout() {
        if (!videoPanel_ || natW_ <= 0.0f || natH_ <= 0.0f) return;
        const float w = natW_ * scale_;
        const float h = natH_ * scale_;
        if (videoLayout_) {
            videoLayout_->setWidth(w);
            videoLayout_->setHeight(h);
        }
        if (auto cover = videoCoverImg_.lock()) {
            cover->setWidth(w);
            cover->setHeight(h);
        }
        videoPanel_->setWidth(w);
        videoPanel_->setHeight(h);
        imgW_ = w;
        imgH_ = h;
        scaleShown_ = scale_;
    }

    void Render() {
        if (!stage_ || items_.empty()) return;
        UpdateCaption();
        RenderStrip();
        UpdateLbRail();
        // 切条目/重渲染一律停止内嵌播放并释放旧视频布局
        StopInlineVideo();
        SetVideoControlsVisible(false);
        videoPanel_.reset();
        videoLayout_.reset();
        videoPlayBtn_.reset();
        videoCoverImg_.reset();
        stageImg_ = nullptr;
        hasImg_ = false;
        natW_ = natH_ = 0.0f;
        scale_ = 1.0f;
        scaleShown_ = 0.0f;
        imgW_ = imgH_ = 0.0f;
        stageKind_ = -1;
        UpdatePct();
        const int gen = ++gen_;
        liveGen_->store(gen);   // 旧条目的后台任务看到代号变化立即放弃（同 web 快速跳转中止下载）
        const auto item = Cur();
        auto loading = MakeText("加载中…", 14, Color::fromRgb(0x8A919B));
        loading->setHorizontalAlignment(HorizontalAlignment::Center);
        loading->setVerticalAlignment(VerticalAlignment::Center);
        stage_->setContent(std::static_pointer_cast<Element>(loading));
        if (IsPlaceholder(index_)) {
            stageWaitingIdx_ = index_;
            EnsureIndex(index_);
            EnsureIndex(index_ - 1);
            EnsureIndex(index_ + 1);
            UpdateCaption();
            RenderStrip();
            return;
        }
        stageWaitingIdx_ = -1;
        const std::string baseUrl = ctx_.baseUrl;
        const std::string token = ctx_.token;
        std::weak_ptr<MediaLightbox> weak = shared_from_this();
        const auto live = liveGen_;

        if (item.kind == "video" || item.kind == "audio") {
            if (item.kind == "video") {
                // 视频条目：封面 + 中央播放按钮（点击后内嵌播放并隐藏按钮）
                BuildVideoLayout(item);
                DoPrefetch();
                return;
            }
            ShellCtx::RunAsync([baseUrl, token, item, weak, gen, live] {
                lrd::LinasApi api(baseUrl);
                api.setToken(token);
                if (live->load() != gen) return;
                std::string ticket;
                ticket = CachedApiTicket(api);
                const std::string file = FetchThumb(api, ticket, item);
                if (file.empty() || live->load() != gen) return;
                xamlui::Dispatcher::instance().beginInvoke([weak, gen, file, item] {
                    auto p = weak.lock();
                    if (!p || gen != p->gen_ || !p->stage_ || p->stageKind_ >= 0) return;
                    p->ShowStageCover(file, item);
                    p->DoPrefetch();
                });
            }, [] {});
            return;
        }

        // 1) 本地缓存首帧（同步命中，不等网络）：预览图 > 缩略图
        const std::string pvPath = PreviewCachePathOf(item.path, item.mtime, item.size);
        const std::string thPath = ThumbCachePathOf(item);
        const bool pvCached = CacheFileUsable(pvPath);
        const bool thCached = CacheFileUsable(thPath);
        if (pvCached) {
            ShowStageImage(pvPath, 1);
        } else if (thCached) {
            ShowStageImage(thPath, 0);
        }

        // 2) 后台并行：缩略图垫底（无缓存时）与预览图（无缓存时），互不阻塞；当前优先
        if (!thCached) {
            ShellCtx::RunAsync([baseUrl, token, item, weak, gen, live] {
                lrd::LinasApi api(baseUrl);
                api.setToken(token);
                if (live->load() != gen) return;
                std::string ticket;
                ticket = CachedApiTicket(api);
                const std::string file = FetchThumb(api, ticket, item);
                if (file.empty() || live->load() != gen) return;
                xamlui::Dispatcher::instance().beginInvoke([weak, gen, file] {
                    auto p = weak.lock();
                    if (!p || gen != p->gen_ || !p->stage_ || p->stageKind_ >= 1) return;
                    p->ShowStageImage(file, 0);
                });
            }, [] {});
        }
        if (!pvCached) {
            ShellCtx::RunAsync([baseUrl, token, item, weak, gen, live] {
                lrd::LinasApi api(baseUrl);
                api.setToken(token);
                if (live->load() != gen) return;
                std::string ticket;
                ticket = CachedApiTicket(api);
                const std::string file =
                    FetchPreview(api, ticket, item.path, item.mtime, item.size);
                if (file.empty() || live->load() != gen) return;
                xamlui::Dispatcher::instance().beginInvoke([weak, gen, file] {
                    auto p = weak.lock();
                    if (!p || gen != p->gen_ || !p->stage_ || p->stageKind_ >= 1) return;
                    p->ShowStageImage(file, 1);
                    p->DoPrefetch();
                });
            }, [] {});
        }
        // 3) 当前图已就绪（缓存命中）：随后再预取邻图（同 web 当前 load 完才预取邻域）
        if (pvCached || thCached) DoPrefetch();
    }

    /** 当前条目后就绪/加载完成后预取邻图（每到一个条目只触发一次） */
    void DoPrefetch() {
        if (prefetchedGen_ == gen_) return;
        prefetchedGen_ = gen_;
        PrefetchAround();
    }

    /** 视频/音频：封面铺满 + 中央播放按钮（web 灯箱内嵌播放的客户端对应） */
    void ShowStageCover(const std::string& file,
                        const lrd::LinasApi::MediaItem& item) {
        auto img = std::make_shared<Image>();
        img->setStretch(Stretch::Uniform);
        img->loadFromFile(file);
        const Size nat = img->naturalSize();
        natW_ = nat.isEmpty() ? 640.0f : nat.width;
        natH_ = nat.isEmpty() ? 360.0f : nat.height;
        const Size vp = StageViewport();
        const float f = std::min(vp.width / natW_, vp.height / natH_);
        img->setWidth(natW_ * f);
        img->setHeight(natH_ * f);
        img->setHorizontalAlignment(HorizontalAlignment::Center);
        img->setVerticalAlignment(VerticalAlignment::Center);
        auto box = std::make_shared<Grid>();
        box->add(std::static_pointer_cast<Element>(img));
        auto play = MakeBtn("▶ 播放", [self = shared_from_this(), item] {
                                self->OpenInPlayer(item);
                            });
        play->setHorizontalAlignment(HorizontalAlignment::Center);
        play->setVerticalAlignment(VerticalAlignment::Center);
        box->add(std::static_pointer_cast<Element>(play));
        stageKind_ = 0;
        hasImg_ = false;
        stageImg_ = nullptr;
        stage_->setContent(std::static_pointer_cast<Element>(box));
        UpdatePct();
    }

    /** 把一张本地图作为舞台内容（按可视区铺满适配） */
    void ShowStageImage(const std::string& file, int kind) {
        stageFile_ = file;
        auto img = std::make_shared<Image>();
        img->setStretch(Stretch::Uniform);
        img->loadFromFile(file);
        const Size nat = img->naturalSize();
        if (nat.isEmpty()) return;
        natW_ = nat.isEmpty() ? 0.0f : nat.width;
        natH_ = nat.isEmpty() ? 0.0f : nat.height;
        if (natW_ <= 0.0f || natH_ <= 0.0f) return;
        hasImg_ = true;
        stageImg_ = img;
        stageKind_ = kind;
        scale_ = ComputeFit();
        scaleShown_ = 0.0f;
        std::weak_ptr<MediaLightbox> weak = shared_from_this();
        img->MouseDown += [weak](Object&, MouseEventArgs& e) {
            if (auto p = weak.lock()) p->OnStagePressed(e);
        };
        img->MouseMove += [weak](Object&, MouseEventArgs& e) {
            if (auto p = weak.lock()) p->OnStageMoved(e);
        };
        img->MouseUp += [weak](Object&, MouseEventArgs& e) {
            if (auto p = weak.lock()) p->OnStageReleased(e);
        };
        img->MouseLeave += [weak](Object&, MouseEventArgs&) {
            if (auto p = weak.lock()) p->pressed_ = false;
        };
        stage_->setContent(std::static_pointer_cast<Element>(img));
        ApplyZoomLayout();
        UpdatePct();
    }

    /** 放大用预览图即可（服务端已按 EXIF 转正；原图未转正且体积大，不再加载） */
};

/** 相册卡片异步缩略图回填引用（卡片先渲染占位，后台下载后回填 Image） */
struct MediaThumbRef {
    lrd::LinasApi::MediaItem item;
    std::weak_ptr<Image> img;
};

/** 相册页面（贴 web renderMedia：图库/分组/相册/搜索/收藏/排序/网格列表/灯箱） */
class MediaPage : public std::enable_shared_from_this<MediaPage> {
public:
    explicit MediaPage(ShellCtx& ctx) : ctx_(ctx) {}

    static std::shared_ptr<MediaPage>& Slot() {
        static std::shared_ptr<MediaPage> page;
        return page;
    }

    void Build() {
        auto page = std::make_shared<StackPanel>();
        page->setOrientation(Orientation::Vertical);
        page->setSpacing(10);
        page->setMargin(Thickness(24.0f));
        ClosePromptDialog();
        CloseDedupDialog();
        RemoveRail();

        // ---- 头部（同 web drive-head）：图标 + 位置标题 + 分组/上传/创建文件夹/重复文件 ----
        auto head = std::make_shared<Grid>();
        head->columns({GridLength::Star(1), GridLength::Auto});
        head->setColumnSpacing(8);
        auto hleft = std::make_shared<StackPanel>();
        hleft->setOrientation(Orientation::Horizontal);
        hleft->setSpacing(10);
        auto glyph = std::make_shared<Border>();
        glyph->setWidth(42);
        glyph->setHeight(42);
        glyph->setCornerRadius(10.0f);
        glyph->setBackground(Color::fromRgb(0xE8F0FE));
        glyphText_ = MakeText("相", 20);
        glyphText_->setHorizontalAlignment(HorizontalAlignment::Center);
        glyphText_->setVerticalAlignment(VerticalAlignment::Center);
        glyph->setChild(std::static_pointer_cast<Element>(glyphText_));
        hleft->add(std::static_pointer_cast<Element>(glyph));
        auto tcol = std::make_shared<StackPanel>();
        tcol->setOrientation(Orientation::Vertical);
        locBox_ = std::make_shared<ComboBox>();
        locBox_->setWidth(170);
        locBox_->setFontSize(15);
        for (const auto& label : locLabels_) locBox_->addItem(label);
        locBox_->setSelectedIndex(0);
        locBox_->SelectionChanged += [this](Object&, EventArgs&) {
            const int index = locBox_->selectedIndex();
            if (index < 0 || index >= static_cast<int>(locKeys_.size())) return;
            locKey_ = locKeys_[static_cast<size_t>(index)];
            albumKey_.clear();
            albumLabel_.clear();
            q_.clear();
            if (qBox_) qBox_->setText("");
            UpdateHeader();
            Reload();
        };
        tcol->add(std::static_pointer_cast<Element>(locBox_));
        locSub_ = MakeMuted("全部", 11);
        tcol->add(std::static_pointer_cast<Element>(locSub_));
        hleft->add(std::static_pointer_cast<Element>(tcol));
        Grid::setColumn(hleft.get(), 0);
        head->add(std::static_pointer_cast<Element>(hleft));
        auto hright = std::make_shared<StackPanel>();
        hright->setOrientation(Orientation::Horizontal);
        hright->setSpacing(8);
        auto byLabel = MakeMuted("分组：", 12);
        byLabel->setVerticalAlignment(VerticalAlignment::Center);
        hright->add(std::static_pointer_cast<Element>(byLabel));
        byBox_ = std::make_shared<ComboBox>();
        byBox_->setWidth(110);
        const char* byLabels[] = {"按月", "按日", "按城市", "按类型", "按格式",
                                  "按路径", "按人物", "按物体", "按场景"};
        for (const char* label : byLabels) byBox_->addItem(label);
        byBox_->setSelectedIndex(0);
        byBox_->SelectionChanged += [this](Object&, EventArgs&) {
            const int index = byBox_->selectedIndex();
            if (index < 0 || index >= static_cast<int>(byValues_.size()))
                return;
            by_ = byValues_[static_cast<size_t>(index)];
            albumKey_.clear();
            albumLabel_.clear();
            Reload();
        };
        hright->add(std::static_pointer_cast<Element>(byBox_));
        auto uploadBtn = MakeBtn("上传", [this] { UploadToInbox(); });
        uploadBtn->setToolTip("上传到收件箱，系统按拍摄时间归档到 YYYY/MM");
        hright->add(std::static_pointer_cast<Element>(uploadBtn));
        mkdirBtn_ = MakeBtn("＋ 创建文件夹", [this] { MkdirDialog(); });
        mkdirBtn_->setToolTip("选择一个本地文件夹图库后，可在其中创建文件夹");
        mkdirBtn_->setIsEnabled(false);
        hright->add(std::static_pointer_cast<Element>(mkdirBtn_));
        dedupBtn_ = MakeBtn("重复文件", [this] { DedupDialog(); });
        hright->add(std::static_pointer_cast<Element>(dedupBtn_));
        Grid::setColumn(hright.get(), 1);
        head->add(std::static_pointer_cast<Element>(hright));
        page->add(std::static_pointer_cast<Element>(head));

        // ---- 工具栏卡（同 web drive-bar）：↑ 上一级 + 面包屑 | 搜索/排序/布局/视图/刷新 ----
        auto bar = std::make_shared<Border>();
        bar->setBackground(Color::fromRgb(0xF5F5F4));
        bar->setCornerRadius(10.0f);
        bar->setPadding(Thickness(12.0f, 8.0f, 12.0f, 8.0f));
        auto bgrid = std::make_shared<Grid>();
        bgrid->columns({GridLength::Auto, GridLength::Star(1), GridLength::Auto});
        bgrid->setColumnSpacing(10);
        upBtn_ = MakeBtn("↑", [this] { GoUp(); });
        upBtn_->setWidth(34);
        upBtn_->setToolTip("上一级");
        upBtn_->setIsEnabled(false);
        Grid::setColumn(upBtn_.get(), 0);
        bgrid->add(std::static_pointer_cast<Element>(upBtn_));
        crumbBar_ = std::make_shared<StackPanel>();
        crumbBar_->setOrientation(Orientation::Horizontal);
        crumbBar_->setSpacing(6);
        crumbBar_->setVerticalAlignment(VerticalAlignment::Center);
        Grid::setColumn(crumbBar_.get(), 1);
        bgrid->add(std::static_pointer_cast<Element>(crumbBar_));
        auto tools = std::make_shared<StackPanel>();
        tools->setOrientation(Orientation::Horizontal);
        tools->setSpacing(8);
        qBox_ = std::make_shared<TextBox>();
        qBox_->setWidth(200);
        qBox_->setPlaceholderText("搜索文件名前缀…");
        qBox_->setText(q_);
        qBox_->MouseDown += [this](Object&, MouseEventArgs&) {
            FocusManager::setFocus(qBox_.get());
        };
        qBox_->KeyDown += [this](Object&, KeyEventArgs& e) {
            if (e.key() == xamlui::Key::Return) {
                q_ = qBox_->text();
                const size_t b = q_.find_first_not_of(" \t\r\n");
                const size_t e2 = q_.find_last_not_of(" \t\r\n");
                q_ = b == std::string::npos ? std::string()
                                            : q_.substr(b, e2 - b + 1);
                Reload();
            }
        };
        tools->add(std::static_pointer_cast<Element>(qBox_));
        orderBox_ = std::make_shared<ComboBox>();
        orderBox_->setWidth(100);
        for (const char* label : {"最新优先", "最早优先", "名称", "大小"})
            orderBox_->addItem(label);
        orderBox_->setSelectedIndex(0);
        orderBox_->SelectionChanged += [this](Object&, EventArgs&) {
            const int index = orderBox_->selectedIndex();
            if (index < 0 || index >= static_cast<int>(orderValues_.size()))
                return;
            order_ = orderValues_[static_cast<size_t>(index)];
            Reload();
        };
        tools->add(std::static_pointer_cast<Element>(orderBox_));
        layBtn_ = MakeBtn(lay_ == "single" ? "分层" : "单页", [this] {
            lay_ = lay_ == "single" ? "layers" : "single";
            if (layBtn_)
                layBtn_->setContent(std::make_shared<String>(
                    lay_ == "single" ? "分层" : "单页"));
            Reload();
        });
        layBtn_->setToolTip("切换 单页（分组平铺）/ 分层（逐层进入）");
        tools->add(std::static_pointer_cast<Element>(layBtn_));
        viewBtn_ = MakeBtn(view_ == "grid" ? "☰" : "▦", [this] {
            view_ = view_ == "grid" ? "list" : "grid";
            if (viewBtn_)
                viewBtn_->setContent(std::make_shared<String>(
                    view_ == "grid" ? "☰" : "▦"));
            Reload();
        });
        viewBtn_->setWidth(34);
        viewBtn_->setToolTip("切换网格/列表视图");
        tools->add(std::static_pointer_cast<Element>(viewBtn_));
        auto refresh = MakeBtn("⟳", [this] { Reload(); });
        refresh->setWidth(34);
        refresh->setToolTip("刷新");
        tools->add(std::static_pointer_cast<Element>(refresh));
        Grid::setColumn(tools.get(), 2);
        bgrid->add(std::static_pointer_cast<Element>(tools));
        bar->setChild(std::static_pointer_cast<Element>(bgrid));
        page->add(std::static_pointer_cast<Element>(bar));

        status_ = MakeMuted("", 11);
        page->add(std::static_pointer_cast<Element>(status_));

        body_ = std::make_shared<StackPanel>();
        body_->setOrientation(Orientation::Vertical);
        body_->setSpacing(10);
        page->add(std::static_pointer_cast<Element>(body_));
        ctx_.content->setContent(std::static_pointer_cast<Element>(page));

        // 页面槽 ScrollViewer：滚动近底自动追加下一批（同影视页懒加载）
        if (auto ps = ctx_.content) {
            pageScroll_ = ps;
            std::weak_ptr<MediaPage> weak = shared_from_this();
            ps->ViewChanged += [weak](Object&, EventArgs&) {
                if (auto p = weak.lock()) {
                    p->OnReachEnd();
                    p->UpdateRail();
                }
            };
        }

        UpdateHeader();
        Reload();
        LoadLibs();
    }

    /** 窗口切页通知：单页右侧标尺跟随页面显隐 */
    void SetPageVisible(bool visible) {
        pageVisible_ = visible;
        SyncRailVisibility();
    }

private:
    ShellCtx& ctx_;
    std::shared_ptr<ComboBox> byBox_, orderBox_, locBox_;
    std::shared_ptr<TextBox> qBox_;
    std::shared_ptr<TextBlock> status_, locSub_, glyphText_;
    std::shared_ptr<StackPanel> crumbBar_, body_;
    std::shared_ptr<Button> upBtn_, viewBtn_, layBtn_, mkdirBtn_, dedupBtn_;
    std::shared_ptr<MediaLightbox> lightbox_;
    std::vector<long long> libIds_;
    std::vector<std::string> locKeys_ = {"", "lib:0", "@fav"};
    std::vector<std::string> locLabels_ = {"全部", "相册", "收藏"};
    std::vector<std::string> byValues_ = {"date", "day", "place", "type",
                                          "format", "path", "person", "object",
                                          "scene"};
    std::vector<std::string> orderValues_ = {"time_desc", "time_asc", "name",
                                             "size_desc"};
    std::string locKey_, by_ = "date", order_ = "time_desc", view_ = "grid";
    std::string albumKey_, albumLabel_, q_;
    std::vector<lrd::LinasApi::MediaItem> items_;
    int gen_ = 0;
    // 懒加载状态（同影视页：分页拉取 + 分批渲染 + 近底追加）
    std::weak_ptr<ScrollViewer> pageScroll_;
    std::shared_ptr<std::atomic<int>> loadSeq_ =
        std::make_shared<std::atomic<int>>(0);
    std::function<void()> onReachEnd_;
    std::shared_ptr<StackPanel> chunks_;
    int total_ = 0;
    int rendered_ = 0;
    bool fetching_ = false;
    bool hasMore_ = false;
    std::set<std::string> collapsed_;
    // 弹层（上传/创建文件夹/重复文件）
    std::shared_ptr<Grid> promptOverlay_, dedupOverlay_;
    std::shared_ptr<TextBox> promptBox_;
    std::shared_ptr<StackPanel> dedupList_;
    std::shared_ptr<TextBlock> dedupStatus_;
    std::shared_ptr<DispatcherQueueTimer> dedupTimer_;
    std::vector<std::pair<std::string, std::weak_ptr<CheckBox>>> dedupChecks_;
    bool dedupConfirmDelete_ = false;
    std::function<void(const std::string&)> onPromptOk_;
    // 单页右侧时间轴标尺（同 web spTimeline：刻度 + 点击定位 + 分组名 tip）
    std::shared_ptr<Grid> railOverlay_, railTrack_;
    std::vector<std::shared_ptr<Border>> railTicks_, railTickBars_;
    std::vector<float> railFracs_;
    std::vector<std::string> railLabels_;
    std::shared_ptr<Border> railTip_;
    std::shared_ptr<TextBlock> railTipText_;
    std::shared_ptr<DispatcherQueueTimer> railTipTimer_;
    bool railTipHover_ = false;
    float railLastScroll_ = -1.0f;
    bool pageVisible_ = true;

    static constexpr int kPage = 60;     // 每页拉取条数（同 web offset 分页）
    static constexpr int kChunk = 24;    // 每批渲染卡片数

    /** 单页模式的一个分组段（同 web renderSingleGroups 的 section） */
    struct SingleChunk {
        int baseIdx = 0;                            // 在 items_ 中的起始下标（灯箱索引）
        std::vector<lrd::LinasApi::MediaItem> items;
    };
    struct SingleSection {
        lrd::LinasApi::MediaAlbum g;
        std::shared_ptr<Grid> header;       // 分组头（测量高度用）
        std::shared_ptr<StackPanel> body;   // 段内容（网格 + 提示 / 等高占位）
        std::shared_ptr<TextBlock> ph;      // 占位（向下滚动加载…）
        std::shared_ptr<TextBlock> hint;
        float phH = 0.0f;
        int loaded = 0;
        bool loading = false;
        bool done = false;
        // 虚拟化：只挂载视口附近段落，离开后卸载为等高占位（滚动不抖、元素树规模恒定）
        std::vector<SingleChunk> chunks;
        bool realized = false;
        float settledH = 0.0f;
    };
    std::vector<std::shared_ptr<SingleSection>> sections_;
    bool singleMode_ = false;
    bool pumping_ = false;
    std::string lay_ = "layers";

    bool IsFavMode() const { return locKey_ == "@fav"; }

    std::string LibParam() const {
        if (locKey_.rfind("lib:", 0) == 0) return locKey_.substr(4);
        return {};
    }

    std::string LocLabel() const {
        for (size_t i = 0; i < locKeys_.size() && i < locLabels_.size(); ++i)
            if (locKeys_[i] == locKey_) return locLabels_[i];
        return "全部";
    }

    void UpdateHeader() {
        const std::string label = LocLabel();
        if (locSub_) locSub_->setText(label);
        if (glyphText_) glyphText_->setText(IsFavMode() ? "★" : "相");
        if (locBox_) {
            for (size_t i = 0; i < locKeys_.size(); ++i)
                if (locKeys_[i] == locKey_) {
                    locBox_->setSelectedIndex(static_cast<int>(i));
                    break;
                }
        }
        // 面包屑逐级可点（同 web data-mcrumb）：位置 / 相册 / 搜索
        if (crumbBar_) {
            crumbBar_->clear();
            auto addCrumb = [this](const std::string& text, bool link,
                                   Color color, std::function<void()> onClick) {
                auto tb = MakeText(text, 14, color);
                tb->setVerticalAlignment(VerticalAlignment::Center);
                tb->setTextWrapping(render::TextWrapping::NoWrap);
                auto hit = std::make_shared<Border>();
                hit->setPadding(Thickness(4.0f, 2.0f, 4.0f, 2.0f));
                hit->setCornerRadius(4.0f);
                hit->setVerticalAlignment(VerticalAlignment::Center);
                hit->setChild(std::static_pointer_cast<Element>(tb));
                if (link && onClick) {
                    hit->setBackground(Color::fromArgb(0x01000000));
                    hit->setToolTip("点击跳转");
                    hit->MouseEnter += [p = hit.get()](Object&, MouseEventArgs&) {
                        p->setBackground(Color::fromArgb(0x1F4F8CFF));
                    };
                    hit->MouseLeave += [p = hit.get()](Object&, MouseEventArgs&) {
                        p->setBackground(Color::fromArgb(0x01000000));
                    };
                    hit->MouseDown += [onClick](Object&, MouseEventArgs&) {
                        // 延后到事件分发结束再重建面包屑/页面
                        xamlui::Dispatcher::instance().beginInvoke(
                            [onClick] { onClick(); });
                    };
                }
                crumbBar_->add(std::static_pointer_cast<Element>(hit));
            };
            auto addSep = [this] {
                auto sep = MakeText("›", 14, Color::fromRgb(0x9CA3AF));
                sep->setVerticalAlignment(VerticalAlignment::Center);
                crumbBar_->add(std::static_pointer_cast<Element>(sep));
            };
            addCrumb(label, true, Color::fromRgb(0x1F2937), [this] {
                albumKey_.clear();
                albumLabel_.clear();
                q_.clear();
                if (qBox_) qBox_->setText("");
                UpdateHeader();
                Reload();
            });
            if (!albumKey_.empty()) {
                addSep();
                addCrumb(albumLabel_.empty() ? albumKey_ : albumLabel_, true,
                         Color::fromRgb(0x2563EB), [this] {
                             q_.clear();
                             if (qBox_) qBox_->setText("");
                             UpdateHeader();
                             Reload();
                         });
            }
            if (!q_.empty()) {
                addSep();
                addCrumb("搜索「" + q_ + "」", false,
                         Color::fromRgb(0x2563EB), nullptr);
            }
        }
        if (upBtn_)
            upBtn_->setIsEnabled(!albumKey_.empty() || !q_.empty());
        if (mkdirBtn_) {
            const bool isLib =
                locKey_.rfind("lib:", 0) == 0 && locKey_ != "lib:0";
            mkdirBtn_->setIsEnabled(isLib);
        }
    }

    /** 上一级：搜索中→清搜索；相册内容→回相册列表（同 web mediaUp） */
    void GoUp() {
        if (!q_.empty()) {
            q_.clear();
            if (qBox_) qBox_->setText("");
        } else {
            albumKey_.clear();
            albumLabel_.clear();
        }
        UpdateHeader();
        Reload();
    }

    static std::string JsonEscape(const std::string& s) {
        std::string o;
        for (char c : s) {
            if (c == '\\' || c == '"') o.push_back('\\');
            o.push_back(c);
        }
        return o;
    }

    // ---- 头部三个按钮 ----

    /** 上传（同 web：选文件 → /api/media/config inboxShare → /api/files/upload） */
    void UploadToInbox() {
        std::vector<std::string> files;
#ifdef _WIN32
        OPENFILENAMEA ofn{};
        char buf[32768] = "";
        ofn.lStructSize = sizeof(ofn);
        ofn.lpstrFilter =
            "媒体文件\0*.jpg;*.jpeg;*.png;*.gif;*.bmp;*.webp;*.mp4;*.mov;"
            "*.avi;*.mkv;*.mp3;*.flac;*.m4a;*.wav\0所有文件\0*.*\0";
        ofn.lpstrFile = buf;
        ofn.nMaxFile = sizeof(buf);
        ofn.Flags = OFN_ALLOWMULTISELECT | OFN_EXPLORER | OFN_FILEMUSTEXIST;
        if (!GetOpenFileNameA(&ofn)) return;
        const std::string first = buf;
        char* p = buf + first.size() + 1;
        if (*p == '\0') {
            files.push_back(first);
        } else {
            const std::string dir = first;
            while (*p) {
                files.push_back(dir + "\\" + p);
                p += std::strlen(p) + 1;
            }
        }
#endif
        if (files.empty()) return;
        if (status_) status_->setText("上传中…");
        const std::string baseUrl = ctx_.baseUrl;
        const std::string token = ctx_.token;
        const auto locals = files;
        std::weak_ptr<MediaPage> weak = shared_from_this();
        ShellCtx::RunAsync([weak, baseUrl, token, locals] {
            lrd::LinasApi api(baseUrl);
            api.setToken(token);
            std::string inbox;
            const auto resp = api.get("/api/media/config");
            if (resp.ok()) {
                cJSON* root = cJSON_Parse(resp.body.c_str());
                if (root != nullptr) {
                    const cJSON* s =
                        cJSON_GetObjectItemCaseSensitive(root, "inboxShare");
                    if (cJSON_IsString(s) && s->valuestring != nullptr)
                        inbox = s->valuestring;
                    cJSON_Delete(root);
                }
            }
            int okCount = 0;
            std::string lastErr;
            if (!inbox.empty()) {
                for (const auto& f : locals) {
                    size_t sz = 0;
                    std::string err;
                    if (api.fileUpload(inbox, lrd::BaseNameUtf8(f), f, &sz, err))
                        ++okCount;
                    else
                        lastErr = err;
                }
            }
            const int totalN = static_cast<int>(locals.size());
            xamlui::Dispatcher::instance().beginInvoke(
                [weak, okCount, inbox, lastErr, totalN] {
                    auto p = weak.lock();
                    if (!p) return;
                    if (p->status_ == nullptr) return;
                    if (inbox.empty()) {
                        p->status_->setText("未配置相册收件箱，无法从客户端上传");
                        return;
                    }
                    p->status_->setText(
                        "已上传 " + std::to_string(okCount) + "/" +
                        std::to_string(totalN) +
                        " 个文件到收件箱，系统按拍摄时间归档中" +
                        (lastErr.empty() ? "" : "（失败：" + lastErr + "）"));
                    p->Reload();
                });
        }, [] {});
    }

    /** 创建文件夹（同 web：POST /api/media/libs/folder + 触发扫描） */
    void MkdirDialog() {
        if (!(locKey_.rfind("lib:", 0) == 0 && locKey_ != "lib:0")) {
            if (status_)
                status_->setText("请先点击左上角位置标题，切换到一个本地文件夹图库");
            return;
        }
        ShowPromptDialog(
            "创建文件夹", "文件夹名称（可含子路径，如 2026/春节）",
            [weak = std::weak_ptr<MediaPage>(shared_from_this())](
                const std::string& name) {
                auto p = weak.lock();
                if (!p || name.empty()) return;
                const long long lib = std::atoll(p->locKey_.c_str() + 4);
                if (p->status_) p->status_->setText("创建中…");
                const std::string baseUrl = p->ctx_.baseUrl;
                const std::string token = p->ctx_.token;
                const std::string bodyJson =
                    "{\"lib\":" + std::to_string(lib) +
                    ",\"name\":\"" + JsonEscape(name) + "\"}";
                ShellCtx::RunAsync(
                    [weak, baseUrl, token, bodyJson] {
                        lrd::LinasApi api(baseUrl);
                        api.setToken(token);
                        api.postJson("/api/media/libs/folder", bodyJson);
                        api.postJson("/api/media/scan", "{}");
                        xamlui::Dispatcher::instance().beginInvoke([weak] {
                            if (auto p = weak.lock()) {
                                if (p->status_)
                                    p->status_->setText(
                                        "文件夹已创建，媒体扫描会自动收录其中的媒体");
                                p->Reload();
                            }
                        });
                    },
                    [] {});
            });
    }

    /** 输入弹层（标题 + 文本框 + 确定/取消） */
    void ShowPromptDialog(const std::string& title,
                          const std::string& placeholder,
                          std::function<void(const std::string&)> onOk) {
        ClosePromptDialog();
        auto rootGrid = std::dynamic_pointer_cast<Grid>(
            ctx_.window ? ctx_.window->content() : nullptr);
        if (!rootGrid) return;
        auto overlay = std::make_shared<Grid>();
        overlay->setBackground(Color::fromArgb(0x66000000));
        Grid::setColumnSpan(overlay.get(), 2);
        auto box = std::make_shared<Border>();
        box->setWidth(420);
        box->setBackground(Color::fromRgb(0xFFFFFF));
        box->setCornerRadius(10.0f);
        box->setPadding(Thickness(16.0f, 14.0f, 16.0f, 14.0f));
        box->setHorizontalAlignment(HorizontalAlignment::Center);
        box->setVerticalAlignment(VerticalAlignment::Center);
        auto col = std::make_shared<StackPanel>();
        col->setOrientation(Orientation::Vertical);
        col->setSpacing(10);
        col->add(std::static_pointer_cast<Element>(MakeText(title, 15)));
        promptBox_ = std::make_shared<TextBox>();
        promptBox_->setPlaceholderText(placeholder);
        col->add(std::static_pointer_cast<Element>(promptBox_));
        auto row = std::make_shared<StackPanel>();
        row->setOrientation(Orientation::Horizontal);
        row->setSpacing(8);
        row->setHorizontalAlignment(HorizontalAlignment::Right);
        auto cancel = MakeBtn("取消", [weak = std::weak_ptr<MediaPage>(
                                           shared_from_this())] {
            if (auto p = weak.lock()) p->ClosePromptDialog();
        });
        row->add(std::static_pointer_cast<Element>(cancel));
        auto ok = MakeBtn("确定", [weak = std::weak_ptr<MediaPage>(
                                       shared_from_this())] {
            if (auto p = weak.lock()) {
                const std::string text =
                    p->promptBox_ ? p->promptBox_->text() : "";
                p->ClosePromptDialog();
                if (p->onPromptOk_) p->onPromptOk_(text);
            }
        });
        row->add(std::static_pointer_cast<Element>(ok));
        col->add(std::static_pointer_cast<Element>(row));
        box->setChild(std::static_pointer_cast<Element>(col));
        overlay->add(std::static_pointer_cast<Element>(box));
        onPromptOk_ = std::move(onOk);
        promptOverlay_ = overlay;
        rootGrid->add(std::static_pointer_cast<Element>(overlay));
        FocusManager::setFocus(promptBox_.get());
    }

    void ClosePromptDialog() {
        if (!promptOverlay_) return;
        if (auto rootGrid = std::dynamic_pointer_cast<Grid>(
                ctx_.window ? ctx_.window->content() : nullptr)) {
            rootGrid->remove(promptOverlay_.get());
        }
        promptOverlay_ = nullptr;
        promptBox_ = nullptr;
        onPromptOk_ = nullptr;
    }

    /** 重复文件对话框（同 web：/api/media/dedup 扫描/列表/勾选删除） */
    void DedupDialog() {
        if (dedupOverlay_) return;
        auto rootGrid = std::dynamic_pointer_cast<Grid>(
            ctx_.window ? ctx_.window->content() : nullptr);
        if (!rootGrid) return;
        auto overlay = std::make_shared<Grid>();
        overlay->setBackground(Color::fromArgb(0x88000000));
        Grid::setColumnSpan(overlay.get(), 2);
        auto box = std::make_shared<Border>();
        box->setWidth(720);
        box->setBackground(Color::fromRgb(0xFFFFFF));
        box->setCornerRadius(10.0f);
        box->setPadding(Thickness(16.0f, 14.0f, 16.0f, 14.0f));
        box->setHorizontalAlignment(HorizontalAlignment::Center);
        box->setVerticalAlignment(VerticalAlignment::Center);
        auto col = std::make_shared<StackPanel>();
        col->setOrientation(Orientation::Vertical);
        col->setSpacing(10);
        col->add(std::static_pointer_cast<Element>(MakeText("重复文件", 15)));
        col->add(std::static_pointer_cast<Element>(
            MakeMuted("扫描范围：相册 + 网盘 + 本地文件夹 + 可读共享（按大小筛选候选，"
                      "再逐个 SHA-1 比对；后台执行）。删除会移入所在位置的回收站。",
                      11)));
        auto row = std::make_shared<StackPanel>();
        row->setOrientation(Orientation::Horizontal);
        row->setSpacing(8);
        auto scan = MakeBtn("开始扫描", [weak = std::weak_ptr<MediaPage>(
                                            shared_from_this())] {
            if (auto p = weak.lock()) p->StartDedupScan();
        });
        row->add(std::static_pointer_cast<Element>(scan));
        auto refresh = MakeBtn("刷新", [weak = std::weak_ptr<MediaPage>(
                                            shared_from_this())] {
            if (auto p = weak.lock()) p->LoadDedup();
        });
        row->add(std::static_pointer_cast<Element>(refresh));
        auto del = MakeBtn("删除选中的重复项", [weak = std::weak_ptr<MediaPage>(
                                                   shared_from_this())] {
            if (auto p = weak.lock()) p->DeleteSelectedDedup();
        });
        row->add(std::static_pointer_cast<Element>(del));
        dedupStatus_ = MakeMuted("尚未扫描", 11);
        dedupStatus_->setVerticalAlignment(VerticalAlignment::Center);
        row->add(std::static_pointer_cast<Element>(dedupStatus_));
        col->add(std::static_pointer_cast<Element>(row));
        auto scroll = std::make_shared<ScrollViewer>();
        scroll->setHeight(400);
        scroll->setVerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        dedupList_ = std::make_shared<StackPanel>();
        dedupList_->setOrientation(Orientation::Vertical);
        dedupList_->setSpacing(8);
        scroll->setContent(std::static_pointer_cast<Element>(dedupList_));
        col->add(std::static_pointer_cast<Element>(scroll));
        auto closeRow = std::make_shared<StackPanel>();
        closeRow->setOrientation(Orientation::Horizontal);
        closeRow->setHorizontalAlignment(HorizontalAlignment::Right);
        auto close = MakeBtn("关闭", [weak = std::weak_ptr<MediaPage>(
                                          shared_from_this())] {
            if (auto p = weak.lock()) p->CloseDedupDialog();
        });
        closeRow->add(std::static_pointer_cast<Element>(close));
        col->add(std::static_pointer_cast<Element>(closeRow));
        box->setChild(std::static_pointer_cast<Element>(col));
        overlay->add(std::static_pointer_cast<Element>(box));
        dedupOverlay_ = overlay;
        rootGrid->add(std::static_pointer_cast<Element>(overlay));
        LoadDedup();
    }

    void CloseDedupDialog() {
        if (dedupTimer_) dedupTimer_->stop();
        if (!dedupOverlay_) return;
        if (auto rootGrid = std::dynamic_pointer_cast<Grid>(
                ctx_.window ? ctx_.window->content() : nullptr)) {
            rootGrid->remove(dedupOverlay_.get());
        }
        dedupOverlay_ = nullptr;
        dedupList_ = nullptr;
        dedupStatus_ = nullptr;
        dedupChecks_.clear();
        dedupConfirmDelete_ = false;
    }

    void StartDedupScan() {
        const std::string baseUrl = ctx_.baseUrl;
        const std::string token = ctx_.token;
        std::weak_ptr<MediaPage> weak = shared_from_this();
        if (dedupStatus_) dedupStatus_->setText("启动扫描…");
        ShellCtx::RunAsync([weak, baseUrl, token] {
            lrd::LinasApi api(baseUrl);
            api.setToken(token);
            api.postJson("/api/media/dedup/scan", "{}");
            xamlui::Dispatcher::instance().beginInvoke([weak] {
                if (auto p = weak.lock()) p->LoadDedup();
            });
        }, [] {});
    }

    void EnsureDedupPolling(bool running) {
        if (running) {
            if (!dedupTimer_) {
                dedupTimer_ = Dispatcher::instance().createTimer(
                    std::chrono::milliseconds(1000));
                if (dedupTimer_) {
                    dedupTimer_->Tick += [weak = std::weak_ptr<MediaPage>(
                                              shared_from_this())](Object&,
                                                                   EventArgs&) {
                        if (auto p = weak.lock()) p->LoadDedup();
                    };
                }
            }
            if (dedupTimer_) dedupTimer_->start();
        } else if (dedupTimer_) {
            dedupTimer_->stop();
        }
    }

    void LoadDedup() {
        const std::string baseUrl = ctx_.baseUrl;
        const std::string token = ctx_.token;
        std::weak_ptr<MediaPage> weak = shared_from_this();
        ShellCtx::RunAsync([weak, baseUrl, token] {
            lrd::LinasApi api(baseUrl);
            api.setToken(token);
            bool running = false;
            long long processed = 0, total = 0, scannedAt = 0;
            std::vector<std::pair<long long, std::vector<std::string>>> groups;
            const auto resp = api.get("/api/media/dedup");
            if (resp.ok()) {
                cJSON* root = cJSON_Parse(resp.body.c_str());
                if (root != nullptr) {
                    const cJSON* r = cJSON_GetObjectItemCaseSensitive(root, "running");
                    running = cJSON_IsTrue(r);
                    processed = JLL(root, "processed");
                    total = JLL(root, "total");
                    scannedAt = JLL(root, "scannedAt");
                    const cJSON* gs =
                        cJSON_GetObjectItemCaseSensitive(root, "groups");
                    if (cJSON_IsArray(gs)) {
                        const cJSON* g = nullptr;
                        cJSON_ArrayForEach(g, gs) {
                            const cJSON* fs =
                                cJSON_GetObjectItemCaseSensitive(g, "files");
                            std::vector<std::string> files;
                            if (cJSON_IsArray(fs)) {
                                const cJSON* f = nullptr;
                                cJSON_ArrayForEach(f, fs) {
                                    if (cJSON_IsString(f) && f->valuestring)
                                        files.push_back(f->valuestring);
                                }
                            }
                            groups.push_back({JLL(g, "size"), files});
                        }
                    }
                    cJSON_Delete(root);
                }
            }
            xamlui::Dispatcher::instance().beginInvoke(
                [weak, running, processed, total, scannedAt, groups] {
                    auto p = weak.lock();
                    if (!p || !p->dedupOverlay_) return;
                    if (p->dedupStatus_) {
                        p->dedupStatus_->setText(
                            running
                                ? "扫描中… " + std::to_string(processed) + "/" +
                                      std::to_string(total)
                                : (scannedAt > 0
                                       ? "上次扫描 " +
                                             TimeStr(scannedAt) + "，" +
                                             std::to_string(groups.size()) +
                                             " 组重复"
                                       : "尚未扫描"));
                    }
                    p->EnsureDedupPolling(running);
                    if (!p->dedupList_) return;
                    p->dedupList_->clear();
                    p->dedupChecks_.clear();
                    p->dedupConfirmDelete_ = false;
                    if (groups.empty()) {
                        p->dedupList_->add(std::static_pointer_cast<Element>(
                            MakeMuted("没有发现重复文件", 12)));
                        return;
                    }
                    int gi = 0;
                    for (const auto& [size, files] : groups) {
                        ++gi;
                        p->dedupList_->add(std::static_pointer_cast<Element>(
                            MakeMuted("第 " + std::to_string(gi) + " 组 · " +
                                          HumanSize(size) + " · " +
                                          std::to_string(files.size()) +
                                          " 个文件（勾选要删除的，至少保留一个）",
                                      11)));
                        int fi = 0;
                        for (const auto& f : files) {
                            auto cb = std::make_shared<CheckBox>();
                            cb->setContent(std::make_shared<String>(f));
                            cb->setIsChecked(fi != 0);
                            p->dedupChecks_.push_back({f, cb});
                            p->dedupList_->add(
                                std::static_pointer_cast<Element>(cb));
                            ++fi;
                        }
                    }
                });
        }, [] {});
    }

    static long long JLL(const cJSON* obj, const char* key, long long fb = 0) {
        const cJSON* v = cJSON_GetObjectItemCaseSensitive(obj, key);
        return cJSON_IsNumber(v) ? static_cast<long long>(v->valuedouble) : fb;
    }

    void DeleteSelectedDedup() {
        std::vector<std::string> paths;
        for (const auto& [path, cb] : dedupChecks_) {
            if (auto c = cb.lock(); c && c->isChecked().value_or(false))
                paths.push_back(path);
        }
        if (!dedupStatus_) return;
        if (paths.empty()) {
            dedupStatus_->setText("请先勾选要删除的重复文件");
            return;
        }
        if (!dedupConfirmDelete_) {
            dedupConfirmDelete_ = true;
            dedupStatus_->setText("将删除 " + std::to_string(paths.size()) +
                                  " 个文件（移入回收站），再点一次确认");
            return;
        }
        dedupConfirmDelete_ = false;
        std::string arr;
        for (size_t i = 0; i < paths.size(); ++i) {
            if (i > 0) arr += ",";
            arr += "\"" + JsonEscape(paths[i]) + "\"";
        }
        const std::string bodyJson = "{\"paths\":[" + arr + "]}";
        const std::string baseUrl = ctx_.baseUrl;
        const std::string token = ctx_.token;
        std::weak_ptr<MediaPage> weak = shared_from_this();
        if (dedupStatus_) dedupStatus_->setText("删除中…");
        ShellCtx::RunAsync([weak, baseUrl, token, bodyJson] {
            lrd::LinasApi api(baseUrl);
            api.setToken(token);
            long long removed = 0;
            const auto resp = api.postJson("/api/media/dedup/delete", bodyJson);
            if (resp.ok()) {
                cJSON* root = cJSON_Parse(resp.body.c_str());
                if (root != nullptr) {
                    removed = JLL(root, "removed");
                    cJSON_Delete(root);
                }
            }
            xamlui::Dispatcher::instance().beginInvoke([weak, removed] {
                if (auto p = weak.lock()) {
                    if (p->dedupStatus_)
                        p->dedupStatus_->setText("已删除 " +
                                                 std::to_string(removed) +
                                                 " 个文件");
                    p->LoadDedup();
                    p->Reload();
                }
            });
        }, [] {});
    }

    void LoadLibs() {
        const std::string baseUrl = ctx_.baseUrl;
        const std::string token = ctx_.token;
        ShellCtx::RunAsync(
            [baseUrl, token, this] {
                lrd::LinasApi api(baseUrl);
                api.setToken(token);
                std::vector<lrd::LinasApi::MediaLibEx> libs;
                api.mediaLibsEx(libs);
                xamlui::Dispatcher::instance().beginInvoke([this, libs] {
                    for (const auto& lib : libs) {
                        if (lib.id == 0) continue;
                        libIds_.push_back(lib.id);
                        locKeys_.push_back("lib:" + std::to_string(lib.id));
                        locLabels_.push_back(lib.name);
                        if (locBox_) locBox_->addItem(lib.name);
                    }
                    UpdateHeader();
                });
            },
            [] {});
    }

    void ApplyAlbumToQuery(lrd::LinasApi::MediaQuery& mq) const {
        if (albumKey_.empty()) return;
        if (by_ == "date" || by_ == "day")
            mq.album = albumKey_;
        else if (by_ == "place") {
            if (albumKey_.find(',') != std::string::npos) mq.place = albumKey_;
            else mq.city = albumKey_;
        } else if (by_ == "type") {
            mq.kind = albumKey_ == "1" ? "image"
                    : albumKey_ == "2" ? "video"
                    : albumKey_ == "3" ? "audio" : "";
        } else if (by_ == "format")
            mq.format = albumKey_;
        else if (by_ == "path")
            mq.dir = albumKey_;
        else if (by_ == "person")
            mq.person = std::atoll(albumKey_.c_str());
        else if (by_ == "object" || by_ == "scene" || by_ == "label")
            mq.ai = by_ + ":" + albumKey_;
    }

    /** 相册条目查询条件（limit/offset 分页，同 web 滚动加载） */
    static lrd::LinasApi::MediaQuery MediaQueryFor(const std::string& lib,
                                            const std::string& by,
                                            const std::string& order,
                                            const std::string& albumKey,
                                            const std::string& q, int offset) {
        lrd::LinasApi::MediaQuery mq;
        mq.lib = lib;
        mq.order = order;
        mq.limit = kPage;
        mq.offset = offset;
        if (!q.empty()) {
            mq.q = q;
        } else if (!albumKey.empty()) {
            if (by == "date" || by == "day")
                mq.album = albumKey;
            else if (by == "place") {
                if (albumKey.find(',') != std::string::npos)
                    mq.place = albumKey;
                else
                    mq.city = albumKey;
            } else if (by == "type") {
                mq.kind = albumKey == "1" ? "image"
                        : albumKey == "2" ? "video"
                        : albumKey == "3" ? "audio" : "";
            } else if (by == "format")
                mq.format = albumKey;
            else if (by == "path")
                mq.dir = albumKey;
            else if (by == "person")
                mq.person = std::atoll(albumKey.c_str());
            else if (by == "object" || by == "scene" || by == "label")
                mq.ai = by + ":" + albumKey;
        }
        return mq;
    }

    void Reload() {
        if (!body_) return;
        UpdateHeader();
        const int gen = ++gen_;
        ++(*loadSeq_);
        items_.clear();
        total_ = 0;
        rendered_ = 0;
        fetching_ = false;
        hasMore_ = false;
        onReachEnd_ = nullptr;
        chunks_.reset();
        singleMode_ = false;
        sections_.clear();
        RemoveRail();
        body_->clear();
        body_->add(std::static_pointer_cast<Element>(MakeMuted("加载中…", 12)));
        if (status_) status_->setText("");
        const std::string baseUrl = ctx_.baseUrl;
        const std::string token = ctx_.token;
        const bool fav = IsFavMode();
        const std::string lib = LibParam();
        const std::string by = by_, order = order_, albumKey = albumKey_;
        const std::string q = q_;
        std::weak_ptr<MediaPage> weak = shared_from_this();
        if (lay_ == "single" && !fav && albumKey.empty() && q.empty()) {
            // 单页模式：全部条目按当前分组分块平铺（同 web renderSingleGroups）
            LoadSingle(gen, by, order);
            return;
        }
        ShellCtx::RunAsync(
            [weak, baseUrl, token, gen, fav, lib, by, order, albumKey, q] {
                lrd::LinasApi api(baseUrl);
                api.setToken(token);
                if (fav) {
                    std::vector<lrd::LinasApi::MediaItem> list;
                    std::string e;
                    const bool ok = api.mediaFavorites(list, e);
                    xamlui::Dispatcher::instance().beginInvoke(
                        [weak, gen, ok, e, list] {
                            auto p = weak.lock();
                            if (!p || gen != p->gen_) return;
                            p->ApplyLoaded(gen, ok, e, list,
                                           static_cast<int>(list.size()), false);
                        });
                    return;
                }
                if (albumKey.empty() && q.empty()) {
                    // 相册分组视图（同 web：先看相册卡片，点进相册才拉条目）
                    std::vector<lrd::LinasApi::MediaAlbum> albums;
                    std::string e;
                    const bool ok = api.mediaAlbums(by, lib, albums, e);
                    xamlui::Dispatcher::instance().beginInvoke(
                        [weak, gen, ok, e, albums, by] {
                            auto p = weak.lock();
                            if (!p || gen != p->gen_) return;
                            p->RenderAlbums(albums, gen, ok, e, by);
                        });
                    return;
                }
                std::vector<lrd::LinasApi::MediaItem> list;
                int total = 0;
                std::string e;
                const bool ok = api.mediaQuery(
                    MediaQueryFor(lib, by, order, albumKey, q, 0), list, total, e);
                xamlui::Dispatcher::instance().beginInvoke(
                    [weak, gen, ok, e, list, total] {
                        auto p = weak.lock();
                        if (!p || gen != p->gen_) return;
                        p->ApplyLoaded(gen, ok, e, list, total,
                                       ok && static_cast<int>(list.size()) >= kPage &&
                                           static_cast<int>(list.size()) < total);
                    });
            },
            [] {});
    }

    void RenderAlbums(const std::vector<lrd::LinasApi::MediaAlbum>& albums,
                      int gen, bool ok, const std::string& err,
                      const std::string& by) {
        if (gen != gen_ || !body_) return;
        body_->clear();
        std::vector<MediaThumbRef> coverRefs;
        if (!ok) {
            body_->add(std::static_pointer_cast<Element>(
                MakeMuted("相册加载失败：" + err, 12)));
            return;
        }
        if (albums.empty()) {
            body_->add(std::static_pointer_cast<Element>(MakeMuted(
                "暂无相册。点击上方「立即扫描」导入拍摄目录，或在「文件」页上传到收件箱。",
                12)));
            return;
        }
        auto labelOf = [by](const lrd::LinasApi::MediaAlbum& a) {
            if (by == "person" &&
                (a.label.rfind("p_", 0) == 0 ||
                 (!a.label.empty() &&
                  a.label.find_first_not_of("0123456789") == std::string::npos)))
                return std::string("未命名");
            return a.label.empty() ? a.key : a.label;
        };
        if (view_ == "grid") {
            auto grid = std::make_shared<Grid>();
            constexpr int kCols = 5;
            const int rows = static_cast<int>((albums.size() + kCols - 1) / kCols);
            for (int c = 0; c < kCols; ++c)
                grid->columnDefinitions().push_back({GridLength::Pixel(210)});
            for (int r = 0; r < rows; ++r)
                grid->rowDefinitions().push_back({GridLength::Pixel(200)});
            grid->setColumnSpacing(10);
            grid->setRowSpacing(10);
            for (size_t i = 0; i < albums.size(); ++i) {
                const auto& a = albums[i];
                // 相册卡（同 web .album：白底圆角细边，悬浮边框变蓝）
                auto cardBox = std::make_shared<Border>();
                cardBox->setWidth(210);
                cardBox->setCornerRadius(8.0f);
                cardBox->setBackground(Color::fromRgb(0xFFFFFF));
                cardBox->setBorderThickness(Thickness(1.0f));
                cardBox->setBorderBrush(Color::fromRgb(0xE5E7EB));
                cardBox->setClipToBounds(true);
                auto card = std::make_shared<StackPanel>();
                card->setOrientation(Orientation::Vertical);
                card->setSpacing(4);
                card->setMargin(Thickness(0.0f, 0.0f, 0.0f, 8.0f));
                auto frame = std::make_shared<Border>();
                frame->setWidth(208);
                frame->setHeight(140);
                frame->setCornerRadius(0.0f);
                frame->setBackground(Color::fromRgb(0xF3F4F6));
                frame->setClipToBounds(true);
                // 封面异步回填：卡片先渲染，封面后台回填
                auto img = std::make_shared<Image>();
                img->setWidth(208);
                img->setHeight(140);
                img->setStretch(Stretch::UniformToFill);
                frame->setChild(std::static_pointer_cast<Element>(img));
                if (!a.coverThumb.empty()) {
                    lrd::LinasApi::MediaItem cov;
                    cov.thumb = a.coverThumb;
                    cov.format = "jpg";
                    coverRefs.push_back({cov, img});
                }
                card->add(std::static_pointer_cast<Element>(frame));
                auto cap = MakeText(labelOf(a), 13);
                cap->setWidth(192);
                cap->setMargin(Thickness(8.0f, 4.0f, 8.0f, 0.0f));
                cap->setTextWrapping(render::TextWrapping::NoWrap);
                cap->setTextTrimming(render::TextTrimming::CharacterEllipsis);
                card->add(std::static_pointer_cast<Element>(cap));
                auto cnt = MakeMuted(std::to_string(a.count) + " 项", 11);
                cnt->setMargin(Thickness(8.0f, 0.0f, 8.0f, 0.0f));
                card->add(std::static_pointer_cast<Element>(cnt));
                cardBox->setChild(std::static_pointer_cast<Element>(card));
                cardBox->MouseEnter += [p = cardBox.get()](Object&, MouseEventArgs&) {
                    p->setBorderBrush(Color::fromRgb(0x4F8CFF));
                };
                cardBox->MouseLeave += [p = cardBox.get()](Object&, MouseEventArgs&) {
                    p->setBorderBrush(Color::fromRgb(0xE5E7EB));
                };
                const std::string key = a.key;
                const std::string label = labelOf(a);
                cardBox->MouseDown += [this, key, label](Object&, MouseEventArgs&) {
                    albumKey_ = key;
                    albumLabel_ = label;
                    Reload();
                };
                Grid::setColumn(cardBox.get(), static_cast<int>(i % kCols));
                Grid::setRow(cardBox.get(), static_cast<int>(i / kCols));
                grid->add(std::static_pointer_cast<Element>(cardBox));
            }
            body_->add(std::static_pointer_cast<Element>(grid));
            StartThumbLoad(std::move(coverRefs));
        } else {
            for (const auto& a : albums) {
                auto row = std::make_shared<StackPanel>();
                row->setOrientation(Orientation::Horizontal);
                row->setSpacing(12);
                auto folder = MakeText("📁", 14);
                row->add(std::static_pointer_cast<Element>(folder));
                const std::string label = labelOf(a);
                auto name = MakeText(label, 13);
                name->setWidth(320);
                name->setTextWrapping(render::TextWrapping::NoWrap);
                name->setTextTrimming(render::TextTrimming::CharacterEllipsis);
                row->add(std::static_pointer_cast<Element>(name));
                row->add(std::static_pointer_cast<Element>(
                    MakeMuted(std::to_string(a.count) + " 项", 12)));
                auto border = MakeRow(row);
                border->MouseEnter += [p = border.get()](Object&, MouseEventArgs&) {
                    p->setBackground(Color::fromRgb(0xEFF6FF));
                };
                border->MouseLeave += [p = border.get()](Object&, MouseEventArgs&) {
                    p->setBackground(Color::fromRgb(0xFFFFFF));
                };
                border->MouseDown += [this, key = a.key, label](Object&, MouseEventArgs&) {
                    albumKey_ = key;
                    albumLabel_ = label;
                    Reload();
                };
                body_->add(std::static_pointer_cast<Element>(border));
            }
        }
        if (status_)
            status_->setText(std::to_string(albums.size()) + " 个相册");
    }

    void SetFavorite(const lrd::LinasApi::MediaItem& item, bool fav) {
        const std::string baseUrl = ctx_.baseUrl;
        const std::string token = ctx_.token;
        const std::string path = item.path;
        auto err = std::make_shared<std::string>();
        auto ok = std::make_shared<bool>(false);
        ShellCtx::RunAsync(
            [baseUrl, token, path, fav, err, ok] {
                lrd::LinasApi api(baseUrl);
                api.setToken(token);
                std::vector<std::string> tags;
                *ok = api.mediaFavorite(path, fav, tags, *err);
            },
            [this, ok, err, fav] {
                if (!*ok) {
                    if (status_)
                        status_->setText((fav ? "收藏失败：" : "取消收藏失败：") + *err);
                    return;
                }
                Reload();
            });
    }

    void ToggleFavorite(const lrd::LinasApi::MediaItem& item) {
        SetFavorite(item, !item.favorite);
    }

    void OpenLightbox(int index) {
        if (items_.empty() || index < 0 || index >= static_cast<int>(items_.size()))
            return;
        // 单页进入：灯箱数据源 = 全部分组（时间线覆盖全部图片，条目按组/页懒加载）；
        // 分层/搜索/收藏进入：沿用当前分组已加载列表（只含这一个分组的内容）
        LbSource src;
        int lbIndex = index;
        if (singleMode_ && !sections_.empty()) {
            src.grouped = true;
            src.by = by_;
            src.order = order_;
            const std::string wantPath = items_[static_cast<size_t>(index)].path;
            int acc = 0;
            bool found = false;
            for (const auto& sec : sections_) {
                LbGroupSrc g;
                g.key = sec->g.key;
                g.label = sec->g.label.empty() ? sec->g.key : sec->g.label;
                g.count = static_cast<int>(sec->g.count);
                for (const auto& c : sec->chunks)
                    for (const auto& it : c.items)
                        if (static_cast<int>(g.seed.size()) < g.count)
                            g.seed.push_back(it);
                if (!found && !wantPath.empty()) {
                    for (size_t i = 0; i < g.seed.size(); ++i)
                        if (g.seed[i].path == wantPath) {
                            lbIndex = acc + static_cast<int>(i);
                            found = true;
                            break;
                        }
                }
                acc += g.count;
                src.groups.push_back(std::move(g));
            }
            if (acc <= 0) {
                src.grouped = false;
                lbIndex = index;
            }
        }
        auto self = shared_from_this();
        lightbox_ = std::make_shared<MediaLightbox>(
            ctx_, items_, lbIndex,
            [weak = std::weak_ptr<MediaPage>(self)] {
                if (auto p = weak.lock()) p->lightbox_.reset();
            },
            [weak = std::weak_ptr<MediaPage>(self)](
                const lrd::LinasApi::MediaItem& item, bool fav) {
                if (auto p = weak.lock()) p->SetFavorite(item, fav);
            },
            std::move(src));
        lightbox_->Show();
    }

    /** 单页模式：先铺所有分组头 + 占位高度（滚动条比例真实），滚动就近加载条目 */
    void LoadSingle(int gen, const std::string& by, const std::string& order) {
        const std::string baseUrl = ctx_.baseUrl;
        const std::string token = ctx_.token;
        std::weak_ptr<MediaPage> weak = shared_from_this();
        ShellCtx::RunAsync([weak, baseUrl, token, gen, by] {
            lrd::LinasApi api(baseUrl);
            api.setToken(token);
            std::vector<lrd::LinasApi::MediaAlbum> groups;
            std::string e;
            const bool ok = api.mediaAlbums(by, "", groups, e);
            xamlui::Dispatcher::instance().beginInvoke(
                [weak, gen, ok, e, groups, by] {
                    auto p = weak.lock();
                    if (!p || gen != p->gen_ || !p->body_) return;
                    p->body_->clear();
                    p->sections_.clear();
                    p->singleMode_ = false;
                    p->pumping_ = false;
                    p->items_.clear();
                    if (!ok) {
                        p->body_->add(std::static_pointer_cast<Element>(
                            MakeMuted("分组加载失败：" + e, 12)));
                        return;
                    }
                    if (groups.empty()) {
                        p->body_->add(std::static_pointer_cast<Element>(
                            MakeMuted("暂无分组。点击上方「扫描」导入拍摄目录。", 12)));
                        return;
                    }
                    auto wrap = std::make_shared<StackPanel>();
                    wrap->setOrientation(Orientation::Vertical);
                    wrap->setSpacing(10);
                    for (const auto& g : groups) {
                        if (g.count <= 0) continue;
                        auto sec = std::make_shared<SingleSection>();
                        sec->g = g;
                        auto body = std::make_shared<StackPanel>();
                        body->setOrientation(Orientation::Vertical);
                        body->setSpacing(8);
                        sec->body = body;
                        auto head = p->BuildGroupHead(*sec);
                        sec->header = head;
                        // 占位高度：按条数估算（同 web estHeight），滚动条比例真实
                        const int rows =
                            (static_cast<int>(g.count) + 4) / 5;
                        const int ph =
                            std::min(1800, std::max(60, rows * 166));
                        sec->phH = static_cast<float>(ph);
                        auto phT = MakeMuted("向下滚动加载…", 12);
                        phT->setHorizontalAlignment(HorizontalAlignment::Center);
                        phT->setHeight(static_cast<float>(ph - 30));
                        sec->ph = phT;
                        body->add(std::static_pointer_cast<Element>(phT));
                        p->sections_.push_back(sec);
                        wrap->add(std::static_pointer_cast<Element>(head));
                        wrap->add(std::static_pointer_cast<Element>(body));
                    }
                    p->body_->add(std::static_pointer_cast<Element>(wrap));
                    p->singleMode_ = true;
                    if (p->status_)
                        p->status_->setText("共 " +
                                            std::to_string(p->sections_.size()) +
                                            " 个分组");
                    p->onReachEnd_ = [pweak = std::weak_ptr<MediaPage>(p)] {
                        if (auto pp = pweak.lock()) pp->PumpSingle();
                    };
                    p->BuildRail();
                    p->PumpSingle();
                    p->UpdateRail();
                });
        }, [] {});
    }

    /** 分组头：▾ 标题 + 数量右对齐，点击折叠/展开 */
    std::shared_ptr<Grid> BuildGroupHead(SingleSection& sec) {
        auto head = std::make_shared<Grid>();
        head->columns({GridLength::Star(1), GridLength::Auto});
        const std::string label =
            sec.g.label.empty() ? sec.g.key : sec.g.label;
        auto title = MakeText((collapsed_.count(sec.g.key) ? "▸ " : "▾ ") + label,
                              15);
        title->setHorizontalAlignment(HorizontalAlignment::Left);
        Grid::setColumn(title.get(), 0);
        head->add(std::static_pointer_cast<Element>(title));
        auto count = MakeMuted(std::to_string(sec.g.count) + " 项", 12);
        count->setHorizontalAlignment(HorizontalAlignment::Right);
        count->setVerticalAlignment(VerticalAlignment::Center);
        Grid::setColumn(count.get(), 1);
        head->add(std::static_pointer_cast<Element>(count));
        const std::string key = sec.g.key;
        auto body = sec.body;
        head->MouseDown += [this, key, label, title, body](Object&,
                                                           MouseEventArgs&) {
            if (collapsed_.count(key)) {
                collapsed_.erase(key);
                if (title) title->setText("▾ " + label);
                if (body) body->setVisibility(Visibility::Visible);
            } else {
                collapsed_.insert(key);
                if (title) title->setText("▸ " + label);
                if (body) body->setVisibility(Visibility::Collapsed);
            }
            PumpSingle();
            UpdateRail();
        };
        return head;
    }

    /** 页面内容区顶部到分组列表的偏移估算（margin24 + 头部62 + 10 + 工具栏46 + 10 + 状态18 + 10） */
    static constexpr float kBodyTop = 180.0f;

    /** 滚动泵/虚拟化：按分组实际/占位高度累积定位——
     *  ① 取数：进入「视口底部+800px」的未完成分组拉下一批（同 web IntersectionObserver）
     *  ② 挂载：有数据且进入「视口±600px」的分组才渲染卡片树
     *  ③ 卸载：离开「视口±1400px」的分组换成等高占位（保留滚动高度，元素树规模恒定） */
    void PumpSingle() {
        if (!singleMode_ || sections_.empty() || pumping_) return;
        auto ps = pageScroll_.lock();
        if (!ps) return;
        pumping_ = true;
        const float scrollTop = ps->verticalOffset();
        const float vh = ps->viewportHeight();
        const float loadUntil = scrollTop + vh + 800.0f;
        const float realLow = scrollTop - 600.0f;
        const float realHigh = scrollTop + vh + 600.0f;
        const float keepLow = scrollTop - 1400.0f;
        const float keepHigh = scrollTop + vh + 1400.0f;
        float y = kBodyTop;
        for (size_t i = 0; i < sections_.size(); ++i) {
            auto& s = sections_[i];
            const float headH = s->header ? s->header->actualHeight() : 22.0f;
            float bodyH = s->body ? s->body->actualHeight() : 0.0f;
            if (bodyH <= 1.0f) {
                if (s->realized && s->settledH > 1.0f) bodyH = s->settledH;
                else if (!s->realized && s->settledH > 1.0f) bodyH = s->settledH;
                else bodyH = s->phH;
            }
            const float secTop = y;
            const float secBottom = y + headH + 10.0f + bodyH;
            const bool collapsed = collapsed_.count(s->g.key) != 0;
            if (!collapsed) {
                const bool nearLoad =
                    secTop <= loadUntil && secBottom >= scrollTop - 300.0f;
                if (nearLoad && !s->done && !s->loading) {
                    if (s->loaded == 0 ||
                        (s->realized && s->loaded > 0))
                        EnsureSection(static_cast<int>(i));
                }
                if (!s->chunks.empty()) {
                    if (secBottom >= realLow && secTop <= realHigh) {
                        if (!s->realized) RealizeSection(s);
                    } else if (s->realized &&
                               (secBottom < keepLow || secTop > keepHigh)) {
                        UnrealizeSection(s);
                    }
                }
            }
            y = secBottom + 10.0f;
        }
        pumping_ = false;
    }

    /** 挂载分组卡片（用已缓存条目重建网格，缩略图命中磁盘缓存秒回填） */
    void RealizeSection(const std::shared_ptr<SingleSection>& s) {
        if (!s || s->realized || !s->body) return;
        if (s->chunks.empty() && !s->hint) return;
        s->body->clear();
        std::vector<MediaThumbRef> refs;
        for (const auto& c : s->chunks) {
            if (c.items.empty()) continue;
            auto grid = BuildGroupGrid(c.items, c.baseIdx, &refs);
            s->body->add(std::static_pointer_cast<Element>(grid));
        }
        if (s->hint)
            s->body->add(std::static_pointer_cast<Element>(s->hint));
        s->realized = true;
        s->settledH = 0.0f;
        StartThumbLoad(std::move(refs));
    }

    /** 卸载分组为等高占位（滚动高度不变，不触发滚动跳变） */
    void UnrealizeSection(const std::shared_ptr<SingleSection>& s) {
        if (!s || !s->realized || !s->body) return;
        const float h = s->body->actualHeight();
        if (h > 20.0f) s->settledH = h;
        s->body->clear();
        auto sp = MakeMuted("", 11);
        sp->setHeight(s->settledH > 20.0f ? s->settledH : 120.0f);
        s->body->add(std::static_pointer_cast<Element>(sp));
        s->realized = false;
    }

    /** 取一个分组的一页条目（120/页，同 web pageSize）；取回后若在视口附近立即挂载 */
    void EnsureSection(int idx) {
        auto& s = sections_[static_cast<size_t>(idx)];
        if (s->loading || s->done) return;
        s->loading = true;
        const std::string baseUrl = ctx_.baseUrl;
        const std::string token = ctx_.token;
        const std::string by = by_, order = order_;
        const int gen = gen_;
        const int offset = s->loaded;
        std::weak_ptr<MediaPage> weak = shared_from_this();
        const auto sec = sections_[static_cast<size_t>(idx)];
        ShellCtx::RunAsync(
            [weak, baseUrl, token, gen, by, order, sec, offset] {
                lrd::LinasApi api(baseUrl);
                api.setToken(token);
                std::vector<lrd::LinasApi::MediaItem> list;
                int total = 0;
                std::string e;
                const bool ok = api.mediaQuery(
                    MediaQueryFor("", by, order, sec->g.key, "", offset), list,
                    total, e);
                xamlui::Dispatcher::instance().beginInvoke(
                    [weak, gen, ok, e, list, total, sec, offset] {
                        auto p = weak.lock();
                        if (!p || gen != p->gen_ || !p->singleMode_) return;
                        sec->loading = false;
                        if (!ok) {
                            sec->done = true;
                            sec->hint = MakeMuted("加载失败：" + e, 12);
                            sec->hint->setHorizontalAlignment(
                                HorizontalAlignment::Center);
                            sec->realized = false;
                            p->RealizeSection(sec);
                            p->UpdateRail();
                            return;
                        }
                        const int base = static_cast<int>(p->items_.size());
                        for (const auto& m : list) p->items_.push_back(m);
                        if (!list.empty())
                            sec->chunks.push_back({base, list});
                        sec->loaded += static_cast<int>(list.size());
                        if (sec->loaded >= sec->g.count ||
                            static_cast<int>(list.size()) < 120) {
                            sec->done = true;
                            sec->hint = MakeMuted("（已全部加载）", 11);
                        } else {
                            sec->hint = MakeMuted(
                                "（已显示 " + std::to_string(sec->loaded) + "/" +
                                std::to_string(sec->g.count) + "，向下滚动继续）",
                                11);
                        }
                        sec->hint->setHorizontalAlignment(
                            HorizontalAlignment::Center);
                        sec->realized = false;   // 待 Pump 按是否在视口附近决定挂载
                        p->UpdateRail();
                        p->PumpSingle();
                    });
            },
            [] {});
    }

    /** 一段分组的卡片网格（5 列方形卡，同 web 单页 grid） */
    std::shared_ptr<Grid> BuildGroupGrid(
        const std::vector<lrd::LinasApi::MediaItem>& list, int baseIdx,
        std::vector<MediaThumbRef>* refs) {
        auto grid = std::make_shared<Grid>();
        constexpr int kCols = 5;
        const int rows = static_cast<int>((list.size() + kCols - 1) / kCols);
        for (int c = 0; c < kCols; ++c)
            grid->columnDefinitions().push_back({GridLength::Pixel(164)});
        for (int r = 0; r < rows; ++r)
            grid->rowDefinitions().push_back({GridLength::Pixel(226)});
        grid->setColumnSpacing(8);
        grid->setRowSpacing(8);
        for (size_t i = 0; i < list.size(); ++i) {
            std::weak_ptr<Image> img;
            auto card = MakeMediaCard(list[i], baseIdx + static_cast<int>(i), &img);
            if (refs != nullptr) refs->push_back({list[i], img});
            Grid::setColumn(card.get(), static_cast<int>(i % kCols));
            Grid::setRow(card.get(), static_cast<int>(i / kCols));
            grid->add(std::static_pointer_cast<Element>(card));
        }
        return grid;
    }

    // ---- 单页右侧时间轴标尺（同 web spTimeline：竖线 + 每组刻度 + 拖动定位 + 气泡）----
    void BuildRail() {
        RemoveRail();
        auto rootGrid = std::dynamic_pointer_cast<Grid>(
            ctx_.window ? ctx_.window->content() : nullptr);
        if (!rootGrid) return;
        railOverlay_ = std::make_shared<Grid>();
        railOverlay_->setHorizontalAlignment(HorizontalAlignment::Stretch);
        railOverlay_->setVerticalAlignment(VerticalAlignment::Stretch);
        Grid::setColumn(railOverlay_.get(), 1);
        // 与页面滚动区（= 原生滚动条）完全等高，放在右侧滚动条旁；不隐藏原生滚动条
        float topM = 0.0f, bottomM = 0.0f;
        if (auto ps = pageScroll_.lock()) {
            const Point p =
                ps->transformToElement(Point(0.0f, 0.0f), rootGrid.get());
            topM = p.y > 0.0f ? p.y : 0.0f;
            const float used = p.y + ps->actualHeight();
            const float rootH = rootGrid->actualHeight();
            if (rootH > used) bottomM = rootH - used;
        }
        // 与页面滚动区等高，但整体左移让出原生滚动条宽度（两者都可点）
        railOverlay_->setMargin(Thickness(0.0f, topM, 16.0f, bottomM));
        railTrack_ = std::make_shared<Grid>();
        railTrack_->setWidth(30);
        railTrack_->setBackground(Color::fromArgb(0x01000000));   // 整条 30px 可点击
        railTrack_->setHorizontalAlignment(HorizontalAlignment::Right);
        railTrack_->setVerticalAlignment(VerticalAlignment::Stretch);
        auto line = std::make_shared<Border>();
        line->setWidth(3);
        line->setCornerRadius(2.0f);
        line->setBackground(Color::fromArgb(0x33000000));
        line->setHorizontalAlignment(HorizontalAlignment::Center);
        line->setVerticalAlignment(VerticalAlignment::Stretch);
        line->setMargin(Thickness(0.0f, 8.0f, 0.0f, 8.0f));
        railTrack_->add(std::static_pointer_cast<Element>(line));
        railTicks_.clear();
        for (size_t i = 0; i < sections_.size(); ++i) {
            auto tickHit = std::make_shared<Border>();
            tickHit->setWidth(22);
            tickHit->setHeight(14);
            tickHit->setBackground(Color::fromArgb(0x01000000));
            tickHit->setHorizontalAlignment(HorizontalAlignment::Center);
            tickHit->setVerticalAlignment(VerticalAlignment::Top);
            auto bar = std::make_shared<Border>();
            bar->setWidth(12);
            bar->setHeight(2);
            bar->setCornerRadius(1.0f);
            bar->setBackground(Color::fromArgb(0x88555F6D));
            bar->setHorizontalAlignment(HorizontalAlignment::Center);
            bar->setVerticalAlignment(VerticalAlignment::Center);
            tickHit->setChild(std::static_pointer_cast<Element>(bar));
            const int gi = static_cast<int>(i);
            tickHit->MouseEnter += [this, gi](Object&, MouseEventArgs&) {
                railTipHover_ = true;
                ShowRailTip(gi);
            };
            tickHit->MouseLeave += [this](Object&, MouseEventArgs&) {
                railTipHover_ = false;
                HideRailTip();
            };
            tickHit->MouseDown += [this, gi](Object&, MouseEventArgs& e) {
                e.setHandled(true);
                SeekRailFrac(gi < static_cast<int>(railFracs_.size())
                                 ? railFracs_[static_cast<size_t>(gi)]
                                 : 0.0f);
            };
            railTrack_->add(std::static_pointer_cast<Element>(tickHit));
            railTicks_.push_back(tickHit);
            railTickBars_.push_back(bar);
        }
        railOverlay_->add(std::static_pointer_cast<Element>(railTrack_));
        // 分组名 tip（滚动/悬停刻度时浮出，自动收起）
        railTip_ = std::make_shared<Border>();
        railTip_->setBackground(Color::fromArgb(0xDD111827));
        railTip_->setCornerRadius(8.0f);
        railTip_->setPadding(Thickness(10.0f, 5.0f, 10.0f, 5.0f));
        railTip_->setHorizontalAlignment(HorizontalAlignment::Right);
        railTip_->setVerticalAlignment(VerticalAlignment::Top);
        railTip_->setMargin(Thickness(0.0f, 0.0f, 48.0f, 0.0f));
        railTip_->setVisibility(Visibility::Collapsed);
        railTipText_ = MakeText("", 12, Color::fromRgb(0xFFFFFF));
        railTip_->setChild(std::static_pointer_cast<Element>(railTipText_));
        railOverlay_->add(std::static_pointer_cast<Element>(railTip_));
        if (!railTipTimer_) {
            railTipTimer_ = Dispatcher::instance().createTimer(
                std::chrono::milliseconds(1100));
            if (railTipTimer_) {
                railTipTimer_->setIsRepeating(false);
                railTipTimer_->Tick += [this](Object&, EventArgs&) {
                    if (!railTipHover_) HideRailTip();
                };
            }
        }
        // 只做标尺：点击定位，无圆球、无拖动
        railTrack_->MouseDown += [this](Object&, MouseEventArgs& e) {
            SeekRail(e.getPosition(railTrack_.get()).y);
        };
        rootGrid->add(std::static_pointer_cast<Element>(railOverlay_));
        SyncRailVisibility();
    }

    void RemoveRail() {
        if (railOverlay_) {
            if (auto rootGrid = std::dynamic_pointer_cast<Grid>(
                    ctx_.window ? ctx_.window->content() : nullptr))
                rootGrid->remove(railOverlay_.get());
        }
        railOverlay_.reset();
        railTrack_.reset();
        railTicks_.clear();
        railTickBars_.clear();
        railTip_.reset();
        railTipText_.reset();
        railTipHover_ = false;
        railLastScroll_ = -1.0f;
    }

    void HideRailTip() {
        if (railTip_) railTip_->setVisibility(Visibility::Collapsed);
    }

    void ShowRailTip(int gi) {
        if (!railTip_ || !railTipText_ || !railTrack_) return;
        if (gi < 0 || gi >= static_cast<int>(railLabels_.size())) return;
        railTipText_->setText(railLabels_[static_cast<size_t>(gi)]);
        const float H = railTrack_->actualHeight();
        const float frac = gi < static_cast<int>(railFracs_.size())
                               ? railFracs_[static_cast<size_t>(gi)]
                               : 0.0f;
        float top = frac * H - 12.0f;
        if (top < 0.0f) top = 0.0f;
        railTip_->setMargin(Thickness(0.0f, top, 48.0f, 0.0f));
        railTip_->setVisibility(Visibility::Visible);
        if (railTipTimer_) railTipTimer_->start();
    }

    void SeekRailFrac(float frac) {
        auto ps = pageScroll_.lock();
        if (!ps) return;
        const float vh = ps->viewportHeight();
        const float maxScroll =
            ps->extentHeight() - vh > 1.0f ? ps->extentHeight() - vh : 1.0f;
        frac = std::min(std::max(frac, 0.0f), 1.0f);
        ps->changeView(0.0f, frac * maxScroll);
        UpdateRail();
    }

    void SyncRailVisibility() {
        if (railOverlay_)
            railOverlay_->setVisibility(singleMode_ && pageVisible_
                                           ? Visibility::Visible
                                           : Visibility::Collapsed);
    }

    void UpdateRail() {
        if (!railOverlay_ || !singleMode_ || sections_.empty()) return;
        auto ps = pageScroll_.lock();
        if (!ps || !railTrack_) return;
        const float H = railTrack_->actualHeight();
        if (H <= 10.0f) return;
        const float scrollTop = ps->verticalOffset();
        const float vh = ps->viewportHeight();
        const float ext = ps->extentHeight();
        const float maxScroll = ext - vh > 1.0f ? ext - vh : 1.0f;
        const float pastY = scrollTop + 80.0f;
        railFracs_.resize(sections_.size());
        railLabels_.resize(sections_.size());
        float y = kBodyTop;
        int cur = 0;
        for (size_t i = 0; i < sections_.size(); ++i) {
            const auto& s = sections_[i];
            const float frac = std::min(std::max(y / maxScroll, 0.0f), 1.0f);
            railFracs_[i] = frac;
            const auto& g = s->g;
            railLabels_[i] = (g.label.empty() ? g.key : g.label) + " · " +
                             std::to_string(g.count) + " 项（" +
                             std::to_string(i + 1) + "/" +
                             std::to_string(sections_.size()) + "）";
            if (i < railTicks_.size() && railTicks_[i]) {
                railTicks_[i]->setMargin(
                    Thickness(0.0f, frac * H - 7.0f, 0.0f, 0.0f));
                if (i < railTickBars_.size() && railTickBars_[i])
                    railTickBars_[i]->setBackground(
                        y <= pastY ? Color::fromArgb(0xCC4F8CFF)
                                   : Color::fromArgb(0x88555F6D));
            }
            if (y <= pastY) cur = static_cast<int>(i);
            const float headH = s->header ? s->header->actualHeight() : 22.0f;
            float bodyH = s->body ? s->body->actualHeight() : 0.0f;
            if (bodyH <= 1.0f && !s->done) bodyH = s->phH;
            y += headH + 10.0f + bodyH + 10.0f;
        }
        // 滚动变化时浮出当前分组名 tip（悬停刻度时不覆盖）
        if (scrollTop != railLastScroll_) {
            railLastScroll_ = scrollTop;
            if (!railTipHover_) ShowRailTip(cur);
        }
    }

    void SeekRail(float y) {
        auto ps = pageScroll_.lock();
        if (!ps || !railTrack_) return;
        const float H = railTrack_->actualHeight();
        if (H <= 10.0f) return;
        const float frac = std::min(std::max(y / H, 0.0f), 1.0f);
        const float vh = ps->viewportHeight();
        const float maxScroll =
            ps->extentHeight() - vh > 1.0f ? ps->extentHeight() - vh : 1.0f;
        ps->changeView(0.0f, frac * maxScroll);
        UpdateRail();
    }

    bool NearPageEnd() const {
        auto ps = pageScroll_.lock();
        if (!ps) return false;
        const float off = ps->verticalOffset();
        const float vp = ps->viewportHeight();
        const float ext = ps->extentHeight();
        return ext > 0 && off + vp >= ext - 360.0f;
    }

    void OnReachEnd() {
        if (onReachEnd_) onReachEnd_();
    }

    void UpdateStatus() {
        if (!status_) return;
        const int shown = static_cast<int>(items_.size());
        const int total = total_ > 0 ? total_ : shown;
        status_->setText("共 " + std::to_string(total) + " 项（已显示 " +
                         std::to_string(shown) + "）");
    }

    /** 单张媒体卡片（贴 web：方形缩略图 + 圆形星标 + 名称换行 + 格式·大小） */
    std::shared_ptr<StackPanel> MakeMediaCard(const lrd::LinasApi::MediaItem& m,
                                              int idx,
                                              std::weak_ptr<Image>* imgOut) {
        auto card = std::make_shared<StackPanel>();
        card->setOrientation(Orientation::Vertical);
        card->setSpacing(3);
        auto box = std::make_shared<Grid>();
        box->setHeight(156);
        auto frame = std::make_shared<Border>();
        frame->setHeight(156);
        frame->setCornerRadius(8.0f);
        frame->setBackground(Color::fromRgb(0xE5E7EB));
        frame->setBorderBrush(Color::fromRgb(0xE5E7EB));
        frame->setBorderThickness(Thickness(1.0f));
        frame->setClipToBounds(true);
        auto img = std::make_shared<Image>();
        img->setStretch(Stretch::UniformToFill);
        frame->setChild(std::static_pointer_cast<Element>(img));
        if (imgOut != nullptr) *imgOut = img;
        box->add(std::static_pointer_cast<Element>(frame));
        // 视频/音频缩略图中央播放角标
        if (m.kind == "video" || m.kind == "audio") {
            auto badge = std::make_shared<Border>();
            badge->setWidth(42);
            badge->setHeight(42);
            badge->setCornerRadius(21.0f);
            badge->setBackground(Color::fromArgb(0x99000000));
            badge->setHorizontalAlignment(HorizontalAlignment::Center);
            badge->setVerticalAlignment(VerticalAlignment::Center);
            auto glyph = MakeText(m.kind == "video" ? "▶" : "♪", 17,
                                  Color::fromRgb(0xFFFFFF));
            glyph->setHorizontalAlignment(HorizontalAlignment::Center);
            glyph->setVerticalAlignment(VerticalAlignment::Center);
            badge->setChild(std::static_pointer_cast<Element>(glyph));
            box->add(std::static_pointer_cast<Element>(badge));
        }
        // 圆形半透明星标（同 web .item .star）
        auto star = MakeBtn(m.favorite ? "★" : "☆", [this, m] { ToggleFavorite(m); });
        star->setWidth(28);
        star->setHeight(28);
        star->setCornerRadius(14.0f);
        star->setPadding(Thickness(0.0f, 0.0f, 0.0f, 0.0f));
        star->setHorizontalAlignment(HorizontalAlignment::Right);
        star->setVerticalAlignment(VerticalAlignment::Top);
        star->setMargin(Thickness(0.0f, 4.0f, 4.0f, 0.0f));
        box->add(std::static_pointer_cast<Element>(star));
        card->add(std::static_pointer_cast<Element>(box));
        auto cap = MakeText(m.name.empty() ? m.path : m.name, 12);
        cap->setHeight(34);
        cap->setTextWrapping(render::TextWrapping::Wrap);
        card->add(std::static_pointer_cast<Element>(cap));
        std::string metaText = m.format.empty() ? "?" : m.format;
        metaText += " · " + HumanSize(m.size);
        if (m.durationMs > 0)
            metaText += " · " + MediaDurationText(m.durationMs);
        auto meta = MakeMuted(metaText, 10);
        card->add(std::static_pointer_cast<Element>(meta));
        card->MouseEnter += [frame](Object&, MouseEventArgs&) {
            frame->setBorderBrush(Color::fromRgb(0x4F8CFF));
            frame->setBorderThickness(Thickness(2.0f));
        };
        card->MouseLeave += [frame](Object&, MouseEventArgs&) {
            frame->setBorderBrush(Color::fromRgb(0xE5E7EB));
            frame->setBorderThickness(Thickness(1.0f));
        };
        card->MouseDown += [this, idx](Object&, MouseEventArgs&) {
            OpenLightbox(idx);
        };
        return card;
    }

    /** 一批缩略图请求（有界 4 线程取缓存，UI 经 ThumbScheduler 逐步解码回填卡片） */
    void StartThumbLoad(std::vector<MediaThumbRef> refs) {
        const std::string baseUrl = ctx_.baseUrl;
        const std::string token = ctx_.token;
        for (const auto& r : refs)
            ThumbScheduler().request(r.img, r.item, baseUrl, token);
    }

    /** 列表视图追加行（轻量，直接渲染取回区间） */
    void AppendListRows(size_t begin, size_t end) {
        for (size_t i = begin; i < end && i < items_.size(); ++i) {
            const auto& m = items_[i];
            auto row = std::make_shared<StackPanel>();
            row->setOrientation(Orientation::Horizontal);
            row->setSpacing(10);
            auto star = MakeBtn(m.favorite ? "★" : "☆", [this, m] { ToggleFavorite(m); });
            star->setWidth(28);
            row->add(std::static_pointer_cast<Element>(star));
            auto name = MakeText(m.name.empty() ? m.path : m.name, 13);
            name->setWidth(340);
            name->setTextWrapping(render::TextWrapping::NoWrap);
            name->setTextTrimming(render::TextTrimming::CharacterEllipsis);
            row->add(std::static_pointer_cast<Element>(name));
            auto size = MakeMuted(HumanSize(m.size), 12);
            size->setWidth(90);
            row->add(std::static_pointer_cast<Element>(size));
            const long long ts = m.taken > 0 ? m.taken : m.mtime;
            auto time = MakeMuted(ts > 0 ? TimeStr(ts) : "-", 12);
            time->setWidth(140);
            row->add(std::static_pointer_cast<Element>(time));
            auto border = MakeRow(row);
            const int idx = static_cast<int>(i);
            border->MouseDown += [this, idx](Object&, MouseEventArgs&) {
                OpenLightbox(idx);
            };
            body_->add(std::static_pointer_cast<Element>(border));
        }
    }

    /** 渲染下一批 24 张卡片；本地批渲染完则继续拉下一页（同影视页 loadMore） */
    void RenderNextBatch() {
        if (view_ != "grid") {
            MaybeFetchMore();
            return;
        }
        if (!chunks_) return;
        if (rendered_ < static_cast<int>(items_.size())) {
            const int begin = rendered_;
            const int end = std::min(static_cast<int>(items_.size()), begin + kChunk);
            auto grid = std::make_shared<Grid>();
            constexpr int kCols = 5;
            const int rows = static_cast<int>((end - begin + kCols - 1) / kCols);
            for (int c = 0; c < kCols; ++c)
                grid->columnDefinitions().push_back({GridLength::Pixel(164)});
            for (int r = 0; r < rows; ++r)
                grid->rowDefinitions().push_back({GridLength::Pixel(226)});
            grid->setColumnSpacing(8);
            grid->setRowSpacing(8);
            std::vector<MediaThumbRef> refs;
            for (int i = begin; i < end; ++i) {
                std::weak_ptr<Image> img;
                auto card = MakeMediaCard(items_[static_cast<size_t>(i)], i, &img);
                refs.push_back({items_[static_cast<size_t>(i)], img});
                Grid::setColumn(card.get(), (i - begin) % kCols);
                Grid::setRow(card.get(), (i - begin) / kCols);
                grid->add(std::static_pointer_cast<Element>(card));
            }
            rendered_ = end;
            chunks_->add(std::static_pointer_cast<Element>(grid));
            UpdateStatus();
            StartThumbLoad(std::move(refs));
        }
        if (rendered_ >= static_cast<int>(items_.size()))
            MaybeFetchMore();
        else if (NearPageEnd())
            RenderNextBatch();
    }

    /** 已取回的批次都渲染完：拉取下一页（offset 分页，同 web 滚动加载） */
    void MaybeFetchMore() {
        if (fetching_ || !hasMore_) return;
        fetching_ = true;
        const std::string baseUrl = ctx_.baseUrl;
        const std::string token = ctx_.token;
        const std::string lib = LibParam();
        const std::string by = by_, order = order_, albumKey = albumKey_, q = q_;
        const int offset = static_cast<int>(items_.size());
        const int gen = gen_;
        std::weak_ptr<MediaPage> weak = shared_from_this();
        ShellCtx::RunAsync(
            [weak, baseUrl, token, gen, lib, by, order, albumKey, q, offset] {
                lrd::LinasApi api(baseUrl);
                api.setToken(token);
                std::vector<lrd::LinasApi::MediaItem> list;
                int total = 0;
                std::string e;
                const bool ok = api.mediaQuery(
                    MediaQueryFor(lib, by, order, albumKey, q, offset), list, total,
                    e);
                xamlui::Dispatcher::instance().beginInvoke(
                    [weak, gen, ok, e, list, total, offset] {
                        auto p = weak.lock();
                        if (!p || gen != p->gen_) return;
                        p->fetching_ = false;
                        if (!ok || list.empty()) {
                            p->hasMore_ = false;
                            return;
                        }
                        for (const auto& m : list) p->items_.push_back(m);
                        if (static_cast<int>(list.size()) < kPage ||
                            p->items_.size() >= static_cast<size_t>(p->total_))
                            p->hasMore_ = false;
                        if (p->view_ == "grid") {
                            p->RenderNextBatch();
                        } else {
                            p->AppendListRows(
                                static_cast<size_t>(offset), p->items_.size());
                            p->rendered_ = static_cast<int>(p->items_.size());
                            p->UpdateStatus();
                            if (p->NearPageEnd()) p->MaybeFetchMore();
                        }
                    });
            },
            [] {});
    }

    void ApplyLoaded(int gen, bool ok, const std::string& err,
                     const std::vector<lrd::LinasApi::MediaItem>& list, int total,
                     bool hasMore) {
        if (gen != gen_ || !body_) return;
        body_->clear();
        chunks_.reset();
        if (!ok) {
            body_->add(std::static_pointer_cast<Element>(
                MakeMuted("媒体加载失败：" + err, 12)));
            return;
        }
        items_ = list;
        total_ = total;
        hasMore_ = hasMore;
        rendered_ = 0;
        if (list.empty()) {
            body_->add(std::static_pointer_cast<Element>(MakeMuted(
                !q_.empty()
                    ? "没有匹配「" + q_ + "」的文件。搜索按文件名前缀匹配（不区分大小写）。"
                    : (IsFavMode() ? "还没有收藏任何媒体。" : "这里还没有媒体文件。"),
                12)));
            if (status_) status_->setText("共 0 项");
            return;
        }
        if (!q_.empty()) {
            body_->add(std::static_pointer_cast<Element>(
                MakeMuted("搜索「" + q_ + "」的结果（按文件名前缀匹配）", 12)));
        }
        if (view_ == "grid") {
            chunks_ = std::make_shared<StackPanel>();
            chunks_->setOrientation(Orientation::Vertical);
            chunks_->setSpacing(10);
            body_->add(std::static_pointer_cast<Element>(chunks_));
            onReachEnd_ = [this] { if (NearPageEnd()) RenderNextBatch(); };
            RenderNextBatch();
        } else {
            AppendListRows(0, items_.size());
            rendered_ = static_cast<int>(items_.size());
            onReachEnd_ = [this] { if (NearPageEnd()) MaybeFetchMore(); };
            UpdateStatus();
            if (NearPageEnd()) MaybeFetchMore();
        }
    }
};

void ShowMedia(ShellCtx& ctx) {
    auto& slot = MediaPage::Slot();
    if (!slot) slot = std::make_shared<MediaPage>(ctx);
    slot->Build();
}

void OnMediaPageVisible(bool visible) {
    auto& slot = MediaPage::Slot();
    if (slot) slot->SetPageVisible(visible);
}

// ============ 视频 / 音乐（同一接口不同 kind） ============

static void ShowVideoList(ShellCtx& ctx, const std::string& kind, const std::string& title) {
    std::shared_ptr<TextBlock> status;
    auto page = MakePage(title, kind == "audio" ? "音乐库（艺术家 / 专辑 / 时长）"
                                                : "影视库（时长 / 大小 / 观看状态）",
                         &status);
    auto body = std::make_shared<StackPanel>();
    body->setOrientation(Orientation::Vertical);
    page->add(body);
    ctx.content->setContent(std::static_pointer_cast<Element>(page));

    ShellCtx::RunAsync([&ctx, body, status, kind] {
        lrd::LinasApi api = ctx.api();
        std::vector<lrd::LinasApi::VideoItem> items;
        int total = 0;
        const bool ok = api.videosEx(kind, 200, 0, items, total);
        Dispatcher::instance().beginInvoke([body, status, items, total, ok, kind] {
            body->clear();
            if (!ok) {
                SetStatus(status, "读取失败（或没有权限）", true);
                return;
            }
            SetStatus(status, "共 " + std::to_string(total) + " 项");
            if (items.empty()) {
                body->add(MakeMuted("暂无条目", 13));
                return;
            }
            for (const auto& v : items) {
                auto row = std::make_shared<StackPanel>();
                row->setOrientation(Orientation::Horizontal);
                row->setSpacing(12);
                row->add(MakeFixedText(RowText(v.title, 34), 320, 13));
                if (kind == "audio")
                    row->add(MakeFixedText(RowText(v.artist.empty() ? "-" : v.artist, 16),
                                           130, 12, Color::fromRgb(0x5F6368)));
                if (v.durationMs > 0)
                    row->add(MakeFixedText(MediaDurationText(v.durationMs), 70, 12,
                                           Color::fromRgb(0x5F6368)));
                row->add(MakeFixedText(HumanSize(v.size), 90, 12,
                                       Color::fromRgb(0x5F6368)));
                if (v.watched)
                    row->add(MakeFixedText("已看", 50, 12, Color::fromRgb(0x16A34A)));
                body->add(MakeRow(row));
            }
        });
    });
}

namespace {

std::string VideoPosterCacheDir() {
    const std::string dir = HomeDir() + "/.linas-video-posters";
    lrd::MakeDirsUtf8(dir);
    return dir;
}

/** 影视卡片：海报 + 评分/已看角标 + 进度条 + 标题/年份（含悬停/按下反馈） */
std::shared_ptr<Element> MakeVideoCard(const lrd::LinasApi::VideoCardInfo& v,
                                       const std::string& posterPath,
                                       const std::function<void(const lrd::LinasApi::VideoCardInfo&)>& onClick,
                                       const std::function<void(const lrd::LinasApi::VideoCardInfo&)>& onPlay = {},
                                       std::weak_ptr<Image>* imageOut = nullptr) {
    auto card = std::make_shared<Border>();
    card->setWidth(150);
    card->setBackground(Color::fromArgb(0x00000000));
    card->setBorderThickness(Thickness(0.0f));
    auto content = std::make_shared<StackPanel>();
    content->setOrientation(Orientation::Vertical);
    content->setSpacing(4);
    card->setChild(std::static_pointer_cast<Element>(content));

    // ---- 海报（2:3、圆角 6、无外框，贴 web .vcard-poster）----
    auto poster = std::make_shared<Grid>();
    poster->setWidth(150);
    poster->setHeight(225);
    poster->setClipToBounds(true);
    auto frame = std::make_shared<Border>();
    frame->setWidth(150);
    frame->setHeight(225);
    frame->setCornerRadius(6.0f);
    frame->setBackground(Color::fromRgb(0x222222));
    frame->setClipToBounds(true);
    // 图片元素先建好，海报可由后台加载后异步补图；无海报时显示占位
    auto img = std::make_shared<Image>();
    img->setWidth(150);
    img->setHeight(225);
    img->setStretch(Stretch::UniformToFill);
    if (!posterPath.empty()) img->loadFromFile(posterPath);
    frame->setChild(std::static_pointer_cast<Element>(img));
    if (imageOut != nullptr) *imageOut = img;
    if (!v.hasPoster) {
        auto no = MakeText("无封面", 12, Color::fromRgb(0x9CA3AF));
        no->setHorizontalAlignment(HorizontalAlignment::Center);
        no->setVerticalAlignment(VerticalAlignment::Center);
        poster->add(std::static_pointer_cast<Element>(no));
    }
    poster->add(std::static_pointer_cast<Element>(frame));

    // 已看 / 评分角标（深色半透明药丸）
    const std::string titleText =
        v.kind == "episode" ? v.seriesName : v.title;
    if (v.watched) {
        auto chip = std::make_shared<Border>();
        chip->setBackground(Color::fromArgb(0xB8000000));
        chip->setCornerRadius(10.0f);
        chip->setPadding(Thickness(6.0f, 2.0f, 6.0f, 2.0f));
        chip->setHorizontalAlignment(HorizontalAlignment::Left);
        chip->setVerticalAlignment(VerticalAlignment::Top);
        chip->setMargin(Thickness(6.0f, 6.0f, 0.0f, 0.0f));
        chip->setChild(std::static_pointer_cast<Element>(
            MakeText("已看", 10, Color::fromRgb(0xFFFFFF))));
        poster->add(std::static_pointer_cast<Element>(chip));
    }
    if (v.rating > 0) {
        auto chip = std::make_shared<Border>();
        chip->setBackground(Color::fromArgb(0xB8000000));
        chip->setCornerRadius(10.0f);
        chip->setPadding(Thickness(6.0f, 2.0f, 6.0f, 2.0f));
        chip->setHorizontalAlignment(HorizontalAlignment::Right);
        chip->setVerticalAlignment(VerticalAlignment::Top);
        chip->setMargin(Thickness(0.0f, 6.0f, 6.0f, 0.0f));
        char rb[24];
        std::snprintf(rb, sizeof(rb), "★ %.1f", v.rating);
        chip->setChild(std::static_pointer_cast<Element>(
            MakeText(rb, 10, Color::fromRgb(0xF5C518))));
        poster->add(std::static_pointer_cast<Element>(chip));
    }
    if (v.durationMs > 0 && v.positionMs > 0) {
        const double pct = std::min(1.0, static_cast<double>(v.positionMs) /
                                           static_cast<double>(v.durationMs));
        auto barBg = std::make_shared<Border>();
        barBg->setWidth(150);
        barBg->setHeight(3);
        barBg->setBackground(Color::fromArgb(0x66FFFFFF));
        barBg->setVerticalAlignment(VerticalAlignment::Bottom);
        auto bar = std::make_shared<Border>();
        bar->setWidth(static_cast<float>(150.0 * pct));
        bar->setHeight(3);
        bar->setBackground(Color::fromRgb(0xEF4444));
        bar->setHorizontalAlignment(HorizontalAlignment::Left);
        bar->setVerticalAlignment(VerticalAlignment::Bottom);
        auto barGrid = std::make_shared<Grid>();
        barGrid->add(std::static_pointer_cast<Element>(barBg));
        barGrid->add(std::static_pointer_cast<Element>(bar));
        poster->add(std::static_pointer_cast<Element>(barGrid));
    }

    // 悬停遮罩：渐变暗底 + 标题/简介 + 播放胶囊（贴 web .vcard-hover）
    auto hover = std::make_shared<Border>();
    hover->setWidth(150);
    hover->setHeight(225);
    hover->setCornerRadius(6.0f);
    hover->setPadding(Thickness(10.0f));
    // 实色遮罩：D2D 后端对圆角 Border + 渐变画刷的 fillPath 存在崩溃，改用纯色半透明
    hover->setBackground(Color::fromArgb(0x99000000));
    auto hoverStack = std::make_shared<StackPanel>();
    hoverStack->setOrientation(Orientation::Vertical);
    hoverStack->setSpacing(6);
    hoverStack->setVerticalAlignment(VerticalAlignment::Bottom);
    if (!titleText.empty()) {
        auto ht = MakeText(titleText, 13, Color::fromRgb(0xFFFFFF));
        ht->setTextWrapping(render::TextWrapping::Wrap);
        ht->setMaxHeight(36.0f);
        ht->setTextTrimming(render::TextTrimming::CharacterEllipsis);
        hoverStack->add(std::static_pointer_cast<Element>(ht));
    }
    if (!v.plot.empty()) {
        std::string plot = v.plot;
        if (plot.size() > 110) plot = plot.substr(0, 110) + "…";
        auto hp = MakeText(plot, 10, Color::fromArgb(0xD9FFFFFF));
        hp->setTextWrapping(render::TextWrapping::Wrap);
        hp->setMaxHeight(58.0f);
        hp->setTextTrimming(render::TextTrimming::CharacterEllipsis);
        hoverStack->add(std::static_pointer_cast<Element>(hp));
    }
    auto playBtn = std::make_shared<Button>();
    {
        auto pill = std::make_shared<Border>();
        pill->setBackground(Color::fromArgb(0x29FFFFFF));
        pill->setCornerRadius(10.0f);
        pill->setPadding(Thickness(8.0f, 3.0f, 8.0f, 3.0f));
        pill->setChild(std::static_pointer_cast<Element>(
            MakeText("▶ 播放", 11, Color::fromRgb(0xFFFFFF))));
        playBtn->setContent(std::static_pointer_cast<Object>(pill));
        playBtn->setBackground(Color::fromArgb(0x00000000));
        playBtn->setBorderThickness(Thickness(0.0f));
        playBtn->setPadding(Thickness(0.0f));
        playBtn->setHorizontalAlignment(HorizontalAlignment::Left);
        playBtn->Click += [onPlay, v](Object&, EventArgs&) {
            if (onPlay) onPlay(v);
        };
    }
    hoverStack->add(std::static_pointer_cast<Element>(playBtn));
    hover->setChild(std::static_pointer_cast<Element>(hoverStack));
    hover->setVisibility(Visibility::Collapsed);
    poster->add(std::static_pointer_cast<Element>(hover));
    content->add(std::static_pointer_cast<Element>(poster));

    // ---- 图注：标题 + 年份/集号 ----
    auto cap = MakeText(titleText.empty() ? "-" : titleText, 12);
    cap->setWidth(150);
    cap->setTextWrapping(render::TextWrapping::NoWrap);
    cap->setTextTrimming(render::TextTrimming::CharacterEllipsis);
    content->add(std::static_pointer_cast<Element>(cap));
    std::string sub = v.kind == "episode" ? v.episodeLabel
                     : (v.year > 0 ? std::to_string(v.year) : "");
    if (!sub.empty()) {
        auto subText = MakeMuted(sub, 11);
        subText->setWidth(150);
        subText->setTextWrapping(render::TextWrapping::NoWrap);
        content->add(std::static_pointer_cast<Element>(subText));
    }

    auto showHover = [hover](bool on) {
        hover->setVisibility(on ? Visibility::Visible : Visibility::Collapsed);
    };
    card->MouseEnter += [showHover](Object&, MouseEventArgs&) { showHover(true); };
    card->MouseLeave += [showHover](Object&, MouseEventArgs&) { showHover(false); };
    content->MouseEnter += [showHover](Object&, MouseEventArgs&) { showHover(true); };
    content->MouseLeave += [showHover](Object&, MouseEventArgs&) { showHover(false); };
    poster->MouseEnter += [showHover](Object&, MouseEventArgs&) { showHover(true); };
    poster->MouseLeave += [showHover](Object&, MouseEventArgs&) { showHover(false); };
    hover->MouseLeave += [showHover](Object&, MouseEventArgs&) { showHover(false); };
    card->MouseDown += [onClick, v](Object&, MouseEventArgs&) { onClick(v); };
    return std::static_pointer_cast<Element>(card);
}

/** 剧集聚合行（/api/videos/series） */
struct SeriesRow {
    std::string key, name;
    long long seasonCount = 0, episodeCount = 0;
    double rating = 0;
    bool hasPoster = false;
};

/** 卡片占位图与后台海报加载的关联信息 */
struct VideoPosterRef {
    long long id = 0;
    std::string seriesKey;
    std::string cachePath;
    bool hasPoster = false;
    std::weak_ptr<Image> image;
};

std::string HexKey(const std::string& s) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(s.size() * 2);
    for (unsigned char c : s) {
        out.push_back(kHex[c >> 4]);
        out.push_back(kHex[c & 0x0F]);
    }
    return out;
}

/** GET /api/videos/series → 剧集列表（兼容数组与 {value:[]} 两种形态） */
bool FetchSeriesList(lrd::LinasApi& api, const std::string& query,
                     std::vector<SeriesRow>& out) {
    const lrd::HttpResponse resp = api.get("/api/videos/series" + query);
    if (!resp.ok()) return false;
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) return false;
    cJSON* list = cJSON_IsArray(root)
                      ? root
                      : cJSON_GetObjectItemCaseSensitive(root, "value");
    if (cJSON_IsArray(list)) {
        cJSON* node = nullptr;
        cJSON_ArrayForEach(node, list) {
            SeriesRow row;
            cJSON* key = cJSON_GetObjectItemCaseSensitive(node, "key");
            cJSON* name = cJSON_GetObjectItemCaseSensitive(node, "name");
            if (cJSON_IsString(key)) row.key = key->valuestring;
            if (cJSON_IsString(name)) row.name = name->valuestring;
            if (row.key.empty()) continue;
            cJSON* seasons = cJSON_GetObjectItemCaseSensitive(node, "seasonCount");
            cJSON* episodes = cJSON_GetObjectItemCaseSensitive(node, "episodeCount");
            cJSON* rating = cJSON_GetObjectItemCaseSensitive(node, "rating");
            cJSON* poster = cJSON_GetObjectItemCaseSensitive(node, "hasPoster");
            if (cJSON_IsNumber(seasons))
                row.seasonCount = static_cast<long long>(seasons->valuedouble);
            if (cJSON_IsNumber(episodes))
                row.episodeCount = static_cast<long long>(episodes->valuedouble);
            if (cJSON_IsNumber(rating)) row.rating = rating->valuedouble;
            row.hasPoster = cJSON_IsTrue(poster);
            out.push_back(std::move(row));
        }
    }
    cJSON_Delete(root);
    return true;
}

/** 剧集海报字节（/api/videos/series/poster?key=&ticket=） */
bool FetchSeriesPoster(lrd::LinasApi& api, const std::string& key,
                       const std::string& ticket, std::string& bytes) {
    const lrd::HttpResponse resp =
        api.get("/api/videos/series/poster?key=" + UrlEnc(key) +
                "&ticket=" + UrlEnc(ticket));
    if (!resp.ok()) return false;
    bytes = resp.body;
    return !bytes.empty();
}

/** 剧集卡片：海报 + 评分 + 名称 + N 季 · M 集 */
/** 剧集卡片：海报（圆角无外框）+ 评分 + 名称 + N 季 · M 集 */
std::shared_ptr<Element> MakeSeriesCard(
    const SeriesRow& row, const std::string& posterPath,
    const std::function<void(const SeriesRow&)>& onClick,
    std::weak_ptr<Image>* imageOut = nullptr) {
    auto card = std::make_shared<Border>();
    card->setWidth(150);
    card->setBackground(Color::fromArgb(0x00000000));
    card->setBorderThickness(Thickness(0.0f));
    auto content = std::make_shared<StackPanel>();
    content->setOrientation(Orientation::Vertical);
    content->setSpacing(4);
    card->setChild(std::static_pointer_cast<Element>(content));

    auto poster = std::make_shared<Grid>();
    poster->setWidth(150);
    poster->setHeight(225);
    poster->setClipToBounds(true);
    auto frame = std::make_shared<Border>();
    frame->setWidth(150);
    frame->setHeight(225);
    frame->setCornerRadius(6.0f);
    frame->setBackground(Color::fromRgb(0x222222));
    frame->setClipToBounds(true);
    auto img = std::make_shared<Image>();
    img->setWidth(150);
    img->setHeight(225);
    img->setStretch(Stretch::UniformToFill);
    if (!posterPath.empty()) img->loadFromFile(posterPath);
    frame->setChild(std::static_pointer_cast<Element>(img));
    if (imageOut != nullptr) *imageOut = img;
    if (!row.hasPoster) {
        auto no = MakeText("无封面", 12, Color::fromRgb(0x9CA3AF));
        no->setHorizontalAlignment(HorizontalAlignment::Center);
        no->setVerticalAlignment(VerticalAlignment::Center);
        poster->add(std::static_pointer_cast<Element>(no));
    }
    poster->add(std::static_pointer_cast<Element>(frame));
    if (row.rating > 0) {
        auto chip = std::make_shared<Border>();
        chip->setBackground(Color::fromArgb(0xB8000000));
        chip->setCornerRadius(10.0f);
        chip->setPadding(Thickness(6.0f, 2.0f, 6.0f, 2.0f));
        chip->setHorizontalAlignment(HorizontalAlignment::Right);
        chip->setVerticalAlignment(VerticalAlignment::Top);
        chip->setMargin(Thickness(0.0f, 6.0f, 6.0f, 0.0f));
        char rb[24];
        std::snprintf(rb, sizeof(rb), "★ %.1f", row.rating);
        chip->setChild(std::static_pointer_cast<Element>(
            MakeText(rb, 10, Color::fromRgb(0xF5C518))));
        poster->add(std::static_pointer_cast<Element>(chip));
    }
    content->add(std::static_pointer_cast<Element>(poster));

    auto cap = MakeText(row.name.empty() ? "-" : row.name, 12);
    cap->setWidth(150);
    cap->setTextWrapping(render::TextWrapping::NoWrap);
    cap->setTextTrimming(render::TextTrimming::CharacterEllipsis);
    content->add(std::static_pointer_cast<Element>(cap));
    std::string sub;
    if (row.seasonCount > 0) sub = std::to_string(row.seasonCount) + " 季";
    if (row.episodeCount > 0)
        sub += (sub.empty() ? "" : " · ") + std::to_string(row.episodeCount) + " 集";
    if (!sub.empty()) {
        auto subText = MakeMuted(sub, 11);
        subText->setWidth(150);
        content->add(std::static_pointer_cast<Element>(subText));
    }
    card->MouseDown += [onClick, row](Object&, MouseEventArgs&) { onClick(row); };
    return std::static_pointer_cast<Element>(card);
}

/** 打开剧集详情：优先未看完的一集，找不到则第一集 */
void OpenSeriesDetail(
    const std::string& baseUrl, const std::string& token, const std::string& key,
    const std::function<void(const lrd::LinasApi::VideoCardInfo&)>& showDetail) {
    ShellCtx::RunAsync(
        [baseUrl, token, key, showDetail] {
            lrd::LinasApi api(baseUrl);
            api.setToken(token);
            lrd::LinasApi::SeriesDetail series;
            std::string err;
            if (!api.videoSeries(key, series, err)) {
                LRE("videos: 读取剧集失败 %s", err.c_str());
                return;
            }
            long long id = series.nextEpisodeId;
            if (id <= 0 && !series.episodes.empty()) id = series.episodes.front().id;
            if (id <= 0) return;
            lrd::LinasApi::VideoCardInfo entry;
            entry.id = id;
            entry.kind = "episode";
            entry.seriesName = series.name;
            entry.hasPoster = true;
            xamlui::Dispatcher::instance().beginInvoke(
                [showDetail, entry] { showDetail(entry); });
        },
        [] {});
}

std::string LowerAscii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

/** 毫秒 → mm:ss / h:mm:ss（0 返回空串） */
std::string FmtMs(long long ms) {
    if (ms <= 0) return {};
    const long long total = ms / 1000;
    char buf[32];
    if (total >= 3600)
        std::snprintf(buf, sizeof(buf), "%lld:%02lld:%02lld", total / 3600,
                      (total % 3600) / 60, total % 60);
    else
        std::snprintf(buf, sizeof(buf), "%lld:%02lld", total / 60, total % 60);
    return buf;
}

/** 优先中文字幕轨；返回 subtitle 接口的附加查询串（&index= / &track=） */
/** 自动字幕选择：优先中文字幕轨；返回 nullptr = 无 */
const lrd::LinasApi::VideoDetail::Subtitle* PickSubtitle(
    const lrd::LinasApi::VideoDetail& detail) {
    const lrd::LinasApi::VideoDetail::Subtitle* pick = nullptr;
    for (const auto& sub : detail.subtitles) {
        if (sub.kind != "embedded" && !sub.webPlayable) continue;
        const std::string name = LowerAscii(sub.name);
        const bool chinese = name.find("中文") != std::string::npos ||
                             name.find("简体") != std::string::npos ||
                             name.find("繁体") != std::string::npos ||
                             name.find("chs") != std::string::npos ||
                             name.find("chi") != std::string::npos ||
                             name.find("zho") != std::string::npos ||
                             name.find("zh") != std::string::npos;
        if (chinese) {
            pick = &sub;
            break;
        }
    }
    if (pick == nullptr) {
        for (const auto& sub : detail.subtitles) {
            if (sub.webPlayable || sub.kind == "embedded") {
                pick = &sub;
                break;
            }
        }
    }
    return pick;
}

/**
 * 播放一部/一集：拉详情 + 票据 + 字幕，再交给独立播放器窗口。
 * 播放器每 4 秒/暂停/结束/关窗回报进度，这里负责落库、自动下一集与刷新列表。
 */
void BeginVideoPlay(const std::string& baseUrl, const std::string& token, long long videoId,
                    long long startOverride, std::function<void()> onChanged,
                    int audioStream = -1, int maxHeight = 0, int subtitleChoice = -1) {
    ShellCtx::RunAsync([baseUrl, token, videoId, startOverride, onChanged, audioStream,
                        maxHeight, subtitleChoice] {
        lrd::LinasApi api(baseUrl);
        api.setToken(token);
        lrd::LinasApi::VideoDetail detail;
        std::string err;
        if (!api.videoItem(videoId, detail, err)) {
            LRE("player: 读取详情失败：%s", err.c_str());
            return;
        }
        std::string ticket;
        ticket = CachedApiTicket(api);

        // 字幕：内嵌轨交给客户端 FFmpeg 解码；外挂文本取 VTT；其它情况不加载
        const lrd::LinasApi::VideoDetail::Subtitle* chosen = nullptr;
        if (subtitleChoice >= 0 &&
            static_cast<size_t>(subtitleChoice) < detail.subtitles.size()) {
            chosen = &detail.subtitles[static_cast<size_t>(subtitleChoice)];
        } else if (subtitleChoice == -1) {
            chosen = PickSubtitle(detail);
        }
        std::string vtt;
        int subtitleStream = -1;
        if (chosen != nullptr) {
            if (chosen->kind == "embedded" && chosen->track >= 0) {
                // 内嵌文本/位图字幕都交给客户端 FFmpeg 解码
                subtitleStream = chosen->track;
            } else if (chosen->webPlayable && chosen->kind == "file") {
                const std::string suffix = "&index=" + std::to_string(chosen->index);
                api.videoSubtitle(detail.id, suffix, vtt, err);
                LRI("player: 外挂字幕 %s → %zu 字节", suffix.c_str(), vtt.size());
            }
        }

        long long start = startOverride >= 0 ? startOverride : detail.positionMs;
        if (detail.durationMs > 0 && start > detail.durationMs * 95 / 100) start = 0;
        if (start < 5000) start = 0;

        PlayerRequest request;
        request.streamUrl = baseUrl + "/api/videos/stream?id=" + std::to_string(detail.id);
        if (!ticket.empty()) request.streamUrl += "&ticket=" + UrlEnc(ticket);
        request.title = detail.kind == "episode" && !detail.seriesName.empty()
                            ? detail.seriesName + " " + detail.episodeLabel
                            : detail.title;
        request.subtitleVtt = vtt;
        request.subtitleStream = subtitleStream;
        request.audioStream = audioStream;
        request.maxHeight = maxHeight;
        request.startMs = start;
        request.durationMs = detail.durationMs;
        LRI("player: 客户端解码 音轨=%d 字幕=%d 分辨率上限=%d", audioStream, subtitleStream,
            maxHeight);

        const long long id = detail.id;
        const long long nextId = detail.nextEpisodeId;
        PlayerRequest requestCopy = request;
        requestCopy.hasNext = nextId > 0;
        if (nextId > 0) {
            requestCopy.onNextEpisode = [baseUrl, token, nextId, onChanged] {
                BeginVideoPlay(baseUrl, token, nextId, 0, onChanged);
            };
        }
        PlayVideo(requestCopy,
                  [baseUrl, token, id, onChanged](const PlayerStatus& status) {
            std::thread([baseUrl, token, id, status] {
                lrd::LinasApi api(baseUrl);
                api.setToken(token);
                std::string err;
                api.videoProgress(id, status.positionMs, status.durationMs, status.ended, err);
            }).detach();
            if ((status.closed || status.ended) && onChanged) {
                xamlui::Dispatcher::instance().beginInvoke(onChanged);
            }
        });
    });
}

} // namespace

void ShowVideos(ShellCtx& ctx) {
    struct State {
        int view = 0;                 // 0 首页 / 1 电影 / 2 剧集 / 3 最近播放 / 4 最近添加
        std::string q;
        std::string sort = "mtime_desc";
        std::string genre;
        long long year = 0;
        long long movies = 0, episodes = 0;
        bool loading = false;
        std::shared_ptr<StackPanel> body;
        std::shared_ptr<TextBlock> countText;
        std::shared_ptr<std::atomic<int>> loadSeq =
            std::make_shared<std::atomic<int>>(0);
        std::function<void()> onReachEnd;
    };
    auto st = std::make_shared<State>();

    // 页面自己的外层 ScrollViewer（页面槽），用于滚动到底时追加下一批卡片
    const std::shared_ptr<ScrollViewer> pageScroll = ctx.content;
    if (pageScroll) {
        std::weak_ptr<State> weakState = st;
        pageScroll->ViewChanged += [weakState](Object&, EventArgs&) {
            auto s = weakState.lock();
            if (!s || !s->onReachEnd) return;
            s->onReachEnd();
        };
    }

    auto page = std::make_shared<StackPanel>();
    page->setOrientation(Orientation::Vertical);
    page->setSpacing(14);
    page->setMargin(Thickness(24.0f));

    // ---- 工具条 ----
    auto toolbar = std::make_shared<Border>();
    toolbar->setBackground(Color::fromRgb(0xF5F5F4));
    toolbar->setCornerRadius(10.0f);
    toolbar->setPadding(Thickness(14.0f, 10.0f, 14.0f, 10.0f));
    auto tb = std::make_shared<StackPanel>();
    tb->setOrientation(Orientation::Horizontal);
    tb->setSpacing(8);

    auto load = std::make_shared<std::function<void()>>();

    auto rescanBtn = MakeBtn("重新扫描", [&ctx, st] {
        ShellCtx::RunAsync([&ctx] {
            lrd::LinasApi api = ctx.api();
            std::string err;
            api.videoRescan(err);
        }, [] {});
    });
    tb->add(std::static_pointer_cast<Element>(rescanBtn));
    auto scrapeBtn = MakeBtn("刮削元数据", [&ctx] {
        ShellCtx::RunAsync([&ctx] {
            lrd::LinasApi api = ctx.api();
            api.postJson("/api/videos/scrape", "{}");
        }, [] {});
    });
    tb->add(std::static_pointer_cast<Element>(scrapeBtn));
    auto viewLabel = MakeMuted("视图：", 13);
    viewLabel->setVerticalAlignment(VerticalAlignment::Center);
    tb->add(std::static_pointer_cast<Element>(viewLabel));
    auto viewBox = std::make_shared<ComboBox>();
    viewBox->setWidth(120);
    viewBox->addItem("首页");
    viewBox->addItem("电影");
    viewBox->addItem("剧集");
    viewBox->addItem("最近播放");
    viewBox->addItem("最近添加");
    viewBox->setSelectedIndex(0);
    tb->add(std::static_pointer_cast<Element>(viewBox));
    auto searchBox = std::make_shared<TextBox>();
    searchBox->setPlaceholderText("搜索片名/剧名");
    searchBox->setWidth(260);
    searchBox->KeyDown += [st, load, searchBox](Object&, KeyEventArgs& e) {
        if (e.key() != Key::Return) return;
        st->q = searchBox->text();
        (*load)();
    };
    tb->add(std::static_pointer_cast<Element>(searchBox));
    tb->add(std::static_pointer_cast<Element>(MakeBtn("搜索", [st, load, searchBox] {
        st->q = searchBox->text();
        (*load)();
    })));
    st->countText = MakeMuted("", 12);
    st->countText->setVerticalAlignment(VerticalAlignment::Center);
    tb->add(std::static_pointer_cast<Element>(st->countText));
    toolbar->setChild(std::static_pointer_cast<Element>(tb));
    page->add(std::static_pointer_cast<Element>(toolbar));

    // 详情弹层在点击海报时动态挂到窗口根 Grid 上（模态覆盖，不占页面排版）

    st->body = std::make_shared<StackPanel>();
    st->body->setOrientation(Orientation::Vertical);
    st->body->setSpacing(18);
    page->add(std::static_pointer_cast<Element>(st->body));
    ctx.content->setContent(std::static_pointer_cast<Element>(page));

    // ================= 详情弹层（覆盖窗口内容，模态） =================
    auto rootGrid = std::dynamic_pointer_cast<Grid>(
        ctx.window ? ctx.window->content() : nullptr);
    auto modalRoot = std::make_shared<std::shared_ptr<Grid>>(rootGrid);
    auto modalLayer = std::make_shared<std::shared_ptr<Grid>>();
    auto modalGen = std::make_shared<int>(0);

    auto closeModal = [modalRoot, modalLayer] {
        if (*modalLayer && *modalRoot) (*modalRoot)->remove(modalLayer->get());
        *modalLayer = nullptr;
    };

    auto detailFn = std::make_shared<std::function<void(const lrd::LinasApi::VideoCardInfo&)>>();

    std::function<void(const lrd::LinasApi::VideoCardInfo&)> showDetail =
        [&ctx, load, detailFn, closeModal, modalRoot, modalLayer,
         modalGen](const lrd::LinasApi::VideoCardInfo& entry) {
            if (!*modalRoot) return;                 // 没有根 Grid 时退化为不弹
            const int gen = ++(*modalGen);
            closeModal();

            auto overlay = std::make_shared<Grid>();
            overlay->setBackground(Color::fromArgb(0x8C000000));
            Grid::setColumnSpan(overlay.get(), 2);
            auto card = std::make_shared<Border>();
            card->setBackground(Color::fromRgb(0xFFFFFF));
            card->setCornerRadius(16.0f);
            card->setPadding(Thickness(0.0f));
            card->setMaxWidth(1060.0f);
            card->setMaxHeight(760.0f);
            card->setClipToBounds(true);
            card->setHorizontalAlignment(HorizontalAlignment::Center);
            card->setVerticalAlignment(VerticalAlignment::Center);
            auto scroll = std::make_shared<ScrollViewer>();
            scroll->setVerticalScrollBarVisibility(ScrollBarVisibility::Auto);
            scroll->setHorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
            scroll->setMaxHeight(760.0f);
            auto stack = std::make_shared<StackPanel>();
            stack->setOrientation(Orientation::Vertical);
            stack->setSpacing(0);
            auto loadingWrap = MakeMuted("正在加载详情…", 12);
            loadingWrap->setMargin(Thickness(22.0f, 18.0f, 22.0f, 18.0f));
            stack->add(std::static_pointer_cast<Element>(loadingWrap));
            scroll->setContent(std::static_pointer_cast<Element>(stack));
            card->setChild(std::static_pointer_cast<Element>(scroll));
            overlay->add(std::static_pointer_cast<Element>(card));
            (*modalRoot)->add(std::static_pointer_cast<Element>(overlay));
            *modalLayer = overlay;

            const std::string baseUrl = ctx.baseUrl;
            const std::string token = ctx.token;
            const long long entryId = entry.id;
            const bool entryHasPoster = entry.hasPoster;

            ShellCtx::RunAsync(
                [baseUrl, token, entryId, entryHasPoster, load, detailFn, gen, modalGen,
                 modalLayer, overlay, stack, closeModal] {
                    lrd::LinasApi api(baseUrl);
                    api.setToken(token);
                    auto detail = std::make_shared<lrd::LinasApi::VideoDetail>();
                    std::string err;
                    const bool ok = api.videoItem(entryId, *detail, err);
                    auto series = std::make_shared<lrd::LinasApi::SeriesDetail>();
                    bool hasSeries = false;
                    if (ok && detail->kind == "episode" && !detail->seriesKey.empty())
                        hasSeries = api.videoSeries(detail->seriesKey, *series, err);

                    std::string posterPath;
                    if (entryHasPoster) {
                        const std::string cache =
                            VideoPosterCacheDir() + "/" + std::to_string(entryId) + ".img";
                        std::error_code ec;
                        if (std::filesystem::exists(lrd::FsPath(cache), ec) &&
                            std::filesystem::file_size(lrd::FsPath(cache), ec) > 0) {
                            posterPath = cache;
                        } else {
                            std::string ticket, bytes;
                            ticket = CachedApiTicket(api);
                            if (api.videoPoster(entryId, ticket, bytes, err) &&
                                !bytes.empty()) {
                                std::FILE* f = lrd::OpenFileUtf8(cache, "wb");
                                if (f != nullptr) {
                                    std::fwrite(bytes.data(), 1, bytes.size(), f);
                                    std::fclose(f);
                                    posterPath = cache;
                                }
                            }
                        }
                    }

                    xamlui::Dispatcher::instance().beginInvoke(
                        [baseUrl, token, load, detailFn, gen, modalGen, modalLayer, overlay,
                         stack, closeModal, ok, detail, series, hasSeries, posterPath, err,
                         entryId] {
                            if (gen != *modalGen || *modalLayer != overlay) return;
                            stack->clear();
                            if (!ok) {
                                stack->add(std::static_pointer_cast<Element>(
                                    MakeMuted(err.empty() ? "详情加载失败" : err, 13)));
                                stack->add(std::static_pointer_cast<Element>(MakeBtn(
                                    "关闭", [closeModal] { closeModal(); })));
                                return;
                            }

                            const bool isSeriesEntry =
                                detail->kind == "episode" && hasSeries &&
                                !series->episodes.empty();

                            auto stylePill = [](const std::shared_ptr<Button>& btn, bool primary) {
                                btn->setCornerRadius(16.0f);
                                btn->setPadding(Thickness(14.0f, 7.0f, 14.0f, 7.0f));
                                btn->setBorderThickness(Thickness(1.0f));
                                if (primary) {
                                    btn->setBackground(Color::fromRgb(0x2563EB));
                                    btn->setBorderBrush(Color::fromRgb(0x2563EB));
                                    btn->setForeground(Color::fromRgb(0xFFFFFF));
                                } else {
                                    btn->setBackground(Color::fromArgb(0x26FFFFFF));
                                    btn->setBorderBrush(Color::fromArgb(0x66FFFFFF));
                                    btn->setForeground(Color::fromRgb(0xFFFFFF));
                                }
                            };

                            // ---- 影院式头部：海报背景 + 暗色渐变 + 左侧海报/右侧信息 ----
                            auto hero = std::make_shared<Border>();
                            hero->setCornerRadius(16.0f);
                            hero->setBackground(Color::fromRgb(0x141416));
                            hero->setClipToBounds(true);
                            if (!posterPath.empty()) {
                                auto bgBrush = std::make_shared<ImageBrush>();
                                bgBrush->setImageSource(posterPath);
                                bgBrush->setStretch(Stretch::UniformToFill);
                                hero->setBackgroundBrush(bgBrush);
                            }
                            auto heroGrid = std::make_shared<Grid>();
                            auto shade = std::make_shared<Border>();
                            {
                                auto grad = std::make_shared<LinearGradientBrush>(
                                    Color::fromArgb(0x59000000), Color::fromArgb(0xE6000000));
                                grad->setStartPoint(Point(0.5f, 0.0f));
                                grad->setEndPoint(Point(0.5f, 1.0f));
                                shade->setBackgroundBrush(grad);
                            }
                            heroGrid->add(std::static_pointer_cast<Element>(shade));
                            auto mainRow = std::make_shared<Grid>();
                            mainRow->columns({GridLength::Pixel(150), GridLength::Star(1)});
                            mainRow->setColumnSpacing(22);
                            mainRow->setPadding(Thickness(24.0f, 22.0f, 26.0f, 24.0f));
                            auto posterBox = std::make_shared<Border>();
                            posterBox->setWidth(150);
                            posterBox->setHeight(225);
                            posterBox->setCornerRadius(10.0f);
                            posterBox->setBackground(Color::fromRgb(0x222222));
                            posterBox->setClipToBounds(true);
                            if (!posterPath.empty()) {
                                auto img = std::make_shared<Image>();
                                img->setWidth(150);
                                img->setHeight(225);
                                img->setStretch(Stretch::UniformToFill);
                                img->loadFromFile(posterPath);
                                posterBox->setChild(std::static_pointer_cast<Element>(img));
                            } else {
                                auto ph = MakeText("无封面", 12, Color::fromRgb(0x9CA3AF));
                                ph->setHorizontalAlignment(HorizontalAlignment::Center);
                                ph->setVerticalAlignment(VerticalAlignment::Center);
                                posterBox->setChild(std::static_pointer_cast<Element>(ph));
                            }
                            Grid::setColumn(posterBox.get(), 0);
                            mainRow->add(std::static_pointer_cast<Element>(posterBox));

                            auto info = std::make_shared<StackPanel>();
                            info->setOrientation(Orientation::Vertical);
                            info->setSpacing(8);
                            const std::string heading = detail->kind == "episode"
                                                            ? detail->seriesName
                                                            : detail->title;
                            std::string titleLine = heading.empty() ? "未命名" : heading;
                            if (detail->kind == "episode") {
                                if (!detail->episodeLabel.empty())
                                    titleLine += " " + detail->episodeLabel;
                            } else if (detail->year > 0) {
                                titleLine += " (" + std::to_string(detail->year) + ")";
                            }
                            auto titleText =
                                MakeText(titleLine, 26, Color::fromRgb(0xFFFFFF));
                            titleText->setFontWeight(render::FontWeight::SemiBold);
                            titleText->setTextWrapping(render::TextWrapping::Wrap);
                            info->add(std::static_pointer_cast<Element>(titleText));

                            std::string meta;
                            auto appendMeta = [&meta](const std::string& piece) {
                                if (piece.empty()) return;
                                if (!meta.empty()) meta += " · ";
                                meta += piece;
                            };
                            if (detail->rating > 0) {
                                char rb[32];
                                std::snprintf(rb, sizeof(rb), "★ %.1f", detail->rating);
                                appendMeta(rb);
                            }
                            appendMeta(detail->genres);
                            if (!meta.empty()) {
                                auto metaText =
                                    MakeText(meta, 13, Color::fromRgb(0x60A5FA));
                                metaText->setTextWrapping(render::TextWrapping::Wrap);
                                info->add(std::static_pointer_cast<Element>(metaText));
                            }

                            if (!detail->plot.empty()) {
                                auto plot = MakeText(detail->plot, 13,
                                                     Color::fromArgb(0xE6FFFFFF));
                                plot->setTextWrapping(render::TextWrapping::Wrap);
                                plot->setMaxHeight(104.0f);
                                plot->setTextTrimming(
                                    render::TextTrimming::CharacterEllipsis);
                                info->add(std::static_pointer_cast<Element>(plot));
                            } else {
                                info->add(std::static_pointer_cast<Element>(MakeText(
                                    "暂无简介（可点「刷新元数据」）", 12,
                                    Color::fromArgb(0xB3FFFFFF))));
                            }

                            const bool resumable =
                                !detail->watched && detail->positionMs > 5000 &&
                                (detail->durationMs <= 0 ||
                                 detail->positionMs < detail->durationMs * 95 / 100);
                            auto audioStream = std::make_shared<int>(-1);
                            auto maxHeight = std::make_shared<int>(0);
                            auto subtitleChoice = std::make_shared<int>(-1);

                            auto actions = std::make_shared<StackPanel>();
                            actions->setOrientation(Orientation::Horizontal);
                            actions->setSpacing(8);
                            const long long playId = detail->id;
                            int playPct = 0;
                            if (detail->durationMs > 0 && detail->positionMs > 0)
                                playPct = static_cast<int>(std::min(
                                    100LL, (detail->positionMs * 100 + detail->durationMs / 2) /
                                               detail->durationMs));
                            std::string playLabel = "▶ 播放";
                            if (playPct > 0 && resumable)
                                playLabel = "▶ 继续播放（" + std::to_string(playPct) + "%）";
                            auto playBtn = MakeBtn(
                                playLabel,
                                [baseUrl, token, playId, load, closeModal, audioStream,
                                 maxHeight] {
                                    closeModal();
                                    BeginVideoPlay(baseUrl, token, playId, -1,
                                                   [load] { (*load)(); }, *audioStream,
                                                   *maxHeight);
                                });
                            stylePill(playBtn, true);
                            actions->add(std::static_pointer_cast<Element>(playBtn));

                            const std::string seriesKey =
                                detail->kind == "episode" ? detail->seriesKey : std::string();
                            auto watchBtn = MakeBtn(detail->watchlisted ? "移出片单" : "+ 片单",
                                                    [] {});
                            const bool watchedInitial =
                                isSeriesEntry ? series->watchlisted : detail->watchlisted;
                            const long long watchId = detail->id;
                            watchBtn->setContent(std::make_shared<String>(
                                watchedInitial
                                    ? "移出片单"
                                    : (isSeriesEntry ? "+ 剧集片单" : "+ 片单")));
                            stylePill(watchBtn, false);
                            auto watchedFlag = std::make_shared<bool>(watchedInitial);
                            watchBtn->Click += [baseUrl, token, watchId, seriesKey,
                                                watchedFlag, watchBtn,
                                                isSeriesEntry](Object&, EventArgs&) {
                                const bool add = !*watchedFlag;
                                ShellCtx::RunAsync(
                                    [baseUrl, token, watchId, seriesKey, add] {
                                        lrd::LinasApi api(baseUrl);
                                        api.setToken(token);
                                        std::string e;
                                        api.watchlistSet(watchId, seriesKey, add, e);
                                    },
                                    [watchedFlag, watchBtn, add, isSeriesEntry] {
                                        *watchedFlag = add;
                                        watchBtn->setContent(std::make_shared<String>(
                                            add ? "移出片单"
                                                : (isSeriesEntry ? "+ 剧集片单"
                                                                 : "+ 片单")));
                                    });
                            };
                            actions->add(std::static_pointer_cast<Element>(watchBtn));

                            auto matchBox = std::make_shared<StackPanel>();
                            matchBox->setOrientation(Orientation::Vertical);
                            matchBox->setSpacing(6);
                            auto matchWrap = std::make_shared<Border>();
                            matchWrap->setBackground(Color::fromRgb(0xF7F8FA));
                            matchWrap->setCornerRadius(10.0f);
                            matchWrap->setPadding(Thickness(12.0f, 10.0f, 12.0f, 10.0f));
                            matchWrap->setChild(std::static_pointer_cast<Element>(matchBox));
                            matchWrap->setVisibility(Visibility::Collapsed);

                            const std::string matchTitle = heading;
                            const long long matchYear = detail->year;
                            const long long matchId =
                                isSeriesEntry ? series->nextEpisodeId : detail->id;
                            auto matchBtn = MakeBtn("手动匹配", [matchWrap]() {
                                matchWrap->setVisibility(Visibility::Visible);
                            });
                            stylePill(matchBtn, false);
                            actions->add(std::static_pointer_cast<Element>(matchBtn));

                            // 手动匹配面板（贴 web：可编辑片名/年份 + 搜索/收起 + 候选列表）
                            {
                                auto head = std::make_shared<TextBlock>("手动搜索 TMDB（用正确的片名/剧名匹配）");
                                head->setFontSize(12);
                                matchBox->add(std::static_pointer_cast<Element>(head));

                                auto row = std::make_shared<StackPanel>();
                                row->setOrientation(Orientation::Horizontal);
                                row->setSpacing(8);
                                auto qBox = std::make_shared<TextBox>();
                                qBox->setText(matchTitle);
                                qBox->setWidth(260);
                                qBox->setPlaceholderText("片名 / 剧名");
                                auto yBox = std::make_shared<TextBox>();
                                yBox->setWidth(90);
                                if (matchYear > 0) yBox->setText(std::to_string(matchYear));
                                yBox->setPlaceholderText("年份（可选）");
                                row->add(std::static_pointer_cast<Element>(qBox));
                                row->add(std::static_pointer_cast<Element>(yBox));

                                auto msg = std::make_shared<TextBlock>("");
                                msg->setFontSize(11);
                                auto list = std::make_shared<StackPanel>();
                                list->setOrientation(Orientation::Vertical);
                                list->setSpacing(4);

                                auto candidates =
                                    std::make_shared<std::vector<lrd::LinasApi::ScrapeCandidate>>();
                                auto doSearch = std::make_shared<std::function<void()>>();
                                *doSearch = [baseUrl, token, matchId, qBox, yBox, msg, list,
                                             candidates, doSearch, load, detailFn]() {
                                    const std::string q =
                                        std::string(qBox->text().empty() ? "" : "");
                                    std::string query = qBox->text();
                                    if (query.empty()) {
                                        msg->setText("请先输入名称");
                                        return;
                                    }
                                    msg->setText("搜索中…");
                                    list->clear();
                                    const long long year =
                                        std::atoll(yBox->text().c_str());
                                    ShellCtx::RunAsync(
                                        [baseUrl, token, matchId, query, year, candidates] {
                                            lrd::LinasApi api(baseUrl);
                                            api.setToken(token);
                                            std::string e;
                                            api.scrapeSearch(matchId, query, year,
                                                             *candidates, e);
                                        },
                                        [msg, list, candidates, baseUrl, token, matchId,
                                         load, detailFn]() {
                                            list->clear();
                                            if (candidates->empty()) {
                                                msg->setText("没有找到候选，换个名称试试");
                                                return;
                                            }
                                            msg->setText("找到 " +
                                                         std::to_string(candidates->size()) +
                                                         " 个候选，选择正确的条目：");
                                            int index = 0;
                                            for (const auto& candidate : *candidates) {
                                                auto itemRow = std::make_shared<Grid>();
                                                itemRow->columns({GridLength::Star(1),
                                                                  GridLength::Auto});
                                                auto text = std::make_shared<StackPanel>();
                                                text->setOrientation(Orientation::Vertical);
                                                std::string label = candidate.title;
                                                if (candidate.year > 0)
                                                    label += " (" +
                                                             std::to_string(candidate.year) +
                                                             ")";
                                                if (candidate.rating > 0) {
                                                    char rb[24];
                                                    std::snprintf(rb, sizeof(rb), "  ★ %.1f",
                                                                  candidate.rating);
                                                    label += rb;
                                                }
                                                text->add(std::static_pointer_cast<Element>(
                                                    MakeText(label, 12)));
                                                if (!candidate.originalTitle.empty() &&
                                                    candidate.originalTitle !=
                                                        candidate.title) {
                                                    text->add(std::static_pointer_cast<Element>(
                                                        MakeMuted(candidate.originalTitle,
                                                                  10)));
                                                }
                                                if (!candidate.overview.empty()) {
                                                    std::string over = candidate.overview;
                                                    if (over.size() > 160)
                                                        over = over.substr(0, 160) + "…";
                                                    text->add(std::static_pointer_cast<Element>(
                                                        MakeMuted(over, 10)));
                                                }
                                                itemRow->add(
                                                    std::static_pointer_cast<Element>(text));
                                                const long long providerId =
                                                    candidate.providerId;
                                                auto useBtn = std::make_shared<Button>("使用");
                                                useBtn->Click += [useBtn, baseUrl, token,
                                                                  matchId, providerId, msg,
                                                                  load, detailFn](Object&,
                                                                                   EventArgs&) {
                                                    useBtn->setIsEnabled(false);
                                                    ShellCtx::RunAsync(
                                                        [baseUrl, token, matchId,
                                                         providerId] {
                                                            lrd::LinasApi api(baseUrl);
                                                            api.setToken(token);
                                                            std::string e;
                                                            api.scrapeApply(matchId,
                                                                            providerId, e);
                                                        },
                                                        [msg, load, detailFn, matchId]() {
                                                            msg->setText("已应用，正在刷新详情…");
                                                            (*load)();
                                                            lrd::LinasApi::VideoCardInfo ep;
                                                            ep.id = matchId;
                                                            ep.hasPoster = true;
                                                            (*detailFn)(ep);
                                                        });
                                                };
                                                Grid::setColumn(useBtn.get(), 1);
                                                itemRow->add(
                                                std::static_pointer_cast<Element>(useBtn));
                                                auto wrap = std::make_shared<Border>();
                                                wrap->setBackground(
                                                    Color::fromRgb(0xF7F8FA));
                                                wrap->setCornerRadius(6.0f);
                                                wrap->setPadding(
                                                    Thickness(8.0f, 6.0f, 8.0f, 6.0f));
                                                wrap->setChild(std::static_pointer_cast<Element>(
                                                    itemRow));
                                                list->add(
                                                    std::static_pointer_cast<Element>(wrap));
                                                ++index;
                                            }
                                        });
                                };
                                auto goBtn = MakeBtn("搜索", [doSearch] { (*doSearch)(); });
                                auto cancelBtn = MakeBtn("收起", [matchWrap] {
                                    matchWrap->setVisibility(Visibility::Collapsed);
                                });
                                row->add(std::static_pointer_cast<Element>(goBtn));
                                row->add(std::static_pointer_cast<Element>(cancelBtn));
                                matchBox->add(std::static_pointer_cast<Element>(row));
                                matchBox->add(std::static_pointer_cast<Element>(msg));
                                matchBox->add(std::static_pointer_cast<Element>(list));
                                qBox->KeyDown += [doSearch](Object&, KeyEventArgs& e) {
                                    if (e.key() == xamlui::Key::Return) (*doSearch)();
                                };
                            }

                            auto refreshBtn = MakeBtn(
                                "刷新元数据", [baseUrl, token, playId, load, detailFn,
                                              entryId, closeModal, detail]( ) {
                                    const std::string beforePlot = detail->plot;
                                    const std::string beforeTitle = detail->title;
                                    ShellCtx::RunAsync(
                                        [baseUrl, token, entryId, beforePlot,
                                         beforeTitle] {
                                            lrd::LinasApi api(baseUrl);
                                            api.setToken(token);
                                            std::string e;
                                            api.scrapeItem(entryId, e);
                                            for (int i = 0; i < 14; ++i) {
                                                std::this_thread::sleep_for(
                                                    std::chrono::milliseconds(700));
                                                lrd::LinasApi::VideoDetail now;
                                                if (!api.videoItem(entryId, now, e)) continue;
                                                if (now.plot != beforePlot ||
                                                    now.title != beforeTitle)
                                                    break;
                                            }
                                        },
                                        [load, detailFn, entryId] {
                                            (*load)();
                                            lrd::LinasApi::VideoCardInfo ep;
                                            ep.id = entryId;
                                            ep.hasPoster = true;
                                            (*detailFn)(ep);
                                        });
                                });
                            stylePill(refreshBtn, false);
                            actions->add(std::static_pointer_cast<Element>(refreshBtn));
                            auto closeBtn = MakeBtn("关闭", [closeModal] { closeModal(); });
                            stylePill(closeBtn, false);
                            actions->add(std::static_pointer_cast<Element>(closeBtn));

                            info->add(std::static_pointer_cast<Element>(actions));

                            Grid::setColumn(info.get(), 1);
                            mainRow->add(std::static_pointer_cast<Element>(info));
                            heroGrid->add(std::static_pointer_cast<Element>(mainRow));
                            hero->setChild(std::static_pointer_cast<Element>(heroGrid));
                            stack->add(std::static_pointer_cast<Element>(hero));

                            auto contentBody = std::make_shared<StackPanel>();
                            contentBody->setOrientation(Orientation::Vertical);
                            contentBody->setSpacing(12);
                            contentBody->setMargin(Thickness(22.0f, 16.0f, 22.0f, 20.0f));
                            contentBody->add(std::static_pointer_cast<Element>(matchWrap));
                            stack->add(std::static_pointer_cast<Element>(contentBody));

                            // ---- 剧集列表（分季） ----
                            if (isSeriesEntry) {
                                auto epsPanel = std::make_shared<StackPanel>();
                                epsPanel->setOrientation(Orientation::Vertical);
                                epsPanel->setSpacing(6);
                                auto seasonBar = std::make_shared<StackPanel>();
                                seasonBar->setOrientation(Orientation::Horizontal);
                                seasonBar->setSpacing(6);

                                std::vector<long long> seasons;
                                for (const auto& ep : series->episodes) {
                                    const long long season = ep.year;  // 占位避免未用
                                    (void)season;
                                }
                                // 季号未在卡片里保留，按 SxxExx 解析
                                auto seasonOf = [](const lrd::LinasApi::VideoCardInfo& ep) {
                                    const std::string& label = ep.episodeLabel;
                                    const size_t s = label.find('S');
                                    if (s == std::string::npos) return 1LL;
                                    return static_cast<long long>(
                                        std::atoll(label.substr(s + 1).c_str()));
                                };
                                for (const auto& ep : series->episodes) {
                                    const long long season = seasonOf(ep);
                                    if (std::find(seasons.begin(), seasons.end(), season) ==
                                        seasons.end())
                                        seasons.push_back(season);
                                }
                                std::sort(seasons.begin(), seasons.end());
                                auto currentSeason = std::make_shared<long long>(
                                    series->nextEpisodeId > 0
                                        ? [&] {
                                              for (const auto& ep : series->episodes)
                                                  if (ep.id == series->nextEpisodeId)
                                                      return seasonOf(ep);
                                              return seasons.empty() ? 1LL
                                                                     : seasons.front();
                                          }()
                                        : (seasons.empty() ? 1LL : seasons.front()));

                                auto renderEpisodes = std::make_shared<std::function<void()>>();
                                auto rowsBox = std::make_shared<StackPanel>();
                                rowsBox->setOrientation(Orientation::Vertical);
                                rowsBox->setSpacing(4);
                                *renderEpisodes = [series, currentSeason, rowsBox, seasonOf,
                                                   baseUrl, token, load, detailFn,
                                                   closeModal, audioStream, maxHeight,
                                                   subtitleChoice] {
                                    rowsBox->clear();
                                    for (const auto& ep : series->episodes) {
                                        if (seasonOf(ep) != *currentSeason) continue;
                                        auto row = std::make_shared<Grid>();
                                        row->columns({GridLength::Star(1),
                                                      GridLength::Auto});
                                        auto label = std::make_shared<StackPanel>();
                                        label->setOrientation(Orientation::Horizontal);
                                        label->setSpacing(8);
                                        std::string text =
                                            ep.episodeLabel.empty() ? "剧集" : ep.episodeLabel;
                                        if (ep.watched) text = "✓ " + text;
                                        label->add(std::static_pointer_cast<Element>(
                                            MakeText(text, 13)));
                                        std::string meta;
                                        if (ep.durationMs > 0)
                                            meta = FmtMs(ep.durationMs);
                                        if (ep.size > 0) {
                                            char sizeText[32];
                                            std::snprintf(sizeText, sizeof(sizeText),
                                                          "%.1f GB",
                                                          static_cast<double>(ep.size) /
                                                              (1024.0 * 1024.0 * 1024.0));
                                            if (!meta.empty()) meta += " · ";
                                            meta += sizeText;
                                        }
                                        if (ep.positionMs > 5000 && !ep.watched &&
                                            ep.durationMs > 0) {
                                            meta += " · 已看 " +
                                                    std::to_string(static_cast<int>(
                                                        ep.positionMs * 100.0 /
                                                        ep.durationMs)) +
                                                    "%";
                                        }
                                        label->add(std::static_pointer_cast<Element>(
                                            MakeMuted(meta, 11)));
                                        row->add(std::static_pointer_cast<Element>(label));

                                        const long long epId = ep.id;
                                        auto playBtn = MakeBtn(
                                            "▶", [baseUrl, token, epId, load, closeModal,
                                                  audioStream, maxHeight] {
                                                closeModal();
                                                BeginVideoPlay(baseUrl, token, epId, 0,
                                                               [load] { (*load)(); },
                                                               *audioStream, *maxHeight);
                                            });
                                        Grid::setColumn(playBtn.get(), 1);
                                        row->add(std::static_pointer_cast<Element>(playBtn));

                                        auto wrap = std::make_shared<Border>();
                                        wrap->setBackground(Color::fromRgb(0xF9FAFB));
                                        wrap->setCornerRadius(6.0f);
                                        wrap->setPadding(
                                            Thickness(10.0f, 6.0f, 10.0f, 6.0f));
                                        wrap->setChild(std::static_pointer_cast<Element>(row));
                                        wrap->MouseDown += [detailFn, ep](Object&,
                                                                          MouseEventArgs&) {
                                            (*detailFn)(ep);
                                        };
                                        rowsBox->add(std::static_pointer_cast<Element>(wrap));
                                    }
                                };
                                for (long long season : seasons) {
                                    auto btn = MakeBtn(
                                        "第 " + std::to_string(season) + " 季",
                                        [renderEpisodes, currentSeason, season] {
                                            *currentSeason = season;
                                            (*renderEpisodes)();
                                        });
                                    btn->setHeight(28);
                                    seasonBar->add(std::static_pointer_cast<Element>(btn));
                                }
                                if (seasons.size() > 1)
                                    epsPanel->add(
                                        std::static_pointer_cast<Element>(seasonBar));
                                epsPanel->add(std::static_pointer_cast<Element>(rowsBox));
                                (*renderEpisodes)();
                                contentBody->add(std::static_pointer_cast<Element>(epsPanel));
                            }

                            // ---- 演职员 / 预告片 / 相似推荐 ----
                            auto discoverBox = std::make_shared<StackPanel>();
                            discoverBox->setOrientation(Orientation::Vertical);
                            discoverBox->setSpacing(6);
                            discoverBox->add(std::static_pointer_cast<Element>(
                                MakeMuted("加载演职员与推荐…", 11)));
                            contentBody->add(std::static_pointer_cast<Element>(discoverBox));
                            auto discover = std::make_shared<lrd::LinasApi::DiscoverInfo>();
                            ShellCtx::RunAsync(
                                [baseUrl, token, playId, discover] {
                                    lrd::LinasApi api(baseUrl);
                                    api.setToken(token);
                                    std::string e;
                                    api.videoDiscover(playId, *discover, e);
                                },
                                [discoverBox, discover] {
                                    discoverBox->clear();
                                    if (!discover->cast.empty()) {
                                        std::string castText = "演职员：";
                                        for (size_t i = 0; i < discover->cast.size(); ++i) {
                                            if (i > 0) castText += "、";
                                            castText += discover->cast[i].name;
                                            if (!discover->cast[i].role.empty())
                                                castText += "（" + discover->cast[i].role + "）";
                                        }
                                        auto castBlock = MakeText(
                                            castText, 13, Color::fromRgb(0x4B5563));
                                        castBlock->setTextWrapping(render::TextWrapping::Wrap);
                                        discoverBox->add(std::static_pointer_cast<Element>(
                                            castBlock));
                                    }
                                    if (!discover->trailerName.empty() ||
                                        !discover->trailerUrl.empty()) {
                                        discoverBox->add(std::static_pointer_cast<Element>(
                                            MakeMuted("预告片：" +
                                                          (discover->trailerName.empty()
                                                               ? discover->trailerUrl
                                                               : discover->trailerName),
                                                      11)));
                                    }
                                    if (!discover->similar.empty()) {
                                        std::string similarText = "相似推荐：";
                                        for (size_t i = 0; i < discover->similar.size(); ++i) {
                                            if (i > 0) similarText += "、";
                                            similarText += discover->similar[i].title;
                                            if (discover->similar[i].year > 0)
                                                similarText +=
                                                    "（" +
                                                    std::to_string(
                                                        discover->similar[i].year) +
                                                    "）";
                                        }
                                        discoverBox->add(std::static_pointer_cast<Element>(
                                            MakeMuted(similarText, 11)));
                                    }
                                });
                        });
                },
                [] {});
        };
    *detailFn = [showDetail](const lrd::LinasApi::VideoCardInfo& card) {
        showDetail(card);
    };

    auto playNow = [&ctx, load](const lrd::LinasApi::VideoCardInfo& v) {
        BeginVideoPlay(ctx.baseUrl, ctx.token, v.id, -1, [load] { (*load)(); }, -1, 0);
    };
    auto playCard = [playNow](const lrd::LinasApi::VideoCardInfo& v) { playNow(v); };
    *load = [&ctx, st, load, showDetail, viewBox, playCard, pageScroll]() {
        if (st->loading) return;
        st->loading = true;
        const int seq = ++(*st->loadSeq);
        st->countText->setText("加载中…");
        st->body->clear();
        const int view = st->view;
        const std::string q = st->q;
        const std::string sort = st->sort;
        const std::string genre = st->genre;
        const long long year = st->year;
        auto items = std::make_shared<std::vector<lrd::LinasApi::VideoCardInfo>>();
        auto recent = std::make_shared<std::vector<lrd::LinasApi::VideoCardInfo>>();
        auto played = std::make_shared<std::vector<lrd::LinasApi::VideoCardInfo>>();
        auto homeMovies = std::make_shared<std::vector<lrd::LinasApi::VideoCardInfo>>();
        auto posters = std::make_shared<std::map<long long, std::string>>();
        auto series = std::make_shared<std::vector<SeriesRow>>();
        auto seriesPosters = std::make_shared<std::map<std::string, std::string>>();
        auto err = std::make_shared<std::string>();
        auto moviesN = std::make_shared<long long>(0);
        auto epsN = std::make_shared<long long>(0);
        auto rootsN = std::make_shared<long long>(0);
        auto genres = std::make_shared<std::vector<std::string>>();
        auto years = std::make_shared<std::vector<long long>>();

        ShellCtx::RunAsync([&ctx, items, recent, played, homeMovies, posters, series,
                            seriesPosters, err, moviesN, epsN, rootsN, genres, years,
                            view, q, sort, genre, year] {
            lrd::LinasApi api = ctx.api();
            bool scanning = false;
            api.videoStatus(*moviesN, *epsN, scanning, *rootsN);
            if (view == 0) {
                api.videosList("/api/videos/recent?days=30&limit=20&kind=video", *recent,
                               *err);
                api.videosList("/api/videos/played?limit=20&kind=video", *played, *err);
                api.videosList("/api/videos?kind=movie&sort=mtime_desc&limit=18",
                               *homeMovies, *err);
                FetchSeriesList(api, "?limit=18&sort=added_desc", *series);
            } else if (view == 1) {
                // 首屏只取一页；滚动接近底部时再取下一页
                std::string url = "/api/videos?kind=movie&limit=24&sort=" + UrlEnc(sort);
                if (!genre.empty()) url += "&genre=" + UrlEnc(genre);
                if (year > 0) url += "&year=" + std::to_string(year);
                if (!q.empty()) url += "&q=" + UrlEnc(q);
                api.videosList(url, *items, *err);
                api.videoFacets("movie", *genres, *years);
            } else if (view == 2) {
                std::string url = "?limit=200&sort=" + UrlEnc(sort);
                if (!genre.empty()) url += "&genre=" + UrlEnc(genre);
                if (year > 0) url += "&year=" + std::to_string(year);
                if (!q.empty()) url += "&q=" + UrlEnc(q);
                FetchSeriesList(api, url, *series);
                api.videoFacets("episode", *genres, *years);
            } else {
                const std::string url =
                    view == 3 ? "/api/videos/played?limit=60&kind=video"
                              : "/api/videos/recent?days=30&limit=60&kind=video";
                api.videosList(url, *items, *err);
            }
        }, [&ctx, st, items, recent, played, homeMovies, posters, series, seriesPosters, err,
            moviesN, epsN, rootsN, genres, years, showDetail, load, viewBox, playCard,
            pageScroll, seq, sort, genre, year, q] {

            if (st->loadSeq->load() != seq) return;   // 已有更新加载，丢弃旧结果
            VideoDbg("videos ui render start seq=" + std::to_string(seq));
            st->loading = false;
            st->countText->setText("电影 " + std::to_string(*moviesN) + " · 剧集 " +
                                   std::to_string(*epsN) + " 集");
            st->body->clear();
            st->onReachEnd = nullptr;
            const std::string cacheDir = VideoPosterCacheDir();
            const std::string baseUrl = ctx.baseUrl;
            const std::string token = ctx.token;
            // 海报异步补图：卡片先显示占位，后台逐个下载/读缓存后回填
            auto startPosterLoad =
                [baseUrl, token, cacheDir](std::vector<VideoPosterRef> refs) {
                    if (refs.empty()) return;
                    ShellCtx::RunAsync([baseUrl, token, cacheDir, refs] {
                        lrd::LinasApi api(baseUrl);
                        api.setToken(token);
                        std::string ticket, e;
                        ticket = CachedApiTicket(api);
                        for (const auto& ref : refs) {
                            auto img = ref.image.lock();
                            if (!img) continue;
                            std::string path = ref.cachePath;
                            std::error_code ec;
                            if (path.empty() ||
                                !std::filesystem::exists(lrd::FsPath(path), ec) ||
                                std::filesystem::file_size(lrd::FsPath(path), ec) == 0) {
                                if (!ref.hasPoster) continue;
                                std::string bytes;
                                if (!api.videoPoster(ref.id, ticket, bytes, e) ||
                                    bytes.empty())
                                    continue;
                                std::FILE* f = lrd::OpenFileUtf8(path, "wb");
                                if (f == nullptr) continue;
                                std::fwrite(bytes.data(), 1, bytes.size(), f);
                                std::fclose(f);
                            }
                            xamlui::Dispatcher::instance().beginInvoke(
                                [img, path] { img->loadFromFile(path); img->invalidateVisual(); });
                        }
                    });
                };
            auto startSeriesPosterLoad =
                [baseUrl, token, cacheDir](std::vector<VideoPosterRef> refs) {
                    if (refs.empty()) return;
                    ShellCtx::RunAsync([baseUrl, token, cacheDir, refs] {
                        lrd::LinasApi api(baseUrl);
                        api.setToken(token);
                        std::string ticket, e;
                        ticket = CachedApiTicket(api);
                        for (const auto& ref : refs) {
                            auto img = ref.image.lock();
                            if (!img) continue;
                            std::string path = ref.cachePath;
                            std::error_code ec;
                            if (path.empty() ||
                                !std::filesystem::exists(lrd::FsPath(path), ec) ||
                                std::filesystem::file_size(lrd::FsPath(path), ec) == 0) {
                                if (!ref.hasPoster) continue;
                                std::string bytes;
                                if (!FetchSeriesPoster(api, ref.seriesKey, ticket,
                                                       bytes) ||
                                    bytes.empty())
                                    continue;
                                std::FILE* f = lrd::OpenFileUtf8(path, "wb");
                                if (f == nullptr) continue;
                                std::fwrite(bytes.data(), 1, bytes.size(), f);
                                std::fclose(f);
                            }
                            xamlui::Dispatcher::instance().beginInvoke(
                                [img, path] { img->loadFromFile(path); img->invalidateVisual(); });
                        }
                    });
                };

            auto goView = [st, load, viewBox](int index) {
                st->view = index;
                viewBox->setSelectedIndex(index);
                (*load)();
            };
            auto wireRowScroll = [pageScroll](const std::shared_ptr<ScrollViewer>& sv) {
                // 横排 Scroller 会吞掉滚轮；把纵向滚动转给页面，Shift+滚轮保留横向
                sv->PreviewMouseWheel += [pageScroll, sv](Object&, MouseWheelEventArgs& e) {
#ifdef _WIN32
                    if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) {
                        sv->changeView(sv->horizontalOffset() -
                                           (e.delta() > 0 ? 160.0f : -160.0f),
                                       0.0f);
                        e.setHandled(true);
                        return;
                    }
#endif
                    const float step = e.delta() > 0 ? -90.0f : 90.0f;
                    pageScroll->changeView(0.0f, pageScroll->verticalOffset() + step);
                    e.setHandled(true);
                };
            };
            auto addSectionHead = [st](const std::string& title, bool withMore,
                                       const std::function<void()>& onMore) {
                auto head = std::make_shared<Grid>();
                head->columns({GridLength::Star(1), GridLength::Auto});
                head->add(std::static_pointer_cast<Element>(MakeText(title, 20)));
                if (withMore) {
                    auto link = MakeText("查看全部 ›", 12, Color::fromRgb(0x2563EB));
                    link->setTextWrapping(render::TextWrapping::NoWrap);
                    link->setHorizontalAlignment(HorizontalAlignment::Right);
                    link->setVerticalAlignment(VerticalAlignment::Center);
                    Grid::setColumn(link.get(), 1);
                    link->MouseDown += [onMore](Object&, MouseEventArgs&) { onMore(); };
                    head->add(std::static_pointer_cast<Element>(link));
                }
                st->body->add(std::static_pointer_cast<Element>(head));
            };
            auto addRow = [st, showDetail, wireRowScroll, addSectionHead, goView,
                           playCard, startPosterLoad, cacheDir](
                              const std::string& title, int targetView,
                              const std::vector<lrd::LinasApi::VideoCardInfo>& list) {
                if (list.empty()) return;
                VideoDbg("addRow begin " + title + " n=" + std::to_string(list.size()));
                addSectionHead(title, true, [goView, targetView] { goView(targetView); });
                auto rowScroll = std::make_shared<ScrollViewer>();
                rowScroll->setHorizontalScrollBarVisibility(ScrollBarVisibility::Auto);
                rowScroll->setVerticalScrollBarVisibility(ScrollBarVisibility::Hidden);
                auto row = std::make_shared<StackPanel>();
                row->setOrientation(Orientation::Horizontal);
                row->setSpacing(12);
                std::vector<VideoPosterRef> refs;
                constexpr size_t kHomeRowMax = 6;   // 仅展示首屏一屏，其余走「查看全部」
                for (size_t i = 0; i < list.size() && i < kHomeRowMax; ++i) {
                    const auto& v = list[i];
                    std::weak_ptr<Image> img;
                    row->add(MakeVideoCard(v, {}, showDetail, playCard, &img));
                    refs.push_back({v.id, {}, cacheDir + "/" + std::to_string(v.id) +
                                               ".img", v.hasPoster, img});
                }
                rowScroll->setContent(std::static_pointer_cast<Element>(row));
                wireRowScroll(rowScroll);
                st->body->add(std::static_pointer_cast<Element>(rowScroll));
                VideoDbg("addRow end " + title);
                startPosterLoad(std::move(refs));
            };
            auto addSeriesRow = [st, wireRowScroll, addSectionHead, goView,
                                 showDetail, startSeriesPosterLoad, cacheDir, &ctx](
                                  const std::string& title,
                                  const std::vector<SeriesRow>& list) {
                if (list.empty()) return;
                addSectionHead(title, true, [goView] { goView(2); });
                auto rowScroll = std::make_shared<ScrollViewer>();
                rowScroll->setHorizontalScrollBarVisibility(ScrollBarVisibility::Auto);
                rowScroll->setVerticalScrollBarVisibility(ScrollBarVisibility::Hidden);
                auto row = std::make_shared<StackPanel>();
                row->setOrientation(Orientation::Horizontal);
                row->setSpacing(12);
                const std::string baseUrl = ctx.baseUrl;
                const std::string token = ctx.token;
                std::vector<VideoPosterRef> refs;
                constexpr size_t kHomeRowMax = 6;
                for (size_t i = 0; i < list.size() && i < kHomeRowMax; ++i) {
                    const auto& s = list[i];
                    std::weak_ptr<Image> img;
                    row->add(MakeSeriesCard(
                        s, {}, [baseUrl, token, showDetail](const SeriesRow& r) {
                            OpenSeriesDetail(baseUrl, token, r.key, showDetail);
                        }, &img));
                    refs.push_back({0, s.key,
                                    cacheDir + "/series_" + HexKey(s.key) + ".img",
                                    s.hasPoster, img});
                }
                rowScroll->setContent(std::static_pointer_cast<Element>(row));
                wireRowScroll(rowScroll);
                st->body->add(std::static_pointer_cast<Element>(rowScroll));
                startSeriesPosterLoad(std::move(refs));
            };
            constexpr size_t kLazyChunk = 24;
            auto nearPageEnd = [pageScroll]() {
                if (!pageScroll) return false;
                const float off = pageScroll->verticalOffset();
                const float vp = pageScroll->viewportHeight();
                const float ext = pageScroll->extentHeight();
                return ext > 0 && off + vp >= ext - 360.0f;
            };
            auto addLazyVideoGrid =
                [st, showDetail, playCard, startPosterLoad, cacheDir, err, pageScroll,
                 baseUrl, token, sort, genre, year, q, seq, nearPageEnd](
                    std::vector<lrd::LinasApi::VideoCardInfo> initial,
                    const std::string& emptyText,
                    std::function<std::vector<lrd::LinasApi::VideoCardInfo>(
                        int, std::string&)>
                        fetchPage) {
                    if (initial.empty() && !fetchPage) {
                        st->body->add(std::static_pointer_cast<Element>(
                            MakeMuted(err->empty() ? emptyText : *err, 13)));
                        return;
                    }
                    auto chunks = std::make_shared<StackPanel>();
                    chunks->setOrientation(Orientation::Vertical);
                    chunks->setSpacing(10);
                    st->body->add(std::static_pointer_cast<Element>(chunks));

                    auto loaded =
                        std::make_shared<std::vector<lrd::LinasApi::VideoCardInfo>>(
                            std::move(initial));
                    auto rendered = std::make_shared<size_t>(0);
                    auto fetching = std::make_shared<bool>(false);
                    auto hasMore = std::make_shared<bool>(fetchPage != nullptr &&
                                                           loaded->size() >= 24);
                    auto offset = std::make_shared<int>(
                        static_cast<int>(loaded->size()));
                    auto refs = std::make_shared<std::vector<VideoPosterRef>>();

                    auto appendLoaded =
                        std::make_shared<std::function<void()>>();
                    auto loadMore = std::make_shared<std::function<void()>>();
                    *appendLoaded = [=]() {
                        if (*rendered >= loaded->size()) return;
                        const size_t begin = *rendered;
                        const size_t end = std::min(loaded->size(), begin + kLazyChunk);
                        auto grid = std::make_shared<Grid>();
                        constexpr int kCols = 6;
                        const int rows = static_cast<int>((end - begin + kCols - 1) / kCols);
                        for (int i = 0; i < kCols; ++i)
                            grid->columnDefinitions().push_back({GridLength::Pixel(170)});
                        for (int r = 0; r < rows; ++r)
                            grid->rowDefinitions().push_back({GridLength::Pixel(275)});
                        grid->setColumnSpacing(10);
                        grid->setRowSpacing(10);
                        std::vector<VideoPosterRef> newRefs;
                        for (size_t i = begin; i < end; ++i) {
                            const auto& v = (*loaded)[i];
                            std::weak_ptr<Image> img;
                            auto card =
                                MakeVideoCard(v, {}, showDetail, playCard, &img);
                            newRefs.push_back({v.id, {}, cacheDir + "/" +
                                                          std::to_string(v.id) + ".img",
                                               v.hasPoster, img});
                            Grid::setColumn(card.get(),
                                            static_cast<int>((i - begin) % kCols));
                            Grid::setRow(card.get(),
                                         static_cast<int>((i - begin) / kCols));
                            grid->add(card);
                        }
                        *rendered = end;
                        refs->insert(refs->end(), newRefs.begin(), newRefs.end());
                        chunks->add(std::static_pointer_cast<Element>(grid));
                        startPosterLoad(std::move(newRefs));
                    };
                    *loadMore = [=]() {
                        if (*fetching) return;
                        if (*rendered < loaded->size()) {
                            (*appendLoaded)();
                            return;
                        }
                        if (!fetchPage || !*hasMore) return;
                        *fetching = true;
                        const int off = *offset;
                        ShellCtx::RunAsync(
                            [fetchPage, off, loaded, offset, hasMore, fetching,
                             appendLoaded, st, seq, pageScroll, loadMore,
                             nearPageEnd] {
                                std::string e;
                                auto page = fetchPage(off, e);
                                xamlui::Dispatcher::instance().beginInvoke(
                                    [loaded, offset, hasMore, fetching, appendLoaded,
                                     st, seq, pageScroll, loadMore, page, e,
                                     nearPageEnd] {
                                        if (st->loadSeq->load() != seq) return;
                                        *fetching = false;
                                        if (!e.empty() && page.empty()) {
                                            *hasMore = false;
                                            return;
                                        }
                                        for (const auto& v : page)
                                            loaded->push_back(v);
                                        *offset += static_cast<int>(page.size());
                                        if (page.size() < 24) *hasMore = false;
                                        (*appendLoaded)();
                                        if (nearPageEnd()) (*loadMore)();
                                    });
                            },
                            [] {});
                    };
                    st->onReachEnd = [nearPageEnd, loadMore]() {
                        if (nearPageEnd()) (*loadMore)();
                    };
                    (*loadMore)();
                };
            auto addLazySeriesGrid =
                [st, showDetail, startSeriesPosterLoad, cacheDir, err, baseUrl, token,
                 nearPageEnd](
                    const std::vector<SeriesRow>& list, const std::string& emptyText) {
                    if (list.empty()) {
                        st->body->add(
                            std::static_pointer_cast<Element>(MakeMuted(emptyText, 13)));
                        return;
                    }
                    auto chunks = std::make_shared<StackPanel>();
                    chunks->setOrientation(Orientation::Vertical);
                    chunks->setSpacing(10);
                    st->body->add(std::static_pointer_cast<Element>(chunks));
                    size_t rendered = 0;
                    std::vector<VideoPosterRef> allRefs;
                    auto append = [&]() {
                        if (rendered >= list.size()) return;
                        const size_t begin = rendered;
                        const size_t end = std::min(list.size(), begin + kLazyChunk);
                        auto grid = std::make_shared<Grid>();
                        constexpr int kCols = 6;
                        const int rows = static_cast<int>((end - begin + kCols - 1) / kCols);
                        for (int i = 0; i < kCols; ++i)
                            grid->columnDefinitions().push_back({GridLength::Pixel(170)});
                        for (int r = 0; r < rows; ++r)
                            grid->rowDefinitions().push_back({GridLength::Pixel(275)});
                        grid->setColumnSpacing(10);
                        grid->setRowSpacing(10);
                        std::vector<VideoPosterRef> newRefs;
                        for (size_t i = begin; i < end; ++i) {
                            const auto& s = list[i];
                            std::weak_ptr<Image> img;
                            auto card = MakeSeriesCard(
                                s, {}, [baseUrl, token, showDetail](const SeriesRow& r) {
                                    OpenSeriesDetail(baseUrl, token, r.key, showDetail);
                                }, &img);
                            newRefs.push_back({0, s.key,
                                               cacheDir + "/series_" + HexKey(s.key) +
                                                   ".img",
                                               s.hasPoster, img});
                            Grid::setColumn(card.get(),
                                            static_cast<int>((i - begin) % kCols));
                            Grid::setRow(card.get(),
                                         static_cast<int>((i - begin) / kCols));
                            grid->add(card);
                        }
                        rendered = end;
                        allRefs.insert(allRefs.end(), newRefs.begin(), newRefs.end());
                        chunks->add(std::static_pointer_cast<Element>(grid));
                        startSeriesPosterLoad(std::move(newRefs));
                    };
                    st->onReachEnd = [nearPageEnd, append]() {
                        if (nearPageEnd()) append();
                    };
                    append();
                };
            auto addFilterBar = [st, load, genres, years](const std::string& unit,
                                                          size_t total) {
                auto filter = std::make_shared<StackPanel>();
                filter->setOrientation(Orientation::Horizontal);
                filter->setSpacing(8);
                filter->add(std::static_pointer_cast<Element>(MakeMuted("排序：", 12)));
                auto sortBox = std::make_shared<ComboBox>();
                sortBox->setWidth(120);
                for (const char* s : {"最近更新", "最近添加", "评分", "年份 ↓", "年份 ↑",
                                      "名称"})
                    sortBox->addItem(s);
                static const char* kSortVals[] = {"mtime_desc", "added_desc", "rating_desc",
                                                  "year_desc", "year_asc", "name_asc"};
                int sortIdx = 0;
                for (int i = 0; i < 6; ++i)
                    if (st->sort == kSortVals[i]) sortIdx = i;
                sortBox->setSelectedIndex(sortIdx);
                sortBox->SelectionChanged += [st, load, sortBox](Object&, EventArgs&) {
                    const int i = sortBox->selectedIndex();
                    st->sort = (i >= 0 && i < 6) ? kSortVals[i] : "mtime_desc";
                    (*load)();
                };
                filter->add(std::static_pointer_cast<Element>(sortBox));
                filter->add(std::static_pointer_cast<Element>(MakeMuted("类型：", 12)));
                auto genreBox = std::make_shared<ComboBox>();
                genreBox->setWidth(120);
                genreBox->addItem("全部");
                for (const auto& g : *genres) genreBox->addItem(g);
                genreBox->setSelectedIndex(0);
                for (size_t i = 0; i < genres->size(); ++i)
                    if ((*genres)[i] == st->genre)
                        genreBox->setSelectedIndex(static_cast<int>(i + 1));
                genreBox->SelectionChanged += [st, load, genreBox, genres](Object&,
                                                                            EventArgs&) {
                    const int i = genreBox->selectedIndex();
                    st->genre = i <= 0 || static_cast<size_t>(i - 1) >= genres->size()
                                    ? std::string()
                                    : (*genres)[static_cast<size_t>(i - 1)];
                    (*load)();
                };
                filter->add(std::static_pointer_cast<Element>(genreBox));
                filter->add(std::static_pointer_cast<Element>(MakeMuted("年份：", 12)));
                auto yearBox = std::make_shared<ComboBox>();
                yearBox->setWidth(100);
                yearBox->addItem("全部");
                for (const auto& y : *years) yearBox->addItem(std::to_string(y));
                yearBox->setSelectedIndex(0);
                for (size_t i = 0; i < years->size(); ++i)
                    if ((*years)[i] == st->year)
                        yearBox->setSelectedIndex(static_cast<int>(i + 1));
                yearBox->SelectionChanged += [st, load, yearBox, years](Object&,
                                                                         EventArgs&) {
                    const int i = yearBox->selectedIndex();
                    st->year = i <= 0 || static_cast<size_t>(i - 1) >= years->size()
                                   ? 0
                                   : (*years)[static_cast<size_t>(i - 1)];
                    (*load)();
                };
                filter->add(std::static_pointer_cast<Element>(yearBox));
                filter->add(std::static_pointer_cast<Element>(
                    MakeMuted("共 " + std::to_string(total) + " " + unit, 12)));
                st->body->add(std::static_pointer_cast<Element>(filter));
            };

            if (st->view == 0) {
                VideoDbg("videos add recent");
                addRow("最近添加", 4, *recent);
                VideoDbg("videos add played");
                addRow("最近播放", 3, *played);
                VideoDbg("videos add movies");
                addRow("电影", 1, *homeMovies);
                VideoDbg("videos add series");
                addSeriesRow("剧集", *series);
                VideoDbg("videos add done");
                if (recent->empty() && played->empty() && homeMovies->empty() &&
                    series->empty()) {
                    auto none = MakeMuted(*rootsN == 0
                        ? "影视库还没有配置根目录（管理员可在设置页添加）"
                        : "影视库还没有内容，先点「重新扫描」", 13);
                    st->body->add(std::static_pointer_cast<Element>(none));
                }
            } else if (st->view == 1) {
                addFilterBar("部", items->size());
                auto fetchMoviePage =
                    [baseUrl, token, sort, genre, year, q](
                        int offset, std::string& e)
                    -> std::vector<lrd::LinasApi::VideoCardInfo> {
                    lrd::LinasApi api(baseUrl);
                    api.setToken(token);
                    std::string url =
                        "/api/videos?kind=movie&limit=24&offset=" +
                        std::to_string(offset) + "&sort=" + UrlEnc(sort);
                    if (!genre.empty()) url += "&genre=" + UrlEnc(genre);
                    if (year > 0) url += "&year=" + std::to_string(year);
                    if (!q.empty()) url += "&q=" + UrlEnc(q);
                    std::vector<lrd::LinasApi::VideoCardInfo> page;
                    api.videosList(url, page, e);
                    return page;
                };
                addLazyVideoGrid(*items, "没有匹配的影片", fetchMoviePage);
            } else if (st->view == 2) {
                addFilterBar("部剧集", series->size());
                addLazySeriesGrid(*series, "没有匹配的剧集");
            } else {
                addSectionHead(st->view == 3 ? "最近播放" : "最近添加", false, [] {});
                addLazyVideoGrid(*items, "没有内容", nullptr);
            }
        });
    };

    // 调试钩子：LINAS_CLIENT_VIDEO_VIEW 指定初始视图（home/movie/series/played/recent 或 0-4）
    if (const char* viewName = std::getenv("LINAS_CLIENT_VIDEO_VIEW");
        viewName != nullptr && *viewName != '\0') {
        const std::string value = LowerAscii(viewName);
        int index = 0;
        if (value == "movie" || value == "1") index = 1;
        else if (value == "series" || value == "2") index = 2;
        else if (value == "played" || value == "3") index = 3;
        else if (value == "recent" || value == "4") index = 4;
        else index = std::atoi(viewName);
        if (index < 0 || index > 4) index = 0;
        st->view = index;
        viewBox->setSelectedIndex(index);
    }
    viewBox->SelectionChanged += [st, load, viewBox](Object&, EventArgs&) {
        const int index = viewBox->selectedIndex();
        st->view = (index >= 0 && index <= 4) ? index : 0;
        (*load)();
    };
    VideoDbg("videos initial load");
    (*load)();
    VideoDbg("videos initial load returned");

    // 调试钩子：LINAS_CLIENT_START_SERIES=<key> 直接打开剧集详情
    if (const char* seriesKey = std::getenv("LINAS_CLIENT_START_SERIES");
        seriesKey != nullptr && *seriesKey != '\0') {
        static bool seriesOpened = false;
        if (!seriesOpened) {
            seriesOpened = true;
            OpenSeriesDetail(ctx.baseUrl, ctx.token, seriesKey, showDetail);
        }
    }

    // 调试/自动验收钩子：直接打开指定条目详情（可选自动播放）
    if (const char* startId = std::getenv("LINAS_CLIENT_START_VIDEO_ID");
        startId != nullptr && *startId != '\0') {
        static bool debugOpened = false;
        if (debugOpened) return;
        debugOpened = true;
        lrd::LinasApi::VideoCardInfo autoCard;
        autoCard.id = std::atoll(startId);
        autoCard.kind = "movie";
        autoCard.hasPoster = true;
        showDetail(autoCard);
        if (const char* play = std::getenv("LINAS_CLIENT_PLAY");
            play != nullptr && std::string(play) == "1") {
            const char* audioEnv = std::getenv("LINAS_CLIENT_AUDIO_STREAM");
            const char* heightEnv = std::getenv("LINAS_CLIENT_MAX_HEIGHT");
            const int audioStream =
                audioEnv != nullptr && *audioEnv != '\0' ? std::atoi(audioEnv) : -1;
            const int maxHeight =
                heightEnv != nullptr && *heightEnv != '\0' ? std::atoi(heightEnv) : 0;
            BeginVideoPlay(ctx.baseUrl, ctx.token, autoCard.id, -1,
                           [load] { (*load)(); }, audioStream, maxHeight);
        }
    }
}
// ============ 音乐库（对齐 web：路径/专辑/歌手 + 全局音频播放器） ============

namespace {

/** 全局音频播放器：跨页面常驻（web 的 AP） */
struct AudioPlayerGlobal {
    std::shared_ptr<FfPlayer> player;
    std::vector<lrd::LinasApi::AudioItem> queue;
    int index = -1;
    lrd::LinasApi::AudioItem item;
    long long itemId = 0;
    bool playing = false;
    long long pendingSeekMs = 0;

    static AudioPlayerGlobal* Get() {
        static AudioPlayerGlobal g;
        return &g;
    }
};

AudioPlayerGlobal* Audio() { return AudioPlayerGlobal::Get(); }

std::string MusicPosterDir() { return HomeDir() + "/.linas-music-posters"; }

/** 下载音频封面到本地缓存，返回文件路径（空 = 无封面） */
std::string MusicCoverFile(lrd::LinasApi& api, const std::string& ticket, long long id) {
    const std::string dir = MusicPosterDir();
    lrd::MakeDirsUtf8(dir);
    const std::string path = dir + "/" + std::to_string(id) + ".img";
    std::error_code ec;
    if (std::filesystem::exists(lrd::FsPath(path), ec) &&
        std::filesystem::file_size(lrd::FsPath(path), ec) > 0)
        return path;
    std::string bytes, e;
    if (!api.audioPoster(id, ticket, bytes, e) || bytes.empty()) return {};
    std::FILE* f = lrd::OpenFileUtf8(path, "wb");
    if (f == nullptr) return {};
    std::fwrite(bytes.data(), 1, bytes.size(), f);
    std::fclose(f);
    return path;
}

void AudioReport(long long id, long long positionMs, long long durationMs, bool watched,
                 const std::string& baseUrl, const std::string& token) {
    ShellCtx::RunAsync([baseUrl, token, id, positionMs, durationMs, watched] {
        lrd::LinasApi api(baseUrl);
        api.setToken(token);
        std::string e;
        api.videoProgress(id, positionMs, durationMs, watched, e, "audio");
    });
}

void AudioPlayItem(const std::string& baseUrl, const std::string& token,
                   const lrd::LinasApi::AudioItem& item,
                   const std::vector<lrd::LinasApi::AudioItem>& queue, int index) {
    auto* audio = Audio();
    audio->queue = queue;
    audio->index = index >= 0 ? index : 0;
    audio->item = item;
    audio->itemId = item.id;
    const std::string ticket = [&] {
        lrd::LinasApi api(baseUrl);
        api.setToken(token);
        std::string tk, e;
        api.ticket(tk);
        return tk;
    }();
    if (!audio->player) audio->player = std::make_shared<FfPlayer>();
    audio->player->Close();
    std::string ffError;
    std::string url = baseUrl + "/api/videos/stream?kind=audio&id=" +
                      std::to_string(item.id);
    if (!ticket.empty()) url += "&ticket=" + UrlEnc(ticket);
    if (!audio->player->Open(url, nullptr, ffError)) {
        LRE("music: 音频打开失败 %s", ffError.c_str());
        audio->playing = false;
        return;
    }
    audio->player->SetVolume(1.0f);
    audio->playing = true;
    audio->pendingSeekMs = item.positionMs > 3000 ? item.positionMs : 0;
    if (audio->pendingSeekMs > 0) audio->player->Seek(audio->pendingSeekMs);
    audio->player->Play();
    AudioReport(item.id, item.positionMs, item.durationMs, false, baseUrl, token);
}

void AudioToggle() {
    auto* audio = Audio();
    if (audio->itemId == 0 || !audio->player) return;
    if (audio->playing) {
        audio->player->Pause();
        audio->playing = false;
    } else {
        audio->player->Play();
        audio->playing = true;
    }
}

void AudioNext(const std::string& baseUrl, const std::string& token, bool autoEnded) {
    auto* audio = Audio();
    if (audio->queue.empty()) {
        if (audio->player) audio->player->Pause();
        audio->playing = false;
        audio->itemId = 0;
        return;
    }
    int next = audio->index + 1;
    if (next >= static_cast<int>(audio->queue.size())) {
        if (autoEnded) {
            if (audio->player) audio->player->Pause();
            audio->playing = false;
            return;
        }
        next = 0;
    }
    AudioPlayItem(baseUrl, token, audio->queue[static_cast<size_t>(next)],
                  audio->queue, next);
}

void AudioPrev(const std::string& baseUrl, const std::string& token) {
    auto* audio = Audio();
    if (audio->queue.empty()) return;
    int prev = audio->index - 1;
    if (prev < 0) prev = static_cast<int>(audio->queue.size()) - 1;
    AudioPlayItem(baseUrl, token, audio->queue[static_cast<size_t>(prev)],
                  audio->queue, prev);
}

/** LRC 解析（贴 web parseLrc） */
struct LrcLine {
    double t = 0;
    std::string text;
};

std::vector<LrcLine> ParseLrc(const std::string& text) {
    std::vector<LrcLine> out;
    std::string body = text;
    if (body.size() >= 3 && static_cast<unsigned char>(body[0]) == 0xEF &&
        static_cast<unsigned char>(body[1]) == 0xBB &&
        static_cast<unsigned char>(body[2]) == 0xBF) {
        body.erase(0, 3);
    }
    std::istringstream stream(body);
    std::string raw;
    while (std::getline(stream, raw)) {
        if (!raw.empty() && raw.back() == '\r') raw.pop_back();
        std::vector<double> times;
        size_t pos = 0;
        bool hasTag = false;
        while (pos < raw.size() && raw[pos] == '[') {
            const size_t end = raw.find(']', pos);
            if (end == std::string::npos) break;
            const std::string tag = raw.substr(pos + 1, end - pos - 1);
            int mm = 0, ss = 0, frac = 0;
            char dot = ':';
            if (std::sscanf(tag.c_str(), "%d:%d%c%d", &mm, &ss, &dot, &frac) >= 2) {
                double t = mm * 60 + ss;
                if (frac > 0) {
                    t += frac > 100 ? frac / 1000.0
                                    : (frac >= 10 ? frac / 100.0 : frac / 10.0);
                }
                times.push_back(t);
                hasTag = true;
            }
            pos = end + 1;
        }
        std::string content = raw;
        // 去掉所有 [..] 标记
        std::string cleaned;
        for (size_t i = 0; i < content.size(); ++i) {
            if (content[i] == '[') {
                const size_t end = content.find(']', i);
                if (end == std::string::npos) break;
                i = end;
                continue;
            }
            cleaned.push_back(content[i]);
        }
        content = [&] {
            const size_t begin = cleaned.find_first_not_of(" \t\r\n");
            const size_t end = cleaned.find_last_not_of(" \t\r\n");
            return begin == std::string::npos
                       ? std::string()
                       : cleaned.substr(begin, end - begin + 1);
        }();
        if (!hasTag || content.empty()) continue;
        for (double t : times) out.push_back({t, content});
    }
    std::sort(out.begin(), out.end(),
              [](const LrcLine& a, const LrcLine& b) { return a.t < b.t; });
    return out;
}

/** 音频详情弹框（介绍 / 歌词，贴 web openAudioDetail） */
class AudioDetailModal {
public:
    AudioDetailModal(ShellCtx& ctx, long long id,
                     std::vector<lrd::LinasApi::AudioItem> queue, int index)
        : ctx_(ctx), queue_(std::move(queue)), index_(index) {
        Open(id);
    }

private:
    ShellCtx& ctx_;
    std::vector<lrd::LinasApi::AudioItem> queue_;
    int index_ = 0;
    lrd::LinasApi::AudioItem item_;
    bool isLyrics_ = false;
    std::shared_ptr<Grid> overlay_;
    std::shared_ptr<StackPanel> body_;
    std::shared_ptr<StackPanel> lyricsWrap_;
    std::shared_ptr<TextBlock> lyricSrc_;
    std::shared_ptr<DispatcherQueueTimer> timer_;
    std::vector<std::pair<double, std::weak_ptr<TextBlock>>> lyricLines_;
    int lyricAid_ = 0;
    std::shared_ptr<TextBlock> title_;
    std::shared_ptr<Button> introTabBtn_;
    std::shared_ptr<Button> lyricsTabBtn_;

    static std::string JStr(const cJSON* obj, const char* key,
                            const char* fb = "") {
        const cJSON* v = cJSON_GetObjectItemCaseSensitive(obj, key);
        return (cJSON_IsString(v) && v->valuestring) ? v->valuestring : fb;
    }
    static long long JInt(const cJSON* obj, const char* key, long long fb = 0) {
        const cJSON* v = cJSON_GetObjectItemCaseSensitive(obj, key);
        return cJSON_IsNumber(v) ? static_cast<long long>(v->valuedouble) : fb;
    }

    void Open(long long id) {
        const std::string baseUrl = ctx_.baseUrl;
        const std::string token = ctx_.token;
        auto overlay = std::make_shared<Grid>();
        overlay->setBackground(Color::fromArgb(0x8C000000));
        Grid::setColumnSpan(overlay.get(), 2);
        auto card = std::make_shared<Border>();
        card->setBackground(Color::fromRgb(0xFFFFFF));
        card->setCornerRadius(12.0f);
        card->setPadding(Thickness(16.0f));
        card->setMaxWidth(900.0f);
        card->setMaxHeight(720.0f);
        card->setHorizontalAlignment(HorizontalAlignment::Center);
        card->setVerticalAlignment(VerticalAlignment::Center);
        auto root = std::make_shared<StackPanel>();
        root->setOrientation(Orientation::Vertical);
        root->setSpacing(10);

        auto head = std::make_shared<Grid>();
        head->columns({GridLength::Star(1), GridLength::Auto, GridLength::Auto});
        auto title = MakeText("加载中…", 18);
        Grid::setColumn(title.get(), 0);
        head->add(std::static_pointer_cast<Element>(title));
        auto tabs = std::make_shared<StackPanel>();
        tabs->setOrientation(Orientation::Horizontal);
        tabs->setSpacing(6);
        introTabBtn_ = MakeBtn("介绍", [this] { ShowTab(false, introTabBtn_); });
        lyricsTabBtn_ = MakeBtn("歌词", [this] { ShowTab(true, lyricsTabBtn_); });
        tabs->add(std::static_pointer_cast<Element>(introTabBtn_));
        tabs->add(std::static_pointer_cast<Element>(lyricsTabBtn_));
        Grid::setColumn(tabs.get(), 1);
        head->add(std::static_pointer_cast<Element>(tabs));
        auto closeBtn = MakeBtn("✕", [this] { Close(); });
        Grid::setColumn(closeBtn.get(), 2);
        head->add(std::static_pointer_cast<Element>(closeBtn));
        root->add(std::static_pointer_cast<Element>(head));

        auto scroll = std::make_shared<ScrollViewer>();
        scroll->setVerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        scroll->setMaxHeight(600.0f);
        body_ = std::make_shared<StackPanel>();
        body_->setOrientation(Orientation::Vertical);
        body_->setSpacing(10);
        body_->add(std::static_pointer_cast<Element>(MakeMuted("加载中…", 12)));
        scroll->setContent(std::static_pointer_cast<Element>(body_));
        root->add(std::static_pointer_cast<Element>(scroll));

        card->setChild(std::static_pointer_cast<Element>(root));
        overlay->add(std::static_pointer_cast<Element>(card));
        auto rootGrid =
            std::dynamic_pointer_cast<Grid>(ctx_.window ? ctx_.window->content()
                                                        : nullptr);
        if (!rootGrid) return;
        rootGrid->add(std::static_pointer_cast<Element>(overlay));
        overlay_ = overlay;
        title_ = title;

        // 数据加载
        AudioDetailModal* self = this;
        ShellCtx::RunAsync(
            [baseUrl, token, id, self] {
                lrd::LinasApi api(baseUrl);
                api.setToken(token);
                auto item = std::make_shared<lrd::LinasApi::AudioItem>();
                std::string e;
                // item?kind=audio 返回 AudioToJson 字段
                lrd::HttpResponse resp = api.get("/api/videos/item?kind=audio&id=" +
                                                 std::to_string(id));
                if (resp.ok()) {
                    cJSON* root2 = cJSON_Parse(resp.body.c_str());
                    if (root2 != nullptr) {
                        item->id = self->JInt(root2, "id", id);
                        item->title = self->JStr(root2, "title");
                        item->artist = self->JStr(root2, "artist");
                        item->album = self->JStr(root2, "album");
                        item->trackNo = self->JInt(root2, "trackNo");
                        item->durationMs = self->JInt(root2, "durationMs");
                        item->size = self->JInt(root2, "size");
                        item->hasPoster = cJSON_IsTrue(
                            cJSON_GetObjectItemCaseSensitive(root2, "hasPoster"));
                        item->positionMs = self->JInt(root2, "positionMs");
                        item->watched = cJSON_IsTrue(
                            cJSON_GetObjectItemCaseSensitive(root2, "watched"));
                        cJSON_Delete(root2);
                    }
                }
                xamlui::Dispatcher::instance().beginInvoke([self, item] {
                    self->ApplyItem(*item);
                });
            },
            [] {});
    }

    void ApplyItem(const lrd::LinasApi::AudioItem& item) {
        item_ = item;
        if (title_)
            title_->setText(item.title.empty() ? "曲目 " + std::to_string(item.id)
                                               : item.title);
        RenderIntro();
    }

    void Close() {
        if (overlay_) {
            if (auto root =
                    std::dynamic_pointer_cast<Grid>(ctx_.window->content())) {
                root->remove(overlay_.get());
            }
            overlay_ = nullptr;
        }
        if (timer_) {
            timer_->stop();
            timer_ = nullptr;
        }
    }

    // 与全局播放器保持一致的 item（用于 介绍/歌词 的 播放/上一首/下一首）
    void ShowTab(bool lyrics, std::shared_ptr<Button> tabBtn) {
        isLyrics_ = lyrics;
        if (introTabBtn_) introTabBtn_->setBackground(
            Color::fromRgb(lyrics ? 0xFFFFFF : 0x2563EB));
        if (lyricsTabBtn_) lyricsTabBtn_->setBackground(
            Color::fromRgb(lyrics ? 0x2563EB : 0xFFFFFF));
        if (lyricsTabBtn_) lyricsTabBtn_->setForeground(
            Color::fromRgb(lyrics ? 0xFFFFFF : 0x1F1F1F));
        if (introTabBtn_) introTabBtn_->setForeground(
            Color::fromRgb(lyrics ? 0x1F1F1F : 0xFFFFFF));
        if (!lyrics) RenderIntro();
        else RenderLyrics();
    }

    /** 介绍 Tab：封面 + 信息 + 播放/上一首/下一首 */
    void RenderIntro() {
        body_->clear();
        lyricLines_.clear();

        // 封面（异步下载缓存）
        auto hero = std::make_shared<StackPanel>();
        hero->setOrientation(Orientation::Horizontal);
        hero->setSpacing(16);
        auto cover = std::make_shared<Border>();
        cover->setWidth(170);
        cover->setHeight(170);
        cover->setCornerRadius(10.0f);
        cover->setBackground(Color::fromRgb(0xE5E7EB));
        cover->setClipToBounds(true);
        if (item_.hasPoster) {
            ShellCtx::RunAsync([this, cover, id = item_.id] {
                lrd::LinasApi api(ctx_.baseUrl);
                api.setToken(ctx_.token);
                std::string ticket, e;
                ticket = CachedApiTicket(api);
                const std::string file = MusicCoverFile(api, ticket, id);
                if (file.empty()) return;
                xamlui::Dispatcher::instance().beginInvoke([cover, file] {
                    auto img = std::make_shared<Image>();
                    img->setWidth(170);
                    img->setHeight(170);
                    img->setStretch(Stretch::UniformToFill);
                    img->loadFromFile(file);
                    cover->setChild(std::static_pointer_cast<Element>(img));
                });
            }, [] {});
        } else {
            auto note = MakeText("♪", 42, Color::fromRgb(0x9CA3AF));
            note->setHorizontalAlignment(HorizontalAlignment::Center);
            note->setVerticalAlignment(VerticalAlignment::Center);
            cover->setChild(std::static_pointer_cast<Element>(note));
        }
        hero->add(std::static_pointer_cast<Element>(cover));

        auto info = std::make_shared<StackPanel>();
        info->setOrientation(Orientation::Vertical);
        info->setSpacing(6);
        info->add(std::static_pointer_cast<Element>(
            MakeText(item_.title.empty() ? "曲目 " + std::to_string(item_.id)
                                          : item_.title, 20)));
        info->add(std::static_pointer_cast<Element>(MakeMuted(
            item_.artist.empty() ? "未知歌手" : item_.artist, 13)));
        if (!item_.album.empty())
            info->add(std::static_pointer_cast<Element>(
                MakeMuted("专辑：" + item_.album, 12)));
        if (item_.trackNo > 0)
            info->add(std::static_pointer_cast<Element>(
                MakeMuted("曲目：" + std::to_string(item_.trackNo), 12)));
        if (item_.durationMs > 0)
            info->add(std::static_pointer_cast<Element>(
                MakeMuted("时长：" + FmtMs(item_.durationMs), 12)));
        if (item_.size > 0) {
            char sizeText[32];
            std::snprintf(sizeText, sizeof(sizeText), "%.1f MB",
                          static_cast<double>(item_.size) / (1024.0 * 1024.0));
            info->add(std::static_pointer_cast<Element>(
                MakeMuted(std::string("大小：") + sizeText, 12)));
        }
        auto actions = std::make_shared<StackPanel>();
        actions->setOrientation(Orientation::Horizontal);
        actions->setSpacing(8);
        const std::string baseUrl = ctx_.baseUrl;
        const std::string token = ctx_.token;
        actions->add(std::static_pointer_cast<Element>(MakeBtn(
            "▶ 播放", [baseUrl, token, this] {
                if (Audio()->itemId == item_.id) {
                    AudioToggle();
                } else {
                    AudioPlayItem(baseUrl, token, item_, queue_, index_);
                }
            })));
        actions->add(std::static_pointer_cast<Element>(MakeBtn(
            "上一首", [baseUrl, token] { AudioPrev(baseUrl, token); })));
        actions->add(std::static_pointer_cast<Element>(MakeBtn(
            "下一首", [baseUrl, token] { AudioNext(baseUrl, token, false); })));
        info->add(std::static_pointer_cast<Element>(actions));
        hero->add(std::static_pointer_cast<Element>(info));
        body_->add(std::static_pointer_cast<Element>(hero));
    }

    /** 歌词 Tab：LRC 解析 + 跟唱高亮 + 刮削 */
    void RenderLyrics() {
        body_->clear();
        lyricLines_.clear();
        lyricsWrap_ = std::make_shared<StackPanel>();
        lyricsWrap_->setOrientation(Orientation::Vertical);
        lyricsWrap_->setSpacing(4);
        auto box = std::make_shared<ScrollViewer>();
        box->setVerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        box->setMaxHeight(430.0f);
        box->setContent(std::static_pointer_cast<Element>(lyricsWrap_));
        body_->add(std::static_pointer_cast<Element>(box));

        auto actions = std::make_shared<StackPanel>();
        actions->setOrientation(Orientation::Horizontal);
        actions->setSpacing(10);
        lyricSrc_ = std::make_shared<TextBlock>("");
        lyricSrc_->setFontSize(11);
        actions->add(std::static_pointer_cast<Element>(MakeBtn(
            "刮削歌词", [baseUrl = ctx_.baseUrl, token = ctx_.token, id = item_.id,
                         this]() {
                auto result = std::make_shared<lrd::LinasApi::LyricsScrape>();
                ShellCtx::RunAsync([baseUrl, token, id, result] {
                    lrd::LinasApi api(baseUrl);
                    api.setToken(token);
                    std::string e;
                    api.lyricsScrape(id, *result, e);
                }, [this, result] {
                    if (result->lyrics.empty()) {
                        if (lyricSrc_)
                            lyricSrc_->setText("未找到歌词（或网络不可用）");
                        return;
                    }
                    ShowLyrics(result->lyrics, result->source);
                });
            })));
        actions->add(std::static_pointer_cast<Element>(lyricSrc_));
        body_->add(std::static_pointer_cast<Element>(actions));

        lyricAid_ = item_.id;
        lyricLines_.clear();
        // 定时器：高亮当前行
        if (!timer_) {
            timer_ = xamlui::Dispatcher::instance().createTimer(
                std::chrono::milliseconds(300));
            timer_->Tick += [this](Object&, EventArgs&) { Tick(); };
            timer_->start();
        }
        ShellCtx::RunAsync(
            [baseUrl = ctx_.baseUrl, token = ctx_.token, id = item_.id, this] {
                lrd::LinasApi api(baseUrl);
                api.setToken(token);
                std::string lyrics, source, e;
                api.audioLyrics(id, lyrics, source, e);
                xamlui::Dispatcher::instance().beginInvoke(
                    [this, lyrics, source] { ShowLyrics(lyrics, source); });
            }, [] {});
    }

    void ShowLyrics(const std::string& lyrics, const std::string& source) {
        if (!lyricsWrap_) return;
        lyricLines_.clear();
        lyricsWrap_->clear();
        if (lyricSrc_) {
            const std::string srcLabel =
                source == "netease" ? "来源：网易云"
                : source == "file"  ? "来源：同名 .lrc 文件"
                : source == "manual"? "来源：手动导入"
                                    : "";
            lyricSrc_->setText(srcLabel);
        }
        const std::vector<LrcLine> lines = ParseLrc(lyrics);
        if (lines.empty()) {
            lyricsWrap_->add(std::static_pointer_cast<Element>(MakeMuted(
                "暂无歌词。点击下方「刮削歌词」从网易云音乐获取。", 12)));
            return;
        }
        const std::string baseUrl = ctx_.baseUrl;
        const std::string token = ctx_.token;
        for (const auto& line : lines) {
            auto label = std::make_shared<TextBlock>(line.text);
            label->setFontSize(14);
            label->setForeground(Color::fromRgb(0x6B7280));
            auto weak = std::weak_ptr<TextBlock>(label);
            lyricLines_.push_back({line.t, weak});
            const double t = line.t;
            label->MouseDown += [this, t, baseUrl, token](Object&, MouseEventArgs&) {
                auto* audio = Audio();
                if (audio->itemId != item_.id || !audio->player) {
                    AudioPlayItem(baseUrl, token, item_, queue_, index_);
                }
                if (audio->player) audio->player->Seek(static_cast<long long>(t * 1000));
                if (!audio->playing) {
                    audio->player->Play();
                    audio->playing = true;
                }
            };
            lyricsWrap_->add(std::static_pointer_cast<Element>(label));
        }
        lyricAid_ = item_.id;
        lyricsWrap_->setVisibility(Visibility::Visible);
    }

    /** 300ms 心跳：歌词高亮 + 播完自动下一首 */
    void Tick() {
        auto* audio = Audio();
        if (!audio->player) return;
        if (audio->player->Failed()) {
            LRE("music: 音频播放失败 %s", audio->player->Error().c_str());
            audio->playing = false;
            return;
        }
        if (lyricAid_ == audio->itemId && !lyricLines_.empty() && lyricsWrap_) {
            const double t = audio->player->PositionMs() / 1000.0;
            int active = -1;
            for (size_t i = 0; i < lyricLines_.size(); ++i) {
                if (lyricLines_[i].first <= t) active = static_cast<int>(i);
                else break;
            }
            for (size_t i = 0; i < lyricLines_.size(); ++i) {
                auto line = lyricLines_[i].second.lock();
                if (!line) continue;
                const bool isActive = static_cast<int>(i) == active;
                line->setForeground(isActive ? Color::fromRgb(0x2563EB)
                                             : Color::fromRgb(0x6B7280));
            }
        }
        if (audio->player->Ended() && audio->itemId != 0) {
            // 自动连播由 MusicPage 的心跳统一处理；弹框只同步歌词高亮
        }
        if (audio->itemId != 0) {
            const long long pos = audio->player->PositionMs();
            if (audio->playing &&
                std::abs(pos - audio->item.positionMs) > 8000) {
                audio->item.positionMs = pos;
                AudioReport(audio->itemId, pos, audio->player->DurationMs(), false,
                            ctx_.baseUrl, ctx_.token);
            }
        }
    }
};

}  // namespace

/** 音乐库页面（贴 web renderMusic：路径/专辑/歌手分组 + 迷你播放条） */
class MusicPage : public std::enable_shared_from_this<MusicPage> {
public:
    explicit MusicPage(ShellCtx& ctx) : ctx_(ctx) {}

    static std::shared_ptr<MusicPage>& Slot() {
        static std::shared_ptr<MusicPage> page;
        return page;
    }

    void Build() {
        auto page = std::make_shared<StackPanel>();
        page->setOrientation(Orientation::Vertical);
        page->setSpacing(12);
        page->setMargin(Thickness(24.0f));

        auto toolbar = std::make_shared<StackPanel>();
        toolbar->setOrientation(Orientation::Horizontal);
        toolbar->setSpacing(8);
        toolbar->add(std::static_pointer_cast<Element>(MakeBtn("重新扫描", [this] {
            ShellCtx::RunAsync([this] {
                lrd::LinasApi api = ctx_.api();
                std::string e;
                api.videoRescan(e);
            }, [] {});
        })));
        toolbar->add(std::static_pointer_cast<Element>(MakeMuted("分组：", 12)));
        auto byBox = std::make_shared<ComboBox>();
        byBox->setWidth(110);
        for (const char* s : {"按路径", "按专辑", "按歌手"}) byBox->addItem(s);
        byBox->setSelectedIndex(by_ == "album" ? 1 : (by_ == "artist" ? 2 : 0));
        byBox->SelectionChanged += [this, byBox](Object&, EventArgs&) {
            const int index = byBox->selectedIndex();
            by_ = index == 1 ? "album" : (index == 2 ? "artist" : "path");
            key_.clear();
            name_.clear();
            path_.clear();
            q_.clear();
            if (qBox_) qBox_->setText("");
            Reload();
        };
        toolbar->add(std::static_pointer_cast<Element>(byBox));
        qBox_ = std::make_shared<TextBox>();
        qBox_->setWidth(240);
        qBox_->setPlaceholderText("搜索歌名/歌手/专辑");
        qBox_->setText(q_);
        qBox_->KeyDown += [this](Object&, KeyEventArgs& e) {
            if (e.key() == xamlui::Key::Return) {
                q_ = qBox_->text();
                Reload();
            }
        };
        toolbar->add(std::static_pointer_cast<Element>(qBox_));
        backBtn_ = MakeBtn("返回", [this] {
            if (!key_.empty()) {
                key_.clear();
                name_.clear();
            } else {
                path_.clear();
            }
            q_.clear();
            if (qBox_) qBox_->setText("");
            Reload();
        });
        backBtn_->setVisibility(
            (!key_.empty() || !path_.empty()) ? Visibility::Visible
                                              : Visibility::Collapsed);
        toolbar->add(std::static_pointer_cast<Element>(backBtn_));

        // 迷你播放条（全局播放器状态，贴 web apBar）
        apBar_ = std::make_shared<Border>();
        apBar_->setBackground(Color::fromRgb(0x1B1E27));
        apBar_->setCornerRadius(10.0f);
        apBar_->setPadding(Thickness(10.0f, 6.0f, 14.0f, 6.0f));
        auto apRow = std::make_shared<StackPanel>();
        apRow->setOrientation(Orientation::Horizontal);
        apRow->setSpacing(10);
        apToggleBtn_ = MakeBtn("▶", [this] { AudioToggle(); });
        apToggleBtn_->setWidth(36);
        apRow->add(std::static_pointer_cast<Element>(apToggleBtn_));
        auto metaBtn = std::make_shared<Button>();
        metaBtn->setBackground(Color::fromRgb(0x1B1E27));
        metaBtn->setHorizontalAlignment(HorizontalAlignment::Stretch);
        auto metaPanel = std::make_shared<StackPanel>();
        metaPanel->setOrientation(Orientation::Vertical);
        apTitle_ = std::make_shared<TextBlock>("");
        apTitle_->setFontSize(13);
        apTitle_->setForeground(Color::fromRgb(0xFFFFFF));
        apArtist_ = std::make_shared<TextBlock>("");
        apArtist_->setFontSize(11);
        apArtist_->setForeground(Color::fromRgb(0x9CA3AF));
        metaPanel->add(std::static_pointer_cast<Element>(apTitle_));
        metaPanel->add(std::static_pointer_cast<Element>(apArtist_));
        metaBtn->setContent(std::static_pointer_cast<Object>(metaPanel));
        metaBtn->setPadding(Thickness(8.0f, 2.0f, 8.0f, 2.0f));
        metaBtn->Click += [this](Object&, EventArgs&) {
            auto* audio = Audio();
            if (audio->itemId != 0) {
                std::vector<lrd::LinasApi::AudioItem> queue = audio->queue;
                const long long id = audio->itemId;
                const int index = audio->index;
                OpenAudioModal(id, std::move(queue), index);
            }
        };
        apRow->add(std::static_pointer_cast<Element>(metaBtn));
        apBar_->setChild(std::static_pointer_cast<Element>(apRow));
        apBar_->setVisibility(Visibility::Collapsed);
        page->add(std::static_pointer_cast<Element>(toolbar));
        page->add(std::static_pointer_cast<Element>(apBar_));

        body_ = std::make_shared<StackPanel>();
        body_->setOrientation(Orientation::Vertical);
        body_->setSpacing(10);
        page->add(std::static_pointer_cast<Element>(body_));
        ctx_.content->setContent(std::static_pointer_cast<Element>(page));

        RefreshMiniBar();
        Reload();

        if (timer_) {
            timer_->stop();
            timer_ = nullptr;
        }
        timer_ = xamlui::Dispatcher::instance().createTimer(
            std::chrono::milliseconds(400));
        std::weak_ptr<MusicPage> weak = shared_from_this();
        timer_->Tick += [weak](Object&, EventArgs&) {
            auto self = weak.lock();
            if (!self) return;
            self->Tick();
        };
        timer_->start();
    }

    void Tick() {
        RefreshMiniBar();
        auto* audio = Audio();
        if (!audio->player) return;
        if (audio->player->Ended() && audio->itemId != 0) {
            AudioReport(audio->itemId, audio->player->DurationMs(),
                        audio->player->DurationMs(), true, ctx_.baseUrl, ctx_.token);
            AudioNext(ctx_.baseUrl, ctx_.token, true);
        }
        for (auto& row : rowHighlights_) {
            auto border = row.second.lock();
            if (!border) continue;
            const bool playingRow = audio->itemId == row.first && audio->playing;
            border->setBackground(playingRow ? Color::fromRgb(0xE8F0FE)
                                             : Color::fromRgb(0xFFFFFF));
        }
    }

    void RefreshMiniBar() {
        auto* audio = Audio();
        if (audio->itemId == 0) {
            apBar_->setVisibility(Visibility::Collapsed);
            return;
        }
        apBar_->setVisibility(Visibility::Visible);
        apToggleBtn_->setContent(
            std::make_shared<String>(audio->playing ? "⏸" : "▶"));
        apTitle_->setText(audio->item.title.empty()
                              ? "曲目 " + std::to_string(audio->itemId)
                              : audio->item.title);
        apArtist_->setText(audio->item.artist);
    }

private:
    ShellCtx& ctx_;
    std::string by_ = "path";
    std::string key_, name_, q_, path_;
    std::shared_ptr<StackPanel> body_;
    std::shared_ptr<Border> apBar_;
    std::shared_ptr<Button> apToggleBtn_;
    std::shared_ptr<TextBlock> apTitle_;
    std::shared_ptr<TextBlock> apArtist_;
    std::shared_ptr<Button> backBtn_;
    std::shared_ptr<TextBox> qBox_;
    std::shared_ptr<DispatcherQueueTimer> timer_;
    std::vector<std::pair<long long, std::weak_ptr<Border>>> rowHighlights_;

    void Reload() {
        if (!body_) return;
        body_->clear();
        rowHighlights_.clear();
        const bool hasSearch = !q_.empty() && key_.empty();
        backBtn_->setVisibility(
            (!key_.empty() || !path_.empty() || hasSearch)
                ? Visibility::Visible
                : Visibility::Collapsed);
        backBtn_->setContent(std::make_shared<String>(
            !key_.empty() ? "返回列表" : (hasSearch ? "清除搜索" : "返回路径")));
        body_->add(std::static_pointer_cast<Element>(MakeMuted("加载中…", 12)));
        const std::string baseUrl = ctx_.baseUrl;
        const std::string token = ctx_.token;
        const std::string by = by_, key = key_, name = name_, q = q_, path = path_;
        ShellCtx::RunAsync(
            [this, baseUrl, token, by, key, name, q, path] {
                lrd::LinasApi api(baseUrl);
                api.setToken(token);
                if (!key.empty() || !path.empty()) {
                    std::string query = "kind=audio&limit=500";
                    if (!key.empty()) {
                        if (by == "artist") query += "&artist=" + UrlEnc(key);
                        else query += "&album=" + UrlEnc(key);
                    }
                    if (!path.empty()) query += "&root=" + UrlEnc(path);
                    if (!q.empty()) query += "&q=" + UrlEnc(q);
                    std::vector<lrd::LinasApi::AudioItem> tracks;
                    std::string e;
                    api.audioList(query, tracks, e);
                    xamlui::Dispatcher::instance().beginInvoke(
                        [this, tracks, key, name, path] {
                            RenderTracks(tracks, key, name, path);
                        });
                    return;
                }
                if (!q.empty()) {
                    std::string query = "kind=audio&limit=500&q=" + UrlEnc(q);
                    if (!path.empty()) query += "&root=" + UrlEnc(path);
                    std::vector<lrd::LinasApi::AudioItem> tracks;
                    std::string e;
                    api.audioList(query, tracks, e);
                    xamlui::Dispatcher::instance().beginInvoke(
                        [this, tracks, q, path] {
                            RenderTracks(tracks, "", "", path, q);
                        });
                    return;
                }
                if (by == "path") {
                    std::vector<lrd::LinasApi::AudioPath> paths;
                    std::string e;
                    api.audioPaths(paths, e);
                    xamlui::Dispatcher::instance().beginInvoke([this, paths] {
                        RenderPaths(paths);
                    });
                    return;
                }
                std::vector<lrd::LinasApi::AudioAlbum> groups;
                std::string e;
                api.audioAlbums(by, path, groups, e);
                xamlui::Dispatcher::instance().beginInvoke([this, groups] {
                    RenderGroups(groups);
                });
            },
            [] {});
    }

    static std::string BaseName(std::string path) {
        const size_t pos = path.find_last_of("/\\");
        return pos == std::string::npos ? path : path.substr(pos + 1);
    }

    void RenderTracks(const std::vector<lrd::LinasApi::AudioItem>& tracks,
                      const std::string& key, const std::string& name,
                      const std::string& path, const std::string& search = "") {
        body_->clear();
        std::string title = !search.empty()
                                ? "搜索：" + search
                                : (!key.empty() ? (!name.empty() ? name : key)
                                                : (!path.empty() ? BaseName(path) : ""));
        if (tracks.empty()) {
            body_->add(std::static_pointer_cast<Element>(MakeMuted(
                !search.empty() ? "没有匹配"
                                : (key.empty() ? "该路径下没有曲目" : "没有曲目"), 12)));
            return;
        }
        auto head = std::make_shared<Grid>();
        head->columns({GridLength::Auto, GridLength::Auto});
        head->setColumnSpacing(8);
        auto headTitle = MakeText(title, 20);
        headTitle->setVerticalAlignment(VerticalAlignment::Center);
        Grid::setColumn(headTitle.get(), 0);
        head->add(std::static_pointer_cast<Element>(headTitle));
        auto headCount = MakeText("（" + std::to_string(tracks.size()) + " 首）", 12,
                                  Color::fromRgb(0x8A8A8A));
        headCount->setVerticalAlignment(VerticalAlignment::Bottom);
        headCount->setMargin(Thickness(0.0f, 0.0f, 0.0f, 4.0f));
        Grid::setColumn(headCount.get(), 1);
        head->add(std::static_pointer_cast<Element>(headCount));
        body_->add(std::static_pointer_cast<Element>(head));

        const std::string baseUrl = ctx_.baseUrl;
        const std::string token = ctx_.token;
        int rowIndex = 0;
        for (const auto& track : tracks) {
            auto row = std::make_shared<Border>();
            row->setBackground(Color::fromRgb(0xFFFFFF));
            row->setCornerRadius(6.0f);
            row->setPadding(Thickness(10.0f, 6.0f, 10.0f, 6.0f));
            row->setMargin(Thickness(0.0f, 0.0f, 0.0f, 4.0f));
            auto grid = std::make_shared<Grid>();
            grid->columns({GridLength::Auto, GridLength::Star(1), GridLength::Auto,
                           GridLength::Auto});
            grid->setColumnSpacing(10);

            auto idxPanel = std::make_shared<StackPanel>();
            idxPanel->setOrientation(Orientation::Horizontal);
            idxPanel->setSpacing(6);
            const long long trackId = track.id;
            idxPanel->add(std::static_pointer_cast<Element>(MakeBtn(
                "▶", [baseUrl, token, track, tracks, rowIndex] {
                    AudioPlayItem(baseUrl, token, track, tracks, rowIndex);
                })));
            idxPanel->add(std::static_pointer_cast<Element>(MakeText(
                track.trackNo > 0
                    ? (track.trackNo < 10 ? "0" + std::to_string(track.trackNo)
                                          : std::to_string(track.trackNo))
                    : "—",
                12, Color::fromRgb(0x9CA3AF))));
            Grid::setColumn(idxPanel.get(), 0);
            grid->add(std::static_pointer_cast<Element>(idxPanel));

            auto main = std::make_shared<StackPanel>();
            main->setOrientation(Orientation::Vertical);
            main->add(std::static_pointer_cast<Element>(MakeText(
                track.title.empty() ? "曲目" : track.title, 13)));
            std::string sub = track.artist;
            if (!track.album.empty())
                sub += sub.empty() ? track.album : " · " + track.album;
            if (!sub.empty())
                main->add(std::static_pointer_cast<Element>(MakeMuted(sub, 11)));
            Grid::setColumn(main.get(), 1);
            grid->add(std::static_pointer_cast<Element>(main));

            if (track.durationMs > 0) {
                auto dur = MakeText(FmtMs(track.durationMs), 12,
                                    Color::fromRgb(0x9CA3AF));
                Grid::setColumn(dur.get(), 2);
                grid->add(std::static_pointer_cast<Element>(dur));
            }
            if (track.watched) {
                auto badge = std::make_shared<Border>();
                badge->setBackground(Color::fromRgb(0x374151));
                badge->setCornerRadius(4.0f);
                badge->setPadding(Thickness(6.0f, 2.0f, 6.0f, 2.0f));
                badge->setChild(std::static_pointer_cast<Element>(
                    MakeText("已听", 10, Color::fromRgb(0xFFFFFF))));
                Grid::setColumn(badge.get(), 3);
                grid->add(std::static_pointer_cast<Element>(badge));
            }

            row->setChild(std::static_pointer_cast<Element>(grid));
            row->MouseDown += [this, track, tracks, rowIndex](Object&,
                                                              MouseEventArgs&) {
                OpenAudioModal(track.id, tracks, rowIndex);
            };
            rowHighlights_.push_back({trackId, row});
            body_->add(std::static_pointer_cast<Element>(row));
            ++rowIndex;
        }
    }

    void RenderPaths(const std::vector<lrd::LinasApi::AudioPath>& paths) {
        body_->clear();
        if (paths.empty()) {
            body_->add(std::static_pointer_cast<Element>(
                MakeMuted("暂无可见音乐路径", 12)));
            return;
        }
        auto grid = std::make_shared<Grid>();
        constexpr int kCols = 4;
        const int rows = static_cast<int>((paths.size() + kCols - 1) / kCols);
        for (int c = 0; c < kCols; ++c)
            grid->columnDefinitions().push_back({GridLength::Pixel(230)});
        for (int r = 0; r < rows; ++r)
            grid->rowDefinitions().push_back({GridLength::Pixel(170)});
        grid->setColumnSpacing(10);
        grid->setRowSpacing(10);
        int cell = 0;
        for (const auto& p : paths) {
            auto card = std::make_shared<StackPanel>();
            card->setOrientation(Orientation::Vertical);
            card->setSpacing(4);
            auto frame = std::make_shared<Border>();
            frame->setWidth(220);
            frame->setHeight(100);
            frame->setCornerRadius(10.0f);
            frame->setBackground(Color::fromRgb(0xF3F4F6));
            auto note = MakeText("♪", 34, Color::fromRgb(0x9CA3AF));
            note->setHorizontalAlignment(HorizontalAlignment::Center);
            note->setVerticalAlignment(VerticalAlignment::Center);
            frame->setChild(std::static_pointer_cast<Element>(note));
            card->add(std::static_pointer_cast<Element>(frame));
            card->add(std::static_pointer_cast<Element>(MakeText(BaseName(p.path), 13)));
            card->add(std::static_pointer_cast<Element>(MakeMuted(p.path, 10)));
            card->add(std::static_pointer_cast<Element>(MakeMuted(
                std::to_string(p.count) + " 首", 10)));
            card->MouseDown += [this, p](Object&, MouseEventArgs&) {
                path_ = p.path;
                key_.clear();
                name_.clear();
                q_.clear();
                if (qBox_) qBox_->setText("");
                Reload();
            };
            Grid::setColumn(card.get(), cell % kCols);
            Grid::setRow(card.get(), cell / kCols);
            grid->add(std::static_pointer_cast<Element>(card));
            ++cell;
        }
        body_->add(std::static_pointer_cast<Element>(grid));
    }

    void RenderGroups(const std::vector<lrd::LinasApi::AudioAlbum>& groups) {
        body_->clear();
        if (groups.empty()) {
            body_->add(std::static_pointer_cast<Element>(MakeMuted(
                ctx_.role == "admin"
                    ? "音乐库为空。请在「设置 → 音乐」中完善库路径并保存。"
                    : "音乐库为空。请联系管理员配置音乐库路径。",
                12)));
            return;
        }
        auto grid = std::make_shared<Grid>();
        constexpr int kCols = 4;
        const int rows = static_cast<int>((groups.size() + kCols - 1) / kCols);
        for (int c = 0; c < kCols; ++c)
            grid->columnDefinitions().push_back({GridLength::Pixel(200)});
        for (int r = 0; r < rows; ++r)
            grid->rowDefinitions().push_back({GridLength::Pixel(250)});
        grid->setColumnSpacing(10);
        grid->setRowSpacing(10);
        int cell = 0;
        for (const auto& group : groups) {
            auto card = std::make_shared<StackPanel>();
            card->setOrientation(Orientation::Vertical);
            card->setSpacing(4);
            auto frame = std::make_shared<Border>();
            frame->setWidth(190);
            frame->setHeight(190);
            frame->setCornerRadius(10.0f);
            frame->setBackground(Color::fromRgb(0xF3F4F6));
            frame->setClipToBounds(true);
            if (group.coverId > 0) {
                const long long coverId = group.coverId;
                ShellCtx::RunAsync([this, frame, coverId] {
                    lrd::LinasApi api(ctx_.baseUrl);
                    api.setToken(ctx_.token);
                    std::string ticket, e;
                    ticket = CachedApiTicket(api);
                    const std::string file = MusicCoverFile(api, ticket, coverId);
                    if (file.empty()) return;
                    xamlui::Dispatcher::instance().beginInvoke([frame, file] {
                        auto img = std::make_shared<Image>();
                        img->setWidth(190);
                        img->setHeight(190);
                        img->setStretch(Stretch::UniformToFill);
                        img->loadFromFile(file);
                        frame->setChild(std::static_pointer_cast<Element>(img));
                    });
                }, [] {});
            } else {
                auto note = MakeText("♪", 44, Color::fromRgb(0x9CA3AF));
                note->setHorizontalAlignment(HorizontalAlignment::Center);
                note->setVerticalAlignment(VerticalAlignment::Center);
                frame->setChild(std::static_pointer_cast<Element>(note));
            }
            card->add(std::static_pointer_cast<Element>(frame));
            card->add(std::static_pointer_cast<Element>(MakeText(group.name, 13)));
            if (by_ == "album" && !group.artist.empty())
                card->add(std::static_pointer_cast<Element>(
                    MakeMuted(group.artist, 11)));
            card->add(std::static_pointer_cast<Element>(MakeMuted(
                std::to_string(group.trackCount) + " 首", 11)));
            card->MouseDown += [this, group](Object&, MouseEventArgs&) {
                key_ = group.key;
                name_ = group.name;
                path_.clear();
                q_.clear();
                if (qBox_) qBox_->setText("");
                Reload();
            };
            Grid::setColumn(card.get(), cell % kCols);
            Grid::setRow(card.get(), cell / kCols);
            grid->add(std::static_pointer_cast<Element>(card));
            ++cell;
        }
        body_->add(std::static_pointer_cast<Element>(grid));
    }

    void OpenAudioModal(long long id,
                        std::vector<lrd::LinasApi::AudioItem> queue, int index) {
        audioModal_ = std::make_shared<AudioDetailModal>(ctx_, id, std::move(queue),
                                                          index);
    }

    std::shared_ptr<AudioDetailModal> audioModal_;
};

void ShowMusic(ShellCtx& ctx) {
    auto& slot = MusicPage::Slot();
    if (!slot) slot = std::make_shared<MusicPage>(ctx);
    slot->Build();
}

// ---------- 下载页辅助 ----------

std::string DlStatusText(const std::string& s) {
    if (s == "queued") return "排队中";
    if (s == "fetching_metadata") return "解析元数据";
    if (s == "downloading") return "下载中";
    if (s == "paused") return "已暂停";
    if (s == "moving") return "落位中";
    if (s == "done") return "已完成";
    if (s == "failed") return "失败";
    if (s == "cancelled") return "已取消";
    return s.empty() ? "-" : s;
}

Color DlStatusColor(const std::string& s) {
    if (s == "downloading" || s == "moving" || s == "fetching_metadata")
        return Color::fromRgb(0x2563EB);
    if (s == "done") return Color::fromRgb(0x16A34A);
    if (s == "failed") return Color::fromRgb(0xD93025);
    if (s == "paused") return Color::fromRgb(0xD97706);
    return Color::fromRgb(0x5F6368);
}

bool DlActive(const std::string& s) {
    return s == "queued" || s == "fetching_metadata" || s == "downloading" ||
           s == "moving";
}

double DlPct(const lrd::LinasApi::DownloadTask& t) {
    if (t.totalBytes > 0) {
        if (t.downloadedBytes >= t.totalBytes) return 100.0;
        if (t.downloadedBytes <= 0) return 0.0;
        return std::floor(static_cast<double>(t.downloadedBytes) * 1000.0 /
                          static_cast<double>(t.totalBytes)) / 10.0;
    }
    const double p = t.progress / 10.0;
    return std::min(100.0, std::max(0.0, p));
}

std::string DlPctText(double pct) {
    if (pct >= 100.0) return "100%";
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f%%", pct);
    return buf;
}

std::string DlLower(std::string s) {
    for (char& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string DlFmtTime(long long ts) {
    if (ts <= 0) return "-";
    if (ts > 100000000000LL) ts /= 1000;   // 毫秒
    return TimeStr(ts);
}

std::string DlFmtEta(long long sec) {
    if (sec < 0) return "-";
    if (sec < 60) return std::to_string(sec) + " 秒";
    if (sec < 3600)
        return std::to_string(sec / 60) + " 分 " + std::to_string(sec % 60) + " 秒";
    return std::to_string(sec / 3600) + " 小时 " +
           std::to_string((sec % 3600) / 60) + " 分";
}

std::string DlBase64(const std::vector<std::uint8_t>& data) {
    static const char* kTab =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((data.size() + 2) / 3) * 4);
    for (size_t i = 0; i < data.size(); i += 3) {
        const std::uint32_t a = data[i];
        const std::uint32_t b = i + 1 < data.size() ? data[i + 1] : 0;
        const std::uint32_t c = i + 2 < data.size() ? data[i + 2] : 0;
        const std::uint32_t v = (a << 16) | (b << 8) | c;
        out.push_back(kTab[(v >> 18) & 63]);
        out.push_back(kTab[(v >> 12) & 63]);
        out.push_back(i + 1 < data.size() ? kTab[(v >> 6) & 63] : '=');
        out.push_back(i + 2 < data.size() ? kTab[v & 63] : '=');
    }
    return out;
}

bool DlReadFile(const std::string& path, std::vector<std::uint8_t>& out) {
    std::FILE* f = lrd::OpenFileUtf8(path, "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (n <= 0 || n > 16 * 1024 * 1024) {
        std::fclose(f);
        return false;
    }
    out.resize(static_cast<size_t>(n));
    const size_t got = std::fread(out.data(), 1, out.size(), f);
    std::fclose(f);
    out.resize(got);
    return got > 0;
}

std::string DlJsonStr(cJSON* item, const char* key) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(item, key);
    return (cJSON_IsString(v) && v->valuestring) ? std::string(v->valuestring)
                                                  : std::string();
}

long long DlJsonInt(cJSON* item, const char* key) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(item, key);
    return cJSON_IsNumber(v) ? static_cast<long long>(v->valuedouble) : 0;
}

bool DlJsonBool(cJSON* item, const char* key) {
    return cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, key));
}

/** BT 下载页（对齐 web：工具栏/筛选搜索/批量操作/任务表/详情区/新建下载弹窗） */
class DownloadsPage : public std::enable_shared_from_this<DownloadsPage> {
public:
    explicit DownloadsPage(ShellCtx& ctx) : ctx_(ctx) {}

    static std::shared_ptr<DownloadsPage> GetOrCreate(ShellCtx& ctx) {
        auto page = std::static_pointer_cast<DownloadsPage>(ctx.downloadsKeep);
        if (!page) {
            page = std::make_shared<DownloadsPage>(ctx);
            ctx.downloadsKeep = page;
        }
        return page;
    }

    std::shared_ptr<Element> Build() {
        admin_ = (ctx_.role == "admin");
        if (timer_) {
            timer_->stop();
            timer_ = nullptr;
        }
        CloseDlModal();
        CloseTrackersModal();
        detailId_.clear();
        detailTab_ = "general";
        detailDragging_ = false;
        selected_.clear();
        tasks_.clear();
        rowOrder_.clear();
        rowWidgets_.clear();

        if (auto sc = ctx_.content) {
            sc->setVerticalScrollBarVisibility(ScrollBarVisibility::Disabled);
            sc->setHorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
        }
        auto page = std::make_shared<Grid>();
        page->rows({GridLength::Auto, GridLength::Star(1), GridLength::Auto});
        page->setMargin(Thickness(24.0f));
        root_ = page;
        scroll_ = ctx_.content;

        // ---- 工具栏（两行，适配窄窗口）----
        auto bar = std::make_shared<Grid>();
        bar->columns({GridLength::Auto, GridLength::Auto, GridLength::Star(1),
                      GridLength::Auto});
        bar->setColumnSpacing(8.0f);
        newBtn_ = MakeBtn("＋ 新建下载", [self = shared_from_this()] { self->OpenDlModal(); });
        newBtn_->setBackground(Color::fromRgb(0x2563EB));
        newBtn_->setForeground(Color::fromRgb(0xFFFFFF));
        newBtn_->setBorderThickness(Thickness(0.0f));
        newBtn_->setCornerRadius(8.0f);
        newBtn_->setHeight(34);
        newBtn_->setPadding(Thickness(12.0f, 4.0f, 12.0f, 4.0f));
        Grid::setColumn(newBtn_.get(), 0);
        bar->add(std::static_pointer_cast<Element>(newBtn_));

        statusBox_ = std::make_shared<ComboBox>();
        statusBox_->setWidth(118);
        statusBox_->setHeight(34);
        for (const char* s : {"全部状态", "排队中", "解析元数据", "下载中", "已暂停",
                              "落位中", "已完成", "失败", "已取消"})
            statusBox_->addItem(s);
        statusBox_->setSelectedIndex(0);
        statusBox_->SelectionChanged += [this](Object&, EventArgs&) {
            statusFilter_ = std::max(0, statusBox_->selectedIndex());
            RenderTasks();
        };
        Grid::setColumn(statusBox_.get(), 1);
        bar->add(std::static_pointer_cast<Element>(statusBox_));

        searchBox_ = std::make_shared<TextBox>();
        searchBox_->setPlaceholderText("搜索任务名…");
        searchBox_->setHeight(34);
        searchBox_->setHorizontalAlignment(HorizontalAlignment::Stretch);
        searchBox_->addHandler(TextBox::TextChangedEvent(),
                               [this](Element*, RoutedEventArgs&) {
                                   const std::string q = DlLower(searchBox_->text());
                                   if (q == search_) return;
                                   search_ = q;
                                   RenderTasks();
                               });
        Grid::setColumn(searchBox_.get(), 2);
        bar->add(std::static_pointer_cast<Element>(searchBox_));

        statsText_ = MakeMuted("", 11);
        statsText_->setVerticalAlignment(VerticalAlignment::Center);
        statsText_->setTextWrapping(render::TextWrapping::NoWrap);
        Grid::setColumn(statsText_.get(), 3);
        bar->add(std::static_pointer_cast<Element>(statsText_));

        auto bar2 = std::make_shared<StackPanel>();
        bar2->setOrientation(Orientation::Horizontal);
        bar2->setSpacing(8.0f);
        portBtn_ = MakePlainBtn("端口检测", [self = shared_from_this()] {
            self->RunPortTest();
        });
        bar2->add(std::static_pointer_cast<Element>(portBtn_));
        trackersBtn_ = MakePlainBtn("补 Tracker", [self = shared_from_this()] {
            self->OpenTrackersModal();
        });
        bar2->add(std::static_pointer_cast<Element>(trackersBtn_));
        selResumeBtn_ = MakePlainBtn("继续", [self = shared_from_this()] {
            self->BatchSelected("resume");
        });
        bar2->add(std::static_pointer_cast<Element>(selResumeBtn_));
        selPauseBtn_ = MakePlainBtn("暂停", [self = shared_from_this()] {
            self->BatchSelected("pause");
        });
        bar2->add(std::static_pointer_cast<Element>(selPauseBtn_));
        selDeleteBtn_ = MakePlainBtn("删除", [self = shared_from_this()] {
            self->BatchSelected("delete");
        });
        bar2->add(std::static_pointer_cast<Element>(selDeleteBtn_));
        auto barWrap = std::make_shared<StackPanel>();
        barWrap->setOrientation(Orientation::Vertical);
        barWrap->setSpacing(6.0f);
        barWrap->add(std::static_pointer_cast<Element>(bar));
        barWrap->add(std::static_pointer_cast<Element>(bar2));
        auto topBox = std::make_shared<StackPanel>();
        topBox->setOrientation(Orientation::Vertical);
        topBox->setSpacing(6.0f);
        topBox->add(std::static_pointer_cast<Element>(barWrap));
        Grid::setRow(topBox.get(), 0);
        page->add(std::static_pointer_cast<Element>(topBox));

        note_ = MakeMuted("", 12);
        note_->setTextWrapping(render::TextWrapping::Wrap);
        topBox->add(std::static_pointer_cast<Element>(note_));

        // 端口检测结果条
        portBox_ = std::make_shared<Border>();
        portBox_->setBackground(Color::fromRgb(0xF8FAFC));
        portBox_->setBorderBrush(Color::fromRgb(0xE2E8F0));
        portBox_->setBorderThickness(Thickness(1.0f));
        portBox_->setCornerRadius(8.0f);
        portBox_->setPadding(Thickness(12.0f, 8.0f, 12.0f, 8.0f));
        portBox_->setVisibility(Visibility::Collapsed);
        auto portRow = std::make_shared<Grid>();
        portRow->columns({GridLength::Star(1), GridLength::Auto});
        portText_ = MakeText("", 12, Color::fromRgb(0x374151));
        portText_->setTextWrapping(render::TextWrapping::Wrap);
        Grid::setColumn(portText_.get(), 0);
        portRow->add(std::static_pointer_cast<Element>(portText_));
        auto portClose = MakePlainBtn("✕", [this] {
            if (portBox_) portBox_->setVisibility(Visibility::Collapsed);
        });
        portClose->setWidth(28);
        Grid::setColumn(portClose.get(), 1);
        portRow->add(std::static_pointer_cast<Element>(portClose));
        portBox_->setChild(std::static_pointer_cast<Element>(portRow));
        topBox->add(std::static_pointer_cast<Element>(portBox_));

        // ---- 表头 ----
        auto header = MakeTableGrid();
        header->setBackground(Color::fromRgb(0xF9FAFB));
        header->setPadding(Thickness(8.0f, 8.0f, 8.0f, 8.0f));
        selAllBox_ = std::make_shared<CheckBox>();
        selAllBox_->setIsChecked(false);
        selAllBox_->Click += [this](Object&, EventArgs&) {
            const bool on = selAllBox_->isChecked().value_or(false);
            for (const auto& t : visibleTasks_) {
                if (on)
                    selected_.insert(t.id);
                else
                    selected_.erase(t.id);
            }
            RenderTasks();
        };
        Grid::setColumn(selAllBox_.get(), 0);
        header->add(std::static_pointer_cast<Element>(selAllBox_));
        auto addHead = [&header](int col, const std::string& text) {
            auto tb = MakeMuted(text, 11);
            tb->setVerticalAlignment(VerticalAlignment::Center);
            tb->setTextWrapping(render::TextWrapping::NoWrap);
            Grid::setColumn(tb.get(), col);
            header->add(std::static_pointer_cast<Element>(tb));
        };
        addHead(1, "类型");
        addHead(2, "任务");
        addHead(3, "状态");
        addHead(4, "大小");
        addHead(5, "速度");
        addHead(6, "分享率");
        addHead(7, "进度");
        addHead(8, "");
        auto headerBorder = std::make_shared<Border>();
        headerBorder->setCornerRadius(8.0f);
        headerBorder->setBackground(Color::fromRgb(0xF9FAFB));
        headerBorder->setBorderBrush(Color::fromRgb(0xE5E7EB));
        headerBorder->setBorderThickness(Thickness(1.0f));
        headerBorder->setChild(std::static_pointer_cast<Element>(header));

        // ---- 任务列表（独立滚动）----
        rowsScroll_ = std::make_shared<ScrollViewer>();
        rowsScroll_->setVerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        rowsScroll_->setHorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
        rowsHost_ = std::make_shared<StackPanel>();
        rowsHost_->setOrientation(Orientation::Vertical);
        rowsHost_->setSpacing(0.0f);
        rowsScroll_->setContent(std::static_pointer_cast<Element>(rowsHost_));

        emptyText_ = MakeMuted("", 13);
        emptyText_->setMargin(Thickness(12.0f));
        emptyText_->setHorizontalAlignment(HorizontalAlignment::Center);
        emptyText_->setVerticalAlignment(VerticalAlignment::Center);
        emptyText_->setVisibility(Visibility::Collapsed);

        auto listBody = std::make_shared<Grid>();
        listBody->add(std::static_pointer_cast<Element>(rowsScroll_));
        listBody->add(std::static_pointer_cast<Element>(emptyText_));

        auto listArea = std::make_shared<Grid>();
        listArea->rows({GridLength::Auto, GridLength::Star(1)});
        listArea->setRowSpacing(0.0f);
        Grid::setRow(headerBorder.get(), 0);
        listArea->add(std::static_pointer_cast<Element>(headerBorder));
        Grid::setRow(listBody.get(), 1);
        listArea->add(std::static_pointer_cast<Element>(listBody));
        Grid::setRow(listArea.get(), 1);
        page->add(std::static_pointer_cast<Element>(listArea));

        // ---- 详情区（默认隐藏；底部可拖动高度 + 独立滚动）----
        detailHeight_ = 260.0f;
        splitter_ = std::make_shared<Border>();
        splitter_->setHeight(14.0f);
        splitter_->setBackground(Color::fromRgb(0xF3F4F6));
        splitter_->setCornerRadius(4.0f);
        splitter_->setMargin(Thickness(0.0f, 2.0f, 0.0f, 2.0f));
        auto grip = std::make_shared<Border>();
        grip->setWidth(48.0f);
        grip->setHeight(4.0f);
        grip->setCornerRadius(2.0f);
        grip->setBackground(Color::fromRgb(0xCBD5E1));
        grip->setHorizontalAlignment(HorizontalAlignment::Center);
        grip->setVerticalAlignment(VerticalAlignment::Center);
        splitter_->setChild(std::static_pointer_cast<Element>(grip));
        splitter_->MouseDown += [this](Object&, MouseEventArgs& e) {
            detailDragging_ = true;
            detailDragStartY_ = e.getPosition(root_.get()).y;
            detailDragStartH_ = detailHeight_;
            splitter_->captureMouse();
        };
        splitter_->MouseMove += [this](Object&, MouseEventArgs& e) {
            if (!detailDragging_) return;
            const float dy = e.getPosition(root_.get()).y - detailDragStartY_;
            float nh = detailDragStartH_ - dy;
            const float maxH = std::max(120.0f, root_->actualHeight() - 200.0f);
            nh = std::min(maxH, std::max(120.0f, nh));
            detailHeight_ = nh;
            if (detailPanel_) detailPanel_->setHeight(detailHeight_);
        };
        splitter_->MouseUp += [this](Object&, MouseEventArgs&) {
            if (!detailDragging_) return;
            detailDragging_ = false;
            if (splitter_) splitter_->releaseMouse();
        };

        detailPanel_ = std::make_shared<Border>();
        detailPanel_->setHeight(detailHeight_);
        detailPanel_->setBackground(Color::fromRgb(0xFFFFFF));
        detailPanel_->setBorderBrush(Color::fromRgb(0xE5E7EB));
        detailPanel_->setBorderThickness(Thickness(1.0f));
        detailPanel_->setCornerRadius(8.0f);
        detailPanel_->setPadding(Thickness(12.0f));
        detailHost_ = std::make_shared<Grid>();
        detailHost_->rows({GridLength::Auto, GridLength::Star(1)});
        detailHost_->setRowSpacing(6.0f);
        detailHeader_ = std::make_shared<StackPanel>();
        detailHeader_->setOrientation(Orientation::Vertical);
        Grid::setRow(detailHeader_.get(), 0);
        detailHost_->add(std::static_pointer_cast<Element>(detailHeader_));
        detailBody_ = std::make_shared<StackPanel>();
        detailBody_->setOrientation(Orientation::Vertical);
        detailBody_->setSpacing(5.0f);
        detailScroll_ = std::make_shared<ScrollViewer>();
        detailScroll_->setVerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        detailScroll_->setHorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
        detailScroll_->setContent(std::static_pointer_cast<Element>(detailBody_));
        Grid::setRow(detailScroll_.get(), 1);
        detailHost_->add(std::static_pointer_cast<Element>(detailScroll_));
        detailPanel_->setChild(std::static_pointer_cast<Element>(detailHost_));

        detailWrap_ = std::make_shared<StackPanel>();
        detailWrap_->setOrientation(Orientation::Vertical);
        detailWrap_->setSpacing(0.0f);
        detailWrap_->setMargin(Thickness(0.0f, 4.0f, 0.0f, 0.0f));
        detailWrap_->add(std::static_pointer_cast<Element>(splitter_));
        detailWrap_->add(std::static_pointer_cast<Element>(detailPanel_));
        detailWrap_->setVisibility(Visibility::Collapsed);
        Grid::setRow(detailWrap_.get(), 2);
        page->add(std::static_pointer_cast<Element>(detailWrap_));

        ctx_.content->setContent(std::static_pointer_cast<Element>(page));

        timer_ = Dispatcher::instance().createTimer(std::chrono::milliseconds(3000));
        std::weak_ptr<DownloadsPage> weak = weak_from_this();
        timer_->Tick += [weak](Object&, EventArgs&) {
            auto self = weak.lock();
            if (!self) return;
            auto scroll = self->scroll_.lock();
            if (!scroll || scroll->visibility() != Visibility::Visible) return;
            if (!self->enabled_ || !self->engineReady_ || self->roots_.empty())
                self->LoadRoots();
            self->Reload();
        };
        timer_->start();
        UpdateToolbarState();
        LoadRoots();
        Reload();
        return std::static_pointer_cast<Element>(page);
    }

private:
    struct RowW {
        std::shared_ptr<Border> row;
        std::shared_ptr<CheckBox> sel;
        std::shared_ptr<TextBlock> kindSub, name, status, size, speed, ratio, pct;
        std::shared_ptr<Border> barFill;
        std::shared_ptr<Button> pauseBtn, resumeBtn, retryBtn, delBtn, delDataBtn;
        lrd::LinasApi::DownloadTask task;
    };

    static std::shared_ptr<Button> MakePlainBtn(const std::string& text,
                                                std::function<void()> onClick) {
        auto b = MakeBtn(text, std::move(onClick));
        b->setHeight(30);
        b->setPadding(Thickness(10.0f, 2.0f, 10.0f, 2.0f));
        b->setCornerRadius(6.0f);
        b->setBackground(Color::fromRgb(0xFFFFFF));
        b->setBorderBrush(Color::fromRgb(0xD1D5DB));
        b->setBorderThickness(Thickness(1.0f));
        b->setForeground(Color::fromRgb(0x374151));
        return b;
    }

    static std::shared_ptr<Button> MakeRowActBtn(const std::string& text,
                                                 std::function<void()> onClick,
                                                 bool danger = false) {
        auto b = MakeBtn(text, std::move(onClick));
        b->setHeight(26);
        b->setFontSize(11.0f);
        b->setPadding(Thickness(4.0f, 0.0f, 4.0f, 0.0f));
        b->setCornerRadius(5.0f);
        b->setBackground(Color::fromArgb(0x00FFFFFF));
        b->setBorderThickness(Thickness(0.0f));
        b->setForeground(Color::fromRgb(danger ? 0xDC2626 : 0x2563EB));
        return b;
    }

    static std::shared_ptr<Grid> MakeTableGrid() {
        auto g = std::make_shared<Grid>();
        g->columns({GridLength::Pixel(26), GridLength::Pixel(66), GridLength::Star(1),
                    GridLength::Pixel(56), GridLength::Pixel(104), GridLength::Pixel(70),
                    GridLength::Pixel(40), GridLength::Pixel(120),
                    GridLength::Pixel(120)});
        g->setColumnSpacing(3.0f);
        g->setPadding(Thickness(6.0f, 5.0f, 6.0f, 5.0f));
        return g;
    }

    void SetStatusNote(const std::string& text, bool error = false) {
        if (!note_) return;
        note_->setText(text);
        note_->setForeground(Color::fromRgb(error ? 0xD93025 : 0x5F6368));
    }

    void UpdateToolbarState() {
        const bool hasSel = !selected_.empty();
        if (selResumeBtn_) selResumeBtn_->setIsEnabled(hasSel);
        if (selPauseBtn_) selPauseBtn_->setIsEnabled(hasSel);
        if (selDeleteBtn_) selDeleteBtn_->setIsEnabled(hasSel);
        const bool ready = enabled_ && engineReady_;
        bool writable = false;
        for (const auto& r : roots_)
            if (r.writable) writable = true;
        if (newBtn_) newBtn_->setIsEnabled(ready && writable);
        if (portBtn_)
            portBtn_->setVisibility(admin_ && btAvailable_ ? Visibility::Visible
                                                            : Visibility::Collapsed);
        if (trackersBtn_)
            trackersBtn_->setVisibility(admin_ && btAvailable_ ? Visibility::Visible
                                                                : Visibility::Collapsed);
    }

    void LoadRoots() {
        if (rootsLoading_) return;
        rootsLoading_ = true;
        auto self = shared_from_this();
        auto roots = std::make_shared<std::vector<lrd::LinasApi::DownloadRoot>>();
        auto bt = std::make_shared<bool>(false);
        auto enabled = std::make_shared<bool>(false);
        auto ready = std::make_shared<bool>(false);
        auto err = std::make_shared<std::string>();
        auto ok = std::make_shared<bool>(false);
        ShellCtx::RunAsync([self, roots, bt, enabled, ready, err, ok] {
            lrd::LinasApi api = self->ctx_.api();
            *ok = api.downloadRoots(*roots, bt.get(), *err, enabled.get(), ready.get());
        }, [self, roots, bt, enabled, ready, err, ok] {
            self->rootsLoading_ = false;
            if (!*ok) {
                self->SetStatusNote("读取下载位置失败：" + *err, true);
                return;
            }
            self->roots_ = *roots;
            self->btAvailable_ = *bt;
            self->enabled_ = *enabled;
            self->engineReady_ = *ready;
            self->UpdateToolbarState();
        });
    }

    void Reload() {
        if (loading_) return;
        loading_ = true;
        auto self = shared_from_this();
        auto tasks = std::make_shared<std::vector<lrd::LinasApi::DownloadTask>>();
        auto ok = std::make_shared<bool>(false);
        ShellCtx::RunAsync([self, tasks, ok] {
            lrd::LinasApi api = self->ctx_.api();
            *ok = api.downloads(*tasks);
        }, [self, tasks, ok] {
            self->loading_ = false;
            if (!*ok) {
                self->SetStatusNote("读取下载任务失败（可能无权限）", true);
                return;
            }
            self->tasks_ = *tasks;
            self->RenderTasks();
        });
    }

    bool MatchFilter(const lrd::LinasApi::DownloadTask& t) const {
        static const char* kStatusVals[] = {"", "queued", "fetching_metadata",
                                            "downloading", "paused", "moving",
                                            "done", "failed", "cancelled"};
        if (statusFilter_ > 0 && statusFilter_ < 9 &&
            t.status != kStatusVals[statusFilter_])
            return false;
        if (!search_.empty()) {
            const std::string name = DlLower(t.name.empty() ? t.source : t.name);
            if (name.find(search_) == std::string::npos) return false;
        }
        return true;
    }

    void RenderTasks() {
        if (!rowsHost_) return;
        // 统计全部任务
        long long sumDl = 0, sumUl = 0;
        for (const auto& t : tasks_) {
            sumDl += t.downloadRate;
            sumUl += t.uploadRate;
        }
        if (statsText_)
            statsText_->setText("↓" + HumanSize(sumDl) + "/s ↑" +
                                HumanSize(sumUl) + "/s · " +
                                std::to_string(tasks_.size()) + " 项");

        visibleTasks_.clear();
        for (const auto& t : tasks_)
            if (MatchFilter(t)) visibleTasks_.push_back(t);

        // 清理已不存在的勾选
        {
            std::set<std::string> alive;
            for (const auto& t : tasks_) alive.insert(t.id);
            for (auto it = selected_.begin(); it != selected_.end();) {
                if (!alive.count(*it))
                    it = selected_.erase(it);
                else
                    ++it;
            }
        }

        std::vector<std::string> order;
        order.reserve(visibleTasks_.size());
        for (const auto& t : visibleTasks_) order.push_back(t.id);
        bool rebuild = order != rowOrder_;
        if (rebuild) {
            rowsHost_->clear();
            rowWidgets_.clear();
            rowOrder_ = order;
            // 旧行控件的任务拷贝挂在分享里，重建后自动释放
        }
        if (visibleTasks_.empty()) {
            if (emptyText_) {
                emptyText_->setVisibility(Visibility::Visible);
                emptyText_->setText(tasks_.empty()
                    ? "暂无任务 — 点「新建下载」添加磁力 / 种子 / HTTP 任务"
                    : "当前筛选没有任务");
            }
        } else if (emptyText_) {
            emptyText_->setVisibility(Visibility::Collapsed);
        }
        for (const auto& t : visibleTasks_) {
            if (rebuild) {
                auto w = BuildRow(t);
                rowWidgets_[t.id] = w;
                rowsHost_->add(std::static_pointer_cast<Element>(w->row));
            }
            auto it = rowWidgets_.find(t.id);
            if (it != rowWidgets_.end()) UpdateRow(it->second, t);
        }
        if (selAllBox_) {
            bool all = !visibleTasks_.empty();
            for (const auto& t : visibleTasks_)
                if (!selected_.count(t.id)) { all = false; break; }
            selAllBox_->setIsChecked(all);
        }
        UpdateToolbarState();
    }

    void RefreshActions(RowW& w) {
        const auto& t = w.task;
        if (w.pauseBtn)
            w.pauseBtn->setVisibility((t.status == "downloading" ||
                                       t.status == "fetching_metadata" ||
                                       t.status == "queued")
                                          ? Visibility::Visible
                                          : Visibility::Collapsed);
        if (w.resumeBtn)
            w.resumeBtn->setVisibility(t.status == "paused" ? Visibility::Visible
                                                             : Visibility::Collapsed);
        if (w.retryBtn)
            w.retryBtn->setVisibility(t.status == "failed" ? Visibility::Visible
                                                            : Visibility::Collapsed);
        if (w.delDataBtn)
            w.delDataBtn->setVisibility(t.finalPath.empty() ? Visibility::Collapsed
                                                             : Visibility::Visible);
    }

    void UpdateRow(const std::shared_ptr<RowW>& w, const lrd::LinasApi::DownloadTask& t) {
        w->task = t;
        const std::string path = t.destRoot + (t.destPath.empty() ? "" : " / " + t.destPath);
        if (!rebuildDummy_ && w->kindSub)
            w->kindSub->setText(path.empty() ? " " : RowText(path, 14));
        if (w->name) w->name->setText(t.name.empty() ? ("任务 " + t.id) : t.name);
        if (w->status) {
            w->status->setText(DlStatusText(t.status));
            w->status->setForeground(DlStatusColor(t.status));
        }
        if (w->size) {
            const std::string done = HumanSize(t.downloadedBytes);
            const std::string total = t.totalBytes > 0 ? HumanSize(t.totalBytes) : "—";
            w->size->setText(done + " / " + total);
        }
        if (w->speed) {
            std::string sp = "↓ " + HumanSize(t.downloadRate) + "/s";
            if (t.uploadRate > 0) sp += "  ↑ " + HumanSize(t.uploadRate) + "/s";
            w->speed->setText(sp);
            w->speed->setForeground(Color::fromRgb(
                (t.downloadRate > 0 || t.uploadRate > 0) ? 0x2563EB : 0x6B7280));
        }
        if (w->ratio)
            w->ratio->setText(t.ratio > 0
                                  ? [&] {
                                        char b[24];
                                        std::snprintf(b, sizeof(b), "%.2f",
                                                      t.ratio / 1000.0);
                                        return std::string(b);
                                    }()
                                  : "—");
        const double pct = DlPct(t);
        if (w->barFill) w->barFill->setWidth(72.0f * static_cast<float>(pct) / 100.0f);
        if (w->pct) w->pct->setText(DlPctText(pct));
        if (w->sel) w->sel->setIsChecked(selected_.count(t.id) != 0);
        RefreshActions(*w);
    }

    std::shared_ptr<RowW> BuildRow(const lrd::LinasApi::DownloadTask& t) {
        auto w = std::make_shared<RowW>();
        const std::string id = t.id;
        auto border = std::make_shared<Border>();
        border->setBackground(Color::fromRgb(0xFFFFFF));
        border->setBorderBrush(Color::fromRgb(0xF0F0F0));
        border->setBorderThickness(Thickness(0.0f, 0.0f, 0.0f, 1.0f));
        border->MouseDown += [self = shared_from_this(), id](Object&, MouseEventArgs&) {
            self->ShowDetail(id, false);
        };
        auto g = MakeTableGrid();
        w->sel = std::make_shared<CheckBox>();
        w->sel->setIsChecked(selected_.count(id) != 0);
        w->sel->Click += [this, id, w](Object&, EventArgs&) {
            if (w->sel->isChecked().value_or(false))
                selected_.insert(id);
            else
                selected_.erase(id);
            UpdateToolbarState();
        };
        Grid::setColumn(w->sel.get(), 0);
        g->add(std::static_pointer_cast<Element>(w->sel));

        auto kindCol = std::make_shared<StackPanel>();
        kindCol->setOrientation(Orientation::Vertical);
        kindCol->setSpacing(1.0f);
        auto kindMain = MakeText("离线下载", 11, Color::fromRgb(0x1F2937));
        w->kindSub = MakeMuted("", 10);
        w->kindSub->setTextWrapping(render::TextWrapping::NoWrap);
        w->kindSub->setTextTrimming(render::TextTrimming::CharacterEllipsis);
        kindCol->add(std::static_pointer_cast<Element>(kindMain));
        kindCol->add(std::static_pointer_cast<Element>(w->kindSub));
        Grid::setColumn(kindCol.get(), 1);
        g->add(std::static_pointer_cast<Element>(kindCol));

        w->name = MakeText(t.name.empty() ? ("任务 " + id) : t.name, 12);
        w->name->setTextWrapping(render::TextWrapping::NoWrap);
        w->name->setTextTrimming(render::TextTrimming::CharacterEllipsis);
        w->name->setVerticalAlignment(VerticalAlignment::Center);
        Grid::setColumn(w->name.get(), 2);
        g->add(std::static_pointer_cast<Element>(w->name));

        w->status = MakeText("", 11, Color::fromRgb(0x5F6368));
        w->status->setVerticalAlignment(VerticalAlignment::Center);
        w->status->setTextWrapping(render::TextWrapping::NoWrap);
        Grid::setColumn(w->status.get(), 3);
        g->add(std::static_pointer_cast<Element>(w->status));

        w->size = MakeText("", 11, Color::fromRgb(0x4B5563));
        w->size->setVerticalAlignment(VerticalAlignment::Center);
        w->size->setTextWrapping(render::TextWrapping::NoWrap);
        Grid::setColumn(w->size.get(), 4);
        g->add(std::static_pointer_cast<Element>(w->size));

        w->speed = MakeText("", 11, Color::fromRgb(0x6B7280));
        w->speed->setVerticalAlignment(VerticalAlignment::Center);
        w->speed->setTextWrapping(render::TextWrapping::NoWrap);
        Grid::setColumn(w->speed.get(), 5);
        g->add(std::static_pointer_cast<Element>(w->speed));

        w->ratio = MakeText("—", 11, Color::fromRgb(0x4B5563));
        w->ratio->setVerticalAlignment(VerticalAlignment::Center);
        Grid::setColumn(w->ratio.get(), 6);
        g->add(std::static_pointer_cast<Element>(w->ratio));

        auto prog = std::make_shared<StackPanel>();
        prog->setOrientation(Orientation::Horizontal);
        prog->setSpacing(4.0f);
        prog->setVerticalAlignment(VerticalAlignment::Center);
        auto barBox = std::make_shared<Grid>();
        barBox->setWidth(72.0f);
        barBox->setHeight(14.0f);
        auto track = std::make_shared<Border>();
        track->setHeight(7.0f);
        track->setCornerRadius(3.5f);
        track->setBackground(Color::fromRgb(0xE5E7EB));
        track->setVerticalAlignment(VerticalAlignment::Center);
        track->setHorizontalAlignment(HorizontalAlignment::Stretch);
        barBox->add(std::static_pointer_cast<Element>(track));
        w->barFill = std::make_shared<Border>();
        w->barFill->setHeight(7.0f);
        w->barFill->setWidth(0.0f);
        w->barFill->setCornerRadius(3.5f);
        w->barFill->setBackground(Color::fromRgb(0x2563EB));
        w->barFill->setVerticalAlignment(VerticalAlignment::Center);
        w->barFill->setHorizontalAlignment(HorizontalAlignment::Left);
        barBox->add(std::static_pointer_cast<Element>(w->barFill));
        prog->add(std::static_pointer_cast<Element>(barBox));
        w->pct = MakeText("0%", 10, Color::fromRgb(0x4B5563));
        w->pct->setWidth(42.0f);
        w->pct->setVerticalAlignment(VerticalAlignment::Center);
        prog->add(std::static_pointer_cast<Element>(w->pct));
        Grid::setColumn(prog.get(), 7);
        g->add(std::static_pointer_cast<Element>(prog));

        auto acts = std::make_shared<StackPanel>();
        acts->setOrientation(Orientation::Horizontal);
        acts->setSpacing(1.0f);
        acts->setVerticalAlignment(VerticalAlignment::Center);
        auto self = shared_from_this();
        w->pauseBtn = MakeRowActBtn("暂停", [self, id] { self->Act(id, "pause"); });
        w->resumeBtn = MakeRowActBtn("继续", [self, id] { self->Act(id, "resume"); });
        w->retryBtn = MakeRowActBtn("重试", [self, id] { self->Act(id, "retry"); });
        w->delBtn = MakeRowActBtn("删除", [self, id] { self->ConfirmRemove(id, false); });
        w->delDataBtn = MakeRowActBtn("删数据", [self, id] { self->ConfirmRemove(id, true); }, true);
        for (auto* b : {&w->pauseBtn, &w->resumeBtn, &w->retryBtn, &w->delBtn,
                        &w->delDataBtn})
            acts->add(std::static_pointer_cast<Element>(*b));
        Grid::setColumn(acts.get(), 8);
        g->add(std::static_pointer_cast<Element>(acts));

        border->setChild(std::static_pointer_cast<Element>(g));
        w->row = border;
        return w;
    }

    void Act(const std::string& id, const std::string& action) {
        auto self = shared_from_this();
        ShellCtx::RunAsync([self, id, action] {
            lrd::LinasApi api = self->ctx_.api();
            std::string err;
            if (!api.downloadActionErr(id, action.c_str(), err)) {
                xamlui::Dispatcher::instance().beginInvoke(
                    [self, err] { self->SetStatusNote("操作失败：" + err, true); });
            }
        }, [self] { self->Reload(); });
    }

    void ConfirmRemove(const std::string& id, bool deleteData) {
        if (confirmId_ == id && confirmData_ == deleteData) {
            confirmId_.clear();
            auto self = shared_from_this();
            ShellCtx::RunAsync([self, id, deleteData] {
                lrd::LinasApi api = self->ctx_.api();
                api.downloadDelete(id, deleteData);
            }, [self, id] {
                self->selected_.erase(id);
                if (self->detailId_ == id) self->CloseDetail();
                self->Reload();
            });
            return;
        }
        confirmId_ = id;
        confirmData_ = deleteData;
        SetStatusNote(deleteData
                          ? "再次点击「删数据」确认删除任务及已下载数据（不可恢复）"
                          : "再次点击「删除」确认移除任务记录（数据保留）");
    }

    void BatchSelected(const std::string& action) {
        if (selected_.empty()) return;
        std::vector<std::string> ids(selected_.begin(), selected_.end());
        selected_.clear();
        auto self = shared_from_this();
        ShellCtx::RunAsync([self, ids, action] {
            lrd::LinasApi api = self->ctx_.api();
            for (const auto& id : ids) {
                if (action == "delete")
                    api.downloadDelete(id, false);
                else {
                    std::string err;
                    api.downloadActionErr(id, action.c_str(), err);
                }
            }
        }, [self] {
            self->Reload();
            self->UpdateToolbarState();
        });
    }

    void RunPortTest() {
        auto self = shared_from_this();
        if (portBox_) {
            portBox_->setVisibility(Visibility::Visible);
            if (portText_) portText_->setText("检测中…（需要已开启 BT 并运行片刻）");
        }
        ShellCtx::RunAsync([self] {
            lrd::LinasApi api = self->ctx_.api();
            std::string body, err;
            const bool ok = api.downloadPost("/api/downloads/session/port-test", "{}",
                                             body, err);
            std::string text;
            if (!ok) {
                text = "端口检测失败：" + err;
            } else {
                cJSON* root = cJSON_Parse(body.c_str());
                if (root) {
                    const std::string ext = DlJsonStr(root, "externalIp");
                    const std::string nat = DlJsonStr(root, "nat");
                    std::string natText = nat;
                    if (nat == "public") natText = "公网直连";
                    else if (nat == "nat") natText = "路由器后（有公网出口）";
                    else if (nat == "cgnat") natText = "运营商大内网（CGNAT）";
                    else if (nat == "unknown") natText = "未知（稍后再试）";
                    std::string lan;
                    if (cJSON* arr = cJSON_GetObjectItemCaseSensitive(root, "lanIps")) {
                        if (cJSON_IsArray(arr)) {
                            cJSON* it = nullptr;
                            cJSON_ArrayForEach(it, arr) {
                                if (!cJSON_IsString(it) || !it->valuestring) continue;
                                if (!lan.empty()) lan += ", ";
                                lan += it->valuestring;
                            }
                        }
                    }
                    text = "观测外部地址：" + (ext.empty() ? std::string("尚未观测到") : ext) +
                           "（本机：" + (lan.empty() ? std::string("—") : lan) + "）"
                           "  BT 监听端口：" + std::to_string(DlJsonInt(root, "listenPort")) +
                           "（TCP+UDP）  NAT 判定：" + natText +
                           " · UPnP：" + DlJsonStr(root, "upnpLog") +
                           "  DHT：" + (DlJsonBool(root, "dht") ? "开启" : "关闭") +
                           "  路由表节点：" +
                           (DlJsonInt(root, "dhtNodes") >= 0
                                ? std::to_string(DlJsonInt(root, "dhtNodes"))
                                : std::string("未知")) +
                           "  " + DlJsonStr(root, "advice");
                    cJSON_Delete(root);
                }
            }
            xamlui::Dispatcher::instance().beginInvoke([self, text] {
                if (self->portBox_) self->portBox_->setVisibility(Visibility::Visible);
                if (self->portText_) self->portText_->setText(text);
            });
        }, [] {});
    }

    // ---------------- 详情区 ----------------
    void CloseDetail() {
        detailId_.clear();
        detailTask_.reset();
        detailFiles_.reset();
        detailDragging_ = false;
        trkConfirm_ = false;
        trkInput_.reset();
        if (splitter_) splitter_->releaseMouse();
        if (detailHeader_) detailHeader_->clear();
        if (detailBody_) detailBody_->clear();
        if (detailWrap_) detailWrap_->setVisibility(Visibility::Collapsed);
        UpdateToolbarState();
    }

    void ShowDetail(const std::string& id, bool force) {
        if (!force && detailId_ == id && detailWrap_ &&
            detailWrap_->visibility() == Visibility::Visible)
            return;
        detailId_ = id;
        if (force) {
            trkConfirm_ = false;
            trkInput_.reset();
        }
        detailTab_ = detailTab_.empty() ? "general" : detailTab_;
        if (detailWrap_) detailWrap_->setVisibility(Visibility::Visible);
        if (detailHeader_) detailHeader_->clear();
        if (detailBody_) {
            detailBody_->clear();
            detailBody_->add(std::static_pointer_cast<Element>(
                MakeMuted("加载详情…", 12)));
        }
        auto self = shared_from_this();
        auto task = std::make_shared<lrd::LinasApi::DownloadTask>();
        auto files = std::make_shared<std::vector<lrd::LinasApi::DownloadFile>>();
        auto err = std::make_shared<std::string>();
        auto ok = std::make_shared<bool>(false);
        ShellCtx::RunAsync([self, id, task, files, err, ok] {
            lrd::LinasApi api = self->ctx_.api();
            *ok = api.downloadTask(id, *task, *files, *err);
        }, [self, id, task, files, err, ok] {
            if (self->detailId_ != id) return;
            if (!*ok) {
                if (self->detailBody_) {
                    self->detailBody_->clear();
                    self->detailBody_->add(std::static_pointer_cast<Element>(
                        MakeMuted("读取详情失败：" + *err, 12)));
                }
                return;
            }
            self->detailTask_ = task;
            self->detailFiles_ = files;
            self->RenderDetail();
        });
    }

    void RenderDetail() {
        if (!detailHeader_ || !detailBody_ || !detailTask_) return;
        const auto& t = *detailTask_;
        const bool bt = (t.kind == "bt");
        if (!bt && detailTab_ != "general") detailTab_ = "general";
        detailHeader_->clear();
        detailBody_->clear();
        if (detailWrap_) detailWrap_->setVisibility(Visibility::Visible);

        auto head = std::make_shared<Grid>();
        head->columns({GridLength::Auto, GridLength::Auto, GridLength::Auto,
                       GridLength::Auto, GridLength::Auto, GridLength::Auto,
                       GridLength::Star(1), GridLength::Auto, GridLength::Auto});
        head->setColumnSpacing(6.0f);
        auto title = MakeText("任务详情 #" + t.id, 15);
        title->setVerticalAlignment(VerticalAlignment::Center);
        Grid::setColumn(title.get(), 0);
        head->add(std::static_pointer_cast<Element>(title));
        auto addTab = [&head, bt, this](int col, const std::string& key,
                                        const std::string& label) {
            if (!bt && key != "general") return;
            auto b = MakePlainBtn(label, [this, key] {
                detailTab_ = key;
                trkConfirm_ = false;
                RenderDetail();
            });
            if (detailTab_ == key) {
                b->setBackground(Color::fromRgb(0xE8F0FE));
                b->setForeground(Color::fromRgb(0x2563EB));
            }
            Grid::setColumn(b.get(), col);
            head->add(std::static_pointer_cast<Element>(b));
        };
        addTab(1, "general", "常规");
        addTab(2, "files", "文件");
        addTab(3, "trackers", "TRACKERS");
        addTab(4, "peers", "PEERS");
        addTab(5, "http", "HTTP");
        auto refresh = MakePlainBtn("刷新", [self = shared_from_this()] {
            if (self->detailId_ == self->detailTask_->id)
                self->ShowDetail(self->detailId_, true);
        });
        Grid::setColumn(refresh.get(), 7);
        head->add(std::static_pointer_cast<Element>(refresh));
        auto close = MakePlainBtn("关闭", [self = shared_from_this()] {
            self->CloseDetail();
        });
        Grid::setColumn(close.get(), 8);
        head->add(std::static_pointer_cast<Element>(close));
        detailHeader_->add(std::static_pointer_cast<Element>(head));

        if (detailTab_ == "files") {
            RenderDetailFiles();
            return;
        }
        if (detailTab_ == "trackers") {
            RenderDetailTrackers();
            return;
        }
        if (detailTab_ == "peers") {
            RenderDetailPeers();
            return;
        }
        if (detailTab_ == "http") {
            detailBody_->add(std::static_pointer_cast<Element>(
                MakeMuted("该种子没有 HTTP Sources（Web 种子）。", 12)));
            return;
        }
        // ---- 常规 tab ----
        auto box = std::make_shared<Border>();
        box->setBackground(Color::fromRgb(0xFFFFFF));
        box->setBorderBrush(Color::fromRgb(0xE5E7EB));
        box->setBorderThickness(Thickness(1.0f));
        box->setCornerRadius(8.0f);
        box->setPadding(Thickness(12.0f));
        auto col = std::make_shared<StackPanel>();
        col->setOrientation(Orientation::Vertical);
        col->setSpacing(5.0f);
        auto addLine = [&col](const std::string& text, Color color = Color::fromRgb(0x374151)) {
            auto tb = MakeText(text, 12, color);
            tb->setTextWrapping(render::TextWrapping::Wrap);
            col->add(std::static_pointer_cast<Element>(tb));
        };
        addLine("状态：" + DlStatusText(t.status) +
                    (t.error.empty() ? "" : " · " + t.error),
                t.error.empty() ? Color::fromRgb(0x374151) : Color::fromRgb(0xD93025));
        addLine("已下载 " + HumanSize(t.downloadedBytes) + " / " +
                HumanSize(t.totalBytes) + " · 进度 " + DlPctText(DlPct(t)) +
                " · 下载 " + HumanSize(t.downloadRate) + "/s · 上传 " +
                HumanSize(t.uploadRate) + "/s · 分享率 " +
                [&] {
                    if (t.ratio <= 0) return std::string("—");
                    char b[24];
                    std::snprintf(b, sizeof(b), "%.2f", t.ratio / 1000.0);
                    return std::string(b);
                }() +
                " · 剩余 " + DlFmtEta(t.etaSeconds));
        addLine("连接 peer " + std::to_string(t.peersCount) + " 个 · tracker " +
                std::to_string(t.trackers.size()) + " 个" +
                (t.btState.empty() ? "" : " · BT 状态 " + t.btState) +
                (t.seeding ? " · 做种中" : ""));
        addLine("来源：" + (t.source.empty() ? std::string("（种子文件）") : t.source));
        if (!t.infoHash.empty()) addLine("info-hash：" + t.infoHash);
        if (!t.stagingPath.empty()) addLine("暂存：" + t.stagingPath);
        if (!t.finalPath.empty()) addLine("落点：" + t.finalPath);
        addLine("添加 " + DlFmtTime(t.createdAt) + " · 开始 " + DlFmtTime(t.startedAt) +
                " · 完成 " + DlFmtTime(t.finishedAt) + " · 更新 " +
                DlFmtTime(t.updatedAt), Color::fromRgb(0x6B7280));
        if (t.kind == "http") {
            if (!t.userAgent.empty()) addLine("User-Agent：" + t.userAgent);
            if (!t.referer.empty()) addLine("Referer：" + t.referer);
            if (!t.sha256.empty()) addLine("SHA-256 校验：" + t.sha256);
        }
        // 限速编辑
        auto limRow = std::make_shared<StackPanel>();
        limRow->setOrientation(Orientation::Horizontal);
        limRow->setSpacing(8.0f);
        limRow->add(std::static_pointer_cast<Element>(MakeMuted("下载限速", 12)));
        auto downBox = std::make_shared<TextBox>();
        downBox->setWidth(80);
        downBox->setText(std::to_string(t.downloadLimit / 1024));
        limRow->add(std::static_pointer_cast<Element>(downBox));
        limRow->add(std::static_pointer_cast<Element>(MakeMuted("KB/s", 12)));
        limRow->add(std::static_pointer_cast<Element>(MakeMuted("上传限速", 12)));
        auto upBox = std::make_shared<TextBox>();
        upBox->setWidth(80);
        upBox->setText(std::to_string(t.uploadLimit / 1024));
        limRow->add(std::static_pointer_cast<Element>(upBox));
        limRow->add(std::static_pointer_cast<Element>(MakeMuted("KB/s（0=全局限速）", 12)));
        const std::string id = t.id;
        limRow->add(std::static_pointer_cast<Element>(MakePlainBtn(
            "保存限速", [self = shared_from_this(), id, downBox, upBox] {
                const long long dn = std::atoll(downBox->text().c_str());
                const long long up = std::atoll(upBox->text().c_str());
                auto self2 = self;
                ShellCtx::RunAsync([self2, id, dn, up] {
                    lrd::LinasApi api = self2->ctx_.api();
                    std::string err;
                    const bool ok = api.downloadSetLimits(
                        id, std::max(0LL, dn) * 1024, std::max(0LL, up) * 1024, err);
                    xamlui::Dispatcher::instance().beginInvoke([self2, ok, err] {
                        self2->SetStatusNote(ok ? "限速已保存" : "保存限速失败：" + err, !ok);
                    });
                }, [] {});
            })));
        col->add(std::static_pointer_cast<Element>(limRow));
        box->setChild(std::static_pointer_cast<Element>(col));
        detailBody_->add(std::static_pointer_cast<Element>(box));
    }

    void RenderDetailFiles() {
        if (!detailBody_ || !detailFiles_) return;
        if (detailFiles_->empty()) {
            detailBody_->add(std::static_pointer_cast<Element>(
                MakeMuted("该任务没有文件清单（单文件任务以下载进度为准）", 12)));
            return;
        }
        auto boxes = std::make_shared<std::vector<std::shared_ptr<CheckBox>>>();
        for (const auto& f : *detailFiles_) {
            auto row = std::make_shared<StackPanel>();
            row->setOrientation(Orientation::Horizontal);
            row->setSpacing(8.0f);
            auto cb = std::make_shared<CheckBox>();
            cb->setIsChecked(f.selected);
            boxes->push_back(cb);
            row->add(std::static_pointer_cast<Element>(cb));
            auto path = MakeText(RowText(f.path, 70), 12);
            path->setWidth(400);
            path->setTextWrapping(render::TextWrapping::NoWrap);
            path->setTextTrimming(render::TextTrimming::CharacterEllipsis);
            row->add(std::static_pointer_cast<Element>(path));
            const double pct = f.size > 0
                ? (f.downloaded >= f.size ? 100.0
                    : std::floor(static_cast<double>(f.downloaded) * 1000.0 /
                                 static_cast<double>(f.size)) / 10.0)
                : 0.0;
            row->add(std::static_pointer_cast<Element>(MakeMuted(
                HumanSize(f.downloaded) + " / " + HumanSize(f.size) + " · " +
                DlPctText(pct), 11)));
            detailBody_->add(std::static_pointer_cast<Element>(row));
        }
        const std::string id = detailId_;
        detailBody_->add(std::static_pointer_cast<Element>(MakePlainBtn(
            "保存文件选择", [self = shared_from_this(), id, boxes] {
                std::vector<int> sel;
                if (self->detailFiles_) {
                    for (size_t i = 0; i < boxes->size() && i < self->detailFiles_->size();
                         ++i)
                        if ((*boxes)[i]->isChecked().value_or(false))
                            sel.push_back((*self->detailFiles_)[i].index);
                }
                auto selPtr = std::make_shared<std::vector<int>>(std::move(sel));
                ShellCtx::RunAsync([self, id, selPtr] {
                    lrd::LinasApi api = self->ctx_.api();
                    std::string e;
                    api.downloadSelectFiles(id, *selPtr, e);
                }, [self, id] {
                    self->ShowDetail(id, true);
                    self->Reload();
                });
            })));
    }

    void RenderDetailTrackers() {
        if (!detailBody_ || !detailTask_) return;
        const auto& t = *detailTask_;
        if (t.trackers.empty()) {
            detailBody_->add(std::static_pointer_cast<Element>(
                MakeMuted("尚无 tracker（磁力任务等待元数据）。", 12)));
        } else {
            for (const auto& tr : t.trackers) {
                auto tb = MakeText(tr, 11, Color::fromRgb(0x374151));
                tb->setTextWrapping(render::TextWrapping::Wrap);
                detailBody_->add(std::static_pointer_cast<Element>(tb));
            }
        }
        auto h = MakeText("追加 Tracker（资源少的种子补 peer，每行一个 URL）", 14);
        h->setMargin(Thickness(0.0f, 8.0f, 0.0f, 2.0f));
        detailBody_->add(std::static_pointer_cast<Element>(h));
        trkInput_ = std::make_shared<TextBox>();
        trkInput_->setIsMultiline(true);
        trkInput_->setHeight(110);
        trkInput_->setPlaceholderText("http://tracker.example.com:6969/announce");
        detailBody_->add(std::static_pointer_cast<Element>(trkInput_));
        auto btns = std::make_shared<StackPanel>();
        btns->setOrientation(Orientation::Horizontal);
        btns->setSpacing(8.0f);
        btns->add(std::static_pointer_cast<Element>(
            MakePlainBtn("追加", [this] { SubmitDetailTrackers(false); })));
        btns->add(std::static_pointer_cast<Element>(
            MakePlainBtn("替换全部", [this] { SubmitDetailTrackers(true); })));
        detailBody_->add(std::static_pointer_cast<Element>(btns));
    }

    void SubmitDetailTrackers(bool replace) {
        if (!detailTask_) return;
        if (replace && !trkConfirm_) {
            trkConfirm_ = true;
            SetStatusNote("再次点击「替换全部」确认替换全部 tracker");
            return;
        }
        trkConfirm_ = false;
        std::vector<std::string> urls;
        std::istringstream in(trkInput_ ? trkInput_->text() : std::string());
        std::string line;
        while (std::getline(in, line)) {
            while (!line.empty() &&
                   (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
                line.pop_back();
            const size_t b = line.find_first_not_of(" \t");
            if (b != std::string::npos) line = line.substr(b);
            else line.clear();
            if (line.empty() || line.find("://") == std::string::npos) continue;
            urls.push_back(line);
        }
        if (urls.empty()) {
            SetStatusNote("请粘贴 tracker URL（每行一个）", true);
            return;
        }
        const std::string id = detailId_;
        cJSON* payload = cJSON_CreateObject();
        cJSON* arr = cJSON_CreateArray();
        for (const auto& u : urls) cJSON_AddItemToArray(arr, cJSON_CreateString(u.c_str()));
        cJSON_AddItemToObject(payload, "urls", arr);
        cJSON_AddBoolToObject(payload, "replace", replace);
        char* text = cJSON_PrintUnformatted(payload);
        const std::string body = text ? text : "{}";
        cJSON_free(text);
        cJSON_Delete(payload);
        auto self = shared_from_this();
        const int count = static_cast<int>(urls.size());
        ShellCtx::RunAsync([self, id, body, replace, count] {
            lrd::LinasApi api = self->ctx_.api();
            std::string out, err;
            const bool ok = api.downloadPost("/api/downloads/" + id + "/trackers", body, out, err);
            long long total = -1;
            if (ok) {
                if (cJSON* j = cJSON_Parse(out.c_str())) {
                    if (cJSON* tr = cJSON_GetObjectItemCaseSensitive(j, "trackers"))
                        if (cJSON_IsArray(tr)) total = cJSON_GetArraySize(tr);
                    cJSON_Delete(j);
                }
            }
            xamlui::Dispatcher::instance().beginInvoke(
                [self, id, ok, err, replace, total, count] {
                if (!ok) {
                    self->SetStatusNote("添加 Tracker 失败：" + err, true);
                    return;
                }
                std::string msg = std::string(replace ? "已替换 " : "已追加 ") +
                                  std::to_string(count) + " 个 tracker";
                if (total >= 0) msg += "，当前共 " + std::to_string(total) + " 个";
                self->SetStatusNote(msg);
                if (self->detailId_ == id) self->ShowDetail(id, true);
                self->Reload();
            });
        }, [] {});
    }

    void RenderDetailPeers() {
        if (!detailBody_ || !detailTask_) return;
        const auto& t = *detailTask_;
        if (t.peers.empty()) {
            detailBody_->add(std::static_pointer_cast<Element>(
                MakeMuted("当前没有连接的 peer。", 12)));
            return;
        }
        auto addRow = [&](const std::string& addr, const std::string& client,
                          const std::string& prog, const std::string& speed, bool header) {
            auto g = std::make_shared<Grid>();
            g->columns({GridLength::Star(1), GridLength::Pixel(110),
                        GridLength::Pixel(56), GridLength::Pixel(170)});
            g->setColumnSpacing(6.0f);
            auto a = header ? MakeMuted(addr, 11) : MakeText(addr, 11, Color::fromRgb(0x374151));
            auto c = header ? MakeMuted(client, 11) : MakeText(client, 11, Color::fromRgb(0x4B5563));
            auto p = header ? MakeMuted(prog, 11) : MakeText(prog, 11, Color::fromRgb(0x4B5563));
            auto s = header ? MakeMuted(speed, 11) : MakeText(speed, 11, Color::fromRgb(0x4B5563));
            auto prep = [](const std::shared_ptr<TextBlock>& tb) {
                tb->setTextWrapping(render::TextWrapping::NoWrap);
                tb->setTextTrimming(render::TextTrimming::CharacterEllipsis);
            };
            prep(a); prep(c); prep(p); prep(s);
            Grid::setColumn(a.get(), 0);
            g->add(std::static_pointer_cast<Element>(a));
            Grid::setColumn(c.get(), 1);
            g->add(std::static_pointer_cast<Element>(c));
            Grid::setColumn(p.get(), 2);
            g->add(std::static_pointer_cast<Element>(p));
            Grid::setColumn(s.get(), 3);
            g->add(std::static_pointer_cast<Element>(s));
            detailBody_->add(std::static_pointer_cast<Element>(g));
        };
        addRow("地址", "客户端", "进度", "速度", true);
        for (const auto& p : t.peers) {
            std::string pct;
            if (p.progress % 10 == 0) {
                pct = std::to_string(p.progress / 10) + "%";
            } else {
                char b[24];
                std::snprintf(b, sizeof(b), "%.1f%%", p.progress / 10.0);
                pct = b;
            }
            addRow(p.address, p.client, pct,
                   "↓" + HumanSize(p.downloadRate) + "/s ↑" +
                   HumanSize(p.uploadRate) + "/s", false);
        }
    }

    // ---------------- 补 Tracker 弹窗 ----------------
    void CloseTrackersModal() {
        if (trackersOverlay_) {
            if (auto root = std::dynamic_pointer_cast<Grid>(
                    ctx_.window ? ctx_.window->content() : nullptr))
                root->remove(trackersOverlay_.get());
            trackersOverlay_.reset();
        }
    }

    void OpenTrackersModal() {
        CloseTrackersModal();
        auto rootGrid = std::dynamic_pointer_cast<Grid>(
            ctx_.window ? ctx_.window->content() : nullptr);
        if (!rootGrid) return;
        auto overlay = std::make_shared<Grid>();
        overlay->setBackground(Color::fromArgb(0x66000000));
        Grid::setColumnSpan(overlay.get(), 2);
        auto card = std::make_shared<Border>();
        card->setBackground(Color::fromRgb(0xFFFFFF));
        card->setCornerRadius(12.0f);
        card->setPadding(Thickness(20.0f));
        card->setWidth(560);
        card->setHorizontalAlignment(HorizontalAlignment::Center);
        card->setVerticalAlignment(VerticalAlignment::Center);
        auto col = std::make_shared<StackPanel>();
        col->setOrientation(Orientation::Vertical);
        col->setSpacing(10.0f);
        col->add(std::static_pointer_cast<Element>(MakeText("批量添加 Tracker", 17)));
        col->add(std::static_pointer_cast<Element>(MakeMuted(
            "给所有未完成的 BT 任务追加/替换 tracker（已完成的不动）。", 12)));
        auto urls = std::make_shared<TextBox>();
        urls->setIsMultiline(true);
        urls->setHeight(220);
        urls->setText(
            "udp://tracker.opentrackr.org:1337/announce\n"
            "udp://open.stealth.si:80/announce\n"
            "udp://tracker.torrent.eu.org:451/announce\n"
            "udp://open.demonii.com:1337/announce\n"
            "udp://open.tracker.cl:1337/announce\n"
            "udp://exodus.desync.com:6969/announce\n"
            "udp://tracker.qu.ax:6969/announce\n"
            "udp://tracker.bittor.pw:1337/announce\n"
            "udp://tracker-udp.gbitt.info:80/announce\n"
            "http://tracker2.dler.org:80/announce\n"
            "http://tracker.dler.org:6969/announce\n"
            "udp://explodie.org:6969/announce\n"
            "udp://tracker.t-rb.org:6969/announce\n"
            "udp://tracker.ixuexi.click:6969/announce\n"
            "udp://tracker.edkj.club:6969/announce");
        col->add(std::static_pointer_cast<Element>(urls));
        auto replaceBox = std::make_shared<CheckBox>();
        replaceBox->setContent(std::make_shared<String>("替换现有 tracker（默认只追加）"));
        col->add(std::static_pointer_cast<Element>(replaceBox));
        auto actions = std::make_shared<Grid>();
        actions->columns({GridLength::Star(1), GridLength::Auto, GridLength::Auto});
        actions->setColumnSpacing(8.0f);
        auto trCancel = MakePlainBtn(
            "取消", [self = shared_from_this()] { self->CloseTrackersModal(); });
        Grid::setColumn(trCancel.get(), 1);
        actions->add(std::static_pointer_cast<Element>(trCancel));
        auto apply = MakeBtn("应用到未完成任务",
                             [self = shared_from_this(), urls, replaceBox] {
            std::vector<std::string> list;
            std::istringstream in(urls->text());
            std::string line;
            while (std::getline(in, line)) {
                while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
                    line.pop_back();
                size_t b = line.find_first_not_of(" \t");
                if (b != std::string::npos) line = line.substr(b);
                if (line.empty()) continue;
                if (line.find("://") == std::string::npos) continue;
                list.push_back(line);
            }
            if (list.empty()) {
                self->SetStatusNote("请先填写 tracker URL", true);
                return;
            }
            const bool replace = replaceBox->isChecked().value_or(false);
            cJSON* payload = cJSON_CreateObject();
            cJSON_AddStringToObject(payload, "action", "addTrackers");
            cJSON* arr = cJSON_CreateArray();
            for (const auto& u : list) cJSON_AddItemToArray(arr, cJSON_CreateString(u.c_str()));
            cJSON_AddItemToObject(payload, "urls", arr);
            cJSON_AddBoolToObject(payload, "replace", replace);
            char* text = cJSON_PrintUnformatted(payload);
            const std::string body = text ? text : "{}";
            cJSON_free(text);
            cJSON_Delete(payload);
            ShellCtx::RunAsync([self, body, replace, count = static_cast<int>(list.size())] {
                lrd::LinasApi api = self->ctx_.api();
                std::string out, err;
                const bool ok = api.downloadPost("/api/downloads/batch", body, out, err);
                int affected = 0;
                if (ok) {
                    if (cJSON* j = cJSON_Parse(out.c_str())) {
                        affected = static_cast<int>(DlJsonInt(j, "affected"));
                        cJSON_Delete(j);
                    }
                }
                xamlui::Dispatcher::instance().beginInvoke(
                    [self, ok, err, replace, count, affected] {
                        if (ok) {
                            self->CloseTrackersModal();
                            self->SetStatusNote(
                                "已为 " + std::to_string(affected) + " 个任务" +
                                (replace ? "替换" : "追加") + " " +
                                std::to_string(count) + " 个 tracker");
                            self->Reload();
                        } else {
                            self->SetStatusNote("批量添加失败：" + err, true);
                        }
                    });
            }, [] {});
        });
        apply->setBackground(Color::fromRgb(0x2563EB));
        apply->setForeground(Color::fromRgb(0xFFFFFF));
        apply->setCornerRadius(8.0f);
        Grid::setColumn(apply.get(), 2);
        actions->add(std::static_pointer_cast<Element>(apply));
        col->add(std::static_pointer_cast<Element>(actions));
        card->setChild(std::static_pointer_cast<Element>(col));
        overlay->add(std::static_pointer_cast<Element>(card));
        trackersOverlay_ = overlay;
        rootGrid->add(std::static_pointer_cast<Element>(overlay));
    }

    // ---------------- 新建下载弹窗 ----------------
    void CloseDlModal() {
        if (dlModal_) {
            if (auto root = std::dynamic_pointer_cast<Grid>(
                    ctx_.window ? ctx_.window->content() : nullptr))
                root->remove(dlModal_.get());
            dlModal_.reset();
        }
        dlSource_.reset();
        dlTorrentPath_.clear();
        dlDestBox_.reset();
        dlPickSeq_++;
        dlPickPath_.clear();
        dlRootIndex_ = -1;
        dlPickList_.reset();
        dlCrumbHost_.reset();
        dlCurrentText_.reset();
        dlUpBtn_.reset();
        dlRefreshBtn_.reset();
        dlError_.reset();
        dlTorrentLabel_.reset();
        dlSubmitBtn_.reset();
        qbPanel_.reset();
        qbDirBox_.reset();
        qbKeepBox_.reset();
        qbMoveBox_.reset();
        qbList_.reset();
        qbActions_.reset();
        qbImportBtn_.reset();
        qbBoxes_.clear();
        qbHashes_.clear();
        qbValid_.clear();
        dlOptsPanel_.reset();
    }

    void OpenDlModal() {
        if (!enabled_ || !engineReady_) {
            SetStatusNote("离线下载未启用或下载引擎未就绪", true);
            return;
        }
        bool hasWritable = false;
        for (const auto& r : roots_)
            if (r.writable) hasWritable = true;
        if (!hasWritable) {
            SetStatusNote("没有可写的下载位置（管理员可在配置中添加）", true);
            return;
        }
        CloseDlModal();
        auto rootGrid = std::dynamic_pointer_cast<Grid>(
            ctx_.window ? ctx_.window->content() : nullptr);
        if (!rootGrid) return;
        auto overlay = std::make_shared<Grid>();
        overlay->setBackground(Color::fromArgb(0x66000000));
        Grid::setColumnSpan(overlay.get(), 2);
        auto card = std::make_shared<Border>();
        card->setBackground(Color::fromRgb(0xFFFFFF));
        card->setCornerRadius(14.0f);
        card->setPadding(Thickness(20.0f));
        card->setWidth(560);
        card->setHorizontalAlignment(HorizontalAlignment::Center);
        card->setVerticalAlignment(VerticalAlignment::Center);
        auto scroll = std::make_shared<ScrollViewer>();
        scroll->setVerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        scroll->setHorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
        scroll->setMaxHeight(560.0f);
        auto col = std::make_shared<StackPanel>();
        col->setOrientation(Orientation::Vertical);
        col->setSpacing(10.0f);
        col->add(std::static_pointer_cast<Element>(MakeText("离线下载", 20)));
        // 下载地址组
        auto srcGroup = std::make_shared<Border>();
        srcGroup->setBackground(Color::fromRgb(0xF7F6F3));
        srcGroup->setCornerRadius(8.0f);
        srcGroup->setPadding(Thickness(12.0f));
        auto srcCol = std::make_shared<StackPanel>();
        srcCol->setOrientation(Orientation::Vertical);
        srcCol->setSpacing(6.0f);
        srcCol->add(std::static_pointer_cast<Element>(MakeMuted(
            "下载地址（HTTP/HTTPS 直链或 magnet 磁力）", 12)));
        dlSource_ = std::make_shared<TextBox>();
        dlSource_->setIsMultiline(true);
        dlSource_->setHeight(84);
        dlSource_->setPlaceholderText("https://example.com/file.iso 或 magnet:?xt=urn:btih:...");
        dlSource_->addHandler(TextBox::TextChangedEvent(),
                              [this](Element*, RoutedEventArgs&) {
                                  if (dlSource_ && !dlSource_->text().empty() &&
                                      !dlTorrentPath_.empty()) {
                                      dlTorrentPath_.clear();
                                      if (dlTorrentLabel_)
                                          dlTorrentLabel_->setText("未选择 .torrent");
                                  }
                              });
        srcCol->add(std::static_pointer_cast<Element>(dlSource_));
        auto fileRow = std::make_shared<StackPanel>();
        fileRow->setOrientation(Orientation::Horizontal);
        fileRow->setSpacing(8.0f);
        fileRow->add(std::static_pointer_cast<Element>(MakePlainBtn(
            "选择种子文件", [self = shared_from_this()] { self->PickTorrent(); })));
        dlTorrentLabel_ = MakeMuted("未选择 .torrent", 12);
        dlTorrentLabel_->setWidth(220);
        dlTorrentLabel_->setTextWrapping(render::TextWrapping::NoWrap);
        dlTorrentLabel_->setTextTrimming(render::TextTrimming::CharacterEllipsis);
        dlTorrentLabel_->setVerticalAlignment(VerticalAlignment::Center);
        fileRow->add(std::static_pointer_cast<Element>(dlTorrentLabel_));
        srcCol->add(std::static_pointer_cast<Element>(fileRow));

        if (admin_ && btAvailable_) {
            qbToggle_ = MakePlainBtn("▸ 导入 qBittorrent 未完成任务（管理员）",
                                     [self = shared_from_this()] {
                                         self->ToggleQbPanel();
                                     });
            srcCol->add(std::static_pointer_cast<Element>(qbToggle_));
            qbPanel_ = std::make_shared<StackPanel>();
            qbPanel_->setOrientation(Orientation::Vertical);
            qbPanel_->setSpacing(6.0f);
            qbPanel_->setVisibility(Visibility::Collapsed);
            qbPanel_->add(std::static_pointer_cast<Element>(MakeMuted(
                "填 qBittorrent 的 BT_backup 目录（支持 ~ 开头）。导入前请先退出 qBittorrent。",
                11)));
            qbKeepBox_ = std::make_shared<CheckBox>();
            qbKeepBox_->setContent(std::make_shared<String>(
                "保留在原目录下载（推荐：不移动数据，原地校验续传）"));
            qbKeepBox_->setIsChecked(true);
            qbPanel_->add(std::static_pointer_cast<Element>(qbKeepBox_));
            qbMoveBox_ = std::make_shared<CheckBox>();
            qbMoveBox_->setContent(std::make_shared<String>(
                "移动到 Linas 暂存区（需与 qB 数据同一磁盘分区）"));
            qbMoveBox_->setIsChecked(false);
            qbPanel_->add(std::static_pointer_cast<Element>(qbMoveBox_));
            auto qbRow = std::make_shared<StackPanel>();
            qbRow->setOrientation(Orientation::Horizontal);
            qbRow->setSpacing(6.0f);
            qbDirBox_ = std::make_shared<TextBox>();
            qbDirBox_->setWidth(390);
            qbDirBox_->setPlaceholderText(
                "例：~/.local/share/data/qBittorrent/BT_backup");
            qbRow->add(std::static_pointer_cast<Element>(qbDirBox_));
            qbRow->add(std::static_pointer_cast<Element>(MakePlainBtn(
                "扫描", [self = shared_from_this()] { self->ScanQb(); })));
            qbPanel_->add(std::static_pointer_cast<Element>(qbRow));
            qbList_ = std::make_shared<StackPanel>();
            qbList_->setOrientation(Orientation::Vertical);
            qbList_->setSpacing(3.0f);
            qbPanel_->add(std::static_pointer_cast<Element>(qbList_));
            qbActions_ = std::make_shared<StackPanel>();
            qbActions_->setOrientation(Orientation::Horizontal);
            qbActions_->setSpacing(8.0f);
            qbActions_->setVisibility(Visibility::Collapsed);
            qbCount_ = MakeMuted("已选 0 项", 12);
            qbCount_->setVerticalAlignment(VerticalAlignment::Center);
            qbActions_->add(std::static_pointer_cast<Element>(qbCount_));
            qbImportBtn_ = MakePlainBtn("导入所选（用上方保存位置）",
                                        [self = shared_from_this()] { self->ImportQb(); });
            qbImportBtn_->setIsEnabled(false);
            qbActions_->add(std::static_pointer_cast<Element>(qbImportBtn_));
            qbPanel_->add(std::static_pointer_cast<Element>(qbActions_));
            qbError_ = MakeMuted("", 11);
            qbError_->setForeground(Color::fromRgb(0xD93025));
            qbPanel_->add(std::static_pointer_cast<Element>(qbError_));
            srcCol->add(std::static_pointer_cast<Element>(qbPanel_));
        }
        if (admin_) {
            btDataDir_ = std::make_shared<TextBox>();
            btDataDir_->setPlaceholderText(
                "已下载数据目录（可选，管理员：BT 断点续传，目录须存在）");
            srcCol->add(std::static_pointer_cast<Element>(btDataDir_));
        }
        srcGroup->setChild(std::static_pointer_cast<Element>(srcCol));
        col->add(std::static_pointer_cast<Element>(srcGroup));

        col->add(std::static_pointer_cast<Element>(MakeMuted("保存到", 12)));
        dlDestBox_ = std::make_shared<ComboBox>();
        dlDestBox_->setHorizontalAlignment(HorizontalAlignment::Stretch);
        int firstWritable = -1;
        for (size_t i = 0; i < roots_.size(); ++i) {
            const auto& r = roots_[i];
            std::string text = (r.label.empty() ? r.key : r.label);
            if (!r.writable)
                text += " · 只读，不可写入";
            else if (r.freeBytes > 0)
                text += " · 剩余 " + HumanSize(r.freeBytes);
            dlDestBox_->addItem(text);
            if (firstWritable < 0 && r.writable) firstWritable = static_cast<int>(i);
        }
        dlDestBox_->setSelectedIndex(firstWritable);
        col->add(std::static_pointer_cast<Element>(dlDestBox_));

        // ---- 目标目录选择器（对齐 web：上一级/面包屑/刷新 + 子文件夹列表 + 将保存到）----
        auto browse = std::make_shared<Border>();
        browse->setBackground(Color::fromRgb(0xFFFFFF));
        browse->setBorderBrush(Color::fromRgb(0xE5E7EB));
        browse->setBorderThickness(Thickness(1.0f));
        browse->setCornerRadius(8.0f);
        auto bcol = std::make_shared<StackPanel>();
        bcol->setOrientation(Orientation::Vertical);
        bcol->setSpacing(0.0f);
        auto pathBar = std::make_shared<Grid>();
        pathBar->columns({GridLength::Auto, GridLength::Star(1), GridLength::Auto});
        pathBar->setColumnSpacing(6.0f);
        pathBar->setPadding(Thickness(8.0f, 6.0f, 8.0f, 6.0f));
        dlUpBtn_ = MakePlainBtn("↑", [self = shared_from_this()] { self->DlPickerGoUp(); });
        dlUpBtn_->setWidth(32.0f);
        dlUpBtn_->setHeight(30.0f);
        dlUpBtn_->setPadding(Thickness(0.0f));
        Grid::setColumn(dlUpBtn_.get(), 0);
        pathBar->add(std::static_pointer_cast<Element>(dlUpBtn_));
        dlCrumbHost_ = std::make_shared<StackPanel>();
        dlCrumbHost_->setOrientation(Orientation::Horizontal);
        dlCrumbHost_->setSpacing(2.0f);
        dlCrumbHost_->setVerticalAlignment(VerticalAlignment::Center);
        Grid::setColumn(dlCrumbHost_.get(), 1);
        pathBar->add(std::static_pointer_cast<Element>(dlCrumbHost_));
        dlRefreshBtn_ = MakePlainBtn("⟳", [self = shared_from_this()] {
            self->DlPickerReload();
        });
        dlRefreshBtn_->setWidth(32.0f);
        dlRefreshBtn_->setHeight(30.0f);
        dlRefreshBtn_->setPadding(Thickness(0.0f));
        Grid::setColumn(dlRefreshBtn_.get(), 2);
        pathBar->add(std::static_pointer_cast<Element>(dlRefreshBtn_));
        auto pathWrap = std::make_shared<Border>();
        pathWrap->setBackground(Color::fromRgb(0xF5F5F4));
        pathWrap->setCornerRadius(7.0f);
        pathWrap->setMargin(Thickness(5.0f, 5.0f, 5.0f, 0.0f));
        pathWrap->setChild(std::static_pointer_cast<Element>(pathBar));
        bcol->add(std::static_pointer_cast<Element>(pathWrap));
        auto listBox = std::make_shared<Border>();
        listBox->setHeight(150.0f);
        listBox->setPadding(Thickness(8.0f, 6.0f, 8.0f, 6.0f));
        dlPickList_ = std::make_shared<StackPanel>();
        dlPickList_->setOrientation(Orientation::Vertical);
        dlPickList_->setSpacing(0.0f);
        auto listScroll = std::make_shared<ScrollViewer>();
        listScroll->setVerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        listScroll->setHorizontalScrollBarVisibility(ScrollBarVisibility::Disabled);
        listScroll->setContent(std::static_pointer_cast<Element>(dlPickList_));
        listBox->setChild(std::static_pointer_cast<Element>(listScroll));
        bcol->add(std::static_pointer_cast<Element>(listBox));
        browse->setChild(std::static_pointer_cast<Element>(bcol));
        col->add(std::static_pointer_cast<Element>(browse));
        dlCurrentText_ = MakeText("", 12, Color::fromRgb(0x374151));
        dlCurrentText_->setTextWrapping(render::TextWrapping::NoWrap);
        dlCurrentText_->setTextTrimming(render::TextTrimming::CharacterEllipsis);
        col->add(std::static_pointer_cast<Element>(dlCurrentText_));
        dlDestBox_->SelectionChanged += [this](Object&, EventArgs&) {
            if (!dlDestBox_ || !dlPickList_) return;
            DlPickerSetRoot(dlDestBox_->selectedIndex());
        };
        dlRootIndex_ = -1;
        DlPickerSetRoot(firstWritable);

        // 高级选项折叠
        dlOptsToggle_ = MakePlainBtn("▸ 下载选项（限速 / 做种 / 高级）",
                                     [self = shared_from_this()] {
                                         self->ToggleOptsPanel();
                                     });
        col->add(std::static_pointer_cast<Element>(dlOptsToggle_));
        dlOptsPanel_ = std::make_shared<StackPanel>();
        dlOptsPanel_->setOrientation(Orientation::Vertical);
        dlOptsPanel_->setSpacing(6.0f);
        dlOptsPanel_->setVisibility(Visibility::Collapsed);
        auto addFieldRow = [&](const std::initializer_list<std::pair<const char*, std::shared_ptr<TextBox>>>& fields) {
            auto r = std::make_shared<StackPanel>();
            r->setOrientation(Orientation::Horizontal);
            r->setSpacing(6.0f);
            for (const auto& f : fields) {
                r->add(std::static_pointer_cast<Element>(MakeMuted(f.first, 11)));
                f.second->setWidth(70);
                r->add(std::static_pointer_cast<Element>(f.second));
            }
            dlOptsPanel_->add(std::static_pointer_cast<Element>(r));
        };
        dlPausedBox_ = std::make_shared<CheckBox>();
        dlPausedBox_->setContent(std::make_shared<String>("添加后暂停"));
        dlPausedBox_->setIsChecked(false);
        dlOptsPanel_->add(std::static_pointer_cast<Element>(dlPausedBox_));
        dlSequentialBox_ = std::make_shared<CheckBox>();
        dlSequentialBox_->setContent(std::make_shared<String>("顺序下载（BT）"));
        dlSequentialBox_->setIsChecked(false);
        dlOptsPanel_->add(std::static_pointer_cast<Element>(dlSequentialBox_));
        dlSeedBox_ = std::make_shared<CheckBox>();
        dlSeedBox_->setContent(std::make_shared<String>("完成后继续做种"));
        dlSeedBox_->setIsChecked(false);
        dlOptsPanel_->add(std::static_pointer_cast<Element>(dlSeedBox_));
        dlSeedRatioBox_ = std::make_shared<TextBox>();
        dlSeedRatioBox_->setPlaceholderText("留空=全局");
        dlSeedTimeBox_ = std::make_shared<TextBox>();
        dlSeedTimeBox_->setPlaceholderText("留空=全局");
        addFieldRow({{"分享率上限", dlSeedRatioBox_}, {"做种时间(分)", dlSeedTimeBox_}});
        dlDownLimitBox_ = std::make_shared<TextBox>();
        dlDownLimitBox_->setPlaceholderText("0");
        dlUpLimitBox_ = std::make_shared<TextBox>();
        dlUpLimitBox_->setPlaceholderText("0");
        addFieldRow({{"下载限速(KB/s)", dlDownLimitBox_}, {"上传限速(KB/s)", dlUpLimitBox_}});
        dlUserAgentBox_ = std::make_shared<TextBox>();
        dlUserAgentBox_->setPlaceholderText("User-Agent（留空=默认）");
        dlRefererBox_ = std::make_shared<TextBox>();
        dlRefererBox_->setPlaceholderText("Referer（留空=不发送）");
        dlShaBox_ = std::make_shared<TextBox>();
        dlShaBox_->setPlaceholderText("SHA-256（64 位 hex，留空=不校验）");
        dlOptsPanel_->add(std::static_pointer_cast<Element>(dlUserAgentBox_));
        dlOptsPanel_->add(std::static_pointer_cast<Element>(dlRefererBox_));
        dlOptsPanel_->add(std::static_pointer_cast<Element>(dlShaBox_));
        col->add(std::static_pointer_cast<Element>(dlOptsPanel_));

        dlError_ = MakeMuted("", 12);
        dlError_->setForeground(Color::fromRgb(0xD93025));
        dlError_->setTextWrapping(render::TextWrapping::Wrap);
        col->add(std::static_pointer_cast<Element>(dlError_));

        auto actions = std::make_shared<Grid>();
        actions->columns({GridLength::Star(1), GridLength::Auto, GridLength::Auto});
        actions->setColumnSpacing(8.0f);
        auto cancelBtn = MakePlainBtn(
            "取消", [self = shared_from_this()] { self->CloseDlModal(); });
        Grid::setColumn(cancelBtn.get(), 1);
        actions->add(std::static_pointer_cast<Element>(cancelBtn));
        dlSubmitBtn_ = MakeBtn("开始下载", [self = shared_from_this()] { self->SubmitDlModal(); });
        dlSubmitBtn_->setBackground(Color::fromRgb(0x2563EB));
        dlSubmitBtn_->setForeground(Color::fromRgb(0xFFFFFF));
        dlSubmitBtn_->setBorderThickness(Thickness(0.0f));
        dlSubmitBtn_->setCornerRadius(8.0f);
        dlSubmitBtn_->setPadding(Thickness(16.0f, 5.0f, 16.0f, 5.0f));
        Grid::setColumn(dlSubmitBtn_.get(), 2);
        actions->add(std::static_pointer_cast<Element>(dlSubmitBtn_));
        col->add(std::static_pointer_cast<Element>(actions));

        scroll->setContent(std::static_pointer_cast<Element>(col));
        card->setChild(std::static_pointer_cast<Element>(scroll));
        overlay->add(std::static_pointer_cast<Element>(card));
        dlModal_ = overlay;
        rootGrid->add(std::static_pointer_cast<Element>(overlay));
        if (dlSource_) FocusManager::setFocus(dlSource_.get());
    }

    // ---- 新建下载：目标目录选择器 ----
    std::shared_ptr<Button> MakeLinkBtn(const std::string& text, std::function<void()> onClick) {
        auto b = MakeBtn(text, std::move(onClick));
        b->setHeight(24.0f);
        b->setPadding(Thickness(3.0f, 0.0f, 3.0f, 0.0f));
        b->setBackground(Color::fromArgb(0x00FFFFFF));
        b->setBorderThickness(Thickness(0.0f));
        b->setForeground(Color::fromRgb(0x2563EB));
        b->setFontSize(12.0f);
        return b;
    }

    void DlRenderCurrent() {
        if (!dlCurrentText_) return;
        if (dlRootIndex_ < 0 || dlRootIndex_ >= static_cast<int>(roots_.size())) {
            dlCurrentText_->setText("");
            return;
        }
        const std::string label = roots_[static_cast<size_t>(dlRootIndex_)].label.empty()
            ? roots_[static_cast<size_t>(dlRootIndex_)].key
            : roots_[static_cast<size_t>(dlRootIndex_)].label;
        std::string text = "将保存到： " + label;
        std::istringstream in(dlPickPath_);
        std::string part;
        while (std::getline(in, part, '/'))
            if (!part.empty()) text += " / " + part;
        dlCurrentText_->setText(text);
    }

    void DlRenderCrumb() {
        if (!dlCrumbHost_) return;
        dlCrumbHost_->clear();
        if (dlRootIndex_ < 0 || dlRootIndex_ >= static_cast<int>(roots_.size())) return;
        const std::string label = roots_[static_cast<size_t>(dlRootIndex_)].label.empty()
            ? roots_[static_cast<size_t>(dlRootIndex_)].key
            : roots_[static_cast<size_t>(dlRootIndex_)].label;
        dlCrumbHost_->add(std::static_pointer_cast<Element>(MakeLinkBtn(label, [this] {
            DlPickerLoad("");
        })));
        std::string acc;
        std::istringstream in(dlPickPath_);
        std::string part;
        while (std::getline(in, part, '/')) {
            if (part.empty()) continue;
            acc = acc.empty() ? part : acc + "/" + part;
            auto sep = MakeMuted("›", 12);
            sep->setVerticalAlignment(VerticalAlignment::Center);
            dlCrumbHost_->add(std::static_pointer_cast<Element>(sep));
            const std::string target = acc;
            dlCrumbHost_->add(std::static_pointer_cast<Element>(
                MakeLinkBtn(part, [this, target] { DlPickerLoad(target); })));
        }
    }

    void DlShowPickMsg(const std::string& text, bool error = false) {
        if (!dlPickList_) return;
        dlPickList_->clear();
        auto tb = MakeText(text, 12,
                           Color::fromRgb(error ? 0xD93025 : 0x8A8A8A));
        tb->setHorizontalAlignment(HorizontalAlignment::Center);
        tb->setMargin(Thickness(8.0f, 40.0f, 8.0f, 8.0f));
        dlPickList_->add(std::static_pointer_cast<Element>(tb));
    }

    void DlPickerSetRoot(int idx) {
        if (idx < 0 || idx >= static_cast<int>(roots_.size())) {
            dlRootIndex_ = -1;
            DlRenderCrumb();
            DlRenderCurrent();
            return;
        }
        dlRootIndex_ = idx;
        dlPickPath_.clear();
        if (!roots_[static_cast<size_t>(idx)].writable) {
            dlPickSeq_++;
            DlRenderCrumb();
            DlRenderCurrent();
            if (dlUpBtn_) dlUpBtn_->setIsEnabled(false);
            DlShowPickMsg("该位置只读，请选择其它保存位置", true);
            return;
        }
        DlPickerLoad("");
    }

    void DlPickerReload() {
        if (dlRootIndex_ >= 0) DlPickerLoad(dlPickPath_);
    }

    void DlPickerGoUp() {
        if (dlPickPath_.empty()) return;
        const size_t pos = dlPickPath_.find_last_of('/');
        DlPickerLoad(pos == std::string::npos ? std::string() : dlPickPath_.substr(0, pos));
    }

    void DlPickerLoad(const std::string& rel) {
        if (dlRootIndex_ < 0 || dlRootIndex_ >= static_cast<int>(roots_.size())) return;
        dlPickPath_ = rel;
        DlRenderCrumb();
        DlRenderCurrent();
        if (dlUpBtn_) dlUpBtn_->setIsEnabled(!rel.empty());
        if (!dlPickList_) return;
        DlShowPickMsg("加载中…");
        const int seq = ++dlPickSeq_;
        const std::string rootKey = roots_[static_cast<size_t>(dlRootIndex_)].key;
        auto self = shared_from_this();
        ShellCtx::RunAsync([self, rootKey, rel, seq] {
            std::vector<lrd::LinasApi::FileEntry> out;
            std::vector<lrd::LinasApi::FileEntry> dirs;
            std::string err;
            bool ok = true;
            lrd::LinasApi api = self->ctx_.api();
            if (rootKey.rfind("mount:", 0) == 0) {
                bool ro = false;
                const long long id = std::atoll(rootKey.c_str() + 6);
                ok = api.mountDirList(id, rel, out, ro, err);
            } else {
                const std::string share = rootKey.rfind("share:", 0) == 0
                    ? rootKey.substr(6) : std::string();
                bool wr = false;
                ok = api.fileList(share, rel, out, wr, err);
            }
            if (ok) {
                for (auto& e : out)
                    if (e.isDir) dirs.push_back(e);
                std::sort(dirs.begin(), dirs.end(),
                          [](const lrd::LinasApi::FileEntry& a,
                             const lrd::LinasApi::FileEntry& b) {
                              return DlLower(a.name) < DlLower(b.name);
                          });
            }
            xamlui::Dispatcher::instance().beginInvoke([self, seq, ok, err, dirs, rel] {
                if (seq != self->dlPickSeq_ || !self->dlPickList_) return;
                if (!ok) {
                    self->DlShowPickMsg("读取目录失败：" + err, true);
                    return;
                }
                if (dirs.empty()) {
                    self->DlShowPickMsg(rel.empty() ? "还没有子文件夹"
                                                    : "这个目录下没有子文件夹");
                    return;
                }
                self->dlPickList_->clear();
                auto grid = std::make_shared<Grid>();
                grid->columns({GridLength::Star(1), GridLength::Star(1)});
                grid->setColumnSpacing(4.0f);
                grid->setRowSpacing(2.0f);
                for (size_t i = 0; i < dirs.size(); ++i) {
                    const auto& d = dirs[i];
                    const std::string child = rel.empty() ? d.name : rel + "/" + d.name;
                    auto item = std::make_shared<Border>();
                    item->setBackground(Color::fromRgb(0xFFFFFF));
                    item->setCornerRadius(6.0f);
                    item->setPadding(Thickness(6.0f, 5.0f, 6.0f, 5.0f));
                    item->setMargin(Thickness(0.0f, 0.0f, 0.0f, 2.0f));
                    auto row = std::make_shared<Grid>();
                    row->columns({GridLength::Auto, GridLength::Star(1)});
                    row->setColumnSpacing(6.0f);
                    auto ico = std::make_shared<Border>();
                    ico->setWidth(18.0f);
                    ico->setHeight(13.0f);
                    ico->setBackground(Color::fromRgb(0xFBBF24));
                    ico->setCornerRadius(2.0f);
                    ico->setVerticalAlignment(VerticalAlignment::Center);
                    Grid::setColumn(ico.get(), 0);
                    row->add(std::static_pointer_cast<Element>(ico));
                    auto nm = MakeText(d.name, 12, Color::fromRgb(0x1F2937));
                    nm->setTextWrapping(render::TextWrapping::NoWrap);
                    nm->setTextTrimming(render::TextTrimming::CharacterEllipsis);
                    nm->setVerticalAlignment(VerticalAlignment::Center);
                    Grid::setColumn(nm.get(), 1);
                    row->add(std::static_pointer_cast<Element>(nm));
                    item->setChild(std::static_pointer_cast<Element>(row));
                    item->MouseDown += [self, child](Object&, MouseEventArgs&) {
                        self->DlPickerLoad(child);
                    };
                    Grid::setColumn(item.get(), static_cast<int>(i % 2));
                    Grid::setRow(item.get(), static_cast<int>(i / 2));
                    grid->add(std::static_pointer_cast<Element>(item));
                }
                self->dlPickList_->add(std::static_pointer_cast<Element>(grid));
            });
        }, [] {});
    }

    void ToggleOptsPanel() {
        if (!dlOptsPanel_) return;
        const bool show = dlOptsPanel_->visibility() != Visibility::Visible;
        dlOptsPanel_->setVisibility(show ? Visibility::Visible : Visibility::Collapsed);
        if (dlOptsToggle_)
            dlOptsToggle_->setContent(std::string_view(show ? "▾ 下载选项（限速 / 做种 / 高级）"
                                                            : "▸ 下载选项（限速 / 做种 / 高级）"));
    }

    void ToggleQbPanel() {
        if (!qbPanel_) return;
        const bool show = qbPanel_->visibility() != Visibility::Visible;
        qbPanel_->setVisibility(show ? Visibility::Visible : Visibility::Collapsed);
        if (qbToggle_)
            qbToggle_->setContent(std::string_view(
                show ? "▾ 导入 qBittorrent 未完成任务（管理员）"
                     : "▸ 导入 qBittorrent 未完成任务（管理员）"));
    }

    void PickTorrent() {
#ifdef _WIN32
        OPENFILENAMEA ofn{};
        char buf[1024] = "";
        ofn.lStructSize = sizeof(ofn);
        ofn.lpstrFilter = "种子文件\0*.torrent\0所有文件\0*.*\0";
        ofn.lpstrFile = buf;
        ofn.nMaxFile = sizeof(buf);
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_EXPLORER;
        if (!GetOpenFileNameA(&ofn)) return;
        dlTorrentPath_ = buf;
        const size_t slash = dlTorrentPath_.find_last_of("\\/");
        const std::string name = slash == std::string::npos
            ? dlTorrentPath_ : dlTorrentPath_.substr(slash + 1);
        if (dlTorrentLabel_) dlTorrentLabel_->setText(name);
        if (dlSource_) dlSource_->setText("");
#endif
    }

    void ScanQb() {
        if (!qbDirBox_ || !qbList_) return;
        const std::string dir = qbDirBox_->text();
        if (dir.empty()) {
            if (qbError_) qbError_->setText("请填写 BT_backup 目录");
            return;
        }
        qbList_->clear();
        if (qbActions_) qbActions_->setVisibility(Visibility::Collapsed);
        if (qbError_) qbError_->setText("");
        qbList_->add(std::static_pointer_cast<Element>(MakeMuted("扫描中…", 12)));
        cJSON* payload = cJSON_CreateObject();
        cJSON_AddStringToObject(payload, "dir", dir.c_str());
        char* text = cJSON_PrintUnformatted(payload);
        const std::string body = text ? text : "{}";
        cJSON_free(text);
        cJSON_Delete(payload);
        auto self = shared_from_this();
        ShellCtx::RunAsync([self, body] {
            lrd::LinasApi api = self->ctx_.api();
            std::string out, err;
            const bool ok = api.downloadPost("/api/downloads/qb/scan", body, out, err);
            xamlui::Dispatcher::instance().beginInvoke([self, ok, out, err] {
                if (!self->qbList_) return;
                self->qbList_->clear();
                self->qbBoxes_.clear();
                self->qbHashes_.clear();
                self->qbValid_.clear();
                if (!ok) {
                    if (self->qbError_) self->qbError_->setText("扫描失败：" + err);
                    return;
                }
                cJSON* root = cJSON_Parse(out.c_str());
                cJSON* items = root ? cJSON_GetObjectItemCaseSensitive(root, "items") : nullptr;
                int count = 0;
                if (cJSON_IsArray(items)) {
                    cJSON* it = nullptr;
                    cJSON_ArrayForEach(it, items) {
                        const std::string hash = DlJsonStr(it, "hash");
                        const std::string name = DlJsonStr(it, "name");
                        const std::string savePath = DlJsonStr(it, "savePath");
                        const std::string ierr = DlJsonStr(it, "error");
                        const long long total = DlJsonInt(it, "totalBytes");
                        const long long have = DlJsonInt(it, "haveBytes");
                        auto row = std::make_shared<StackPanel>();
                        row->setOrientation(Orientation::Horizontal);
                        row->setSpacing(6.0f);
                        auto cb = std::make_shared<CheckBox>();
                        cb->setIsChecked(ierr.empty());
                        cb->setIsEnabled(ierr.empty());
                        row->add(std::static_pointer_cast<Element>(cb));
                        auto nm = MakeText(name.empty() ? hash : name, 12);
                        nm->setWidth(230);
                        nm->setTextWrapping(render::TextWrapping::NoWrap);
                        nm->setTextTrimming(render::TextTrimming::CharacterEllipsis);
                        row->add(std::static_pointer_cast<Element>(nm));
                        std::string meta;
                        if (!ierr.empty()) meta = "错误：" + ierr;
                        else {
                            const int pct = total > 0
                                ? static_cast<int>(std::min(100LL, have * 100 / total)) : 0;
                            meta = std::to_string(pct) + "% · " + HumanSize(total);
                        }
                        auto mm = MakeMuted(meta, 11);
                        mm->setWidth(110);
                        row->add(std::static_pointer_cast<Element>(mm));
                        auto sp = MakeMuted(RowText(savePath.empty() ? "无 fastresume" : savePath, 26), 10);
                        sp->setWidth(150);
                        sp->setTextWrapping(render::TextWrapping::NoWrap);
                        sp->setTextTrimming(render::TextTrimming::CharacterEllipsis);
                        row->add(std::static_pointer_cast<Element>(sp));
                        self->qbBoxes_.push_back(cb);
                        self->qbHashes_.push_back(hash);
                        self->qbValid_.push_back(ierr.empty());
                        self->qbList_->add(std::static_pointer_cast<Element>(row));
                        if (ierr.empty()) ++count;
                    }
                }
                if (root) cJSON_Delete(root);
                if (count == 0 && self->qbList_)
                    self->qbList_->add(std::static_pointer_cast<Element>(
                        MakeMuted("没有找到任务（需成对的 .torrent 与 .fastresume）", 12)));
                if (self->qbActions_)
                    self->qbActions_->setVisibility(count > 0 ? Visibility::Visible
                                                              : Visibility::Collapsed);
                self->UpdateQbCount();
            });
        }, [] {});
    }

    void UpdateQbCount() {
        int n = 0;
        for (size_t i = 0; i < qbBoxes_.size(); ++i)
            if (qbBoxes_[i]->isChecked().value_or(false) && i < qbValid_.size() &&
                qbValid_[i])
                ++n;
        if (qbCount_) qbCount_->setText("已选 " + std::to_string(n) + " 项");
        if (qbImportBtn_) qbImportBtn_->setIsEnabled(n > 0);
    }

    void ImportQb() {
        if (!dlDestBox_ || !qbDirBox_) return;
        const int idx = dlDestBox_->selectedIndex();
        if (idx < 0 || idx >= static_cast<int>(roots_.size())) {
            if (qbError_) qbError_->setText("请先在上方选择保存位置");
            return;
        }
        const auto& root = roots_[static_cast<size_t>(idx)];
        if (!root.writable) {
            if (qbError_) qbError_->setText("该保存位置只读，请选择其它位置");
            return;
        }
        std::vector<std::string> hashes;
        for (size_t i = 0; i < qbBoxes_.size() && i < qbHashes_.size(); ++i)
            if (qbBoxes_[i]->isChecked().value_or(false) && i < qbValid_.size() &&
                qbValid_[i])
                hashes.push_back(qbHashes_[i]);
        if (hashes.empty()) return;
        std::string sub = dlPickPath_;
        while (!sub.empty() && (sub.front() == '/' || sub.front() == '\\')) sub.erase(sub.begin());
        while (!sub.empty() && (sub.back() == '/' || sub.back() == '\\')) sub.pop_back();
        const bool keep = !(qbMoveBox_ && qbMoveBox_->isChecked().value_or(false));
        cJSON* payload = cJSON_CreateObject();
        cJSON_AddStringToObject(payload, "dir", qbDirBox_->text().c_str());
        cJSON* arr = cJSON_CreateArray();
        for (const auto& h : hashes) cJSON_AddItemToArray(arr, cJSON_CreateString(h.c_str()));
        cJSON_AddItemToObject(payload, "hashes", arr);
        cJSON_AddStringToObject(payload, "destRoot", root.key.c_str());
        cJSON_AddStringToObject(payload, "destPath", sub.c_str());
        cJSON_AddBoolToObject(payload, "keepInPlace", keep);
        char* text = cJSON_PrintUnformatted(payload);
        const std::string body = text ? text : "{}";
        cJSON_free(text);
        cJSON_Delete(payload);
        if (qbImportBtn_) {
            qbImportBtn_->setIsEnabled(false);
            qbImportBtn_->setContent(std::string_view("导入中…"));
        }
        auto self = shared_from_this();
        ShellCtx::RunAsync([self, body] {
            lrd::LinasApi api = self->ctx_.api();
            std::string out, err;
            const bool ok = api.downloadPost("/api/downloads/qb/import", body, out, err);
            xamlui::Dispatcher::instance().beginInvoke([self, ok, out, err] {
                if (self->qbImportBtn_) {
                    self->qbImportBtn_->setIsEnabled(true);
                    self->qbImportBtn_->setContent(std::string_view("导入所选（用上方保存位置）"));
                }
                if (!ok) {
                    if (self->qbError_) self->qbError_->setText("导入失败：" + err);
                    return;
                }
                int okN = 0;
                std::string failText;
                if (cJSON* root = cJSON_Parse(out.c_str())) {
                    if (cJSON* arr = cJSON_GetObjectItemCaseSensitive(root, "results")) {
                        if (cJSON_IsArray(arr)) {
                            cJSON* it = nullptr;
                            cJSON_ArrayForEach(it, arr) {
                                if (DlJsonBool(it, "ok")) ++okN;
                                else {
                                    const std::string nm = DlJsonStr(it, "name");
                                    const std::string hash = DlJsonStr(it, "hash");
                                    if (!failText.empty()) failText += "、";
                                    failText += (nm.empty() ? hash.substr(0, 8) : nm) +
                                                "（" + DlJsonStr(it, "error") + "）";
                                }
                            }
                        }
                    }
                    cJSON_Delete(root);
                }
                if (!failText.empty()) {
                    if (self->qbError_)
                        self->qbError_->setText("成功 " + std::to_string(okN) +
                                                " 项；失败：" + failText);
                    return;
                }
                self->CloseDlModal();
                self->SetStatusNote("已导入 " + std::to_string(okN) + " 个 qBittorrent 任务");
                self->Reload();
            });
        }, [] {});
    }

    void SubmitDlModal() {
        if (!dlError_) return;
        dlError_->setText("");
        const std::string source = dlSource_ ? dlSource_->text() : std::string();
        std::string srcTrimmed = source;
        while (!srcTrimmed.empty() && (srcTrimmed.front() == ' ' || srcTrimmed.front() == '\n' ||
                                       srcTrimmed.front() == '\r' || srcTrimmed.front() == '\t'))
            srcTrimmed.erase(srcTrimmed.begin());
        while (!srcTrimmed.empty() && (srcTrimmed.back() == ' ' || srcTrimmed.back() == '\n' ||
                                       srcTrimmed.back() == '\r' || srcTrimmed.back() == '\t'))
            srcTrimmed.pop_back();
        if (srcTrimmed.empty() && dlTorrentPath_.empty()) {
            dlError_->setText("请填写下载地址或选择种子文件");
            return;
        }
        if (!dlDestBox_) {
            dlError_->setText("请选择保存位置");
            return;
        }
        const int idx = dlDestBox_->selectedIndex();
        if (idx < 0 || idx >= static_cast<int>(roots_.size())) {
            dlError_->setText("请选择保存位置");
            return;
        }
        const auto& root = roots_[static_cast<size_t>(idx)];
        if (!root.writable) {
            dlError_->setText("该位置只读，请选择其它位置");
            return;
        }
        std::string sub = dlPickPath_;
        while (!sub.empty() && (sub.front() == '/' || sub.front() == '\\')) sub.erase(sub.begin());
        while (!sub.empty() && (sub.back() == '/' || sub.back() == '\\')) sub.pop_back();
        const std::string sha = DlLower(dlShaBox_ ? dlShaBox_->text() : std::string());
        if (!sha.empty()) {
            bool hex = sha.size() == 64;
            for (char c : sha)
                if (!std::isxdigit(static_cast<unsigned char>(c))) hex = false;
            if (!hex) {
                dlError_->setText("SHA-256 必须是 64 位十六进制");
                return;
            }
        }
        std::string torrentB64;
        if (!dlTorrentPath_.empty()) {
            std::vector<std::uint8_t> bytes;
            if (!DlReadFile(dlTorrentPath_, bytes)) {
                dlError_->setText("读取种子文件失败");
                return;
            }
            torrentB64 = DlBase64(bytes);
        }
        const bool isMagnet = DlLower(srcTrimmed).rfind("magnet:?", 0) == 0;
        const std::string kind = (!torrentB64.empty() || isMagnet) ? "bt" : "http";
        if (kind == "bt" && !btAvailable_) {
            dlError_->setText("服务端未启用 BT 引擎");
            return;
        }
        cJSON* payload = cJSON_CreateObject();
        cJSON_AddStringToObject(payload, "kind", kind.c_str());
        cJSON_AddStringToObject(payload, "source", torrentB64.empty() ? srcTrimmed.c_str() : "");
        if (!torrentB64.empty())
            cJSON_AddStringToObject(payload, "torrent", torrentB64.c_str());
        cJSON* dest = cJSON_CreateObject();
        cJSON_AddStringToObject(dest, "root", root.key.c_str());
        cJSON_AddStringToObject(dest, "path", sub.c_str());
        cJSON_AddItemToObject(payload, "dest", dest);
        cJSON_AddBoolToObject(payload, "paused",
                              dlPausedBox_ && dlPausedBox_->isChecked().value_or(false));
        cJSON_AddBoolToObject(payload, "sequential",
                              dlSequentialBox_ && dlSequentialBox_->isChecked().value_or(false));
        cJSON_AddBoolToObject(payload, "seedAfterComplete",
                              dlSeedBox_ && dlSeedBox_->isChecked().value_or(false));
        auto numVal = [](const std::shared_ptr<TextBox>& box) -> double {
            if (!box) return 0.0;
            try {
                return box->text().empty() ? 0.0 : std::stod(box->text());
            } catch (...) {
                return 0.0;
            }
        };
        const double down = std::max(0.0, numVal(dlDownLimitBox_));
        const double up = std::max(0.0, numVal(dlUpLimitBox_));
        cJSON_AddNumberToObject(payload, "downloadLimit", down * 1024.0);
        cJSON_AddNumberToObject(payload, "uploadLimit", up * 1024.0);
        if (dlSeedRatioBox_ && !dlSeedRatioBox_->text().empty())
            cJSON_AddNumberToObject(payload, "seedRatioLimit",
                                    std::max(0.0, numVal(dlSeedRatioBox_)));
        if (dlSeedTimeBox_ && !dlSeedTimeBox_->text().empty())
            cJSON_AddNumberToObject(payload, "seedTimeLimit",
                                    std::max(0.0, numVal(dlSeedTimeBox_)) * 60.0);
        if (dlUserAgentBox_ && !dlUserAgentBox_->text().empty())
            cJSON_AddStringToObject(payload, "userAgent", dlUserAgentBox_->text().c_str());
        if (dlRefererBox_ && !dlRefererBox_->text().empty())
            cJSON_AddStringToObject(payload, "referer", dlRefererBox_->text().c_str());
        if (!sha.empty()) cJSON_AddStringToObject(payload, "sha256", sha.c_str());
        if (admin_ && btDataDir_ && !btDataDir_->text().empty())
            cJSON_AddStringToObject(payload, "btDataDir", btDataDir_->text().c_str());
        char* text = cJSON_PrintUnformatted(payload);
        const std::string body = text ? text : "{}";
        cJSON_free(text);
        cJSON_Delete(payload);

        if (dlSubmitBtn_) {
            dlSubmitBtn_->setIsEnabled(false);
            dlSubmitBtn_->setContent(std::string_view("提交中…"));
        }
        auto self = shared_from_this();
        ShellCtx::RunAsync([self, body] {
            lrd::LinasApi api = self->ctx_.api();
            const lrd::HttpResponse resp = api.postJson("/api/downloads", body);
            std::string err;
            bool ok = resp.ok();
            if (!ok) {
                // 提取错误文本
                cJSON* root = cJSON_Parse(resp.body.c_str());
                if (root) {
                    const std::string e = DlJsonStr(root, "error");
                    cJSON_Delete(root);
                    if (!e.empty()) err = e;
                }
                if (err.empty()) err = resp.error.empty() ? ("HTTP " + std::to_string(resp.status))
                                                          : resp.error;
            }
            xamlui::Dispatcher::instance().beginInvoke([self, ok, err] {
                if (ok) {
                    self->CloseDlModal();
                    self->SetStatusNote("已加入下载队列");
                    self->Reload();
                } else {
                    if (self->dlSubmitBtn_) {
                        self->dlSubmitBtn_->setIsEnabled(true);
                        self->dlSubmitBtn_->setContent(std::string_view("开始下载"));
                    }
                    if (self->dlError_) self->dlError_->setText("提交失败：" + err);
                }
            });
        }, [] {});
    }

    ShellCtx& ctx_;
    std::shared_ptr<Grid> root_, detailHost_;
    std::shared_ptr<StackPanel> rowsHost_, detailHeader_, detailBody_, detailWrap_;
    std::shared_ptr<ScrollViewer> rowsScroll_, detailScroll_;
    std::shared_ptr<Border> detailPanel_, splitter_;
    float detailHeight_ = 260.0f;
    bool detailDragging_ = false;
    float detailDragStartY_ = 0.0f, detailDragStartH_ = 0.0f;
    std::weak_ptr<ScrollViewer> scroll_;
    std::shared_ptr<DispatcherQueueTimer> timer_;
    std::shared_ptr<Button> newBtn_, portBtn_, trackersBtn_, selResumeBtn_, selPauseBtn_,
        selDeleteBtn_, dlSubmitBtn_;
    std::shared_ptr<ComboBox> statusBox_;
    std::shared_ptr<TextBox> searchBox_;
    std::shared_ptr<TextBlock> statsText_, note_, emptyText_, portText_;
    std::shared_ptr<Border> portBox_;
    std::shared_ptr<CheckBox> selAllBox_;
    std::vector<lrd::LinasApi::DownloadRoot> roots_;
    std::vector<lrd::LinasApi::DownloadTask> tasks_, visibleTasks_;
    std::set<std::string> selected_;
    std::map<std::string, std::shared_ptr<RowW>> rowWidgets_;
    std::vector<std::string> rowOrder_;
    int statusFilter_ = 0;
    std::string search_;
    bool enabled_ = false, engineReady_ = false, btAvailable_ = false;
    bool admin_ = false;
    bool loading_ = false;
    bool rootsLoading_ = false;
    bool rebuildDummy_ = false;
    std::string confirmId_;
    bool confirmData_ = false;
    // 详情
    std::string detailId_;
    std::string detailTab_ = "general";
    std::shared_ptr<TextBox> trkInput_;
    bool trkConfirm_ = false;
    std::shared_ptr<lrd::LinasApi::DownloadTask> detailTask_;
    std::shared_ptr<std::vector<lrd::LinasApi::DownloadFile>> detailFiles_;
    // 弹窗
    std::shared_ptr<Grid> dlModal_, trackersOverlay_;
    std::shared_ptr<TextBox> dlSource_, dlSeedRatioBox_, dlSeedTimeBox_,
        dlDownLimitBox_, dlUpLimitBox_, dlUserAgentBox_, dlRefererBox_, dlShaBox_,
        btDataDir_, qbDirBox_;
    std::shared_ptr<Button> dlUpBtn_, dlRefreshBtn_;
    std::shared_ptr<StackPanel> dlCrumbHost_, dlPickList_;
    std::shared_ptr<TextBlock> dlCurrentText_;
    std::string dlPickPath_;
    int dlRootIndex_ = -1;
    int dlPickSeq_ = 0;
    std::string dlTorrentPath_, dlTorrentLabelText_;
    std::shared_ptr<TextBlock> dlTorrentLabel_, dlError_, qbError_, qbCount_;
    std::shared_ptr<ComboBox> dlDestBox_;
    std::shared_ptr<StackPanel> dlOptsPanel_, qbPanel_, qbList_, qbActions_;
    std::shared_ptr<Button> dlOptsToggle_, qbToggle_, qbImportBtn_;
    std::shared_ptr<CheckBox> dlPausedBox_, dlSequentialBox_, dlSeedBox_, qbKeepBox_,
        qbMoveBox_;
    std::vector<std::shared_ptr<CheckBox>> qbBoxes_;
    std::vector<std::string> qbHashes_;
    std::vector<bool> qbValid_;
    bool adminInit_ = false;

public:
    // 注入 admin 标记（Build 前由 ShowDownloads 设置）
    void SetAdmin(bool admin) { admin_ = admin; }
};

void ShowDownloads(ShellCtx& ctx) {
    auto page = DownloadsPage::GetOrCreate(ctx);
    ctx.content->setContent(page->Build());
}

// ============ 远控（设备列表；会话状态页见文件末尾） ============

void showSessionView(ShellCtx& ctx, const std::string& peerId, const std::string& alias);

void ShowRdesk(ShellCtx& ctx) {
    auto page = std::make_shared<StackPanel>();
    page->setOrientation(Orientation::Vertical);
    page->setSpacing(10);
    page->setMargin(Thickness(24.0f));
    page->add(MakeText("远程桌面", 24));
    if (auto host = std::static_pointer_cast<lrd::RdeskHostAgent>(ctx.hostKeep);
        host && host->Running()) {
        page->add(MakeMuted("本机被控已开启 · 设备 ID " + host->DeviceId() +
                            "（手机端远控列表可直接连接本机）", 12));
    } else {
        page->add(MakeMuted("本机被控未开启", 12));
    }
    page->add(MakeMuted("信令/中继链路已打通（relay-smoke 实测登录互通官方被控端）；"
                        "点「连接」建立信令/中继/登录并显示阶段，画面渲染待 xamlui VideoSurface。", 13));
    auto body = std::make_shared<StackPanel>();
    body->setOrientation(Orientation::Vertical);
    page->add(body);
    auto status = std::make_shared<TextBlock>("加载中…");
    status->setFontSize(13);
    status->setForeground(Color::fromRgb(0x5F6368));
    page->add(status);
    ctx.content->setContent(std::static_pointer_cast<Element>(page));

    ShellCtx::RunAsync([&ctx, body, status] {
        lrd::LinasApi api = ctx.api();
        std::string raw;
        const bool ok = api.rdeskPeersJson(raw);
        std::vector<std::tuple<std::string, std::string, bool, bool>> devs;
        cJSON* root = ok ? cJSON_Parse(raw.c_str()) : nullptr;
        if (root != nullptr) {
            cJSON* list = cJSON_GetObjectItemCaseSensitive(root, "peers");
            cJSON* item = nullptr;
            cJSON_ArrayForEach(item, list) {
                const std::string id = JsonStr(item, "id");
                if (id.empty()) continue;
                const std::string alias = JsonStr(item, "alias");
                devs.push_back({alias.empty() ? id : alias, id,
                                JsonBool(item, "online"), JsonBool(item, "busy")});
            }
            cJSON_Delete(root);
        }
        Dispatcher::instance().beginInvoke([body, status, devs, ctx] {
            status->setText("");
            if (devs.empty()) {
                body->add(MakeMuted("暂无设备", 13));
                return;
            }
            for (const auto& [alias, id, online, busy] : devs) {
                auto row = std::make_shared<StackPanel>();
                row->setOrientation(Orientation::Horizontal);
                row->setSpacing(12);
                row->add(MakeFixedText(RowText(alias, 24), 220, 13));
                row->add(MakeFixedText(id, 110, 13, Color::fromRgb(0x5F6368)));
                row->add(MakeFixedText(busy ? "会话中" : online ? "在线" : "离线", 60, 13,
                                       busy ? Color::fromRgb(0xD97706)
                                            : online ? Color::fromRgb(0x16A34A)
                                                     : Color::fromRgb(0x9CA3AF)));
                if (online && !busy)
                    row->add(MakeBtn("连接", [ctx, id, alias]() mutable {
                        showSessionView(ctx, id, alias);
                    }));
                body->add(MakeRow(row));
            }
        });
    });
}

// ============ 远控会话状态页（链路可视化；视频画布 Windows 端 VideoSurface） ============

namespace {

struct RdeskSessionRunner {
    ShellCtx ctx;                     // 按值持有（登录态/入口/窗口引用）
    std::string peerId, alias;
    lrd::RdeskLink link;
    lrd::RdeskSession session;
    std::unique_ptr<lrd::VideoDecoder> decoder;
    std::atomic<bool> stop{false};
    std::thread pumpThread;
    std::atomic<long long> frames{0};
    std::atomic<int> dispW{0};
    std::atomic<int> dispH{0};

    std::weak_ptr<TextBlock> stageText;
    std::weak_ptr<TextBlock> frameText;
    std::weak_ptr<SwapChainPanel> videoPanel;

    // 连接参数（连接前由取数线程填好）
    std::string credHashB64;      // 免密 hash（base64，可空）
    std::string typedPassword;    // 手输密码（credHash 优先）
    std::string linasToken;       // 登录令牌（rdesk WS 鉴权；不再使用 licence key）
    std::string wsHost;           // 主 HTTP 主机（信令/中继同端口）
    uint16_t    wsPort = 0;
    std::string wsPrefix;         // 部署前缀（"" 或 "/linas"）
    bool        wsTls = false;    // https 部署时信令/中继走 wss

    RdeskSessionRunner(const ShellCtx& c, std::string id, std::string a)
        : ctx(c), peerId(std::move(id)), alias(std::move(a)) {}
    ~RdeskSessionRunner() {
        stop = true;
        if (pumpThread.joinable()) pumpThread.join();
        link.Close();   // 幂等：仅在线程尚未启动/异常路径下兜底
    }

    static std::string myId() {
        auto rb = lrd::RandomBytes(4);
        uint32_t n = 0;
        for (auto b : rb) n = (n << 8) | b;
        return std::to_string(1000000000ull + (n % 9000000000ull));
    }

    void disconnect() {
        stop = true;   // 泵线程退出时关闭中继
    }

    void start(const std::string& credHashB64, const std::string& linasToken) {
        session.OnStage([this](lrd::RdeskSession::Stage st, const std::string& info) {
            const char* name = st == lrd::RdeskSession::Stage::WaitHash   ? "等待登录质询"
                             : st == lrd::RdeskSession::Stage::LoggingIn ? "登录中"
                             : st == lrd::RdeskSession::Stage::LoggedIn  ? "已登录"
                             : st == lrd::RdeskSession::Stage::Failed    ? "失败"
                                                                         : "连接中";
            auto stg = stageText.lock();
            if (stg) Dispatcher::instance().beginInvoke([stg, name, info] {
                stg->setText(std::string(name) + " — " + info);
                stg->setForeground(std::string(name) == "失败"
                                       ? Color::fromRgb(0xD93025)
                                       : Color::fromRgb(0x1F1F1F));
            });
        });
        decoder = std::make_unique<lrd::VideoDecoder>();
        lrd::RdeskSession::DecoderCaps dcaps;
        dcaps.h265 = lrd::VideoDecoder::CanDecode(lrd::RdeskSession::Codec::H265);
        dcaps.h264 = lrd::VideoDecoder::CanDecode(lrd::RdeskSession::Codec::H264);
        dcaps.vp9 = lrd::VideoDecoder::CanDecode(lrd::RdeskSession::Codec::VP9);
        dcaps.vp8 = lrd::VideoDecoder::CanDecode(lrd::RdeskSession::Codec::VP8);
        dcaps.av1 = lrd::VideoDecoder::CanDecode(lrd::RdeskSession::Codec::AV1);
        session.SetDecoderCaps(dcaps);
        session.OnVideoPacket([this](const lrd::RdeskSession::VideoPacket& pkt) {
            if (pkt.codec == lrd::RdeskSession::Codec::Auto || pkt.data.empty() || !decoder) return;
            std::vector<uint8_t> bgra;
            int w = 0, h = 0;
            if (!decoder->Decode(pkt.codec, pkt.data.data(), pkt.data.size(), bgra, w, h)) return;
            dispW = w;
            dispH = h;
            const long long n = ++frames;
            auto panel = videoPanel.lock();
            if (panel) panel->presentSoftwareFrame(bgra.data(), w, h, w * 4);
            auto ft = frameText.lock();
            if (ft && (n <= 3 || n % 10 == 0)) {
                const std::string codecName = lrd::RdeskSession::CodecName(pkt.codec);
                Dispatcher::instance().beginInvoke([ft, n, key = pkt.key, w, h, codecName] {
                    ft->setText(codecName + " 帧 #" + std::to_string(n) + "（" +
                                std::string(key ? "关键帧" : "P帧") + " " + std::to_string(w) +
                                "x" + std::to_string(h) + "）");
                });
            }
        });

        lrd::RdeskRelayResult r;
        if (!link.ConnectRelay(wsHost, wsPort, wsPrefix, peerId, linasToken, 20, wsTls, r)) {
            const std::string e = r.error;
            auto stg = stageText.lock();
            if (stg) Dispatcher::instance().beginInvoke([stg, e] {
                stg->setText("连接失败：" + e);
                stg->setForeground(Color::fromRgb(0xD93025));
            });
            return;
        }
        auto stg = stageText.lock();
        if (stg) {
            const std::string host = r.relayHost;
            const uint16_t port = r.relayPort;
            Dispatcher::instance().beginInvoke([stg, host, port] {
                stg->setText("中继已挂载：" + host + ":" + std::to_string(port) + " — 登录中…");
            });
        }

        std::string serr;
        if (!session.Start(link, peerId, credHashB64, "", myId(), serr)) {
            const std::string e = serr;
            auto stg2 = stageText.lock();
            if (stg2) Dispatcher::instance().beginInvoke([stg2, e] {
                stg2->setText("会话启动失败：" + e);
                stg2->setForeground(Color::fromRgb(0xD93025));
            });
            return;
        }

        pumpThread = std::thread([this] {
            while (!stop) {
                if (!session.Pump(200)) break;
            }            link.Close();   // 由泵线程关闭，避免与阻塞中的 Pump 竞争
            auto ft = frameText.lock();
            if (ft) Dispatcher::instance().beginInvoke([ft] {
                ft->setText(ft->text() + "　[会话已结束]");
            });
        });
    }
};

} // namespace

void showSessionView(ShellCtx& ctx, const std::string& peerId,
                     const std::string& alias) {
    auto page = std::make_shared<StackPanel>();
    page->setOrientation(Orientation::Vertical);
    page->setSpacing(10);
    page->setMargin(Thickness(24.0f));
    page->add(MakeText("远控会话 — " + (alias.empty() ? peerId : alias), 22));

    auto stage = std::make_shared<TextBlock>("准备连接（取服务器 Key 与免密凭据）…");
    stage->setFontSize(15);
    page->add(stage);
    auto frames = std::make_shared<TextBlock>("");
    frames->setFontSize(13);
    frames->setForeground(Color::fromRgb(0x5F6368));
    page->add(frames);

    // 与视频播放一致：用 SwapChainPanel 呈现软件帧；点击/拖动/右键映射为 MouseEvent
    auto video = std::make_shared<SwapChainPanel>();
    video->setWidth(960);
    video->setHeight(540);
    video->setContentStretch(Stretch::Uniform);
    page->add(std::static_pointer_cast<Element>(video));

    auto disconnectBtn = MakeBtn("断开会话", nullptr);
    page->add(disconnectBtn);
    ctx.content->setContent(std::static_pointer_cast<Element>(page));

    auto runner = std::make_shared<RdeskSessionRunner>(ctx, peerId, alias);
    runner->stageText = stage;
    runner->frameText = frames;
    runner->videoPanel = video;
    ctx.rdeskKeep = runner;   // 持有会话；切页不中断
    disconnectBtn->Click += [runner](Object&, EventArgs&) { runner->disconnect(); };

    Element* videoPtr = video.get();
    auto mapPos = [runner, videoPtr](const MouseEventArgs& e, int& x, int& y) -> bool {
        const int dw = runner->dispW.load(), dh = runner->dispH.load();
        if (dw <= 0 || dh <= 0) return false;
        const Point p = e.getPosition(videoPtr);
        constexpr float vw = 960.0f, vh = 540.0f;   // video 固定尺寸（见 setWidth/setHeight）
        x = static_cast<int>(std::clamp(p.x / vw, 0.0f, 1.0f) * (dw - 1));
        y = static_cast<int>(std::clamp(p.y / vh, 0.0f, 1.0f) * (dh - 1));
        return true;
    };
    video->MouseDown += [runner, mapPos](Object&, MouseEventArgs& e) {
        int x = 0, y = 0;
        if (!mapPos(e, x, y)) return;
        const int button = e.rightButton() == MouseButtonState::Pressed ? 2 : 1;
        runner->session.SendMouse(lrd::RdeskSession::MouseMask(lrd::RdeskSession::MouseDown, button),
                                  x, y);
    };
    video->MouseMove += [runner, mapPos](Object&, MouseEventArgs& e) {
        int x = 0, y = 0;
        if (!mapPos(e, x, y)) return;
        if (e.leftButton() == MouseButtonState::Pressed) {
            runner->session.SendMouse(
                lrd::RdeskSession::MouseMask(lrd::RdeskSession::MouseDown, lrd::RdeskSession::BtnLeft),
                x, y);
        } else if (e.rightButton() == MouseButtonState::Pressed) {
            runner->session.SendMouse(lrd::RdeskSession::MouseMask(lrd::RdeskSession::MouseDown,
                                                                  lrd::RdeskSession::BtnRight),
                                      x, y);
        } else {
            runner->session.SendMouse(0, x, y);
        }
    };
    video->MouseUp += [runner, mapPos](Object&, MouseEventArgs& e) {
        int x = 0, y = 0;
        if (!mapPos(e, x, y)) return;
        MouseButton btn = MouseButton::Left;
        if (auto* mb = dynamic_cast<MouseButtonEventArgs*>(&e)) btn = mb->changedButton();
        const int button = btn == MouseButton::Right ? lrd::RdeskSession::BtnRight
                           : btn == MouseButton::Middle ? lrd::RdeskSession::BtnWheel
                                                        : lrd::RdeskSession::BtnLeft;
        runner->session.SendMouse(lrd::RdeskSession::MouseMask(lrd::RdeskSession::MouseUp, button),
                                  x, y);
    };

    // 后台：取 Key/凭据 → 连接 → 登录 → 泵帧
    ShellCtx::RunAsync([runner] {
        lrd::LinasApi api = runner->ctx.api();
        std::map<std::string, std::string> creds;
        api.rdeskCredentials(creds);
        auto it = creds.find(runner->peerId);
        runner->credHashB64 = (it != creds.end()) ? it->second : "";
        const lrd::UrlParts u = lrd::ParseUrl(runner->ctx.baseUrl);
        runner->wsHost = u.ok && !u.host.empty() ? u.host : "127.0.0.1";
        runner->wsPort = u.port;
        runner->wsPrefix = u.path == "/" ? "" : u.path;
        runner->wsTls = u.tls;
        runner->linasToken = runner->ctx.token;
        runner->start(runner->credHashB64, runner->linasToken);
    });
}

} // namespace linas

// ============ M1.6：通用清单页（同步/备份/挂载/审计/用户/磁盘/回收站） ============

namespace linas {

namespace {

/** 通用清单页：GET path → 行（行扁平化 k=v 文本行），preferredKeys 优先展示 */
void ShowJsonListPage(ShellCtx& ctx, const std::string& title, const std::string& desc,
                      const std::string& path, const std::string& containerKey,
                      const std::vector<std::string>& preferredKeys) {
    auto page = std::make_shared<StackPanel>();
    page->setOrientation(Orientation::Vertical);
    page->setSpacing(10);
    page->setMargin(Thickness(24.0f));
    page->add(MakeText(title, 24));
    if (!desc.empty()) page->add(MakeMuted(desc, 13));
    auto status = std::make_shared<TextBlock>("加载中…");
    status->setFontSize(13);
    status->setForeground(Color::fromRgb(0x5F6368));
    page->add(status);
    auto body = std::make_shared<StackPanel>();
    body->setOrientation(Orientation::Vertical);
    page->add(body);
    ctx.content->setContent(std::static_pointer_cast<Element>(page));

    ShellCtx::RunAsync([&ctx, body, status, path, containerKey, preferredKeys] {
        lrd::LinasApi api = ctx.api();
        std::vector<std::map<std::string, std::string>> rows;
        const bool ok = api.jsonRows(path, containerKey, rows);
        Dispatcher::instance().beginInvoke([body, status, rows, ok, preferredKeys] {
            status->setText(ok ? std::to_string(rows.size()) + " 行" : "读取失败（可能无权限）");
            status->setForeground(ok ? Color::fromRgb(0x5F6368) : Color::fromRgb(0xD93025));
            if (rows.empty()) return;
            for (const auto& row : rows) {
                auto line = std::make_shared<StackPanel>();
                line->setOrientation(Orientation::Horizontal);
                line->setSpacing(14);
                if (!preferredKeys.empty()) {
                    for (const auto& k : preferredKeys) {
                        auto it = row.find(k);
                        if (it == row.end()) continue;
                        line->add(MakeFixedText(RowText(it->second, 30), 170, 13));
                    }
                } else {
                    for (const auto& [k, v] : row) {
                        (void)k;
                        line->add(MakeFixedText(RowText(v, 24), 150, 13,
                                                Color::fromRgb(0x5F6368)));
                    }
                }
                body->add(MakeRow(line));
            }
        });
    });
}

} // namespace

void ShowSync(ShellCtx& ctx) {
    auto engine = std::make_shared<lrd::SyncEngine>(ctx.baseUrl, ctx.token);
    auto page = std::make_shared<StackPanel>();
    page->setOrientation(Orientation::Vertical);
    page->setSpacing(10);
    page->setMargin(Thickness(24.0f));
    page->add(MakeText("同步", 24));
    page->add(MakeMuted("同一文件夹优先桌面直连手机（/peer/*）；直连不可达时自动经服务端同步。", 13));

    auto status = std::make_shared<TextBlock>("加载中…");
    status->setFontSize(13);
    status->setForeground(Color::fromRgb(0x1A73E8));
    status->setTextWrapping(render::TextWrapping::Wrap);
    page->add(status);

    auto peerUrlBox = std::make_shared<TextBox>();
    peerUrlBox->setText(engine->directPeerUrl());
    auto peerTokenBox = std::make_shared<TextBox>();
    peerTokenBox->setText(engine->directPeerToken());
    auto peerSave = MakeBtn("保存直连配置", [engine, peerUrlBox, peerTokenBox, status] {
        engine->setDirectPeer(peerUrlBox->text(), peerTokenBox->text());
        status->setText("直连对端配置已保存");
    });
    auto peerRow = std::make_shared<StackPanel>();
    peerRow->setOrientation(Orientation::Horizontal);
    peerRow->setSpacing(8);
    peerRow->add(MakeMuted("对端地址：", 13));
    peerRow->add(peerUrlBox);
    peerRow->add(MakeMuted("直连令牌：", 13));
    peerRow->add(peerTokenBox);
    peerRow->add(peerSave);
    page->add(peerRow);

    auto body = std::make_shared<StackPanel>();
    body->setOrientation(Orientation::Vertical);
    body->setSpacing(8);
    page->add(body);
    ctx.content->setContent(std::static_pointer_cast<Element>(page));

    ShellCtx::RunAsync([engine, body, status] {
        std::vector<lrd::SyncFolderInfo> folders;
        std::string err;
        const bool ok = engine->fetchFolders(folders, err);
        std::vector<lrd::SyncDeviceInfo> devices;
        std::string devErr;
        std::string onlineLine;
        if (engine->fetchDevices(devices, devErr)) {
            onlineLine = "在线设备：";
            for (const auto& d : devices) {
                if (d.online) onlineLine += d.name + "(" + d.platform + ") ";
            }
            if (onlineLine == "在线设备：") onlineLine += "无";
        }
        Dispatcher::instance().beginInvoke([engine, body, status, folders, ok, err, onlineLine] {
            body->clear();
            if (!ok) {
                status->setText("读取同步文件夹失败：" + err);
                return;
            }
            status->setText(std::to_string(folders.size()) + " 个服务端同步文件夹；" + onlineLine);
            if (folders.empty()) {
                body->add(MakeMuted("服务端还没有同步配对，请先在手机/网页创建 Sync 下的配对文件夹。", 13));
                return;
            }
            for (const auto& f : folders) {
                auto row = std::make_shared<StackPanel>();
                row->setOrientation(Orientation::Vertical);
                row->setSpacing(4);
                row->add(MakeText(f.name + "  @private:/" + f.path + "  [" + f.direction + "]", 15));
                auto dirBox = std::make_shared<TextBox>();
                dirBox->setText(engine->localDir(f.id));
                auto saveBtn = MakeBtn("保存目录", [engine, f, dirBox, status] {
                    engine->setLocalDir(f.id, dirBox->text());
                    status->setText("已保存本地目录：" + dirBox->text());
                });
                auto syncBtn = MakeBtn("自动同步", [engine, f, dirBox, status] {
                    engine->setLocalDir(f.id, dirBox->text());
                    status->setText("同步中（优先直连，失败走服务端）…");
                    ShellCtx::RunAsync([engine, f, status] {
                        const lrd::SyncFolderResult r = engine->syncAuto(f);
                        const std::string msg = r.ok() ? ("同步完成：" + r.summary)
                                                       : ("同步失败：" + r.error);
                        Dispatcher::instance().beginInvoke([status, msg] { status->setText(msg); });
                    });
                });
                auto hubBtn = MakeBtn("服务端同步", [engine, f, dirBox, status] {
                    engine->setLocalDir(f.id, dirBox->text());
                    status->setText("服务端同步中…");
                    ShellCtx::RunAsync([engine, f, status] {
                        const lrd::SyncFolderResult r = engine->syncHub(f);
                        const std::string msg = r.ok() ? ("服务端同步完成：" + r.summary)
                                                       : ("服务端同步失败：" + r.error);
                        Dispatcher::instance().beginInvoke([status, msg] { status->setText(msg); });
                    });
                });
                auto directBtn = MakeBtn("直连同步", [engine, f, dirBox, status] {
                    engine->setLocalDir(f.id, dirBox->text());
                    status->setText("直连同步中…");
                    ShellCtx::RunAsync([engine, f, status] {
                        const lrd::SyncFolderResult r = engine->syncDirect(f);
                        const std::string msg = r.ok() ? ("直连同步完成：" + r.summary)
                                                       : ("直连同步失败：" + r.error);
                        Dispatcher::instance().beginInvoke([status, msg] { status->setText(msg); });
                    });
                });
                auto ops = std::make_shared<StackPanel>();
                ops->setOrientation(Orientation::Horizontal);
                ops->setSpacing(8);
                ops->add(MakeMuted("本地目录：", 13));
                ops->add(dirBox);
                ops->add(saveBtn);
                ops->add(syncBtn);
                ops->add(hubBtn);
                ops->add(directBtn);
                row->add(ops);
                body->add(MakeRow(row));
            }
        });
    });
}

// ============ 回收站（独立页；M1.6） ============

void ShowTrash(ShellCtx& ctx) {
    auto page = std::make_shared<StackPanel>();
    page->setOrientation(Orientation::Vertical);
    page->setSpacing(10);
    page->setMargin(Thickness(24.0f));
    page->add(MakeText("回收站", 24));
    page->add(MakeMuted("已删除文件暂存于此（按共享区分）；「清空」为永久删除。", 13));
    auto toolbar = std::make_shared<StackPanel>();
    toolbar->setOrientation(Orientation::Horizontal);
    toolbar->setSpacing(8);
    auto purgeBtn = MakeBtn("清空回收站", nullptr);
    auto refreshBtn = MakeBtn("刷新", nullptr);
    toolbar->add(purgeBtn);
    toolbar->add(refreshBtn);
    page->add(toolbar);
    auto status = std::make_shared<TextBlock>("加载中…");
    status->setFontSize(13);
    status->setForeground(Color::fromRgb(0x5F6368));
    page->add(status);
    auto body = std::make_shared<StackPanel>();
    body->setOrientation(Orientation::Vertical);
    page->add(body);
    ctx.content->setContent(std::static_pointer_cast<Element>(page));

    auto load = std::make_shared<std::function<void()>>();
    *load = [ctx, body, status, load]() {
        ShellCtx::RunAsync([ctx, body, status, load] {
            lrd::LinasApi api = ctx.api();
            std::vector<std::map<std::string, std::string>> rows;
            bool enabled = true;
            api.trashRows(rows, enabled);
            Dispatcher::instance().beginInvoke([body, status, rows, enabled, load, ctx] {
                body->clear();
                status->setText(enabled ? (std::to_string(rows.size()) + " 项") : "回收站未启用");
                if (!enabled) {
                    body->add(MakeMuted("回收站功能未启用", 13));
                    return;
                }
                if (rows.empty()) {
                    body->add(MakeMuted("回收站为空", 13));
                    return;
                }
                for (const auto& row : rows) {
                    auto line = std::make_shared<StackPanel>();
                    line->setOrientation(Orientation::Horizontal);
                    line->setSpacing(12);
                    const std::string share = row.count("share") ? row.at("share") : "";
                    const std::string id = row.count("id") ? row.at("id") : "";
                    const std::string path = row.count("path") ? row.at("path") : "";
                    const bool isDir = row.count("isDir") && row.at("isDir") == "true";
                    line->add(MakeFixedText(RowText(path, 32), 300, 12));
                    line->add(MakeFixedText(isDir ? "目录" : HumanSize(
                                  row.count("size") ? std::atoll(row.at("size").c_str()) : 0),
                              90, 12, Color::fromRgb(0x5F6368)));
                    line->add(MakeFixedText(RowText(share, 16), 110, 12,
                                            Color::fromRgb(0x5F6368)));
                    if (!id.empty()) {
                        line->add(MakeBtn("还原", [ctx, share, id, load] {
                            ShellCtx::RunAsync([ctx, share, id] {
                                lrd::LinasApi api = ctx.api();
                                std::string err;
                                api.trashRestore(share, id, err);
                            }, [load] { (*load)(); });
                        }));
                        line->add(MakeBtn("永久删除", [ctx, share, id, load] {
                            ShellCtx::RunAsync([ctx, share, id] {
                                lrd::LinasApi api = ctx.api();
                                std::string err;
                                api.trashPurgeOne(share, id, err);
                            }, [load] { (*load)(); });
                        }));
                    }
                    body->add(MakeRow(line));
                }
            });
        });
    };
    purgeBtn->Click += [ctx, purgeBtn, load, confirmed = false](Object&, EventArgs&) mutable {
        if (!confirmed) {
            confirmed = true;
            purgeBtn->setContent(std::string_view("确认清空？（永久删除）"));
            return;
        }
        purgeBtn->setContent(std::string_view("清空回收站"));
        ShellCtx::RunAsync([ctx] {
            lrd::LinasApi api = ctx.api();
            api.trashPurge("");
        }, [] {});
    };
    refreshBtn->Click += [load](Object&, EventArgs&) { (*load)(); };
    (*load)();
}

// ============ 表格页（对齐 web 的 thead/tbody 样式：聚合/备份/用户/审计） ============

namespace {

enum class TableFormat { Text, Time, Bool, Size };

struct TableCol {
    std::string title;
    std::string key;
    float width = 0;                      // 0 = Star（自适应）
    TableFormat fmt = TableFormat::Text;
};

std::string FormatEpoch(const std::string& v) {
    if (v.empty()) return "-";
    long long n = std::atoll(v.c_str());
    if (n > 1000000000000LL) n /= 1000;   // 毫秒时间戳
    return TimeStr(n);
}

std::string TableCellText(const TableCol& c, const std::map<std::string, std::string>& row) {
    auto it = row.find(c.key);
    if (it == row.end() || it->second.empty()) return "-";
    switch (c.fmt) {
    case TableFormat::Time: return FormatEpoch(it->second);
    case TableFormat::Bool: return it->second == "true" || it->second == "1" ? "是" : "否";
    case TableFormat::Size: {
        const long long n = std::atoll(it->second.c_str());
        return n > 0 ? HumanSize(n) : "不限";
    }
    default: return it->second;
    }
}

std::shared_ptr<Grid> MakeTableGrid(const std::vector<TableCol>& cols, bool header) {
    auto grid = std::make_shared<Grid>();
    for (const auto& c : cols)
        grid->columnDefinitions().push_back(
            {c.width > 0 ? GridLength::Pixel(c.width) : GridLength::Star(1)});
    grid->setColumnSpacing(12);
    for (size_t i = 0; i < cols.size(); ++i) {
        std::shared_ptr<Element> cell;
        if (header) {
            cell = MakeFixedText(cols[i].title, cols[i].width > 0 ? cols[i].width : 200, 12,
                                 Color::fromRgb(0x9CA3AF));
        } else {
            cell = MakeFixedText("", cols[i].width > 0 ? cols[i].width : 200, 13);
        }
        Grid::setColumn(cell.get(), static_cast<int>(i));
        grid->add(cell);
    }
    return grid;
}

void ShowTablePage(ShellCtx& ctx, const std::string& title, const std::string& desc,
                   const std::string& path, const std::string& containerKey,
                   const std::vector<TableCol>& cols) {
    auto page = std::make_shared<StackPanel>();
    page->setOrientation(Orientation::Vertical);
    page->setSpacing(10);
    page->setMargin(Thickness(24.0f));
    page->add(MakeText(title, 24));
    if (!desc.empty()) page->add(MakeMuted(desc, 13));

    auto toolbar = std::make_shared<StackPanel>();
    toolbar->setOrientation(Orientation::Horizontal);
    toolbar->setSpacing(8);
    auto refreshBtn = MakeBtn("刷新", nullptr);
    toolbar->add(refreshBtn);
    auto status = MakeMuted("加载中…", 12);
    status->setVerticalAlignment(VerticalAlignment::Center);
    toolbar->add(status);
    page->add(toolbar);

    page->add(std::static_pointer_cast<Element>(MakeTableGrid(cols, true)));

    auto body = std::make_shared<StackPanel>();
    body->setOrientation(Orientation::Vertical);
    body->setSpacing(2);
    page->add(body);
    ctx.content->setContent(std::static_pointer_cast<Element>(page));

    auto load = std::make_shared<std::function<void()>>();
    *load = [&ctx, body, status, path, containerKey, cols]() {
        status->setText("加载中…");
        ShellCtx::RunAsync([&ctx, body, status, path, containerKey, cols] {
            lrd::LinasApi api = ctx.api();
            std::vector<std::map<std::string, std::string>> rows;
            const bool ok = api.jsonRows(path, containerKey, rows);
            Dispatcher::instance().beginInvoke(
                [body, status, rows, ok, cols] {
                    body->clear();
                    status->setText(ok ? ("共 " + std::to_string(rows.size()) + " 条")
                                       : "读取失败（或没有权限）");
                    status->setForeground(ok ? Color::fromRgb(0x5F6368)
                                             : Color::fromRgb(0xD93025));
                    if (rows.empty()) {
                        body->add(MakeMuted("暂无记录", 13));
                        return;
                    }
                    for (const auto& row : rows) {
                        auto grid = std::make_shared<Grid>();
                        for (const auto& c : cols)
                            grid->columnDefinitions().push_back(
                                {c.width > 0 ? GridLength::Pixel(c.width)
                                             : GridLength::Star(1)});
                        grid->setColumnSpacing(12);
                        for (size_t i = 0; i < cols.size(); ++i) {
                            auto cell = MakeText(TableCellText(cols[i], row), 13);
                            const float w = cols[i].width > 0 ? cols[i].width : 200;
                            cell->setWidth(w);
                            cell->setTextWrapping(render::TextWrapping::NoWrap);
                            cell->setTextTrimming(render::TextTrimming::CharacterEllipsis);
                            Grid::setColumn(cell.get(), static_cast<int>(i));
                            grid->add(std::static_pointer_cast<Element>(cell));
                        }
                        auto border = std::make_shared<Border>();
                        border->setBackground(Color::fromRgb(0xFFFFFF));
                        border->setPadding(Thickness(12.0f, 6.0f, 12.0f, 6.0f));
                        border->setCornerRadius(6.0f);
                        border->setChild(std::static_pointer_cast<Element>(grid));
                        body->add(std::static_pointer_cast<Element>(border));
                    }
                });
        }, [] {});
    };
    refreshBtn->Click += [load](Object&, EventArgs&) { (*load)(); };
    (*load)();
}

} // namespace

namespace {

std::string DriverLabel(const std::string& driver) {
    if (driver == "local") return "本地文件夹";
    if (driver == "smb") return "SMB";
    if (driver == "webdav") return "WebDAV";
    if (driver == "ftp") return "FTP";
    if (driver == "sftp") return "SFTP";
    if (driver == "baidu") return "百度网盘";
    if (driver == "aliyun") return "阿里云盘";
    if (driver == "quark") return "夸克网盘";
    return driver.empty() ? "其它" : driver;
}

} // namespace

void ShowMounts(ShellCtx& ctx) {
    struct State {
        std::vector<lrd::LinasApi::MountInfo> mounts;
        long long id = 0;
        std::string path;
        bool loading = false;
        std::shared_ptr<StackPanel> side;
        std::shared_ptr<StackPanel> crumbs;
        std::shared_ptr<StackPanel> list;
        std::shared_ptr<TextBlock> status;
    };
    auto st = std::make_shared<State>();

    auto page = std::make_shared<Grid>();
    page->columns({GridLength::Pixel(190), GridLength::Star(1)});
    page->setColumnSpacing(16);
    page->setMargin(Thickness(24.0f));

    // 左侧：挂载分组
    auto sideScroll = std::make_shared<ScrollViewer>();
    sideScroll->setVerticalScrollBarVisibility(ScrollBarVisibility::Auto);
    st->side = std::make_shared<StackPanel>();
    st->side->setOrientation(Orientation::Vertical);
    sideScroll->setContent(std::static_pointer_cast<Element>(st->side));
    Grid::setColumn(sideScroll.get(), 0);
    page->add(std::static_pointer_cast<Element>(sideScroll));

    // 右侧：标题 + 面包屑 + 表格
    auto right = std::make_shared<StackPanel>();
    right->setOrientation(Orientation::Vertical);
    right->setSpacing(8);
    right->add(MakeText("聚合", 20));

    auto bar = std::make_shared<StackPanel>();
    bar->setOrientation(Orientation::Horizontal);
    bar->setSpacing(6);
    st->crumbs = std::make_shared<StackPanel>();
    st->crumbs->setOrientation(Orientation::Horizontal);
    st->crumbs->setSpacing(2);
    st->crumbs->setVerticalAlignment(VerticalAlignment::Center);

    st->status = MakeMuted("", 12);
    right->add(std::static_pointer_cast<Element>(bar));

    auto header = std::make_shared<Border>();
    header->setPadding(Thickness(12.0f, 6.0f, 12.0f, 6.0f));
    {
        auto g = std::make_shared<Grid>();
        g->columns({GridLength::Star(1), GridLength::Pixel(90),
                    GridLength::Pixel(150), GridLength::Pixel(180)});
        g->setColumnSpacing(8);
        auto h1 = MakeMuted("名称", 12);
        auto h2 = MakeFixedText("大小", 90, 12, Color::fromRgb(0x9CA3AF));
        auto h3 = MakeFixedText("修改时间", 150, 12, Color::fromRgb(0x9CA3AF));
        auto h4 = MakeFixedText("操作", 180, 12, Color::fromRgb(0x9CA3AF));
        Grid::setColumn(h1.get(), 0);
        Grid::setColumn(h2.get(), 1);
        Grid::setColumn(h3.get(), 2);
        Grid::setColumn(h4.get(), 3);
        g->add(std::static_pointer_cast<Element>(h1));
        g->add(std::static_pointer_cast<Element>(h2));
        g->add(std::static_pointer_cast<Element>(h3));
        g->add(std::static_pointer_cast<Element>(h4));
        header->setChild(std::static_pointer_cast<Element>(g));
    }
    right->add(std::static_pointer_cast<Element>(header));

    st->list = std::make_shared<StackPanel>();
    st->list->setOrientation(Orientation::Vertical);
    st->list->setSpacing(2);
    right->add(std::static_pointer_cast<Element>(st->list));

    auto scroll = std::make_shared<ScrollViewer>();
    scroll->setVerticalScrollBarVisibility(ScrollBarVisibility::Auto);
    Grid::setColumn(right.get(), 1);
    scroll->setContent(std::static_pointer_cast<Element>(right));
    page->add(std::static_pointer_cast<Element>(scroll));
    right->add(std::static_pointer_cast<Element>(st->status));
    ctx.content->setContent(std::static_pointer_cast<Element>(page));

    auto load = std::make_shared<std::function<void()>>();
    std::weak_ptr<State> weak = st;

    // 左侧渲染（每次选中变化重建，更新高亮）
    std::shared_ptr<std::function<void()>> renderSide;
    renderSide = std::make_shared<std::function<void()>>();
    {
        auto fn = std::make_shared<std::function<void()>>();
        std::weak_ptr<std::function<void()>> wfn = fn;
        *fn = [weak, load, wfn, renderSide]() {
            auto s = weak.lock();
            if (!s) return;
            s->side->clear();
            std::vector<std::string> drivers;
            for (const auto& m : s->mounts) {
                if (!m.enabled) continue;
                if (std::find(drivers.begin(), drivers.end(), m.driver) == drivers.end())
                    drivers.push_back(m.driver);
            }
            for (const auto& drv : drivers) {
                auto title = MakeMuted(DriverLabel(drv), 12);
                title->setMargin(Thickness(6.0f, 12.0f, 6.0f, 4.0f));
                s->side->add(std::static_pointer_cast<Element>(title));
                for (const auto& m : s->mounts) {
                    if (!m.enabled || m.driver != drv) continue;
                    const bool active = s->id == m.id;
                    auto box = std::make_shared<Border>();
                    box->setBackground(Color::fromRgb(active ? 0xE8F0FE : 0xFFFFFF));
                    box->setCornerRadius(6.0f);
                    box->setHeight(32);
                    box->setPadding(Thickness(10.0f, 0.0f, 10.0f, 0.0f));
                    auto label = MakeText(m.name, 13);
                    label->setForeground(Color::fromRgb(active ? 0x2563EB : 0x374151));
                    label->setVerticalAlignment(VerticalAlignment::Center);
                    label->setWidth(160);
                    label->setTextWrapping(render::TextWrapping::NoWrap);
                    label->setTextTrimming(render::TextTrimming::CharacterEllipsis);
                    box->setChild(std::static_pointer_cast<Element>(label));
                    const long long id = m.id;
                    auto loadFn = load;
                    auto rsWeak = wfn;
                    box->MouseDown += [weak, loadFn, rsWeak, id](Object&, MouseEventArgs&) {
                        auto s2 = weak.lock();
                        if (!s2 || s2->id == id) return;
                        s2->id = id;
                        s2->path.clear();
                        if (auto rs = rsWeak.lock()) (*rs)();
                        (*loadFn)();
                    };
                    s->side->add(std::static_pointer_cast<Element>(box));
                }
            }
        };
        *renderSide = *fn;
    }

    // 面包屑（↑ + 挂载名 › 路径分段）
    std::weak_ptr<std::function<void()>> wload = load;
    auto rebuildCrumbs = [weak, wload]() {
        auto s = weak.lock();
        if (!s) return;
        s->crumbs->clear();
        std::string rootName;
        for (const auto& m : s->mounts)
            if (m.id == s->id) rootName = m.name;
        auto addCrumb = [weak, wload, s](const std::string& text, const std::string& target) {
            auto btn = MakeBtn(RowText(text, 16), [weak, wload, target] {
                auto s2 = weak.lock();
                if (!s2 || s2->path == target) return;
                s2->path = target;
                if (auto f = wload.lock()) (*f)();
            });
            btn->setHeight(26);
            s->crumbs->add(btn);
        };
        addCrumb(rootName, "");
        std::string acc;
        size_t pos = 0;
        while (pos <= s->path.size()) {
            const size_t slash = s->path.find('/', pos);
            const std::string seg = slash == std::string::npos ? s->path.substr(pos)
                                                               : s->path.substr(pos, slash - pos);
            if (!seg.empty()) {
                acc = acc.empty() ? seg : acc + "/" + seg;
                s->crumbs->add(MakeMuted("›", 12));
                addCrumb(seg, acc);
            }
            if (slash == std::string::npos) break;
            pos = slash + 1;
        }
    };

    auto upBtn = MakeBtn("↑", [weak, load] {
        auto s = weak.lock();
        if (!s) return;
        const size_t slash = s->path.rfind('/');
        s->path = slash == std::string::npos ? "" : s->path.substr(0, slash);
        (*load)();
    });
    upBtn->setHeight(26);
    bar->add(upBtn);
    bar->add(std::static_pointer_cast<Element>(st->crumbs));

    *load = [&ctx, weak, rebuildCrumbs, load]() {
        auto s = weak.lock();
        if (!s || s->id == 0 || s->loading) return;
        s->loading = true;
        s->status->setText("加载中…");
        const long long id = s->id;
        const std::string rel = s->path;
        auto entries = std::make_shared<std::vector<lrd::LinasApi::FileEntry>>();
        auto ro = std::make_shared<bool>(false);
        auto err = std::make_shared<std::string>();
        auto ok = std::make_shared<bool>(false);
        ShellCtx::RunAsync([&ctx, id, rel, entries, ro, err, ok] {
            lrd::LinasApi api = ctx.api();
            *ok = api.mountDirList(id, rel, *entries, *ro, *err);
        }, [&ctx, weak, entries, ro, err, ok, id, rel, rebuildCrumbs, load] {
            auto s = weak.lock();
            if (!s) return;
            s->loading = false;
            if (id != s->id || rel != s->path) return;
            rebuildCrumbs();
            s->list->clear();
            if (!*ok) {
                s->status->setText(*err);
                s->status->setForeground(Color::fromRgb(0xD93025));
                return;
            }
            s->status->setForeground(Color::fromRgb(0x5F6368));
            s->status->setText(std::to_string(entries->size()) + " 项" +
                               (*ro ? " · 只读" : ""));
            if (entries->empty()) {
                s->list->add(MakeMuted("这里还是空的", 13));
                return;
            }
            for (const auto& e : *entries) {
                auto g = std::make_shared<Grid>();
                g->columns({GridLength::Star(1), GridLength::Pixel(90),
                            GridLength::Pixel(150), GridLength::Pixel(180)});
                g->setColumnSpacing(8);
                auto nameCell = std::make_shared<StackPanel>();
                nameCell->setOrientation(Orientation::Horizontal);
                nameCell->setSpacing(6);
                auto icon = std::make_shared<FontIcon>();
                icon->setGlyph(e.isDir ? "\uE8B7" : "\uE8A5");
                icon->setFontSize(14);
                nameCell->add(std::static_pointer_cast<Element>(icon));
                auto name = MakeText(e.name, 13);
                name->setWidth(200);
                name->setTextWrapping(render::TextWrapping::NoWrap);
                name->setTextTrimming(render::TextTrimming::CharacterEllipsis);
                nameCell->add(std::static_pointer_cast<Element>(name));
                Grid::setColumn(nameCell.get(), 0);
                g->add(std::static_pointer_cast<Element>(nameCell));

                auto sizeCell = MakeFixedText(e.isDir ? "—" : HumanSize(e.size), 90, 13,
                                              Color::fromRgb(0x5F6368));
                Grid::setColumn(sizeCell.get(), 1);
                g->add(std::static_pointer_cast<Element>(sizeCell));
                auto timeCell = MakeFixedText(TimeStr(e.mtime), 150, 13,
                                              Color::fromRgb(0x5F6368));
                Grid::setColumn(timeCell.get(), 2);
                g->add(std::static_pointer_cast<Element>(timeCell));

                auto acts = std::make_shared<StackPanel>();
                acts->setOrientation(Orientation::Horizontal);
                acts->setSpacing(6);
                if (e.isDir) {
                    const std::string target = e.path;
                    acts->add(MakeBtn("打开", [weak, load, target] {
                        auto s2 = weak.lock();
                        if (!s2) return;
                        s2->path = target;
                        (*load)();
                    }));
                } else {
                    const std::string rel2 = e.path;
                    const std::string name2 = e.name;
                    const long long id2 = id;
                    acts->add(MakeBtn("下载", [&ctx, weak, id2, rel2, name2] {
                        auto s = weak.lock();
                        if (!s) return;
                        const std::string dir = HomeDir() + "/Downloads";
                        lrd::MakeDirsUtf8(dir);
                        const std::string savePath = UniqueSavePath(dir, name2);
                        s->status->setText("下载中：" + name2 + " → " + savePath);
                        ShellCtx::RunAsync([&ctx, id2, rel2, savePath] {
                            lrd::LinasApi api = ctx.api();
                            size_t size = 0;
                            std::string err;
                            api.mountDownload(id2, rel2, savePath, &size, err);
                        }, [weak, savePath] {
                            auto s2 = weak.lock();
                            if (!s2) return;
                            s2->status->setText("下载完成：" + savePath);
                        });
                    }));
                }
                Grid::setColumn(acts.get(), 3);
                g->add(std::static_pointer_cast<Element>(acts));

                auto border = std::make_shared<Border>();
                border->setBackground(Color::fromRgb(0xFFFFFF));
                border->setPadding(Thickness(12.0f, 6.0f, 12.0f, 6.0f));
                border->setCornerRadius(6.0f);
                border->setChild(std::static_pointer_cast<Element>(g));
                s->list->add(std::static_pointer_cast<Element>(border));
            }
        });
    };

    // 首次加载挂载清单
    ShellCtx::RunAsync([&ctx, st] {
        lrd::LinasApi api = ctx.api();
        api.mountsList(st->mounts);
    }, [weak, renderSide, load] {
        auto s = weak.lock();
        if (!s) return;
        (*renderSide)();
        if (!s->mounts.empty()) {
            s->id = s->mounts.front().id;
            (*renderSide)();
            (*load)();
        } else {
            s->status->setText("暂无挂载点");
        }
    });
}

void ShowBackup(ShellCtx& ctx) {
    ShowTablePage(ctx, "备份", "备份任务清单", "/api/backup/tasks", "",
                  {{"名称", "name", 150},
                   {"源", "source", 160},
                   {"目标", "target", 160},
                   {"启用", "enabled", 56, TableFormat::Bool},
                   {"上次执行", "lastRun", 140, TableFormat::Time}});
}

void ShowUsers(ShellCtx& ctx) {
    auto page = std::make_shared<StackPanel>();
    page->setOrientation(Orientation::Vertical);
    page->setSpacing(10);
    page->setMargin(Thickness(24.0f));
    page->add(MakeText("用户", 24));
    page->add(MakeMuted("账号、组、配额与限速（管理员）", 13));

    // 新建用户
    auto createRow = std::make_shared<StackPanel>();
    createRow->setOrientation(Orientation::Horizontal);
    createRow->setSpacing(8);
    auto nameBox = std::make_shared<TextBox>();
    nameBox->setPlaceholderText("用户名");
    nameBox->setWidth(130);
    createRow->add(nameBox);
    auto passBox = std::make_shared<PasswordBox>();
    passBox->setPlaceholderText("初始密码");
    passBox->setWidth(130);
    createRow->add(passBox);
    auto roleBox = std::make_shared<ComboBox>();
    roleBox->setWidth(90);
    roleBox->addItem("user");
    roleBox->addItem("admin");
    roleBox->setSelectedIndex(0);
    createRow->add(roleBox);
    auto status = MakeMuted("加载中…", 12);
    status->setVerticalAlignment(VerticalAlignment::Center);
    auto refreshBtn = MakeBtn("刷新", nullptr);
    createRow->add(std::static_pointer_cast<Element>(MakeBtn("创建", [&ctx, nameBox, passBox,
                                                                  roleBox, status] {
        const std::string name = nameBox->text();
        const std::string pass = passBox->password();
        const std::string role = roleBox->selectedIndex() == 1 ? "admin" : "user";
        if (name.empty() || pass.empty()) {
            SetStatus(status, "请填写用户名与初始密码", true);
            return;
        }
        SetStatus(status, "创建中…");
        ShellCtx::RunAsync([&ctx, name, pass, role] {
            lrd::LinasApi api = ctx.api();
            std::string err;
            api.userCreate(name, pass, role, err);
        }, [&ctx, status, name] {
            SetStatus(status, "已创建用户：" + name);
            linas::ShowUsers(ctx);
        });
    })));
    createRow->add(std::static_pointer_cast<Element>(refreshBtn));
    createRow->add(std::static_pointer_cast<Element>(status));
    page->add(std::static_pointer_cast<Element>(createRow));

    // 内联编辑区（配额/限速/角色）
    auto editor = std::make_shared<StackPanel>();
    editor->setOrientation(Orientation::Horizontal);
    editor->setSpacing(8);
    editor->setVisibility(Visibility::Collapsed);
    page->add(std::static_pointer_cast<Element>(editor));

    // 表头
    auto header = std::make_shared<Border>();
    header->setPadding(Thickness(12.0f, 6.0f, 12.0f, 6.0f));
    {
        auto g = std::make_shared<Grid>();
        g->columns({GridLength::Pixel(48), GridLength::Star(1), GridLength::Pixel(80),
                    GridLength::Pixel(90), GridLength::Pixel(90), GridLength::Pixel(90),
                    GridLength::Pixel(250)});
        g->setColumnSpacing(8);
        const char* titles[] = {"ID", "用户名", "组", "配额", "上传", "下载", "操作"};
        const float widths[] = {48, 200, 80, 90, 90, 90, 250};
        for (int i = 0; i < 7; ++i) {
            auto t = MakeFixedText(titles[i], widths[i], 12, Color::fromRgb(0x9CA3AF));
            Grid::setColumn(t.get(), i);
            g->add(std::static_pointer_cast<Element>(t));
        }
        header->setChild(std::static_pointer_cast<Element>(g));
    }
    page->add(std::static_pointer_cast<Element>(header));

    auto body = std::make_shared<StackPanel>();
    body->setOrientation(Orientation::Vertical);
    body->setSpacing(2);
    page->add(std::static_pointer_cast<Element>(body));
    ctx.content->setContent(std::static_pointer_cast<Element>(page));

    auto load = std::make_shared<std::function<void()>>();
    *load = [&ctx, body, status, editor, load]() {
        status->setText("加载中…");
        ShellCtx::RunAsync([&ctx, body, status, editor, load] {
            lrd::LinasApi api = ctx.api();
            std::vector<std::map<std::string, std::string>> rows;
            const bool ok = api.jsonRows("/api/users", "", rows);
            Dispatcher::instance().beginInvoke([&ctx, body, status, editor, rows, ok, load] {
                body->clear();
                status->setText(ok ? ("共 " + std::to_string(rows.size()) + " 个用户")
                                   : "读取失败（或没有权限）");
                status->setForeground(ok ? Color::fromRgb(0x5F6368)
                                         : Color::fromRgb(0xD93025));
                if (!ok || rows.empty()) {
                    body->add(MakeMuted("暂无用户", 13));
                    return;
                }
                auto showEditor = [editor](const std::string& title,
                                           std::function<std::shared_ptr<Element>()> fields,
                                           std::function<void()> save) {
                    editor->clear();
                    editor->setVisibility(Visibility::Visible);
                    editor->add(MakeMuted(title, 12));
                    editor->add(fields());
                    auto saveBtn = MakeBtn("保存", save);
                    editor->add(std::static_pointer_cast<Element>(saveBtn));
                    editor->add(std::static_pointer_cast<Element>(MakeBtn("取消", [editor] {
                        editor->clear();
                        editor->setVisibility(Visibility::Collapsed);
                    })));
                };
                for (const auto& row : rows) {
                    const std::string name = row.count("name") ? row.at("name") : "";
                    const std::string role = row.count("role") ? row.at("role") : "";
                    const long long quota = row.count("quota") ? std::atoll(row.at("quota").c_str()) : 0;
                    const long long up = row.count("uploadKbps") ? std::atoll(row.at("uploadKbps").c_str()) : 0;
                    const long long down = row.count("downloadKbps") ? std::atoll(row.at("downloadKbps").c_str()) : 0;

                    auto g = std::make_shared<Grid>();
                    g->columns({GridLength::Pixel(48), GridLength::Star(1), GridLength::Pixel(80),
                                GridLength::Pixel(90), GridLength::Pixel(90), GridLength::Pixel(90),
                                GridLength::Pixel(250)});
                    g->setColumnSpacing(8);
                    auto idCell = MakeFixedText(row.count("id") ? row.at("id") : "-", 48, 13,
                                                Color::fromRgb(0x5F6368));
                    auto nameCell = MakeText(name, 13);
                    nameCell->setWidth(200);
                    nameCell->setTextWrapping(render::TextWrapping::NoWrap);
                    nameCell->setTextTrimming(render::TextTrimming::CharacterEllipsis);
                    auto roleCell = MakeFixedText(role, 80, 13, Color::fromRgb(0x5F6368));
                    auto quotaCell = MakeFixedText(quota > 0 ? HumanSize(quota) : "不限", 90, 13,
                                                   Color::fromRgb(0x5F6368));
                    auto upCell = MakeFixedText(up > 0 ? std::to_string(up) : "不限", 90, 13,
                                                Color::fromRgb(0x5F6368));
                    auto downCell = MakeFixedText(down > 0 ? std::to_string(down) : "不限", 90, 13,
                                                  Color::fromRgb(0x5F6368));
                    auto acts = std::make_shared<StackPanel>();
                    acts->setOrientation(Orientation::Horizontal);
                    acts->setSpacing(6);
                    acts->add(MakeBtn("配额", [&ctx, name, quota, editor, status, load, showEditor] {
                        auto box = std::make_shared<TextBox>();
                        box->setPlaceholderText("配额 GB（0=不限）");
                        box->setWidth(150);
                        box->setText(quota > 0 ? std::to_string(quota / (1024LL * 1024 * 1024)) : "0");
                        auto owner = std::make_shared<StackPanel>();
                        owner->add(std::static_pointer_cast<Element>(box));
                        showEditor("设置配额：" + name, [owner] { return std::static_pointer_cast<Element>(owner); },
                                   [&ctx, name, box, editor, status, load] {
                                       const long long gb = std::atoll(box->text().c_str());
                                       SetStatus(status, "保存中…");
                                       ShellCtx::RunAsync([&ctx, name, gb] {
                                           lrd::LinasApi api = ctx.api();
                                           std::string err;
                                           api.userSetQuota(name, gb * 1024LL * 1024 * 1024, err);
                                       }, [&ctx, editor, load] {
                                           editor->clear();
                                           editor->setVisibility(Visibility::Collapsed);
                                           (*load)();
                                       });
                                   });
                    }));
                    acts->add(MakeBtn("限速", [&ctx, name, up, down, editor, status, load, showEditor] {
                        auto upBox = std::make_shared<TextBox>();
                        upBox->setPlaceholderText("上传 KB/s（0=不限）");
                        upBox->setWidth(130);
                        upBox->setText(std::to_string(up));
                        auto downBox = std::make_shared<TextBox>();
                        downBox->setPlaceholderText("下载 KB/s（0=不限）");
                        downBox->setWidth(130);
                        downBox->setText(std::to_string(down));
                        auto owner = std::make_shared<StackPanel>();
                        owner->setOrientation(Orientation::Horizontal);
                        owner->setSpacing(8);
                        owner->add(std::static_pointer_cast<Element>(upBox));
                        owner->add(std::static_pointer_cast<Element>(downBox));
                        showEditor("限速：" + name, [owner] { return std::static_pointer_cast<Element>(owner); },
                                   [&ctx, name, upBox, downBox, editor, load] {
                                       const int u = std::atoi(upBox->text().c_str());
                                       const int d = std::atoi(downBox->text().c_str());
                                       ShellCtx::RunAsync([&ctx, name, u, d] {
                                           lrd::LinasApi api = ctx.api();
                                           std::string err;
                                           api.userSetLimits(name, u, d, err);
                                       }, [&ctx, editor, load] {
                                           editor->clear();
                                           editor->setVisibility(Visibility::Collapsed);
                                           (*load)();
                                       });
                                   });
                    }));
                    acts->add(MakeBtn("改角色", [&ctx, name, role, editor, load, showEditor] {
                        auto combo = std::make_shared<ComboBox>();
                        combo->setWidth(100);
                        combo->addItem("user");
                        combo->addItem("admin");
                        combo->setSelectedIndex(role == "admin" ? 1 : 0);
                        auto owner = std::make_shared<StackPanel>();
                        owner->add(std::static_pointer_cast<Element>(combo));
                        showEditor("修改角色：" + name, [owner] { return std::static_pointer_cast<Element>(owner); },
                                   [&ctx, name, combo, editor, load] {
                                       const std::string nr = combo->selectedIndex() == 1 ? "admin" : "user";
                                       ShellCtx::RunAsync([&ctx, name, nr] {
                                           lrd::LinasApi api = ctx.api();
                                           std::string err;
                                           api.userSetRole(name, nr, err);
                                       }, [&ctx, editor, load] {
                                           editor->clear();
                                           editor->setVisibility(Visibility::Collapsed);
                                           (*load)();
                                       });
                                   });
                    }));
                    auto delBtn = std::make_shared<Button>("删除");
                    delBtn->Click += [&ctx, name, load, delBtn, confirmed = false](Object&, EventArgs&) mutable {
                        if (!confirmed) {
                            confirmed = true;
                            delBtn->setContent(std::string_view("确认删除"));
                            return;
                        }
                        ShellCtx::RunAsync([&ctx, name] {
                            lrd::LinasApi api = ctx.api();
                            std::string err;
                            api.userDelete(name, err);
                        }, [load] { (*load)(); });
                    };
                    acts->add(std::static_pointer_cast<Element>(delBtn));
                    Grid::setColumn(idCell.get(), 0);
                    Grid::setColumn(nameCell.get(), 1);
                    Grid::setColumn(roleCell.get(), 2);
                    Grid::setColumn(quotaCell.get(), 3);
                    Grid::setColumn(upCell.get(), 4);
                    Grid::setColumn(downCell.get(), 5);
                    Grid::setColumn(acts.get(), 6);
                    g->add(std::static_pointer_cast<Element>(idCell));
                    g->add(std::static_pointer_cast<Element>(nameCell));
                    g->add(std::static_pointer_cast<Element>(roleCell));
                    g->add(std::static_pointer_cast<Element>(quotaCell));
                    g->add(std::static_pointer_cast<Element>(upCell));
                    g->add(std::static_pointer_cast<Element>(downCell));
                    g->add(std::static_pointer_cast<Element>(acts));

                    auto border = std::make_shared<Border>();
                    border->setBackground(Color::fromRgb(0xFFFFFF));
                    border->setPadding(Thickness(12.0f, 6.0f, 12.0f, 6.0f));
                    border->setCornerRadius(6.0f);
                    border->setChild(std::static_pointer_cast<Element>(g));
                    body->add(std::static_pointer_cast<Element>(border));
                }
            });
        }, [] {});
    };
    refreshBtn->Click += [load](Object&, EventArgs&) { (*load)(); };
    (*load)();
}

void ShowAudit(ShellCtx& ctx) {
    auto page = std::make_shared<StackPanel>();
    page->setOrientation(Orientation::Vertical);
    page->setSpacing(10);
    page->setMargin(Thickness(24.0f));
    page->add(MakeText("审计", 24));
    page->add(MakeMuted("最近 200 条操作；统计按天汇总", 13));

    auto toolbar = std::make_shared<StackPanel>();
    toolbar->setOrientation(Orientation::Horizontal);
    toolbar->setSpacing(8);
    auto refreshBtn = MakeBtn("刷新", nullptr);
    auto exportBtn = MakeBtn("导出 CSV", nullptr);
    auto daysBox = std::make_shared<ComboBox>();
    daysBox->setWidth(90);
    for (const char* d : {"7 天", "14 天", "30 天", "90 天"}) daysBox->addItem(d);
    daysBox->setSelectedIndex(1);
    auto status = MakeMuted("加载中…", 12);
    status->setVerticalAlignment(VerticalAlignment::Center);
    toolbar->add(std::static_pointer_cast<Element>(refreshBtn));
    toolbar->add(std::static_pointer_cast<Element>(exportBtn));
    toolbar->add(std::static_pointer_cast<Element>(daysBox));
    toolbar->add(std::static_pointer_cast<Element>(status));
    page->add(std::static_pointer_cast<Element>(toolbar));

    // 统计柱状图容器
    auto chart = std::make_shared<StackPanel>();
    chart->setOrientation(Orientation::Horizontal);
    chart->setSpacing(4);
    chart->setHeight(90);
    chart->setVerticalAlignment(VerticalAlignment::Bottom);
    page->add(std::static_pointer_cast<Element>(chart));
    auto chartInfo = MakeMuted("", 12);
    page->add(std::static_pointer_cast<Element>(chartInfo));

    // 表头
    auto header = std::make_shared<Border>();
    header->setPadding(Thickness(12.0f, 6.0f, 12.0f, 6.0f));
    {
        auto g = std::make_shared<Grid>();
        g->columns({GridLength::Pixel(140), GridLength::Pixel(100), GridLength::Pixel(110),
                    GridLength::Star(1), GridLength::Pixel(160), GridLength::Pixel(56)});
        g->setColumnSpacing(12);
        const char* titles[] = {"时间", "用户", "来源", "动作", "对象", "结果"};
        const float widths[] = {140, 100, 110, 200, 160, 56};
        for (int i = 0; i < 6; ++i) {
            auto t = MakeFixedText(titles[i], widths[i], 12, Color::fromRgb(0x9CA3AF));
            Grid::setColumn(t.get(), i);
            g->add(std::static_pointer_cast<Element>(t));
        }
        header->setChild(std::static_pointer_cast<Element>(g));
    }
    page->add(std::static_pointer_cast<Element>(header));

    auto body = std::make_shared<StackPanel>();
    body->setOrientation(Orientation::Vertical);
    body->setSpacing(2);
    page->add(std::static_pointer_cast<Element>(body));
    ctx.content->setContent(std::static_pointer_cast<Element>(page));

    auto load = std::make_shared<std::function<void()>>();
    *load = [&ctx, body, status, chart, chartInfo, daysBox, load]() {
        const int days = daysBox->selectedIndex() == 0 ? 7
                       : daysBox->selectedIndex() == 2 ? 30
                       : daysBox->selectedIndex() == 3 ? 90 : 14;
        status->setText("加载中…");
        chart->clear();
        ShellCtx::RunAsync([&ctx, body, status, chart, chartInfo, days, load] {
            lrd::LinasApi api = ctx.api();
            std::vector<std::map<std::string, std::string>> rows;
            const bool ok = api.jsonRows("/api/audit?limit=200", "", rows);
            std::vector<std::pair<std::string, long long>> daily;
            long long total = 0, okCount = 0, failCount = 0;
            api.auditStats(days, daily, total, okCount, failCount);
            Dispatcher::instance().beginInvoke([body, status, chart, chartInfo, rows, ok, daily,
                                                total, okCount, failCount, days] {
                body->clear();
                status->setText(ok ? ("最近 " + std::to_string(rows.size()) + " 条")
                                   : "读取失败（或没有权限）");
                status->setForeground(ok ? Color::fromRgb(0x5F6368)
                                         : Color::fromRgb(0xD93025));
                // 柱状图：每日总数
                chart->clear();
                long long maxV = 1;
                for (auto& d : daily) maxV = std::max(maxV, d.second);
                for (const auto& d : daily) {
                    auto bar = std::make_shared<Border>();
                    bar->setWidth(12.0f);
                    const float h = 6.0f + 78.0f * static_cast<float>(d.second) /
                                               static_cast<float>(maxV);
                    bar->setHeight(h);
                    bar->setBackground(Color::fromRgb(0x2563EB));
                    bar->setCornerRadius(2.0f);
                    bar->setVerticalAlignment(VerticalAlignment::Bottom);
                    chart->add(std::static_pointer_cast<Element>(bar));
                }
                chartInfo->setText(daily.empty()
                    ? "暂无统计数据"
                    : ("统计 " + std::to_string(days) + " 天：共 " + std::to_string(total) +
                       " 次（成功 " + std::to_string(okCount) + " / 失败 " +
                       std::to_string(failCount) + "）"));
                if (!ok || rows.empty()) {
                    body->add(MakeMuted("暂无审计记录", 13));
                    return;
                }
                for (const auto& row : rows) {
                    auto g = std::make_shared<Grid>();
                    g->columns({GridLength::Pixel(140), GridLength::Pixel(100),
                                GridLength::Pixel(110), GridLength::Star(1),
                                GridLength::Pixel(160), GridLength::Pixel(56)});
                    g->setColumnSpacing(12);
                    const std::string ts = row.count("ts") ? FormatEpoch(row.at("ts")) : "-";
                    const std::string user = row.count("user") ? row.at("user") : "-";
                    const std::string ip = row.count("ip") ? row.at("ip") : "-";
                    const std::string action = row.count("action") ? row.at("action") : "-";
                    const std::string target = row.count("target") ? row.at("target") : "-";
                    const bool okRow = row.count("ok") &&
                                       (row.at("ok") == "true" || row.at("ok") == "1");
                    auto c0 = MakeFixedText(ts, 140, 13, Color::fromRgb(0x5F6368));
                    auto c1 = MakeFixedText(user, 100, 13, Color::fromRgb(0x5F6368));
                    auto c2 = MakeFixedText(ip, 110, 13, Color::fromRgb(0x5F6368));
                    auto c3 = MakeText(action, 13);
                    c3->setWidth(200);
                    c3->setTextWrapping(render::TextWrapping::NoWrap);
                    c3->setTextTrimming(render::TextTrimming::CharacterEllipsis);
                    auto c4 = MakeFixedText(target, 160, 13, Color::fromRgb(0x5F6368));
                    auto c5 = MakeFixedText(okRow ? "成功" : "失败", 56, 13,
                                            okRow ? Color::fromRgb(0x16A34A)
                                                  : Color::fromRgb(0xD93025));
                    Grid::setColumn(c0.get(), 0);
                    Grid::setColumn(c1.get(), 1);
                    Grid::setColumn(c2.get(), 2);
                    Grid::setColumn(c3.get(), 3);
                    Grid::setColumn(c4.get(), 4);
                    Grid::setColumn(c5.get(), 5);
                    g->add(std::static_pointer_cast<Element>(c0));
                    g->add(std::static_pointer_cast<Element>(c1));
                    g->add(std::static_pointer_cast<Element>(c2));
                    g->add(std::static_pointer_cast<Element>(c3));
                    g->add(std::static_pointer_cast<Element>(c4));
                    g->add(std::static_pointer_cast<Element>(c5));
                    auto border = std::make_shared<Border>();
                    border->setBackground(Color::fromRgb(0xFFFFFF));
                    border->setPadding(Thickness(12.0f, 6.0f, 12.0f, 6.0f));
                    border->setCornerRadius(6.0f);
                    border->setChild(std::static_pointer_cast<Element>(g));
                    body->add(std::static_pointer_cast<Element>(border));
                }
            });
        }, [] {});
    };
    refreshBtn->Click += [load](Object&, EventArgs&) { (*load)(); };
    daysBox->SelectionChanged += [load](Object&, EventArgs&) { (*load)(); };
    exportBtn->Click += [&ctx, status](Object&, EventArgs&) {
        const std::string dir = HomeDir() + "/Downloads";
        lrd::MakeDirsUtf8(dir);
        const std::string savePath = UniqueSavePath(dir, "audit.csv");
        SetStatus(status, "导出中…");
        ShellCtx::RunAsync([&ctx, savePath] {
            lrd::LinasApi api = ctx.api();
            size_t size = 0;
            std::string err;
            api.auditExport(savePath, &size, err);
        }, [status, savePath] {
            SetStatus(status, "已导出：" + savePath);
        });
    };
    (*load)();
}
// ============ 设置（Settings 项）：客户端与服务器信息 ============

void ShowSystem(ShellCtx& ctx) {
    auto page = std::make_shared<StackPanel>();
    page->setOrientation(Orientation::Vertical);
    page->setSpacing(10);
    page->setMargin(Thickness(24.0f));
    page->add(MakeText("设置", 24));
    page->add(MakeMuted("客户端登录信息 / 服务器状态 / 磁盘", 13));

    auto body = std::make_shared<StackPanel>();
    body->setOrientation(Orientation::Vertical);
    page->add(body);
    auto status = MakeMuted("加载中…", 12);
    page->add(status);
    ctx.content->setContent(std::static_pointer_cast<Element>(page));

    auto addRow = [body](const std::string& key, const std::string& value) {
        auto row = std::make_shared<StackPanel>();
        row->setOrientation(Orientation::Horizontal);
        row->setSpacing(10);
        row->add(MakeFixedText(key, 90, 13, Color::fromRgb(0x5F6368)));
        row->add(MakeText(value, 13));
        body->add(MakeRow(row));
    };

    addRow("账号", ctx.username + (ctx.role.empty() ? "" : "（" + ctx.role + "）"));

    // 服务器地址可编辑：保存后清登录态回到登录页（用新地址重新登录）
    auto serverRow = std::make_shared<StackPanel>();
    serverRow->setOrientation(Orientation::Horizontal);
    serverRow->setSpacing(8);
    serverRow->add(MakeFixedText("服务器地址", 90, 13, Color::fromRgb(0x5F6368)));
    auto serverBox = std::make_shared<TextBox>();
    serverBox->setText(ctx.baseUrl);
    serverBox->setWidth(340);
    serverRow->add(serverBox);
    serverRow->add(MakeBtn("保存并重连", [&ctx, serverBox] {
        std::string url = serverBox->text();
        while (!url.empty() && (url.back() == ' ' || url.back() == '/')) url.pop_back();
        if (url.empty() || !ctx.onServerChange) return;
        ctx.onServerChange(url);
    }));
    serverRow->add(MakeBtn("退出登录", [&ctx] {
        if (ctx.onLogout) ctx.onLogout();
    }));
    body->add(MakeRow(serverRow));

    ShellCtx::RunAsync([&ctx, body, status, addRow] {
        lrd::LinasApi api = ctx.api();
        std::string sysRaw, healthStatus = "-";
        std::vector<std::string> issues;
        std::vector<lrd::LinasApi::DiskInfo> disks;
        const bool sysOk = api.systemJson(sysRaw);
        api.health(healthStatus, issues);
        api.disks(disks);

        std::vector<std::pair<std::string, std::string>> rows;
        cJSON* sys = sysOk ? cJSON_Parse(sysRaw.c_str()) : nullptr;
        if (sys != nullptr) {
            rows.push_back({"版本", JsonStr(sys, "app") + " v" + JsonStr(sys, "version")});
            rows.push_back({"运行", std::to_string(JsonInt(sys, "uptime") / 60) + " 分 " +
                                       std::to_string(JsonInt(sys, "uptime") % 60) + " 秒"});
            rows.push_back({"监听", JsonStr(sys, "host") + ":" +
                                       std::to_string(JsonInt(sys, "port"))});
            cJSON* cfgv = cJSON_GetObjectItemCaseSensitive(sys, "config");
            if (cfgv != nullptr) rows.push_back({"数据库", JsonStr(cfgv, "database")});
            cJSON_Delete(sys);
        }
        rows.push_back({"健康", healthStatus});
        std::string healthDetail;
        for (auto& i : issues) healthDetail += (healthDetail.empty() ? "" : "；") + i;

        Dispatcher::instance().beginInvoke([body, status, addRow, rows, healthDetail, disks] {
            for (const auto& [k, v] : rows) addRow(k, v);
            if (!healthDetail.empty()) addRow("问题", healthDetail);
            for (const auto& d : disks) {
                const long long used = d.total > d.free ? d.total - d.free : 0;
                addRow("磁盘 " + d.mountPoint,
                       HumanSize(used) + " / " + HumanSize(d.total) + "（" + d.fsType + "）");
            }
            status->setText("共 " + std::to_string(rows.size() + disks.size()) + " 项");
        });
    });
}

// ============ 文件页搜索/回收站增强（补丁进 FileBrowser 由 main 调用） ============

} // namespace linas

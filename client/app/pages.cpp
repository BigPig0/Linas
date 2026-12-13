/**
 * @file pages.cpp
 * @brief Linas 客户端各业务模块页面（M1.5：既有模块在客户端落地）。
 *
 * API 与管理页 www/app.js 同源同语义；网络调用后台线程 + Dispatcher 回投。
 * 覆盖：概览 / 文件（浏览·下载·建目录·删除）/ 共享 / 媒体图库 / 视频 / 音乐 /
 * 下载任务 / 远控（设备列表，会话 UI 属 M2）/ 系统。
 */
#include "shell.h"

#include <rdcore/rdesk_link.h>
#include <rdcore/rdesk_session.h>
#include <rdcore/random.h>
#include <rdcore/path_util.h>

#include <core/DispatcherQueueTimer.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <thread>

#include <cJSON.h>

#include <core/Dispatcher.h>

#include <rdcore/log.h>

using namespace xamlui;

namespace linas {

// ============ 通用小件 ============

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
    page->setSpacing(10);
    page->setMargin(Thickness(24.0f));
    page->add(MakeText("概览", 24));
    auto status = std::make_shared<TextBlock>("加载中…");
    status->setFontSize(13);
    status->setForeground(Color::fromRgb(0x5F6368));
    page->add(status);
    auto body = std::make_shared<StackPanel>();
    body->setOrientation(Orientation::Vertical);
    page->add(body);
    ctx.content->setContent(std::static_pointer_cast<Element>(page));

    ShellCtx::RunAsync([&ctx, body, status] {
        lrd::LinasApi api = ctx.api();
        std::string sysRaw, healthStatus = "-";
        std::vector<std::string> issues;
        std::vector<lrd::LinasApi::ShareInfo> shares;
        std::vector<lrd::LinasApi::DiskInfo> disks;
        const bool sysOk = api.systemJson(sysRaw);
        api.health(healthStatus, issues);
        api.shares(shares);
        api.disks(disks);

        std::vector<std::pair<std::string, std::string>> rows;
        cJSON* sys = sysOk ? cJSON_Parse(sysRaw.c_str()) : nullptr;
        if (sys != nullptr) {
            rows.push_back({"欢迎", JsonStr(sys, "user")});
            rows.push_back({"程序", JsonStr(sys, "app") + " v" + JsonStr(sys, "version") +
                                        "，运行 " + std::to_string(JsonInt(sys, "uptime") / 60) +
                                        " 分 " + std::to_string(JsonInt(sys, "uptime") % 60) + " 秒"});
            rows.push_back({"监听", JsonStr(sys, "host") + ":" + std::to_string(JsonInt(sys, "port"))});
            cJSON* cfgv = cJSON_GetObjectItemCaseSensitive(sys, "config");
            if (cfgv != nullptr) rows.push_back({"数据库", JsonStr(cfgv, "database")});
            cJSON_Delete(sys);
        } else {
            rows.push_back({"错误", "无法读取系统信息"});
        }
        rows.push_back({"健康", healthStatus + (issues.empty()
            ? "" : "（" + [&] { std::string s; for (auto& i : issues) s += (s.empty() ? "" : "；") + i; return s; }() + "）")});
        rows.push_back({"共享", std::to_string(shares.size()) + " 个"});
        for (const auto& d : disks) {
            const long long used = d.total > d.free ? d.total - d.free : 0;
            rows.push_back({"磁盘 " + d.mountPoint,
                            HumanSize(used) + " / " + HumanSize(d.total) + "（" + d.fsType + "）"});
        }

        Dispatcher::instance().beginInvoke([body, status, rows] {
            status->setText("");
            for (const auto& [k, v] : rows) {
                auto row = std::make_shared<StackPanel>();
                row->setOrientation(Orientation::Horizontal);
                row->setSpacing(10);
                auto kt = MakeFixedText(k, 80, 13, Color::fromRgb(0x5F6368));
                row->add(kt);
                row->add(MakeText(v, 13));
                body->add(MakeRow(row));
            }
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
        locBox_->SelectionChanged += [this](Object&, EventArgs&) {
            const int idx = locBox_ ? locBox_->selectedIndex() : -1;
            if (idx < 0 || static_cast<size_t>(idx) >= roots_.size()) return;
            const std::string key = roots_[static_cast<size_t>(idx)].key;
            if (key == share_) return;
            share_ = key;
            path_.clear();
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
        upBox_ = std::make_shared<TextBox>();
        upBox_->setPlaceholderText("本地文件路径（如 D:\\photo.jpg）");
        upBox_->setWidth(215);
        actions->add(upBox_);
        actions->add(MakeBtn("上传", [this] { Upload(); }));
        mkBox_ = std::make_shared<TextBox>();
        mkBox_->setPlaceholderText("新建文件夹名");
        mkBox_->setWidth(130);
        actions->add(mkBox_);
        actions->add(MakeBtn("＋ 新建文件夹", [this] { Mkdir(); }));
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
        tools->add(searchBox_);
        tools->add(MakeBtn("搜索", [this] { Search(); }));
        sortBox_ = std::make_shared<ComboBox>();
        sortBox_->setWidth(110);
        for (const char* s : {"名称 ↑", "名称 ↓", "时间 ↓", "时间 ↑", "大小 ↓", "大小 ↑"})
            sortBox_->addItem(s);
        sortBox_->setSelectedIndex(0);
        sortBox_->SelectionChanged += [this](Object&, EventArgs&) { Load(); };
        tools->add(sortBox_);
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

        // ---- 表头（与数据行同样的内边距，保证列对齐）----
        {
            auto headerBorder = std::make_shared<Border>();
            headerBorder->setPadding(Thickness(12.0f, 6.0f, 12.0f, 6.0f));
            headerBorder->setChild(std::static_pointer_cast<Element>(MakeRowGrid(
                {MakeMuted("名称", 12),
                 MakeFixedText("大小", 90, 12, Color::fromRgb(0x9CA3AF)),
                 MakeFixedText("修改时间", 150, 12, Color::fromRgb(0x9CA3AF)),
                 MakeFixedText("操作", 230, 12, Color::fromRgb(0x9CA3AF))})));
            page->add(std::static_pointer_cast<Element>(headerBorder));
        }

        list_ = std::make_shared<StackPanel>();
        list_->setOrientation(Orientation::Vertical);
        list_->setSpacing(2);
        auto scroll = std::make_shared<ScrollViewer>();
        scroll->setVerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        scroll->setHeight(400);
        scroll->setContent(std::static_pointer_cast<Element>(list_));
        page->add(scroll);

        dlStatus_ = MakeMuted("", 12);
        page->add(dlStatus_);

        LoadRoots();
        return std::static_pointer_cast<Element>(page);
    }

    /** 表格行：名称 * / 大小 90 / 修改时间 150 / 操作 230 */
    static std::shared_ptr<Grid> MakeRowGrid(
        std::initializer_list<std::shared_ptr<Element>> cells) {
        auto grid = std::make_shared<Grid>();
        grid->columns({GridLength::Star(1), GridLength::Pixel(90),
                       GridLength::Pixel(150), GridLength::Pixel(230)});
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
            rootGlyph_->setGlyph(cur != nullptr && cur->kind == "private" ? "\uE72E" : "\uE8B7");
        if (kindLabel_)
            kindLabel_->setText(cur == nullptr ? "" :
                (cur->kind.empty() ? "" :
                 cur->kind == "private" ? "我的网盘 · 私有目录" : "本地文件夹"));
        if (locBox_ && locBox_->itemCount() != roots_.size()) {
            locBox_->clearItems();
            for (const auto& r : roots_) {
                std::string label = r.label.empty() ? r.key : r.label;
                if (r.kind == "private") label = label;
                else if (!r.kind.empty()) label = label;
                locBox_->addItem(label);
            }
        }
        if (locBox_) {
            for (size_t i = 0; i < roots_.size(); ++i)
                if (roots_[i].key == share_) locBox_->setSelectedIndex(static_cast<int>(i));
        }
        if (!crumbs_) return;
        crumbs_->clear();
        const std::string rootLabel = cur == nullptr || cur->label.empty() ? share_ : cur->label;
        auto addCrumb = [this](const std::string& text, const std::string& target) {
            auto btn = MakeBtn(RowText(text, 18), [this, target] {
                if (target == path_) return;
                path_ = target;
                pendingDelete_.clear();
                Load();
            });
            btn->setHeight(26);
            crumbs_->add(btn);
        };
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
                addCrumb(seg, acc);
            }
            if (slash == std::string::npos) break;
            pos = slash + 1;
        }
    }

    std::shared_ptr<StackPanel> MakeNameCell(const lrd::LinasApi::FileEntry& e) {
        auto cell = std::make_shared<StackPanel>();
        cell->setOrientation(Orientation::Horizontal);
        cell->setSpacing(6);
        auto icon = std::make_shared<FontIcon>();
        icon->setGlyph(e.isDir ? "\uE8B7" : "\uE8A5");
        icon->setFontSize(14);
        cell->add(icon);
        auto name = MakeText(e.name, 13);
        name->setWidth(220);   // 与 web 表格一致：超长省略，不侵入下一列
        name->setTextWrapping(render::TextWrapping::NoWrap);
        name->setTextTrimming(render::TextTrimming::CharacterEllipsis);
        cell->add(name);
        return cell;
    }

    std::shared_ptr<StackPanel> MakeActsCell(const lrd::LinasApi::FileEntry& e,
                                             const std::string& share) {
        auto cell = std::make_shared<StackPanel>();
        cell->setOrientation(Orientation::Horizontal);
        cell->setSpacing(6);
        if (e.isDir) {
            cell->add(MakeBtn("打开", [this, e] {
                path_ = e.path;
                pendingDelete_.clear();
                Load();
            }));
        } else {
            auto self = shared_from_this();
            cell->add(MakeBtn("下载", [this, e, share] { Download(e, share); }));
        }
        if (writable_) {
            auto self = shared_from_this();
            cell->add(MakeBtn("重命名", [this, e, share, cell] {
                BeginRename(e, share, cell);
            }));
            cell->add(MakeBtn("删除", [this, e, share] { Delete(e, share); }));
        }
        return cell;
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
        SetStatus(status_, "加载中…");
        if (share_.empty()) {
            SetStatus(status_, "没有可用位置");
            list_->clear();
            return;
        }
        auto entries = std::make_shared<std::vector<lrd::LinasApi::FileEntry>>();
        auto writable = std::make_shared<bool>(false);
        auto err = std::make_shared<std::string>();
        const std::string share = share_, rel = path_;
        const std::string sort = SortValue();
        ShellCtx::RunAsync([this, entries, writable, err, share, rel, sort,
                            self = shared_from_this()] {
            lrd::LinasApi api = ctx_.api();
            api.fileList(share, rel, *entries, *writable, *err, sort);
        }, [this, entries, writable, err, share, rel, self = shared_from_this()] {
            if (share != share_ || rel != path_) return;   // 已切换目录，丢弃迟到结果
            UpdateHead();
            list_->clear();
            if (!err->empty()) {
                SetStatus(status_, *err, true);
                return;
            }
            writable_ = *writable;
            SetStatus(status_, std::to_string(entries->size()) + " 项" +
                                    (writable_ ? " · 可写" : " · 只读"));
            if (entries->empty()) {
                list_->add(MakeMuted("这里还是空的" +
                                         std::string(writable_ ? "，点右上角「上传」添加文件"
                                                               : "（只读位置）"),
                                     13));
                return;
            }
            if (share_ == "@private" && path_.empty()) {
                // 与 web 一致：网盘根目录固定展示「回收站」入口行
                auto trashName = std::make_shared<StackPanel>();
                trashName->setOrientation(Orientation::Horizontal);
                trashName->setSpacing(6);
                auto ticon = std::make_shared<FontIcon>();
                ticon->setGlyph("\uE74D");
                ticon->setFontSize(14);
                trashName->add(std::static_pointer_cast<Element>(ticon));
                trashName->add(std::static_pointer_cast<Element>(MakeText("回收站", 13)));
                auto trashGrid = MakeRowGrid({
                    trashName,
                    MakeFixedText("—", 90, 13, Color::fromRgb(0x5F6368)),
                    MakeFixedText("—", 150, 13, Color::fromRgb(0x5F6368)),
                    MakeBtn("打开", [this] { linas::ShowTrash(ctx_); })});
                auto trashBorder = std::make_shared<Border>();
                trashBorder->setBackground(Color::fromRgb(0xFFFFFF));
                trashBorder->setPadding(Thickness(12.0f, 6.0f, 12.0f, 6.0f));
                trashBorder->setCornerRadius(6.0f);
                trashBorder->setChild(std::static_pointer_cast<Element>(trashGrid));
                list_->add(std::static_pointer_cast<Element>(trashBorder));
            }
            for (const auto& e : *entries) {
                auto grid = MakeRowGrid({
                    MakeNameCell(e),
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
        });
    }
    void GoUp() {
        const size_t slash = path_.rfind('/');
        path_ = slash == std::string::npos ? "" : path_.substr(0, slash);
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

    ShellCtx& ctx_;
    std::string share_;
    std::string path_;
    bool writable_ = false;
    std::string pendingDelete_;          // 待确认删除的相对路径
    std::vector<lrd::LinasApi::FileRoot> roots_;

    std::shared_ptr<StackPanel> rootsRow_;
    std::shared_ptr<Button> upBtn_;
    std::shared_ptr<Button> refreshBtn_;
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

/** 拉取一张缩略图并落盘缓存，返回本地路径（失败返回空） */
std::string FetchThumb(lrd::LinasApi& api, const std::string& ticket,
                       const lrd::LinasApi::MediaItem& m) {
    if (m.thumb.empty()) return {};
    std::string bytes;
    std::string err;
    if (!api.mediaThumb(m.thumb, ticket, bytes, err) || bytes.empty()) return {};
    const std::string ext = m.format.empty() ? "img" : m.format;
    char name[96];
    std::snprintf(name, sizeof(name), "%016llx.%s",
                  static_cast<unsigned long long>(std::hash<std::string>{}(m.thumb)),
                  ext.c_str());
    const std::string path = MediaThumbCacheDir() + "/" + name;
    std::FILE* f = lrd::OpenFileUtf8(path, "wb");
    if (f == nullptr) return {};
    std::fwrite(bytes.data(), 1, bytes.size(), f);
    std::fclose(f);
    return path;
}

} // namespace

void ShowMedia(ShellCtx& ctx) {
    struct State {
        std::shared_ptr<StackPanel> libRow;
        std::shared_ptr<TextBlock> status;
        std::shared_ptr<TextBlock> pageInfo;
        std::vector<lrd::LinasApi::MediaLibEx> libs;
        long long libId = 0;
        int offset = 0;
        int pageSize = 20;
        bool loading = false;
    };
    auto st = std::make_shared<State>();

    auto page = std::make_shared<StackPanel>();
    page->setOrientation(Orientation::Vertical);
    page->setSpacing(10);
    page->setMargin(Thickness(24.0f));
    page->add(MakeText("媒体", 24));
    page->add(MakeMuted("图库照片墙（缩略图经 /api/media/thumb 缓存到本地）", 13));

    st->libRow = std::make_shared<StackPanel>();
    st->libRow->setOrientation(Orientation::Horizontal);
    st->libRow->setSpacing(8);
    page->add(st->libRow);

    auto pager = std::make_shared<StackPanel>();
    pager->setOrientation(Orientation::Horizontal);
    pager->setSpacing(8);
    auto prevBtn = MakeBtn("上一页", nullptr);
    auto nextBtn = MakeBtn("下一页", nullptr);
    pager->add(prevBtn);
    pager->add(nextBtn);

    st->pageInfo = MakeMuted("", 12);
    pager->add(st->pageInfo);
    page->add(pager);

    auto gridHost = std::make_shared<StackPanel>();
    gridHost->setOrientation(Orientation::Vertical);
    page->add(gridHost);

    st->status = MakeMuted("加载中…", 12);
    page->add(st->status);
    ctx.content->setContent(std::static_pointer_cast<Element>(page));

    auto load = std::make_shared<std::function<void()>>();

    auto renderGrid = [gridHost](const std::vector<lrd::LinasApi::MediaItem>& items,
                                 const std::vector<std::string>& thumbs) {
        gridHost->clear();
        auto grid = std::make_shared<Grid>();
        const int cols = 4;
        const int rows = items.empty() ? 1 : static_cast<int>((items.size() + cols - 1) / cols);
        for (int i = 0; i < rows; ++i)
            grid->rowDefinitions().push_back({GridLength::Pixel(140)});
        for (int i = 0; i < cols; ++i)
            grid->columnDefinitions().push_back({GridLength::Pixel(180)});
        grid->setRowSpacing(6);
        grid->setColumnSpacing(6);
        for (size_t i = 0; i < items.size(); ++i) {
            auto cell = std::make_shared<StackPanel>();
            cell->setOrientation(Orientation::Vertical);
            cell->setSpacing(4);
            auto img = std::make_shared<Image>();
            img->setWidth(160);
            img->setHeight(104);
            img->setStretch(Stretch::UniformToFill);
            if (i < thumbs.size() && !thumbs[i].empty()) img->loadFromFile(thumbs[i]);
            cell->add(img);
            cell->add(MakeFixedText(RowText(items[i].name, 22), 160, 11,
                                    Color::fromRgb(0x5F6368)));
            Grid::setRow(cell.get(), static_cast<int>(i / cols));
            Grid::setColumn(cell.get(), static_cast<int>(i % cols));
            grid->add(std::static_pointer_cast<Element>(cell));
        }
        gridHost->add(std::static_pointer_cast<Element>(grid));
    };

    *load = [&ctx, st, gridHost, renderGrid, load]() {
        if (st->loading) return;
        st->loading = true;
        st->status->setText("加载中…");
        const long long libId = st->libId;
        const int offset = st->offset;
        const int limit = st->pageSize;
        auto items = std::make_shared<std::vector<lrd::LinasApi::MediaItem>>();
        auto thumbs = std::make_shared<std::vector<std::string>>();
        auto err = std::make_shared<std::string>();
        auto ok = std::make_shared<bool>(false);
        ShellCtx::RunAsync([&ctx, items, thumbs, err, ok, libId, offset, limit] {
            lrd::LinasApi api = ctx.api();
            *ok = api.mediaList(libId, "image", limit, offset, *items, *err);
            if (!*ok) return;
            std::string ticket;
            api.ticket(ticket);
            thumbs->resize(items->size());
            for (size_t i = 0; i < items->size(); ++i)
                (*thumbs)[i] = FetchThumb(api, ticket, (*items)[i]);
        }, [st, items, thumbs, ok, err, limit, renderGrid, load] {
            st->loading = false;
            if (!*ok) {
                st->status->setText("读取失败：" + *err);
                return;
            }
            renderGrid(*items, *thumbs);
            const int pageNo = st->offset / limit + 1;
            st->pageInfo->setText("第 " + std::to_string(pageNo) + " 页 · " +
                                  std::to_string(items->size()) + " 张");
            st->status->setText(items->empty() ? "当前图库暂无照片"
                                              : "缩略图已缓存 " + std::to_string(items->size()) + " 张");
        });
    };

    prevBtn->Click += [st, load](Object&, EventArgs&) {
        st->offset = st->offset >= st->pageSize ? st->offset - st->pageSize : 0;
        (*load)();
    };
    nextBtn->Click += [st, load](Object&, EventArgs&) {
        st->offset += st->pageSize;
        (*load)();
    };

    // 图库切换按钮（全部 + 每个库）
    auto fetchedLibs = std::make_shared<std::vector<lrd::LinasApi::MediaLibEx>>();
    ShellCtx::RunAsync([&ctx, fetchedLibs] {
        lrd::LinasApi api = ctx.api();
        api.mediaLibsEx(*fetchedLibs);
    }, [st, load, fetchedLibs] {
        st->libs = *fetchedLibs;
        st->libRow->clear();
        auto mk = [st, load](const std::string& label, long long libId) {
            auto btn = MakeBtn(label, [st, load, libId] {
                st->libId = libId;
                st->offset = 0;
                (*load)();
            });
            st->libRow->add(btn);
        };
        mk("全部", 0);
        for (const auto& lib : st->libs)
            mk(lib.name + "（" + std::to_string(lib.count) + "）", lib.id);
        (*load)();
    });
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

void ShowVideos(ShellCtx& ctx) { ShowVideoList(ctx, "video", "视频"); }
void ShowMusic(ShellCtx& ctx) { ShowVideoList(ctx, "audio", "音乐"); }

// ============ 下载任务 ============

namespace {

std::string DownloadStatusText(const std::string& s) {
    if (s == "queued") return "排队中";
    if (s == "fetching_metadata") return "获取元数据";
    if (s == "downloading") return "下载中";
    if (s == "paused") return "已暂停";
    if (s == "moving") return "整理中";
    if (s == "done") return "已完成";
    if (s == "failed") return "失败";
    if (s == "cancelled") return "已取消";
    return s;
}

Color DownloadStatusColor(const std::string& s) {
    if (s == "downloading" || s == "moving") return Color::fromRgb(0x0071FF);
    if (s == "done") return Color::fromRgb(0x16A34A);
    if (s == "failed") return Color::fromRgb(0xD93025);
    if (s == "paused") return Color::fromRgb(0xD97706);
    return Color::fromRgb(0x5F6368);
}

bool DownloadActive(const std::string& s) {
    return s == "queued" || s == "fetching_metadata" || s == "downloading" || s == "moving";
}

std::string EtaText(long long sec) {
    if (sec < 0) return {};
    if (sec >= 3600)
        return std::to_string(sec / 3600) + "h" + std::to_string((sec % 3600) / 60) + "m";
    if (sec >= 60) return std::to_string(sec / 60) + "m" + std::to_string(sec % 60) + "s";
    return std::to_string(sec) + "s";
}

/** 下载任务页：3 秒自动刷新 + 暂停/继续/重试/取消/删除 */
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
        auto page = std::make_shared<StackPanel>();
        page->setOrientation(Orientation::Vertical);
        page->setSpacing(10);
        page->setMargin(Thickness(24.0f));
        page->add(MakeText("下载", 24));
        page->add(MakeMuted("离线下载（HTTP 直链 / BT 磁力）；列表每 3 秒自动刷新", 13));

        auto newRow = std::make_shared<StackPanel>();
        newRow->setOrientation(Orientation::Horizontal);
        newRow->setSpacing(8);
        urlBox_ = std::make_shared<TextBox>();
        urlBox_->setPlaceholderText("下载 URL 或磁力链接");
        urlBox_->setWidth(360);
        newRow->add(urlBox_);
        createStatus_ = std::make_shared<TextBlock>("");
        createStatus_->setFontSize(12);
        newRow->add(MakeBtn("开始下载", [self = shared_from_this()]( ) {
            self->Create();
        }));
        newRow->add(createStatus_);
        page->add(newRow);

        auto destRow = std::make_shared<StackPanel>();
        destRow->setOrientation(Orientation::Horizontal);
        destRow->setSpacing(8);
        destRow->add(MakeFixedText("位置", 44, 13, Color::fromRgb(0x5F6368)));
        destBox_ = std::make_shared<ComboBox>();
        destBox_->setWidth(200);
        destRow->add(destBox_);
        subBox_ = std::make_shared<TextBox>();
        subBox_->setPlaceholderText("目标子目录（可选）");
        subBox_->setWidth(180);
        destRow->add(subBox_);
        page->add(destRow);

        auto toolbar = std::make_shared<StackPanel>();
        toolbar->setOrientation(Orientation::Horizontal);
        toolbar->setSpacing(8);
        toolbar->add(MakeBtn("刷新", [self = shared_from_this()] { self->Reload(); }));
        note_ = MakeMuted("", 12);
        note_->setVerticalAlignment(VerticalAlignment::Center);
        toolbar->add(note_);
        page->add(toolbar);

        body_ = std::make_shared<StackPanel>();
        body_->setOrientation(Orientation::Vertical);
        auto scroll = std::make_shared<ScrollViewer>();
        scroll->setVerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        scroll->setHeight(420);
        scroll->setContent(std::static_pointer_cast<Element>(body_));
        page->add(scroll);

        root_ = page;
        ctx_.content->setContent(std::static_pointer_cast<Element>(page));

        // 自动刷新：弱引用避免 timer → page → timer 循环引用
        timer_ = Dispatcher::instance().createTimer(std::chrono::milliseconds(3000));
        std::weak_ptr<DownloadsPage> weak = weak_from_this();
        timer_->Tick += [weak](Object&, EventArgs&) {
            auto self = weak.lock();
            if (!self) return;
            auto root = self->root_.lock();
            auto shown = self->ctx_.content->content();
            if (!root || !shown || shown.get() != root.get()) {
                if (self->timer_) self->timer_->stop();   // 已切页：停止刷新
                return;
            }
            self->Reload();
        };
        timer_->start();
        LoadRoots();
        Reload();
        return std::static_pointer_cast<Element>(page);
    }

private:
    void Create() {
        const std::string source = urlBox_->text();
        if (source.empty()) return;
        if (roots_.empty()) {
            SetStatus(createStatus_, "没有可用的下载位置（服务端未配置 [Download] roots？）", true);
            return;
        }
        const int idx = destBox_ ? destBox_->selectedIndex() : -1;
        if (idx < 0 || static_cast<size_t>(idx) >= roots_.size()) {
            SetStatus(createStatus_, "请选择下载位置", true);
            return;
        }
        const auto& root = roots_[static_cast<size_t>(idx)];
        if (!root.writable) {
            SetStatus(createStatus_, "该位置只读，请选择其它位置", true);
            return;
        }
        // 服务端要求显式 kind：磁力链接走 BT，其它按 HTTP 直链
        const std::string kind = source.rfind("magnet:?", 0) == 0 ? "bt" : "http";
        if (kind == "bt" && !btAvailable_) {
            SetStatus(createStatus_, "服务端未启用 BT 引擎", true);
            return;
        }
        std::string sub = subBox_->text();
        while (!sub.empty() && (sub.front() == '/' || sub.front() == '\\')) sub.erase(sub.begin());
        while (!sub.empty() && (sub.back() == '/' || sub.back() == '\\')) sub.pop_back();

        auto self = shared_from_this();
        auto ok = std::make_shared<bool>(false);
        auto err = std::make_shared<std::string>();
        SetStatus(createStatus_, "提交中…");
        ShellCtx::RunAsync([self, source, kind, root, sub, ok, err] {
            lrd::LinasApi api = self->ctx_.api();
            *ok = api.downloadCreate(kind, source, root.key, sub, *err);
        }, [self, ok, err] {
            if (*ok) {
                self->urlBox_->setText("");
                self->subBox_->setText("");
                SetStatus(self->createStatus_, "已加入下载队列");
                self->Reload();
            } else {
                SetStatus(self->createStatus_, "提交失败：" + *err, true);
            }
        });
    }

    /** 拉取下载目标（@private / share:* / mount:*），只把可写项作为默认选中。 */
    void LoadRoots() {
        auto self = shared_from_this();
        auto roots = std::make_shared<std::vector<lrd::LinasApi::DownloadRoot>>();
        auto bt = std::make_shared<bool>(false);
        auto err = std::make_shared<std::string>();
        auto ok = std::make_shared<bool>(false);
        ShellCtx::RunAsync([self, roots, bt, err, ok] {
            lrd::LinasApi api = self->ctx_.api();
            *ok = api.downloadRoots(*roots, bt.get(), *err);
        }, [self, roots, bt, err, ok] {
            if (!*ok) {
                SetStatus(self->createStatus_, "读取下载位置失败：" + *err, true);
                return;
            }
            self->roots_ = *roots;
            self->btAvailable_ = *bt;
            self->destBox_->clearItems();
            int firstWritable = -1;
            for (size_t i = 0; i < self->roots_.size(); ++i) {
                const auto& r = self->roots_[i];
                std::string text = r.label.empty() ? r.key : r.label;
                if (r.freeBytes > 0)
                    text += "（可用 " + HumanSize(r.freeBytes) + "）";
                if (!r.writable) text += "（只读）";
                self->destBox_->addItem(text);
                if (firstWritable < 0 && r.writable) firstWritable = static_cast<int>(i);
            }
            self->destBox_->setSelectedIndex(firstWritable);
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
            self->Render(*tasks, *ok);
        });
    }

    void Render(const std::vector<lrd::LinasApi::DownloadTask>& tasks, bool ok) {
        body_->clear();
        if (!ok) {
            note_->setText("");
            body_->add(MakeMuted("读取下载任务失败（可能无权限）", 13));
            return;
        }
        note_->setText("共 " + std::to_string(tasks.size()) + " 个任务");
        if (tasks.empty()) {
            body_->add(MakeMuted("暂无下载任务", 13));
            return;
        }
        for (const auto& t : tasks) body_->add(MakeRow(BuildRow(t)));
    }

    std::shared_ptr<StackPanel> BuildRow(const lrd::LinasApi::DownloadTask& t) {
        auto row = std::make_shared<StackPanel>();
        row->setOrientation(Orientation::Horizontal);
        row->setSpacing(10);
        row->add(MakeFixedText(RowText(t.id, 12), 110, 12, Color::fromRgb(0x8A8A8A)));
        row->add(MakeFixedText(RowText(t.name, 42), 320, 13));
        row->add(MakeFixedText(DownloadStatusText(t.status), 90, 13,
                               DownloadStatusColor(t.status)));

        char pct[32];
        std::snprintf(pct, sizeof(pct), "%.1f%%", t.progress / 10.0);
        std::string detail = pct;
        if (t.totalBytes > 0)
            detail += "  " + HumanSize(t.downloadedBytes) + " / " + HumanSize(t.totalBytes);
        if (t.downloadRate > 0) detail += "  " + HumanSize(t.downloadRate) + "/s";
        const std::string eta = EtaText(t.etaSeconds);
        if (!eta.empty()) detail += "  剩余 " + eta;
        if (!t.error.empty()) detail += "  " + RowText(t.error, 24);
        row->add(MakeFixedText(RowText(detail, 46), 340, 12, Color::fromRgb(0x5F6368)));

        const std::string id = t.id;
        if (t.status == "paused") {
            row->add(MakeBtn("继续", [self = shared_from_this(), id] { self->Act(id, "resume"); }));
        } else if (DownloadActive(t.status)) {
            row->add(MakeBtn("暂停", [self = shared_from_this(), id] { self->Act(id, "pause"); }));
        } else if (t.status == "failed") {
            row->add(MakeBtn("重试", [self = shared_from_this(), id] { self->Act(id, "retry"); }));
        }
        if (DownloadActive(t.status)) {
            row->add(MakeBtn("取消", [self = shared_from_this(), id] { self->Act(id, "cancel"); }));
        } else {
            auto armed = std::make_shared<bool>(false);
            auto delBtn = MakeBtn("删除", nullptr);
            std::weak_ptr<Button> delWeak = delBtn;
            delBtn->Click += [self = shared_from_this(), id, armed, delWeak](Object&, EventArgs&) {
                if (!*armed) {
                    *armed = true;
                    if (auto b = delWeak.lock()) b->setContent(std::string_view("确认删除"));
                    return;
                }
                self->Remove(id);
            };
            row->add(delBtn);
        }
        return row;
    }

    void Act(const std::string& id, const char* action) {
        auto self = shared_from_this();
        const std::string act = action;
        ShellCtx::RunAsync([self, id, act] {
            lrd::LinasApi api = self->ctx_.api();
            api.downloadAction(id, act.c_str());
        }, [self] { self->Reload(); });
    }

    void Remove(const std::string& id) {
        auto self = shared_from_this();
        ShellCtx::RunAsync([self, id] {
            lrd::LinasApi api = self->ctx_.api();
            api.downloadDelete(id, false);
        }, [self] { self->Reload(); });
    }

    ShellCtx& ctx_;
    std::shared_ptr<TextBox> urlBox_;
    std::shared_ptr<ComboBox> destBox_;
    std::shared_ptr<TextBox> subBox_;
    std::shared_ptr<TextBlock> createStatus_;
    std::shared_ptr<TextBlock> note_;
    std::shared_ptr<StackPanel> body_;
    std::weak_ptr<Element> root_;
    std::shared_ptr<DispatcherQueueTimer> timer_;
    std::vector<lrd::LinasApi::DownloadRoot> roots_;
    bool btAvailable_ = false;
    bool loading_ = false;
};

} // namespace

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
    std::atomic<bool> stop{false};
    std::thread pumpThread;
    std::atomic<long long> frames{0};

    std::weak_ptr<TextBlock> stageText;
    std::weak_ptr<TextBlock> frameText;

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
        session.OnVideo([this](const std::string&, bool key) {
            const long long n = ++frames;
            auto ft = frameText.lock();
            if (ft && (n <= 3 || n % 100 == 0)) {
                Dispatcher::instance().beginInvoke([ft, n, key] {
                    ft->setText("已收到视频帧：" + std::to_string(n) +
                                "（最后关键帧 " + std::string(key ? "I" : "P") + "）"
                                " —— 画布随 Windows 端 VideoSurface 接入");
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
    page->setSpacing(12);
    page->setMargin(Thickness(24.0f));
    page->add(MakeText("远控会话 — " + (alias.empty() ? peerId : alias), 22));

    auto stage = std::make_shared<TextBlock>("准备连接（取服务器 Key 与免密凭据）…");
    stage->setFontSize(15);
    page->add(stage);
    auto frames = std::make_shared<TextBlock>("");
    frames->setFontSize(13);
    frames->setForeground(Color::fromRgb(0x5F6368));
    page->add(frames);
    page->add(MakeMuted("视频画布将随 Windows 端 xamlui VideoSurface 接入；"
                        "当前为链路与登录状态的可视化。", 12));

    auto disconnectBtn = MakeBtn("断开会话", nullptr);
    page->add(disconnectBtn);
    ctx.content->setContent(std::static_pointer_cast<Element>(page));

    auto runner = std::make_shared<RdeskSessionRunner>(ctx, peerId, alias);
    runner->stageText = stage;
    runner->frameText = frames;
    ctx.rdeskKeep = runner;   // 持有会话；切页不中断
    disconnectBtn->Click += [runner](Object&, EventArgs&) { runner->disconnect(); };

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
    ShowJsonListPage(ctx, "同步 · 设备", "本机加入的同步设备", "/api/sync/v1/devices",
                     "", {"name", "id", "status"});
    // 文件夹清单追加展示（独立小节）
    auto page = std::static_pointer_cast<StackPanel>(ctx.content->content());
    auto status = std::make_shared<TextBlock>("文件夹加载中…");
    status->setFontSize(13);
    status->setForeground(Color::fromRgb(0x5F6368));
    page->add(status);
    auto body = std::make_shared<StackPanel>();
    body->setOrientation(Orientation::Vertical);
    page->add(body);

    ShellCtx::RunAsync([&ctx, body, status] {
        lrd::LinasApi api = ctx.api();
        std::vector<std::map<std::string, std::string>> rows;
        api.jsonRows("/api/sync/v1/folders", "folders", rows);
        Dispatcher::instance().beginInvoke([body, status, rows] {
            status->setText(std::to_string(rows.size()) + " 个同步文件夹");
            for (const auto& row : rows) {
                auto line = std::make_shared<StackPanel>();
                line->setOrientation(Orientation::Horizontal);
                line->setSpacing(14);
                for (const auto& k : {"id", "label", "path", "devices"})
                    if (row.count(k)) line->add(MakeFixedText(RowText(row.at(k), 26), 180, 13));
                body->add(MakeRow(line));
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

void ShowMounts(ShellCtx& ctx) {
    ShowTablePage(ctx, "聚合", "挂载点（本地 / 网络存储）", "/api/mounts", "",
                  {{"名称", "name", 0},
                   {"类型", "driver", 100},
                   {"路径", "mountPath", 220},
                   {"启用", "enabled", 60, TableFormat::Bool}});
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
    ShowTablePage(ctx, "用户", "账号、组与配额", "/api/users", "",
                  {{"ID", "id", 48},
                   {"用户名", "name", 0},
                   {"组", "role", 100},
                   {"配额", "quota", 90, TableFormat::Size},
                   {"上传", "uploadKbps", 90},
                   {"下载", "downloadKbps", 90}});
}

void ShowAudit(ShellCtx& ctx) {
    ShowTablePage(ctx, "审计", "最近 200 条操作", "/api/audit?limit=200", "",
                  {{"时间", "ts", 140, TableFormat::Time},
                   {"用户", "user", 100},
                   {"来源", "ip", 110},
                   {"动作", "action", 0},
                   {"对象", "target", 170},
                   {"结果", "ok", 60}});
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

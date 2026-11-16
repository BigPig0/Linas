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

#include <sys/stat.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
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
    localtime_r(&tt, &tmBuf);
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
    return h ? h : ".";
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
        const bool sysOk = api.systemJson(sysRaw);
        api.health(healthStatus, issues);
        api.shares(shares);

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

class FileBrowser {
public:
    explicit FileBrowser(ShellCtx& ctx) : ctx_(ctx) {}

    std::shared_ptr<Element> Build() {
        auto page = std::make_shared<StackPanel>();
        page->setOrientation(Orientation::Vertical);
        page->setSpacing(10);
        page->setMargin(Thickness(24.0f));
        page->add(MakeText("文件", 24));

        rootsRow_ = std::make_shared<StackPanel>();
        rootsRow_->setOrientation(Orientation::Horizontal);
        rootsRow_->setSpacing(6);
        page->add(rootsRow_);

        auto toolbar = std::make_shared<StackPanel>();
        toolbar->setOrientation(Orientation::Horizontal);
        toolbar->setSpacing(8);
        upBtn_ = MakeBtn("上一级", [this] { GoUp(); });
        refreshBtn_ = MakeBtn("刷新", [this] { Load(); });
        toolbar->add(upBtn_);
        toolbar->add(refreshBtn_);
        pathLabel_ = std::make_shared<TextBlock>("");
        pathLabel_->setFontSize(13);
        pathLabel_->setVerticalAlignment(VerticalAlignment::Center);
        toolbar->add(pathLabel_);
        page->add(toolbar);

        auto mkRow = std::make_shared<StackPanel>();
        mkRow->setOrientation(Orientation::Horizontal);
        mkRow->setSpacing(8);
        mkBox_ = std::make_shared<TextBox>();
        mkBox_->setPlaceholderText("新建目录名");
        mkBox_->setWidth(220);
        mkRow->add(mkBox_);
        mkRow->add(MakeBtn("新建目录", [this] { Mkdir(); }));
        page->add(mkRow);

        auto searchRow = std::make_shared<StackPanel>();
        searchRow->setOrientation(Orientation::Horizontal);
        searchRow->setSpacing(8);
        searchBox_ = std::make_shared<TextBox>();
        searchBox_->setPlaceholderText("搜索文件名（全部位置）");
        searchBox_->setWidth(220);
        searchRow->add(searchBox_);
        searchRow->add(MakeBtn("搜索", [this] { Search(); }));
        page->add(searchRow);

        status_ = std::make_shared<TextBlock>("加载中…");
        status_->setFontSize(13);
        status_->setForeground(Color::fromRgb(0x5F6368));
        page->add(status_);

        list_ = std::make_shared<StackPanel>();
        list_->setOrientation(Orientation::Vertical);
        auto scroll = std::make_shared<ScrollViewer>();
        scroll->setVerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        scroll->setHeight(380);
        scroll->setContent(std::static_pointer_cast<Element>(list_));
        page->add(scroll);

        dlStatus_ = MakeMuted("", 12);
        page->add(dlStatus_);

        LoadRoots();
        return std::static_pointer_cast<Element>(page);
    }

private:
    void LoadRoots() {
        ShellCtx::RunAsync([this] {
            lrd::LinasApi api = ctx_.api();
            api.fileRoots(roots_);
        }, [this] {
            Dispatcher::instance().beginInvoke([this] {
                rootsRow_->clear();
                for (const auto& r : roots_) {
                    rootsRow_->add(MakeBtn(r.label, [this, key = r.key] {
                        share_ = key;
                        path_.clear();
                        Load();
                    }));
                }
                if (!roots_.empty() && share_.empty()) share_ = roots_.front().key;
                Load();
            });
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
        ShellCtx::RunAsync([this, entries, writable, err] {
            lrd::LinasApi api = ctx_.api();
            *writable = api.fileList(share_, path_, *entries, *writable, *err);
        }, [this, entries, writable, err] {
            pathLabel_->setText((share_.empty() ? "" : share_) + " / " +
                                (path_.empty() ? "" : path_));
            list_->clear();
            if (!err->empty()) {
                SetStatus(status_, *err, true);
                return;
            }
            SetStatus(status_, std::to_string(entries->size()) + " 项" +
                                    (*writable ? "（可写）" : "（只读）"));
            for (const auto& e : *entries) {
                auto row = std::make_shared<StackPanel>();
                row->setOrientation(Orientation::Horizontal);
                row->setSpacing(10);
                row->add(MakeFixedText(e.isDir ? "[目录]" : "[文件]", 52, 13,
                                       e.isDir ? Color::fromRgb(0x0071FF)
                                               : Color::fromRgb(0x5F6368)));
                row->add(MakeFixedText(RowText(e.name, 28), 240, 13));
                row->add(MakeFixedText(e.isDir ? "-" : HumanSize(e.size), 80, 13,
                                       Color::fromRgb(0x5F6368)));
                row->add(MakeFixedText(TimeStr(e.mtime), 130, 13, Color::fromRgb(0x5F6368)));
                if (e.isDir) {
                    row->add(MakeBtn("打开", [this, e] {
                        share_ = share_;
                        path_ = e.path;
                        Load();
                    }));
                } else {
                    row->add(MakeBtn("下载", [this, e] { Download(e); }));
                }
                if (*writable) {
                    row->add(MakeBtn("删除", [this, e] { Delete(e); }));
                }
                list_->add(MakeRow(row));
            }
            (void)writable;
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
        ShellCtx::RunAsync([this, q] {
            lrd::LinasApi api = ctx_.api();
            std::vector<std::map<std::string, std::string>> rows;
            api.fileSearch(q, rows);
            Dispatcher::instance().beginInvoke([this, list = list_, status = status_, rows, q] {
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
        if (name.empty() || !writableNow()) return;
        const std::string rel = path_.empty() ? name : path_ + "/" + name;
        ShellCtx::RunAsync([this, rel] {
            lrd::LinasApi api = ctx_.api();
            api.fileMkdir(share_, rel);
        }, [this] { Load(); });
        mkBox_->setText("");
    }

    void Delete(const lrd::LinasApi::FileEntry& e) {
        if (!writableNow()) return;
        // 两段式确认：第一次点击置为「确认删除」，再次点击执行
        if (!confirmPending_) {
            confirmPending_ = true;
            SetStatus(status_, "再点一次「删除」确认删除 " + e.name, true);
            return;
        }
        confirmPending_ = false;
        const std::string rel = e.path;
        ShellCtx::RunAsync([this, rel] {
            lrd::LinasApi api = ctx_.api();
            api.fileDelete(share_, rel);
        }, [this] { Load(); });
    }

    void Download(const lrd::LinasApi::FileEntry& e) {
        std::string dir = HomeDir() + "/Downloads";
        ::mkdir(dir.c_str(), 0755);   // 已存在时忽略
        const std::string savePath = dir + "/" + e.name;
        SetStatus(dlStatus_, "下载中：" + e.name + " → " + savePath);
        ShellCtx::RunAsync([this, e, savePath] {
            lrd::LinasApi api = ctx_.api();
            size_t size = 0;
            std::string err;
            api.fileDownload(share_, e.path, savePath, &size, err);
            auto status = dlStatus_;
            Dispatcher::instance().beginInvoke([status, savePath, size, err] {
                SetStatus(status, err.empty()
                    ? "下载完成：" + savePath + "（" + HumanSize(static_cast<long long>(size)) + "）"
                    : "下载失败：" + err, !err.empty());
            });
        });
    }

    bool writableNow() const {
        return writable_;
    }

    ShellCtx& ctx_;
    std::string share_;
    std::string path_;
    bool writable_ = false;
    bool confirmPending_ = false;
    std::vector<lrd::LinasApi::FileRoot> roots_;

    std::shared_ptr<StackPanel> rootsRow_;
    std::shared_ptr<Button> upBtn_;
    std::shared_ptr<Button> refreshBtn_;
    std::shared_ptr<TextBlock> pathLabel_;
    std::shared_ptr<TextBox> mkBox_;
    std::shared_ptr<TextBox> searchBox_;
    std::shared_ptr<TextBlock> status_;
    std::shared_ptr<StackPanel> list_;
    std::shared_ptr<TextBlock> dlStatus_;
};

} // namespace

void ShowFiles(ShellCtx& ctx) {
    FileBrowser browser(ctx);
    ctx.content->setContent(browser.Build());
}

// ============ 共享 ============

void ShowShares(ShellCtx& ctx) {
    auto page = MakePage("共享", "SMB/NFS/ WebDAV 等共享清单（管理在网页端）", nullptr);
    auto body = std::make_shared<StackPanel>();
    body->setOrientation(Orientation::Vertical);
    page->add(body);
    ctx.content->setContent(std::static_pointer_cast<Element>(page));

    ShellCtx::RunAsync([&ctx, body] {
        lrd::LinasApi api = ctx.api();
        std::vector<lrd::LinasApi::ShareInfo> shares;
        const bool ok = api.shares(shares);
        Dispatcher::instance().beginInvoke([body, shares, ok] {
            body->clear();
            if (!ok) {
                body->add(MakeMuted("读取共享失败", 13));
                return;
            }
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
                row->add(MakeText(s.path, 13));
                body->add(MakeRow(row));
            }
        });
    });
}

// ============ 媒体图库 ============

void ShowMedia(ShellCtx& ctx) {
    auto page = MakePage("媒体", "图库与相册（照片浏览在后续里程碑接入）", nullptr);
    auto body = std::make_shared<StackPanel>();
    body->setOrientation(Orientation::Vertical);
    page->add(body);
    ctx.content->setContent(std::static_pointer_cast<Element>(page));

    ShellCtx::RunAsync([&ctx, body] {
        lrd::LinasApi api = ctx.api();
        std::vector<std::pair<int, std::string>> libs;
        const bool ok = api.mediaLibs(libs);
        Dispatcher::instance().beginInvoke([body, libs, ok] {
            body->clear();
            if (!ok) {
                body->add(MakeMuted("读取图库失败（可能无权限）", 13));
                return;
            }
            if (libs.empty()) {
                body->add(MakeMuted("暂无图库", 13));
                return;
            }
            for (const auto& [id, name] : libs) {
                auto row = std::make_shared<StackPanel>();
                row->setOrientation(Orientation::Horizontal);
                row->setSpacing(12);
                row->add(MakeFixedText(std::to_string(id), 40, 13, Color::fromRgb(0x5F6368)));
                row->add(MakeText(name, 13));
                body->add(MakeRow(row));
            }
        });
    });
}

// ============ 视频 / 音乐（同一接口不同 kind） ============

static void ShowVideoList(ShellCtx& ctx, const std::string& kind, const std::string& title) {
    auto page = MakePage(title, "条目清单（在线播放后续里程碑接入）", nullptr);
    auto body = std::make_shared<StackPanel>();
    body->setOrientation(Orientation::Vertical);
    page->add(body);
    ctx.content->setContent(std::static_pointer_cast<Element>(page));

    ShellCtx::RunAsync([&ctx, body, kind, title] {
        lrd::LinasApi api = ctx.api();
        std::vector<std::pair<long long, std::string>> items;
        int total = 0;
        const bool ok = api.videos(kind, 200, items, total);
        Dispatcher::instance().beginInvoke([body, items, total, ok, title] {
            body->clear();
            if (!ok) {
                body->add(MakeMuted("读取失败（可能无权限）", 13));
                return;
            }
            body->add(MakeMuted("共 " + std::to_string(total) + " 个条目（显示前 " +
                                std::to_string(items.size()) + "）", 12));
            if (items.empty()) body->add(MakeMuted("暂无内容", 13));
            for (const auto& [id, t] : items) {
                auto row = std::make_shared<StackPanel>();
                row->setOrientation(Orientation::Horizontal);
                row->setSpacing(12);
                row->add(MakeFixedText(std::to_string(id), 60, 13, Color::fromRgb(0x5F6368)));
                row->add(MakeText(RowText(t, 60), 13));
                body->add(MakeRow(row));
            }
            (void)title;
        });
    });
}

void ShowVideos(ShellCtx& ctx) { ShowVideoList(ctx, "video", "视频"); }
void ShowMusic(ShellCtx& ctx) { ShowVideoList(ctx, "audio", "音乐"); }

// ============ 下载任务 ============

void ShowDownloads(ShellCtx& ctx) {
    auto page = std::make_shared<StackPanel>();
    page->setOrientation(Orientation::Vertical);
    page->setSpacing(10);
    page->setMargin(Thickness(24.0f));
    page->add(MakeText("下载", 24));

    auto newRow = std::make_shared<StackPanel>();
    newRow->setOrientation(Orientation::Horizontal);
    newRow->setSpacing(8);
    auto urlBox = std::make_shared<TextBox>();
    urlBox->setPlaceholderText("下载 URL（http(s) 直链）");
    urlBox->setWidth(380);
    newRow->add(urlBox);
    auto status = std::make_shared<TextBlock>("");
    status->setFontSize(12);
    newRow->add(MakeBtn("开始下载", [&ctx, urlBox, status] {
        const std::string url = urlBox->text();
        if (url.empty()) return;
        ShellCtx::RunAsync([&ctx, url, status] {
            lrd::LinasApi api = ctx.api();
            const bool ok = api.downloadCreate(url);
            Dispatcher::instance().beginInvoke([status, ok] {
                status->setText(ok ? "已加入下载队列" : "提交失败");
                status->setForeground(ok ? Color::fromRgb(0x5F6368) : Color::fromRgb(0xD93025));
            });
        }, [] {});
    }));
    newRow->add(status);
    page->add(newRow);

    auto body = std::make_shared<StackPanel>();
    body->setOrientation(Orientation::Vertical);
    page->add(body);
    auto refreshNote = MakeMuted("", 12);
    page->add(refreshNote);
    ctx.content->setContent(std::static_pointer_cast<Element>(page));

    auto loadOnce = [ctx, body, refreshNote]() mutable {
        ShellCtx::RunAsync([&ctx, body, refreshNote] {
            lrd::LinasApi api = ctx.api();
            std::vector<lrd::LinasApi::DownloadTask> tasks;
            api.downloads(tasks);
            Dispatcher::instance().beginInvoke([body, tasks, refreshNote] {
                body->clear();
                if (tasks.empty()) {
                    body->add(MakeMuted("暂无下载任务", 13));
                    return;
                }
                for (const auto& t : tasks) {
                    auto row = std::make_shared<StackPanel>();
                    row->setOrientation(Orientation::Horizontal);
                    row->setSpacing(10);
                    row->add(MakeFixedText(RowText(t.id, 12), 130, 12, Color::fromRgb(0x5F6368)));
                    row->add(MakeFixedText(RowText(t.name, 40), 300, 13));
                    row->add(MakeFixedText(t.status, 110, 13,
                                           t.status == "downloading"
                                               ? Color::fromRgb(0x0071FF)
                                               : Color::fromRgb(0x5F6368)));
                    body->add(MakeRow(row));
                }
                refreshNote->setText("共 " + std::to_string(tasks.size()) + " 个任务");
            });
        }, [] {});
    };
    loadOnce();
    (void)loadOnce;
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
                        "会话窗口（视频渲染 + 键鼠）为 M2 后续工作。", 13));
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
    std::string serverKey;        // 服务器公钥（信令 licence_key）
    std::string wsHost;           // WS 信令主机

    RdeskSessionRunner(const ShellCtx& c, std::string id, std::string a)
        : ctx(c), peerId(std::move(id)), alias(std::move(a)) {}
    ~RdeskSessionRunner() {
        stop = true;
        if (pumpThread.joinable()) pumpThread.join();
        link.Close();
    }

    static std::string myId() {
        auto rb = lrd::RandomBytes(4);
        uint32_t n = 0;
        for (auto b : rb) n = (n << 8) | b;
        return std::to_string(1000000000ull + (n % 9000000000ull));
    }

    void disconnect() {
        stop = true;
        link.Close();
    }

    void start(const std::string& credHashB64, const std::string& serverKey,
               const std::string& wsHost) {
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
        if (!link.ConnectRelay(wsHost, 21118, peerId, serverKey, 20, r)) {
            const std::string e = r.error;
            auto stg = stageText.lock();
            if (stg) Dispatcher::instance().beginInvoke([stg, e] {
                stg->setText("连接失败：" + e);
                stg->setForeground(Color::fromRgb(0xD93025));
            });
            return;
        }
        auto stg = stageText.lock();
        if (stg) stg->setText("中继已挂载：" + r.relayHost + ":" +
                              std::to_string(r.relayPort) + " — 登录中…");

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
            }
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
        std::string raw;
        if (api.rdeskPeersJson(raw)) {
            cJSON* root = cJSON_Parse(raw.c_str());
            if (root != nullptr) {
                runner->serverKey = JsonStr(root, "key");
                cJSON_Delete(root);
            }
        }
        const lrd::UrlParts u = lrd::ParseUrl(runner->ctx.baseUrl);
        runner->start(runner->credHashB64, runner->serverKey,
                      u.ok && !u.host.empty() ? u.host : "127.0.0.1");
    });
}

void ShowSystem(ShellCtx& ctx) {
    auto page = std::make_shared<StackPanel>();
    page->setOrientation(Orientation::Vertical);
    page->setSpacing(10);
    page->setMargin(Thickness(24.0f));
    page->add(MakeText("系统", 24));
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
        std::string sysRaw;
        const bool ok = api.systemJson(sysRaw);
        cJSON* sys = ok ? cJSON_Parse(sysRaw.c_str()) : nullptr;
        std::vector<std::pair<std::string, std::string>> rows;
        if (sys != nullptr) {
            rows.push_back({"程序", JsonStr(sys, "app") + " v" + JsonStr(sys, "version")});
            rows.push_back({"运行时长", std::to_string(JsonInt(sys, "uptime")) + " 秒"});
            rows.push_back({"监听", JsonStr(sys, "host") + ":" + std::to_string(JsonInt(sys, "port"))});
            cJSON* rt = cJSON_GetObjectItemCaseSensitive(sys, "runtime");
            if (rt != nullptr)
                rows.push_back({"运行时", JsonStr(rt, "go") + " / 线程 " +
                                 std::to_string(JsonInt(rt, "threads"))});
            cJSON_Delete(sys);
        } else {
            rows.push_back({"错误", "无法读取系统信息"});
        }
        Dispatcher::instance().beginInvoke([body, status, rows] {
            status->setText("");
            for (const auto& [k, v] : rows) {
                auto row = std::make_shared<StackPanel>();
                row->setOrientation(Orientation::Horizontal);
                row->setSpacing(10);
                row->add(MakeFixedText(k, 90, 13, Color::fromRgb(0x5F6368)));
                row->add(MakeText(v, 13));
                body->add(MakeRow(row));
            }
        });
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

void ShowBackup(ShellCtx& ctx) {
    ShowJsonListPage(ctx, "备份 · 任务", "备份任务清单", "/api/backup/tasks",
                     "tasks", {"id", "name", "status"});
    auto page = std::static_pointer_cast<StackPanel>(ctx.content->content());
    auto status = std::make_shared<TextBlock>("历史加载中…");
    status->setFontSize(13);
    status->setForeground(Color::fromRgb(0x5F6368));
    page->add(status);
    auto body = std::make_shared<StackPanel>();
    body->setOrientation(Orientation::Vertical);
    page->add(body);

    ShellCtx::RunAsync([&ctx, body, status] {
        lrd::LinasApi api = ctx.api();
        std::vector<std::map<std::string, std::string>> rows;
        api.jsonRows("/api/backup/history?limit=20", "", rows);
        Dispatcher::instance().beginInvoke([body, status, rows] {
            status->setText(std::to_string(rows.size()) + " 条历史");
            for (const auto& row : rows) {
                auto line = std::make_shared<StackPanel>();
                line->setOrientation(Orientation::Horizontal);
                line->setSpacing(14);
                for (const auto& k : {"ts", "task", "status", "detail"})
                    if (row.count(k)) line->add(MakeFixedText(RowText(row.at(k), 26), 170, 13));
                body->add(MakeRow(line));
            }
        });
    });
}

void ShowMounts(ShellCtx& ctx) {
    ShowJsonListPage(ctx, "挂载", "外部存储/网盘挂载清单", "/api/mounts",
                     "", {"name", "type", "remote", "mountpoint", "enabled"});
}

void ShowAudit(ShellCtx& ctx) {
    ShowJsonListPage(ctx, "审计", "最近操作审计（管理员）", "/api/audit?limit=200",
                     "", {"ts", "user", "action", "target", "ok"});
}

void ShowUsers(ShellCtx& ctx) {
    ShowJsonListPage(ctx, "用户", "账号清单（管理员）", "/api/users",
                     "", {"name", "role", "groups"});
    auto page = std::static_pointer_cast<StackPanel>(ctx.content->content());
    auto status = std::make_shared<TextBlock>("用户组加载中…");
    status->setFontSize(13);
    status->setForeground(Color::fromRgb(0x5F6368));
    page->add(status);
    auto body = std::make_shared<StackPanel>();
    body->setOrientation(Orientation::Vertical);
    page->add(body);

    ShellCtx::RunAsync([&ctx, body, status] {
        lrd::LinasApi api = ctx.api();
        std::vector<std::map<std::string, std::string>> rows;
        api.jsonRows("/api/groups", "", rows);
        Dispatcher::instance().beginInvoke([body, status, rows] {
            status->setText(std::to_string(rows.size()) + " 个组");
            for (const auto& row : rows) {
                auto line = std::make_shared<StackPanel>();
                line->setOrientation(Orientation::Horizontal);
                line->setSpacing(14);
                for (const auto& k : {"name", "description"})
                    if (row.count(k)) line->add(MakeFixedText(RowText(row.at(k), 30), 180, 13));
                body->add(MakeRow(line));
            }
        });
    });
}

void ShowDisks(ShellCtx& ctx) {
    ShowJsonListPage(ctx, "磁盘", "磁盘清单与 RAID", "/api/disks",
                     "", {"name", "model", "size", "serial"});
    auto page = std::static_pointer_cast<StackPanel>(ctx.content->content());
    auto status = std::make_shared<TextBlock>("RAID 加载中…");
    status->setFontSize(13);
    status->setForeground(Color::fromRgb(0x5F6368));
    page->add(status);
    auto body = std::make_shared<StackPanel>();
    body->setOrientation(Orientation::Vertical);
    page->add(body);

    ShellCtx::RunAsync([&ctx, body, status] {
        lrd::LinasApi api = ctx.api();
        std::vector<std::map<std::string, std::string>> rows;
        api.jsonRows("/api/storage/raid", "raid", rows);
        Dispatcher::instance().beginInvoke([body, status, rows] {
            status->setText(std::to_string(rows.size()) + " 个 RAID 阵列");
            for (const auto& row : rows) {
                auto line = std::make_shared<StackPanel>();
                line->setOrientation(Orientation::Horizontal);
                line->setSpacing(14);
                for (const auto& k : {"name", "level", "status"})
                    if (row.count(k)) line->add(MakeFixedText(RowText(row.at(k), 24), 150, 13));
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
    *load = [ctx, body, status, purgeBtn, load]() {
        ShellCtx::RunAsync([ctx, body, status] {
            lrd::LinasApi api = ctx.api();
            std::vector<std::map<std::string, std::string>> rows;
            bool enabled = true;
            api.trashRows(rows, enabled);
            Dispatcher::instance().beginInvoke([body, status, rows, enabled] {
                body->clear();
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
                    for (const auto& k : {"share", "path", "size", "deleted_at"})
                        if (row.count(k))
                            line->add(MakeFixedText(RowText(row.at(k), 30), 150, 12,
                                                    Color::fromRgb(0x1F1F1F)));
                    body->add(MakeRow(line));
                }
                (void)status;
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
        }, [load] { (*load)(); });
    };
    refreshBtn->Click += [load](Object&, EventArgs&) { (*load)(); };
    (*load)();
}

// ============ 文件页搜索/回收站增强（补丁进 FileBrowser 由 main 调用） ============

} // namespace linas

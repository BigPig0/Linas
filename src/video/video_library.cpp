#include "video_library.h"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>

#include "application.h"
#include "cJSON.h"
#include "config.h"
#include "event_bus.h"
#include "log.h"
#include "module_registry.h"
#include "thumbnail.h"
#include "video_parser.h"

#include "uv.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

std::string AbsPath(const std::string& path) {
    if(path.empty())
        return path;
    std::error_code ec;
    fs::create_directories(path, ec);
    const fs::path abs = fs::weakly_canonical(fs::path(path), ec);
    return ec ? fs::absolute(fs::path(path)).lexically_normal().string() : abs.string();
}

std::string LowerName(const std::string& in) {
    std::string out = in;
    for(char& c : out)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::vector<std::string> SplitList(const std::string& text, char sep) {
    std::vector<std::string> out;
    std::string cur;
    auto flush = [&out, &cur]() {
        const size_t b = cur.find_first_not_of(" \t\r\n");
        const size_t e = cur.find_last_not_of(" \t\r\n");
        if(b != std::string::npos)
            out.push_back(cur.substr(b, e - b + 1));
        cur.clear();
    };
    for(char c : text) {
        if(c == sep)
            flush();
        else
            cur.push_back(c);
    }
    flush();
    return out;
}

/** 极简 NFO（Kodi XML）字段提取：<title>/<plot>/<year>/<genre>/<rating>/<name> */
struct NfoInfo {
    bool        loaded = false;
    std::string title;
    std::string plot;
    std::string genres;
    std::string poster;
    int         year = 0;
    double      rating = 0.0;
};

std::string XmlText(const std::string& xml, const std::string& tag) {
    const std::string open = "<" + tag + ">";
    const std::string close = "</" + tag + ">";
    const size_t b = xml.find(open);
    if(b == std::string::npos)
        return std::string();
    const size_t e = xml.find(close, b + open.size());
    if(e == std::string::npos)
        return std::string();
    std::string text = xml.substr(b + open.size(), e - b - open.size());
    // 去掉可能的 CDATA
    const size_t cdata = text.find("<![CDATA[");
    if(cdata != std::string::npos) {
        const size_t end = text.find("]]>", cdata);
        if(end != std::string::npos)
            text = text.substr(cdata + 9, end - cdata - 9);
    }
    // 去首尾空白
    const size_t s = text.find_first_not_of(" \t\r\n");
    const size_t t = text.find_last_not_of(" \t\r\n");
    if(s == std::string::npos)
        return std::string();
    return text.substr(s, t - s + 1);
}

NfoInfo ReadNfo(const fs::path& file) {
    NfoInfo info;
    std::ifstream in(file.string());
    if(!in.is_open())
        return info;
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string xml = ss.str();
    info.title = XmlText(xml, "title");
    info.plot = XmlText(xml, "plot");
    info.genres = XmlText(xml, "genre");
    info.poster = XmlText(xml, "poster");
    const std::string year = XmlText(xml, "year");
    if(!year.empty())
        info.year = std::atoi(year.c_str());
    const std::string rating = XmlText(xml, "rating");
    if(!rating.empty())
        info.rating = std::strtod(rating.c_str(), nullptr);
    info.loaded = !(info.title.empty() && info.plot.empty());
    return info;
}

/** 找本地海报：<stem>-poster.jpg / poster.jpg / folder.jpg / <stem>.jpg */
std::string FindLocalPoster(const fs::path& video) {
    static const char* const kNames[] = {"-poster.jpg", "-poster.png", ".jpg", ".png"};
    static const char* const kFixed[] = {"poster.jpg",  "poster.png",  "folder.jpg",
                                         "fanart.jpg", "cover.jpg",   "thumb.jpg"};
    const fs::path dir = video.parent_path();
    const std::string stem = video.stem().string();
    std::error_code ec;
    for(const char* suffix : kNames) {
        const fs::path candidate = dir / (stem + suffix);
        if(fs::is_regular_file(candidate, ec))
            return candidate.string();
    }
    for(const char* name : kFixed) {
        const fs::path candidate = dir / name;
        if(fs::is_regular_file(candidate, ec))
            return candidate.string();
    }
    return std::string();
}

/** 扫描任务（uv_queue_work）：只做文件遍历 + 解析（不碰数据库） */
struct ScanJob {
    uv_work_t                     req{};
    CVideoLibrary*                self = nullptr;
    std::vector<std::string>      roots;
    std::vector<CVideoStore::Item> items;
    std::atomic<int>              processed{0};
    int                           total = 0;
    bool                          ok = true;
};

} // namespace

bool CVideoLibrary::Init(CApplication& app) {
    m_app = &app;
    m_roots.clear();
    for(const auto& root : SplitList(CConfig::Get("Video", "roots", ""), ',')) {
        const std::string abs = AbsPath(root);
        std::error_code ec;
        if(abs.empty() || !fs::is_directory(abs, ec)) {
            LINAS_WARN("影视库根目录不可用，跳过: %s", root.c_str());
            continue;
        }
        m_roots.push_back(abs);
    }
    m_posterDir = AbsPath(CConfig::Get("Video", "posterDir", "./data/posters"));
    m_interval = static_cast<unsigned>(CConfig::GetInt("Video", "scanInterval", 3600));

    if(!m_store.Open(CApplication::DatabaseConfig())) {
        LINAS_ERROR("影视库数据库初始化失败");
        return false;
    }
    LINAS_INFO("影视库已加载：%zu 个根目录，%lld 部电影 / %lld 集剧集（海报目录 %s）",
               m_roots.size(), m_store.Count("movie"), m_store.Count("episode"),
               m_posterDir.c_str());
    return true;
}

void CVideoLibrary::Start() {
    if(!m_roots.empty())
        ScanNow();
    if(m_interval > 0) {
        m_scanTimer = m_app->Scheduler().Every(
            static_cast<uint64_t>(m_interval) * 1000, [this]() { ScanNow(); });
    }
}

void CVideoLibrary::Stop() {
    if(m_scanTimer != 0) {
        m_app->Scheduler().Cancel(m_scanTimer);
        m_scanTimer = 0;
    }
    m_store.Close();
}

bool CVideoLibrary::IsUnderRoots(const std::string& path) const {
    std::error_code ec;
    const std::string target = fs::weakly_canonical(fs::path(path), ec).string();
    if(ec)
        return false;
    for(const auto& root : m_roots) {
        if(target.size() > root.size() && target.compare(0, root.size(), root) == 0
           && target[root.size()] == '/')
            return true;
    }
    return false;
}

bool CVideoLibrary::ScanNow() {
    if(m_roots.empty() || m_scanning.exchange(true))
        return false;
    m_progress = 0;

    auto job = new ScanJob();
    job->self = this;
    job->req.data = job;
    job->roots = m_roots;

    uv_queue_work(m_app->Loop(), &job->req,
        [](uv_work_t* req) {
            ScanJob* job = static_cast<ScanJob*>(req->data);
            try {
            std::vector<std::pair<std::string, fs::path>> files;   // (root, file)
            for(const auto& root : job->roots) {
                std::error_code ec;
                for(const auto& entry : fs::recursive_directory_iterator(
                        root, fs::directory_options::skip_permission_denied, ec)) {
                    if(ec)
                        break;
                    std::error_code itemEc;
                    if(!entry.is_regular_file(itemEc))
                        continue;
                    const std::string name = entry.path().filename().string();
                    if(name.empty() || name[0] == '.')
                        continue;
                    if(!IsVideoExtension(entry.path().extension().string()))
                        continue;
                    // 跳过样片/花絮目录（Plex 同样忽略）
                    const std::string lower = LowerName(name);
                    if(lower.find("sample") != std::string::npos)
                        continue;
                    bool inSampleDir = false;
                    for(const auto& part : entry.path()) {
                        if(LowerName(part.string()) == "sample"
                           || LowerName(part.string()) == "samples") {
                            inSampleDir = true;
                            break;
                        }
                    }
                    if(inSampleDir)
                        continue;
                    files.emplace_back(root, entry.path());
                }
            }
            job->total = static_cast<int>(files.size());

            for(const auto& item : files) {
                const std::string& root = item.first;
                const fs::path& path = item.second;
                VideoInfo info = ParseVideoPath(root, path.string());
                CVideoStore::Item row;
                std::error_code canonEc;
                const std::string canonical = fs::weakly_canonical(path, canonEc).string();
                row.path = canonEc ? path.string() : canonical;
                row.root = root;
                row.kind = info.isEpisode ? "episode" : "movie";
                row.title = info.title;
                row.year = info.year;
                row.seriesName = info.seriesName;
                row.seriesKey = info.seriesKey;
                row.season = info.season;
                row.episode = info.episode;
                std::error_code ec;
                row.size = static_cast<int64_t>(fs::file_size(path, ec));
                const auto ft = fs::last_write_time(path, ec);
                if(!ec) {
                    const auto sys = std::chrono::system_clock::now()
                                     + (ft - fs::file_time_type::clock::now());
                    row.mtime = std::chrono::system_clock::to_time_t(sys);
                }
                // 本地海报 + NFO
                row.poster = FindLocalPoster(path);
                if(info.isEpisode) {
                    const fs::path seriesDir = path.parent_path().parent_path();
                    NfoInfo series = ReadNfo(seriesDir / "tvshow.nfo");
                    if(!series.loaded)
                        series = ReadNfo(path.parent_path() / "tvshow.nfo");
                    if(series.loaded) {
                        if(!series.title.empty())
                            row.seriesName = series.title;
                        row.plot = series.plot;
                        row.genres = series.genres;
                        if(series.year > 0)
                            row.year = series.year;
                        row.rating = series.rating;
                        row.seriesKey = SeriesKeyOf(row.seriesName);
                    }
                } else {
                    NfoInfo movie = ReadNfo(path.parent_path() / "movie.nfo");
                    if(!movie.loaded)
                        movie = ReadNfo(fs::path(path).replace_extension(".nfo"));
                    if(movie.loaded) {
                        if(!movie.title.empty())
                            row.title = movie.title;
                        row.plot = movie.plot;
                        row.genres = movie.genres;
                        if(movie.year > 0)
                            row.year = movie.year;
                        row.rating = movie.rating;
                    }
                }
                job->items.push_back(std::move(row));
                job->processed++;
                job->self->m_progress = job->total > 0
                                            ? job->processed.load() * 100 / job->total : 100;
            }
            } catch(const std::exception& e) {
                LINAS_WARN("影视库扫描异常：%s", e.what());
            } catch(...) {
                LINAS_WARN("影视库扫描异常（未知）");
            }
        },
        [](uv_work_t* req, int) {
            ScanJob* job = static_cast<ScanJob*>(req->data);
            CVideoLibrary* self = job->self;
            auto items = std::move(job->items);
            delete job;
            self->OnScanFinished(std::move(items), true);
        });
    return true;
}

void CVideoLibrary::OnScanFinished(std::vector<CVideoStore::Item> items, bool ok) {
    int added = 0;
    int failed = 0;
    std::vector<std::string> seen;
    seen.reserve(items.size());
    for(const auto& item : items) {
        int64_t id = 0;
        if(m_store.Upsert(item, id))
            added++;
        else
            failed++;
        seen.push_back(item.path);
    }
    const int removed = m_store.RemoveMissing(seen);
    m_scanning = false;
    m_progress = 100;
    LINAS_INFO("影视库扫描完成：%d 条入库（失败 %d），清理 %d 条已删除记录", added, failed,
               removed);
    QueuePosters();
    {
        cJSON* payload = cJSON_CreateObject();
        cJSON_AddStringToObject(payload, "state", ok ? "done" : "error");
        cJSON_AddNumberToObject(payload, "items", added);
        cJSON_AddNumberToObject(payload, "removed", removed);
        char* text = cJSON_PrintUnformatted(payload);
        CEventBus::Instance().Publish("video.scan", text != nullptr ? text : "{}");
        cJSON_free(text);
        cJSON_Delete(payload);
    }
}

void CVideoLibrary::QueuePosters() {
    if(m_posterRunning)
        return;
    m_posterQueue.clear();
    long long total = 0;
    auto rows = m_store.List("", "", "mtime_desc", 500, 0, total);
    for(const auto& item : rows) {
        if(item.poster.empty())
            m_posterQueue.push_back(item.id);
    }
    if(m_posterQueue.empty())
        return;
    LINAS_INFO("影视库：%zu 条缺封面，开始抽帧生成", m_posterQueue.size());
    GenerateOnePoster();
}

namespace {

/** 单个封面的生成任务（工作线程里跑 ffmpeg，避免阻塞事件循环） */
struct PosterJob {
    uv_work_t   req{};
    CVideoLibrary* self = nullptr;
    int64_t     id = 0;
    std::string path;
    std::string dst;
    int64_t     durationMs = 0;
    bool        ok = false;
};

} // namespace

void CVideoLibrary::GenerateOnePoster() {
    if(m_posterQueue.empty()) {
        m_posterRunning = false;
        return;
    }
    m_posterRunning = true;
    const int64_t id = m_posterQueue.front();
    m_posterQueue.erase(m_posterQueue.begin());

    CVideoStore::Item item;
    if(!m_store.Get(id, item)) {
        GenerateOnePoster();
        return;
    }
    char name[64] = {0};
    std::snprintf(name, sizeof(name), "v-%lld.png", static_cast<long long>(id));
    const std::string dst = (fs::path(m_posterDir) / name).string();

    auto job = new PosterJob();
    job->self = this;
    job->req.data = job;
    job->id = id;
    job->path = item.path;
    job->dst = dst;
    uv_queue_work(m_app->Loop(), &job->req,
        [](uv_work_t* req) {
            PosterJob* job = static_cast<PosterJob*>(req->data);
            // 第三方解码器遇到损坏文件可能抛异常：绝不能让它终止整个进程
            try {
                std::error_code ec;
                job->durationMs = CThumbnailer::ProbeDurationMs(job->path);
                if(!fs::exists(job->dst, ec)) {
                    // 取 10% 处的一帧当封面（片头多为黑屏/厂标）；未知时长则取第 5 秒
                    const int64_t atMs = job->durationMs > 0 ? job->durationMs / 10 : 5000;
                    job->ok = CThumbnailer::Generate(job->path, job->dst, 480, atMs);
                } else {
                    job->ok = true;
                }
            } catch(const std::exception& e) {
                LINAS_WARN("封面生成失败 %s：%s", job->path.c_str(), e.what());
                job->ok = false;
            } catch(...) {
                LINAS_WARN("封面生成失败 %s：未知异常", job->path.c_str());
                job->ok = false;
            }
        },
        [](uv_work_t* req, int) {
            PosterJob* job = static_cast<PosterJob*>(req->data);
            CVideoLibrary* self = job->self;
            CVideoStore::Item item;
            if(self->m_store.Get(job->id, item)) {
                bool dirty = false;
                if(job->ok && item.poster.empty()) {
                    item.poster = job->dst;
                    dirty = true;
                }
                if(job->durationMs > 0 && item.durationMs <= 0) {
                    item.durationMs = job->durationMs;
                    dirty = true;
                }
                if(dirty) {
                    int64_t out = 0;
                    self->m_store.Upsert(item, out);
                }
            }
            delete job;
            self->GenerateOnePoster();              // 串行处理下一个
        });
}

LINAS_REGISTER_MODULE("video", CVideoLibrary);

} // namespace linas

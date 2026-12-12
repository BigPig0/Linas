#include "video_library.h"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <regex>
#include <set>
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
#include "uvnetplus.h"

#ifdef LINAS_HAS_FFMPEG
extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
}
#endif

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

/** 样片/预告/花絮/广告：扫描时跳过（避免同片名重复与垃圾条目）。 */
bool IsExtraOrAdName(const std::string& lower) {
    static const char* const kMarkers[] = {
        "sample", "trailer", "预告", "花絮", "featurette", "特典",
        "ncop", "nced", "www.", "http://", "https://", "更多无水印",
        "高清影视之家", "请访问", "公众号", "扫码", "广告"};
    for(const char* marker : kMarkers) {
        if(lower.find(marker) != std::string::npos)
            return true;
    }
    return false;
}

std::string LowerName(const std::string& in) {
    std::string out = in;
    for(char& c : out)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

/** 把 [Metadata] proxy 解析结果应用到单个出站 HTTP 客户端。 */
bool ApplyMetadataProxy(uvNetPlus::Http::CHttpClient& client,
                        const CVideoScraper::Config& config, std::string& error) {
    std::string url;
    bool fallback = false;
    if(!CVideoScraper::ResolveProxy(config, url, fallback, error))
        return false;
    if(url.empty())
        return true;
    if(!client.SetProxy(url)) {
        error = "设置元数据出站代理失败";
        return false;
    }
    client.SetProxyFallback(fallback);
    return true;
}

/** 出站 HTTPS 校验证书：uvnetplus 默认只带测试 CA，需要显式加载系统 CA。 */
void ApplyTlsCa(uvNetPlus::Http::CHttpClient& client,
                const CVideoScraper::Config& config) {
    std::string ca = config.tlsCaFile;
    auto exists = [](const std::string& path) {
        std::error_code ec;
        return !path.empty() && fs::exists(path, ec);
    };
    if(!exists(ca)) {
        static const char* kCandidates[] = {
            "/etc/ssl/certs/ca-certificates.crt",
            "/etc/ssl/cert.pem",
            "/etc/pki/tls/certs/ca-bundle.crt"};
        ca.clear();
        for(const char* path : kCandidates) {
            if(exists(path)) {
                ca = path;
                break;
            }
        }
    }
    if(ca.empty())
        return;
    const char* paths[2] = {ca.c_str(), nullptr};
    client.SetTlsCaFile(paths);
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

/** 音频标签（libavformat 元数据）+ 内嵌封面 */
struct AudioTags {
    std::string title;
    std::string artist;
    std::string album;
    std::string albumArtist;
    int         trackNo = 0;
    int64_t     durationMs = 0;
    std::string coverPath;      // 抽取出的封面文件（可能为空）
};

AudioTags ReadAudioTags(const std::string& path, const std::string& posterDir, int64_t idHint) {
    AudioTags tags;
#ifdef LINAS_HAS_FFMPEG
    AVFormatContext* fmt = nullptr;
    if(avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0)
        return tags;
    if(avformat_find_stream_info(fmt, nullptr) < 0) {
        avformat_close_input(&fmt);
        return tags;
    }
    if(fmt->duration > 0)
        tags.durationMs = fmt->duration / (AV_TIME_BASE / 1000);
    AVDictionaryEntry* entry = nullptr;
    if((entry = av_dict_get(fmt->metadata, "title", nullptr, 0)) != nullptr)
        tags.title = entry->value;
    if((entry = av_dict_get(fmt->metadata, "artist", nullptr, 0)) != nullptr)
        tags.artist = entry->value;
    if((entry = av_dict_get(fmt->metadata, "album", nullptr, 0)) != nullptr)
        tags.album = entry->value;
    if((entry = av_dict_get(fmt->metadata, "album_artist", nullptr, 0)) != nullptr)
        tags.albumArtist = entry->value;
    if((entry = av_dict_get(fmt->metadata, "track", nullptr, 0)) != nullptr)
        tags.trackNo = std::atoi(entry->value);
    // 内嵌封面（attached_pic）
    for(unsigned i = 0; i < fmt->nb_streams; ++i) {
        AVStream* stream = fmt->streams[i];
        if(!(stream->disposition & AV_DISPOSITION_ATTACHED_PIC))
            continue;
        const AVPacket& pic = stream->attached_pic;
        if(pic.size <= 0)
            continue;
        const std::string ext = (pic.data[0] == 0xFF && pic.data[1] == 0xD8) ? ".jpg" : ".png";
        const std::string file = (fs::path(posterDir)
                                  / ("a-" + std::to_string(idHint) + ext)).string();
        std::ofstream out(file, std::ios::binary | std::ios::trunc);
        if(out.is_open()) {
            out.write(reinterpret_cast<const char*>(pic.data), pic.size);
            out.close();
            tags.coverPath = file;
        }
        break;
    }
    avformat_close_input(&fmt);
#endif
    return tags;
}

/** 扫描任务（uv_queue_work）：只做文件遍历 + 解析（不碰数据库） */
struct ScanJob {
    uv_work_t                     req{};
    CVideoLibrary*                self = nullptr;
    std::vector<std::string>      roots;
    std::vector<std::string>      audioRoots;
    std::vector<CVideoStore::Item> items;
    std::vector<CAudioStore::Item> audioItems;
    std::vector<std::string>      failedRoots;   // 本次未能完整遍历的根（其条目须保留）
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
    for(const auto& root : SplitList(CConfig::Get("Audio", "roots", ""), ',')) {
        const std::string abs = AbsPath(root);
        std::error_code ec;
        if(abs.empty() || !fs::is_directory(abs, ec)) {
            LINAS_WARN("音乐库根目录不可用，跳过: %s", root.c_str());
            continue;
        }
        m_audioRoots.push_back(abs);
    }
    m_posterDir = AbsPath(CConfig::Get("Video", "posterDir", "./data/posters"));
    m_scrapeConfig = CVideoScraper::LoadConfig();
    m_interval = static_cast<unsigned>(CConfig::GetInt("Video", "scanInterval", 3600));

    if(!m_store.Open(CApplication::DatabaseConfig())) {
        LINAS_ERROR("影视库数据库初始化失败");
        return false;
    }
    if(!m_audioStore.Open(CApplication::DatabaseConfig())) {
        LINAS_ERROR("音乐库数据库初始化失败");
        return false;
    }
    LINAS_INFO("影视库已加载：%zu 个根目录，%lld 部电影 / %lld 集剧集（海报目录 %s）",
               m_roots.size(), m_store.Count("movie"), m_store.Count("episode"),
               m_posterDir.c_str());
    LINAS_INFO("音乐库已加载：%zu 个根目录，%lld 首曲目",
               m_audioRoots.size(), m_audioStore.Count());
    return true;
}

/**
 * 清理 data/posters 中不再被数据库引用的孤儿海报。
 * 每 10 分钟一轮（见 OnScanFinished 里的注册）；跳过 2 小时内的新文件，
 * 避免误删异步海报队列刚落盘的文件。
 */
void CVideoLibrary::CleanupOrphanPosters() {
    if(m_posterDir.empty())
        return;
    const std::set<std::string> referenced = m_store.ReferencedPosters();
    std::error_code ec;
    const auto cutoff = std::chrono::system_clock::now() - std::chrono::hours(2);
    int removed = 0;
    int64_t freed = 0;
    static const std::regex posterName("[a-z]+-[0-9]+\\.(jpg|jpeg|png|webp)");
    for(const auto& entry : fs::directory_iterator(m_posterDir, ec)) {
        if(ec) break;
        if(!entry.is_regular_file(ec))
            continue;
        const std::string name = entry.path().filename().string();
        if(!std::regex_match(name, posterName))
            continue;                             // 只处理本模块生成的命名形态
        const auto wtNow = std::chrono::system_clock::now()
            + (entry.last_write_time(ec) - fs::file_time_type::clock::now());
        if(wtNow > cutoff)
            continue;                             // 新文件宽限
        if(referenced.count(name))
            continue;                             // 仍被引用
        const uint64_t size = static_cast<uint64_t>(entry.file_size(ec));
        std::error_code rmEc;
        fs::remove(entry.path(), rmEc);
        if(rmEc) {
            LINAS_WARN("孤儿海报删除失败 %s: %s", name.c_str(), rmEc.message().c_str());
            continue;
        }
        ++removed;
        freed += size;
    }
    if(removed > 0)
        LINAS_INFO("孤儿海报清理：删除 %d 个，释放 %.1f MB",
                   removed, static_cast<double>(freed) / (1024.0 * 1024.0));
}

void CVideoLibrary::Start() {
    if(!m_roots.empty() || !m_audioRoots.empty())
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
    if(m_scrapeTimer != 0) {
        m_app->Scheduler().Cancel(m_scrapeTimer);
        m_scrapeTimer = 0;
    }
    m_store.Close();
    m_audioStore.Close();
}

bool CVideoLibrary::UpdateRoots(const std::vector<std::string>& videoRoots,
                                const std::vector<std::string>& audioRoots,
                                std::string& error) {
    if(m_scanning.load()) {
        error = "扫描进行中，请稍后再修改库路径";
        return false;
    }
    auto validate = [&error](const std::vector<std::string>& roots,
                             const char* label) -> bool {
        for(const auto& root : roots) {
            if(root.empty() || root.find(',') != std::string::npos) {
                error = std::string(label) + "路径不能为空或包含逗号: " + root;
                return false;
            }
            std::error_code ec;
            if(!fs::is_directory(root, ec)) {
                error = std::string(label) + "路径不存在或不是目录: " + root;
                return false;
            }
        }
        return true;
    };
    if(!validate(videoRoots, "影视库") || !validate(audioRoots, "音乐库"))
        return false;
    m_roots = videoRoots;
    m_audioRoots = audioRoots;
    LINAS_INFO("影视/音乐库路径已更新：影视 %zu 个，音乐 %zu 个",
               m_roots.size(), m_audioRoots.size());
    return true;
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
    if((m_roots.empty() && m_audioRoots.empty()) || m_scanning.exchange(true))
        return false;
    m_progress = 0;

    auto job = new ScanJob();
    job->self = this;
    job->req.data = job;
    job->roots = m_roots;
    job->audioRoots = m_audioRoots;

    uv_queue_work(m_app->Loop(), &job->req,
        [](uv_work_t* req) {
            ScanJob* job = static_cast<ScanJob*>(req->data);
            try {
            std::vector<std::pair<std::string, fs::path>> files;   // (root, file)
            for(const auto& root : job->audioRoots) {
                std::error_code ec;
                for(const auto& entry : fs::recursive_directory_iterator(
                        root, fs::directory_options::skip_permission_denied, ec)) {
                    if(ec) {
                        // 该根未遍历完整（掉线/无权限）：其条目必须保留，不能当"已删除"
                        job->failedRoots.push_back(root);
                        break;
                    }
                    std::error_code itemEc;
                    if(!entry.is_regular_file(itemEc))
                        continue;
                    const std::string name = entry.path().filename().string();
                    if(name.empty() || name[0] == '.')
                        continue;
                    if(!IsAudioExtension(entry.path().extension().string()))
                        continue;
                    const AudioInfo info = ParseAudioPath(root, entry.path().string());
                    CAudioStore::Item row;
                    std::error_code canonEc;
                    const std::string canonical =
                        fs::weakly_canonical(entry.path(), canonEc).string();
                    row.path = canonEc ? entry.path().string() : canonical;
                    row.root = root;
                    row.title = info.title;
                    row.artist = info.artist;
                    row.album = info.album;
                    row.trackNo = info.trackNo;
                    row.size = static_cast<int64_t>(fs::file_size(entry.path(), itemEc));
                    const auto ft = fs::last_write_time(entry.path(), itemEc);
                    if(!itemEc) {
                        const auto sys = std::chrono::system_clock::now()
                                         + (ft - fs::file_time_type::clock::now());
                        row.mtime = std::chrono::system_clock::to_time_t(sys);
                    }
                    job->audioItems.push_back(std::move(row));
                    job->processed++;
                }
            }
            for(const auto& root : job->roots) {
                std::error_code ec;
                for(const auto& entry : fs::recursive_directory_iterator(
                        root, fs::directory_options::skip_permission_denied, ec)) {
                    if(ec) {
                        job->failedRoots.push_back(root);
                        break;
                    }
                    std::error_code itemEc;
                    if(!entry.is_regular_file(itemEc))
                        continue;
                    const std::string name = entry.path().filename().string();
                    if(name.empty() || name[0] == '.')
                        continue;
                    if(!IsVideoExtension(entry.path().extension().string()))
                        continue;
                    // 跳过样片/预告/花絮/广告文件（Plex 同样忽略）
                    const std::string lower = LowerName(name);
                    if(IsExtraOrAdName(lower))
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
                job->ok = false;
            } catch(...) {
                LINAS_WARN("影视库扫描异常（未知）");
                job->ok = false;
            }
        },
        [](uv_work_t* req, int) {
            ScanJob* job = static_cast<ScanJob*>(req->data);
            CVideoLibrary* self = job->self;
            auto items = std::move(job->items);
            auto audioItems = std::move(job->audioItems);
            auto failedRoots = std::move(job->failedRoots);
            const bool ok = job->ok;
            delete job;
            self->OnScanFinished(std::move(items), std::move(audioItems), ok, failedRoots);
        });
    return true;
}

void CVideoLibrary::OnScanFinished(std::vector<CVideoStore::Item> items,
                                   std::vector<CAudioStore::Item> audioItems, bool ok,
                                   const std::vector<std::string>& failedRoots) {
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
    // 音乐：独立的 audio_items 表（与影视解耦）
    int audioAdded = 0;
    int audioFailed = 0;
    std::vector<std::string> audioSeen;
    audioSeen.reserve(audioItems.size());
    for(const auto& item : audioItems) {
        int64_t id = 0;
        if(m_audioStore.Upsert(item, id))
            audioAdded++;
        else
            audioFailed++;
        audioSeen.push_back(item.path);
    }
    // 音频：读标签与内嵌封面（在事件循环里做，量不大；失败不影响入库）
    if(!m_audioRoots.empty()) {
        long long audioTotal = 0;
        std::vector<CAudioStore::Item> audio;
        for(int offset = 0; offset < 20000; offset += 500) {
            auto page = m_audioStore.List("", "mtime_desc", 500, offset, audioTotal);
            if(page.empty())
                break;
            audio.insert(audio.end(), std::make_move_iterator(page.begin()),
                          std::make_move_iterator(page.end()));
            if(static_cast<int>(audio.size()) >= audioTotal)
                break;
        }
        int enriched = 0;
        for(const auto& item : audio) {
            AudioTags tags = ReadAudioTags(item.path, m_posterDir, item.id);
            if(tags.title.empty() && tags.artist.empty() && tags.album.empty()
               && tags.coverPath.empty() && tags.durationMs == 0)
                continue;
            CAudioStore::Item updated = item;
            if(!tags.title.empty())
                updated.title = tags.title;
            if(!tags.artist.empty())
                updated.artist = tags.artist;
            if(!tags.album.empty())
                updated.album = tags.album;
            if(tags.trackNo > 0)
                updated.trackNo = tags.trackNo;
            if(tags.durationMs > 0)
                updated.durationMs = tags.durationMs;
            if(!tags.coverPath.empty())
                updated.poster = tags.coverPath;
            int64_t out = 0;
            if(m_audioStore.Upsert(updated, out))
                enriched++;
        }
        if(enriched > 0)
            LINAS_INFO("音乐库：%d 首补全了标签/封面", enriched);
    }
    // 扫描异常或存在未扫全的根 → 不清理（宁可残留过期条目，也不能把在盘上的数据删了）
    int removed = 0;
    int audioRemoved = 0;
    int deduped = 0;
    if(!ok) {
        // 扫描中途异常（如 EMFILE/掉盘）时，seen 不完整；此时清理会把
        // 未扫到的条目全部当成“已删除”。整轮放弃清理，保护已有索引。
        LINAS_WARN("媒体库扫描异常，本次不清理任何条目");
    } else if(!failedRoots.empty()) {
        removed = m_store.RemoveMissing(seen, failedRoots);
        audioRemoved = m_audioStore.RemoveMissing(audioSeen, failedRoots);
        LINAS_WARN("媒体库扫描未完整（%zu 个根未扫全/异常），相关条目已保留",
                   failedRoots.size());
    } else {
        removed = m_store.RemoveMissing(seen);
        audioRemoved = m_audioStore.RemoveMissing(audioSeen);
        deduped = m_store.DedupeEpisodes();
    }
    m_scanning = false;
    m_progress = 100;
    LINAS_INFO("媒体库扫描完成：影视 %d 条 / 音乐 %d 首入库（失败 %d/%d），"
               "清理 %d/%d 条，%d 条重复集",
               added, audioAdded, failed, audioFailed, removed, audioRemoved, deduped);
    QueuePosters();
    // 海报为异步生成：孤儿清理走独立周期（每 10 分钟一轮；带 2 小时 mtime 宽限，
    // 不会误删刚生成的海报）
    m_app->Scheduler().Every(10 * 60 * 1000,
                             [this]() { CleanupOrphanPosters(); });

    // 新入库的片目自动补元数据；TMDB/Bangumi 未启用时 StartScrape 会直接拒绝，
    // 这里先判断一次，避免每次扫描都写一条“没有待刮削”的噪声。
    if(added > 0 && CConfig::GetBool("Metadata", "autoScrape", true)
       && CVideoScraper::Enabled(CVideoScraper::LoadConfig())) {
        std::string scrapeError;
        if(!StartScrape(true, 200, scrapeError) && !scrapeError.empty())
            LINAS_DEBUG("自动刮削未启动：%s", scrapeError.c_str());
    }
    {
        cJSON* payload = cJSON_CreateObject();
        cJSON_AddStringToObject(payload, "state", ok ? "done" : "error");
        cJSON_AddNumberToObject(payload, "items", added);
        cJSON_AddNumberToObject(payload, "audioItems", audioAdded);
        cJSON_AddNumberToObject(payload, "removed", removed);
        cJSON_AddNumberToObject(payload, "audioRemoved", audioRemoved);
        char* text = cJSON_PrintUnformatted(payload);
        CEventBus::Instance().Publish("video.scan", text != nullptr ? text : "{}");
        cJSON_free(text);
        cJSON_Delete(payload);
    }
}


/*====================== 元数据刮削（在线，可选） ======================*/

bool CVideoLibrary::StartScrape(bool missingOnly, int limit, std::string& error) {
    error.clear();
    m_scrapeConfig = CVideoScraper::LoadConfig();
    if(!CVideoScraper::Enabled(m_scrapeConfig)) {
        error = m_scrapeConfig.provider == "tmdb"
                    ? "未配置 [Metadata] tmdbAccessToken 或 tmdbApiKey（或 provider 未启用）"
                    : "未启用元数据刮削（[Metadata] provider=tmdb|bangumi）";
        return false;
    }
    if(m_scrapeRunning.exchange(true)) {
        error = "刮削已在进行中";
        return false;
    }
    if(limit <= 0 || limit > 2000)
        limit = 200;

    // 分页遍历（CVideoStore::List 单次上限 500）：否则大库永远只处理前 500 条
    long long total = 0;
    m_scrapeQueue.clear();
    int offset = 0;
    while(m_scrapeQueue.size() < static_cast<size_t>(limit) && offset < 200000) {
        const auto rows = m_store.List("", "", "mtime_desc", 500, offset, total);
        if(rows.empty())
            break;
        for(const auto& item : rows) {
            if(m_scrapeQueue.size() >= static_cast<size_t>(limit))
                break;
            if(item.kind == "audio")
                continue;                    // 音频暂不刮削
            if(missingOnly && item.scrapedAt > 0)
                continue;
            if(item.kind == "episode" && item.seriesName.empty())
                continue;
            if(item.kind == "movie" && item.title.empty())
                continue;
            m_scrapeQueue.push_back(item.id);
        }
        offset += static_cast<int>(rows.size());
        if(offset >= total)
            break;
    }
    m_scrapeTotal = static_cast<int>(m_scrapeQueue.size());
    m_scrapeDone = 0;
    m_scrapeFailed = 0;
    m_scrapeLastError.clear();
    if(m_scrapeQueue.empty()) {
        m_scrapeRunning = false;
        error = missingOnly ? "没有待刮削的条目" : "媒体库为空";
        return false;
    }
    LINAS_INFO("开始刮削：provider=%s，待处理 %d 条", m_scrapeConfig.provider.c_str(),
               m_scrapeTotal);
    m_scrapeTimer = m_app->Scheduler().Every(300, [this]() { ScrapeTick(); });
    return true;
}

bool CVideoLibrary::ScrapeItem(int64_t id, std::string& error) {
    error.clear();
    m_scrapeConfig = CVideoScraper::LoadConfig();
    if(!CVideoScraper::Enabled(m_scrapeConfig)) {
        error = m_scrapeConfig.provider == "tmdb"
                    ? "未配置 [Metadata] tmdbAccessToken 或 tmdbApiKey"
                    : "未启用元数据刮削（[Metadata] provider=tmdb|bangumi）";
        return false;
    }
    CVideoStore::Item item;
    if(!m_store.Get(id, item)) {
        error = "条目不存在";
        return false;
    }
    if(item.kind == "audio" || (item.kind == "episode" && item.seriesName.empty())
       || (item.kind == "movie" && item.title.empty())) {
        error = "条目缺少可刮削的标题";
        return false;
    }
    if(m_scrapeRunning.exchange(true)) {
        error = "刮削已在进行中";
        return false;
    }
    m_scrapeQueue.clear();
    m_scrapeQueue.push_back(id);
    m_scrapeTotal = 1;
    m_scrapeDone = 0;
    m_scrapeFailed = 0;
    m_scrapeLastError.clear();
    m_scrapeInFlight = false;
    m_scrapeInFlightSince = 0;
    m_scrapeTimer = m_app->Scheduler().Every(300, [this]() { ScrapeTick(); });
    return true;
}

CVideoLibrary::ScrapeStatus CVideoLibrary::GetScrapeStatus() const {
    ScrapeStatus status;
    status.running = m_scrapeRunning.load();
    status.provider = m_scrapeConfig.provider;
    status.enabled = CVideoScraper::Enabled(m_scrapeConfig);
    status.total = m_scrapeTotal;
    status.done = m_scrapeDone;
    status.failed = m_scrapeFailed;
    status.lastError = m_scrapeLastError;
    return status;
}

void CVideoLibrary::ScrapeStop(const std::string& error) {
    if(!error.empty())
        m_scrapeLastError = error;
    m_scrapeRunning = false;
    m_scrapeInFlight = false;
    m_scrapeQueue.clear();
    if(m_scrapeTimer != 0) {
        m_app->Scheduler().Cancel(m_scrapeTimer);
        m_scrapeTimer = 0;
    }
}

void CVideoLibrary::ScrapeTick() {
    if(m_scrapeInFlight) {
        // 看门狗：客户端超时/回调丢失时不能永久卡住整个队列
        const int64_t now = static_cast<int64_t>(std::time(nullptr));
        if(m_scrapeInFlightSince > 0 && now - m_scrapeInFlightSince < 60)
            return;                          // 上一请求还没回来
        m_scrapeInFlight = false;
        m_scrapeInFlightSince = 0;
        m_scrapeFailed++;
        m_scrapeLastError = "请求超时（看门狗）";
        LINAS_WARN("刮削请求超过 60 秒未返回，跳过当前条目");
    }
    if(m_scrapeQueue.empty()) {
        LINAS_INFO("刮削完成：成功 %d，失败 %d", m_scrapeDone, m_scrapeFailed);
        ScrapeStop("");
        return;
    }
    const int64_t id = m_scrapeQueue.front();
    m_scrapeQueue.erase(m_scrapeQueue.begin());

    CVideoStore::Item item;
    if(!m_store.Get(id, item)) {
        m_scrapeDone++;
        return;
    }
    ScrapeQuery query;
    if(item.kind == "episode") {
        query.title = item.seriesName;
        query.isSeries = true;
        query.year = item.year;
    } else {
        query.title = item.title;
        query.isSeries = false;
        query.year = item.year;
    }
    CVideoScraper::Request request;
    std::string error;
    if(!CVideoScraper::BuildSearchRequest(m_scrapeConfig, query, request, error)) {
        m_scrapeFailed++;
        m_scrapeLastError = error;
        if(m_scrapeQueue.empty())
            ScrapeStop(error);
        return;
    }

    m_scrapeInFlight = true;
    m_scrapeInFlightSince = static_cast<int64_t>(std::time(nullptr));
    auto client = m_app->Net()->CreateHttpClient(1, 1, 15, 2);
    if(!client) {
        m_scrapeInFlight = false;
        m_scrapeFailed++;
        m_scrapeLastError = "创建 HTTP 客户端失败";
        return;
    }
    client->SetTimeout(15000);
    client->SetFollowRedirects(true);
    // https 请求必须校验证书（uvnetplus 对 https 默认不校验 → 中间人可窃取 API Key
    // 并篡改刮削结果）。仅 https 才启用 TLS，避免影响 http:// 的自建镜像。
    if(request.url.rfind("https://", 0) == 0) {
        client->UseTls(true);
        ApplyTlsCa(*client, m_scrapeConfig);
    }
    {
        std::string proxyError;
        if(!ApplyMetadataProxy(*client, m_scrapeConfig, proxyError)) {
            m_scrapeInFlight = false;
            m_scrapeFailed++;
            m_scrapeLastError = proxyError;
            if(m_scrapeQueue.empty())
                ScrapeStop(proxyError);
            return;
        }
    }

    const CVideoScraper::Config config = m_scrapeConfig;
    const ScrapeQuery queryCopy = query;
    auto onFail = [this, client](const std::string& reason) {
        m_scrapeInFlight = false;
        m_scrapeFailed++;
        m_scrapeLastError = reason;
        LINAS_WARN("刮削失败：%s", reason.c_str());
    };

    client->Request(request.url, std::any{},
                    [this, client, config, queryCopy, onFail, request, id](
                        uvNetPlus::Http::CHttpRequest& req, const std::any&,
                        std::string_view err) {
        if(!err.empty()) {
            onFail("请求失败: " + std::string(err));
            return;
        }
        req.method = uvNetPlus::Http::METHOD::GET;
        req.SetHeader("Accept", request.accept.empty() ? "application/json"
                                                       : request.accept);
        if(!request.userAgent.empty())
            req.SetHeader("User-Agent", request.userAgent);
        if(!request.authorization.empty())
            req.SetHeader("Authorization", request.authorization);
        req.OnError = [onFail](uvNetPlus::Http::CHttpRequest&, uvNetPlus::ErrorCode,
                               std::string_view errorText) {
            onFail("请求错误: " + std::string(errorText));
        };
        req.OnResponse = [this, config, queryCopy, id, onFail](
                             uvNetPlus::Http::CHttpRequest&,
                             uvNetPlus::Http::CHttpMsg& res) mutable {
            if(res.statusCode < 200 || res.statusCode >= 300) {
                onFail("provider 返回 HTTP " + std::to_string(res.statusCode));
                return;
            }
            ScrapeData data;
            std::string secondUrl;
            std::string parseError;
            if(!CVideoScraper::ParseSearchResponse(config, queryCopy, res.content, data,
                                                   secondUrl, parseError)) {
                onFail(parseError);
                return;
            }
            if(secondUrl.empty()) {
                // 单次请求即可（bangumi）
                this->m_scrapeInFlight = false;
                if(data.ok) {
                    this->ScrapeFetchPoster(id, data);
                } else {
                    this->m_scrapeFailed++;
                }
                return;
            }
            // TMDB：再取一次详情（补 genres/简介/海报）
            auto detailClient = this->m_app->Net()->CreateHttpClient(1, 1, 15, 2);
            if(!detailClient) {
                this->m_scrapeInFlight = false;
                onFail("创建 HTTP 客户端失败");
                return;
            }
            // 同上：https 校验证书
            if(secondUrl.rfind("https://", 0) == 0) {
                detailClient->UseTls(true);
                ApplyTlsCa(*detailClient, config);
            }
            detailClient->SetTimeout(15000);
            {
                std::string proxyError;
                if(!ApplyMetadataProxy(*detailClient, config, proxyError)) {
                    this->m_scrapeInFlight = false;
                    onFail(proxyError);
                    return;
                }
            }
            detailClient->Request(secondUrl, std::any{},
                                  [this, detailClient, config, data, id, onFail](
                                      uvNetPlus::Http::CHttpRequest& detailReq, const std::any&,
                                      std::string_view detailErr) {
                if(!detailErr.empty()) {
                    onFail("详情请求失败: " + std::string(detailErr));
                    return;
                }
                detailReq.method = uvNetPlus::Http::METHOD::GET;
                detailReq.SetHeader("Accept", "application/json");
                if(!config.tmdbAccessToken.empty())
                    detailReq.SetHeader("Authorization", "Bearer " + config.tmdbAccessToken);
                ScrapeData merged = data;
                detailReq.OnError = [onFail](uvNetPlus::Http::CHttpRequest&,
                                             uvNetPlus::ErrorCode, std::string_view text) {
                    onFail("详情请求错误: " + std::string(text));
                };
                detailReq.OnResponse = [this, config, merged, id](uvNetPlus::Http::CHttpRequest&,
                                                                 uvNetPlus::Http::CHttpMsg& detailRes) mutable {
                    this->m_scrapeInFlight = false;
                    std::string detailError;
                    CVideoScraper::ParseDetailResponse(config, detailRes.content, merged,
                                                       detailError);
                    if(!merged.ok) {
                        this->m_scrapeFailed++;
                        this->m_scrapeLastError = detailError;
                        return;
                    }
                    this->ScrapeFetchPoster(id, merged);
                };
                detailReq.End();
            });
        };
        req.End();
    });
}

void CVideoLibrary::ScrapeFetchPoster(int64_t id, const ScrapeData& data) {
    if(data.posterUrl.empty()) {
        ScrapeFinishItem(id, data, "");
        return;
    }
    m_scrapeInFlight = true;
    m_scrapeInFlightSince = static_cast<int64_t>(std::time(nullptr));
    auto client = m_app->Net()->CreateHttpClient(1, 1, 20, 2);
    if(!client) {
        ScrapeFinishItem(id, data, "");
        return;
    }
    // 海报下载：https 校验证书
    if(data.posterUrl.rfind("https://", 0) == 0) {
        client->UseTls(true);
        ApplyTlsCa(*client, m_scrapeConfig);
    }
    client->SetTimeout(20000);
    client->SetFollowRedirects(true);
    {
        std::string proxyError;
        if(!ApplyMetadataProxy(*client, m_scrapeConfig, proxyError)) {
            LINAS_WARN("海报下载代理配置失败：%s", proxyError.c_str());
            ScrapeFinishItem(id, data, "");
            return;
        }
    }
    const ScrapeData dataCopy = data;
    client->Request(data.posterUrl, std::any{},
                    [this, client, dataCopy, id](uvNetPlus::Http::CHttpRequest& req,
                                                 const std::any&, std::string_view err) {
        if(!err.empty()) {
            this->ScrapeFinishItem(id, dataCopy, "");
            return;
        }
        req.method = uvNetPlus::Http::METHOD::GET;
        req.OnError = [this, dataCopy, id](uvNetPlus::Http::CHttpRequest&,
                                           uvNetPlus::ErrorCode, std::string_view) {
            this->ScrapeFinishItem(id, dataCopy, "");
        };
        req.OnResponse = [this, dataCopy, id](uvNetPlus::Http::CHttpRequest&,
                                              uvNetPlus::Http::CHttpMsg& res) {
            std::string saved;
            if(res.statusCode >= 200 && res.statusCode < 300 && res.content.size() > 512) {
                const std::string ext = res.content.compare(0, 8, "\x89PNG\r\n\x1a\n") == 0
                                            ? ".png" : ".jpg";
                const std::string file = (fs::path(this->m_posterDir)
                                          / ("s-" + std::to_string(id) + ext)).string();
                std::ofstream out(file, std::ios::binary | std::ios::trunc);
                if(out.is_open()) {
                    out.write(res.content.data(),
                              static_cast<std::streamsize>(res.content.size()));
                    out.close();
                    saved = file;
                }
            }
            this->ScrapeFinishItem(id, dataCopy, saved);
        };
        req.End();
    });
}

void CVideoLibrary::ScrapeFinishItem(int64_t id, const ScrapeData& data,
                                     const std::string& posterFile) {
    m_scrapeInFlight = false;
    // 剧集不改 title（否则每集的标题都会被写成剧名）；剧名以目录/NFO 为准
    CVideoStore::Item item;
    const std::string title = (m_store.Get(id, item) && item.kind == "episode")
                                  ? std::string() : data.title;
    if(!m_store.SetScraped(id, data.provider, title, data.plot, data.genres, data.year,
                           data.rating, posterFile)) {
        m_scrapeFailed++;
        m_scrapeLastError = "写入数据库失败";
        return;
    }
    m_scrapeDone++;
    LINAS_INFO("刮削成功：id=%lld provider=%s title=%s", static_cast<long long>(id),
               data.provider.c_str(), data.title.c_str());
}

void CVideoLibrary::QueueEpisodeThumb(int64_t id) {
    if(id <= 0)
        return;
    for(int64_t queued : m_thumbQueue) {
        if(queued == id)
            return;
    }
    m_thumbQueue.push_back(id);
    if(!m_thumbRunning)
        GenerateOneThumb();
}

namespace {

/** 单集缩略图任务（ffmpeg 抽帧到 e-<id>.png，不覆盖刮削海报） */
struct ThumbJob {
    uv_work_t     req{};
    CVideoLibrary* self = nullptr;
    int64_t       id = 0;
    std::string   path;
    std::string   dst;
    bool          ok = false;
};

} // namespace

void CVideoLibrary::GenerateOneThumb() {
    if(m_thumbQueue.empty()) {
        m_thumbRunning = false;
        return;
    }
    m_thumbRunning = true;
    const int64_t id = m_thumbQueue.front();
    m_thumbQueue.pop_front();
    CVideoStore::Item item;
    if(!m_store.Get(id, item) || item.kind != "episode") {
        GenerateOneThumb();
        return;
    }
    char name[64] = {0};
    std::snprintf(name, sizeof(name), "e-%lld.png", static_cast<long long>(id));
    const std::string dst = (fs::path(m_posterDir) / name).string();
    std::error_code ec;
    if(fs::exists(dst, ec)) {
        GenerateOneThumb();
        return;
    }
    auto job = new ThumbJob();
    job->self = this;
    job->req.data = job;
    job->id = id;
    job->path = item.path;
    job->dst = dst;
    uv_queue_work(m_app->Loop(), &job->req,
        [](uv_work_t* req) {
            ThumbJob* job = static_cast<ThumbJob*>(req->data);
            try {
                job->ok = CThumbnailer::GenerateWithDuration(job->path, job->dst, 480,
                                                             nullptr, 10, 5000);
            } catch(const std::exception& e) {
                LINAS_WARN("单集缩略图生成失败 %s：%s", job->path.c_str(), e.what());
                job->ok = false;
            } catch(...) {
                LINAS_WARN("单集缩略图生成失败 %s：未知异常", job->path.c_str());
                job->ok = false;
            }
        },
        [](uv_work_t* req, int) {
            ThumbJob* job = static_cast<ThumbJob*>(req->data);
            CVideoLibrary* self = job->self;
            delete job;
            self->GenerateOneThumb();
        });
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
                if(fs::exists(job->dst, ec)) {
                    job->ok = true;
                    job->durationMs = CThumbnailer::ProbeDurationMs(job->path);
                } else {
                    // 一次打开同时取时长与封面：10% 处（片头多为黑屏/厂标）；
                    // 未知时长则取第 5 秒。
                    job->ok = CThumbnailer::GenerateWithDuration(job->path, job->dst, 480,
                                                                 &job->durationMs, 10, 5000);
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

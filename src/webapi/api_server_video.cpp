#include "api_server.h"
#include "api_server_util.h"
#include "acl_provider.h"

#include "api_server.h"
#include "module_registry.h"
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>
#include <algorithm>
#include <chrono>
#include "application.h"
#include "auth_manager.h"
#include "config.h"
#include "config_writer.h"
#include "schema.h"
#include "share_access.h"
#include "trash.h"
#include "share_config.h"
#include "cJSON.h"
#include "event_bus.h"
#include "sha1.h"
#include "log.h"
#include "notify.h"
#include "random.h"
#include "media_library.h"
#include "transcoder.h"
#include "video_library.h"
#include "i_http.h"
#include "uvnetplus.h"
#include "remux.h"
#include "storage_manager.h"

namespace linas {

namespace {

cJSON* VideoToJson(const CVideoStore::Item& item) {
    cJSON* node = cJSON_CreateObject();
    cJSON_AddNumberToObject(node, "id", static_cast<double>(item.id));
    cJSON_AddStringToObject(node, "kind", item.kind.c_str());
    cJSON_AddStringToObject(node, "title",
                            (item.kind == "episode" ? item.seriesName : item.title).c_str());
    if(item.kind == "episode") {
        cJSON_AddStringToObject(node, "seriesName", item.seriesName.c_str());
        cJSON_AddStringToObject(node, "seriesKey", item.seriesKey.c_str());
        cJSON_AddNumberToObject(node, "season", item.season);
        cJSON_AddNumberToObject(node, "episode", item.episode);
        cJSON_AddStringToObject(node, "episodeLabel",
                                (std::string("S") + (item.season < 10 ? "0" : "")
                                 + std::to_string(item.season) + "E"
                                 + (item.episode < 10 ? "0" : "")
                                 + std::to_string(item.episode)).c_str());
    }
    if(item.year > 0)
        cJSON_AddNumberToObject(node, "year", item.year);
    if(!item.plot.empty())
        cJSON_AddStringToObject(node, "plot", item.plot.c_str());
    if(!item.genres.empty())
        cJSON_AddStringToObject(node, "genres", item.genres.c_str());
    if(item.rating > 0)
        cJSON_AddNumberToObject(node, "rating", item.rating);
    cJSON_AddBoolToObject(node, "hasPoster", !item.poster.empty());
    cJSON_AddNumberToObject(node, "durationMs", static_cast<double>(item.durationMs));
    cJSON_AddNumberToObject(node, "size", static_cast<double>(item.size));
    cJSON_AddNumberToObject(node, "addedAt", static_cast<double>(item.addedAt));
    cJSON_AddStringToObject(node, "streamUrl",
                            ("/api/videos/stream?id=" + std::to_string(item.id)).c_str());
    return node;
}

cJSON* AudioToJson(const CAudioStore::Item& item) {
    cJSON* node = cJSON_CreateObject();
    cJSON_AddNumberToObject(node, "id", static_cast<double>(item.id));
    cJSON_AddStringToObject(node, "kind", "audio");
    cJSON_AddStringToObject(node, "title", item.title.c_str());
    if(!item.artist.empty())
        cJSON_AddStringToObject(node, "artist", item.artist.c_str());
    if(!item.album.empty())
        cJSON_AddStringToObject(node, "album", item.album.c_str());
    if(item.trackNo > 0)
        cJSON_AddNumberToObject(node, "trackNo", item.trackNo);
    cJSON_AddBoolToObject(node, "hasPoster", !item.poster.empty());
    cJSON_AddBoolToObject(node, "hasLyrics", !item.lyrics.empty());
    cJSON_AddNumberToObject(node, "durationMs", static_cast<double>(item.durationMs));
    cJSON_AddNumberToObject(node, "size", static_cast<double>(item.size));
    cJSON_AddNumberToObject(node, "addedAt", static_cast<double>(item.addedAt));
    cJSON_AddStringToObject(
        node, "streamUrl",
        ("/api/videos/stream?kind=audio&id=" + std::to_string(item.id)).c_str());
    return node;
}

void AttachAudioProgress(cJSON* node, const CAudioStore::Progress& progress) {
    cJSON_AddNumberToObject(node, "positionMs", static_cast<double>(progress.positionMs));
    cJSON_AddBoolToObject(node, "watched", progress.watched);
}

void AttachProgress(cJSON* node, const CVideoStore::Progress& progress) {
    cJSON_AddNumberToObject(node, "positionMs", static_cast<double>(progress.positionMs));
    cJSON_AddBoolToObject(node, "watched", progress.watched);
}

/** 字幕语言代码 → 中文名（常见 ISO 639-2 子集） */
std::string SubtitleLangName(const std::string& lang) {
    static const std::map<std::string, std::string> kNames = {
        {"chi", "中文"}, {"zho", "中文"}, {"zh", "中文"}, {"chs", "简体中文"},
        {"cht", "繁体中文"}, {"eng", "英语"}, {"en", "英语"}, {"jpn", "日语"},
        {"ja", "日语"}, {"kor", "韩语"}, {"ko", "韩语"}, {"fre", "法语"},
        {"fra", "法语"}, {"fr", "法语"}, {"ger", "德语"}, {"deu", "德语"},
        {"de", "德语"}, {"spa", "西班牙语"}, {"es", "西班牙语"}, {"rus", "俄语"},
        {"ru", "俄语"}, {"ita", "意大利语"}, {"it", "意大利语"},
        {"por", "葡萄牙语"}, {"pt", "葡萄牙语"}, {"tha", "泰语"},
        {"vie", "越南语"}, {"ara", "阿拉伯语"}};
    const auto it = kNames.find(lang);
    return it == kNames.end() ? lang : it->second;
}

/** 同名字幕：<stem>.srt / <stem>.zh.srt / <stem>.chs.ass … */
std::vector<std::string> FindSubtitles(const std::string& videoPath) {
    std::vector<std::string> out;
    const fs::path video(videoPath);
    const std::string stem = video.stem().string();
    std::error_code ec;
    for(const auto& entry : fs::directory_iterator(
            video.parent_path(), fs::directory_options::skip_permission_denied, ec)) {
        if(ec)
            break;
        std::error_code itemEc;
        if(!entry.is_regular_file(itemEc))
            continue;
        const std::string name = entry.path().filename().string();
        if(name.rfind(stem, 0) != 0)
            continue;
        const std::string ext = entry.path().extension().string();
        std::string lower = ext;
        for(char& c : lower)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if(lower == ".srt" || lower == ".vtt" || lower == ".ass" || lower == ".ssa")
            out.push_back(entry.path().string());
    }
    return out;
}

/** SRT → WebVTT（浏览器 <track> 只认 VTT） */
std::string SrtToVtt(const std::string& srt) {
    std::string out = "WEBVTT\n\n";
    std::istringstream lines(srt);
    std::string line;
    while(std::getline(lines, line)) {
        if(line.find("-->") != std::string::npos) {
            for(char& c : line) {
                if(c == ',')
                    c = '.';                    // 00:00:01,000 → 00:00:01.000
            }
        }
        out += line;
        out += "\n";
    }
    return out;
}

/** 解析 "HH:MM:SS.mmm" → 毫秒（失败返回 -1） */
int64_t ParseVttTime(const std::string& t) {
    int h = 0, m = 0;
    double s = 0.0;
    if(std::sscanf(t.c_str(), "%d:%d:%lf", &h, &m, &s) != 3)
        return -1;
    return static_cast<int64_t>(((h * 60 + m) * 60 + s) * 1000.0 + 0.5);
}

std::string VttTimeText(int64_t ms) {
    if(ms < 0)
        ms = 0;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d.%03d",
                  static_cast<int>(ms / 3600000),
                  static_cast<int>((ms / 60000) % 60),
                  static_cast<int>((ms / 1000) % 60),
                  static_cast<int>(ms % 1000));
    return buf;
}

/**
 * 字幕整体平移：转码/续播的流时间轴从 0 开始，而字幕 cue 是绝对时间，
 * 需要减去起始偏移才能对上；完全落在偏移之前的 cue 丢弃。
 */
std::string ShiftVtt(const std::string& vtt, int64_t offsetMs) {
    if(offsetMs <= 0)
        return vtt;
    auto trim = [](const std::string& s) {
        size_t l = 0, r = s.size();
        while(l < r && std::isspace(static_cast<unsigned char>(s[l]))) ++l;
        while(r > l && std::isspace(static_cast<unsigned char>(s[r - 1]))) --r;
        return s.substr(l, r - l);
    };
    std::string out = "WEBVTT\n\n";
    std::istringstream in(vtt);
    std::string line;
    bool skipCue = false;
    bool seenCue = false;
    while(std::getline(in, line)) {
        const size_t arrow = line.find("-->");
        if(arrow != std::string::npos) {
            const int64_t start = ParseVttTime(trim(line.substr(0, arrow)));
            const int64_t end = ParseVttTime(trim(line.substr(arrow + 3)));
            if(start < 0 || end < 0) {
                skipCue = true;
                continue;
            }
            int64_t s = start - offsetMs;
            const int64_t e = end - offsetMs;
            if(e <= 0) {
                skipCue = true;          // 整条都在起始点之前
                continue;
            }
            if(s < 0)
                s = 0;
            skipCue = false;
            seenCue = true;
            out += VttTimeText(s) + " --> " + VttTimeText(e) + "\n";
        } else if(!seenCue) {
            continue;                    // 跳过输入自带的 WEBVTT 头/元数据
        } else if(line.empty()) {
            if(!skipCue)
                out += "\n";
            skipCue = false;
        } else if(!skipCue) {
            out += line + "\n";
        }
    }
    return out;
}

} // namespace


namespace {

/*==================== 网易云歌词刮削（公开接口，无需登录） ====================*/

std::string LrcLower(const std::string& in) {
    std::string out = in;
    for(char& c : out)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string LoadSystemCaFile() {
    static const char* kCandidates[] = {"/etc/ssl/certs/ca-certificates.crt",
                                        "/etc/ssl/cert.pem",
                                        "/etc/pki/tls/certs/ca-bundle.crt"};
    for(const char* path : kCandidates) {
        std::error_code ec;
        if(fs::exists(path, ec))
            return path;
    }
    return std::string();
}

/** 去掉标题开头的曲目编号（"001.xxx" / "01 xxx"） */
std::string CleanTrackTitle(const std::string& title) {
    size_t i = 0;
    while(i < title.size() && std::isdigit(static_cast<unsigned char>(title[i])))
        ++i;
    if(i >= 2) {
        size_t j = i;
        while(j < title.size()
              && (title[j] == '.' || title[j] == ' ' || title[j] == '-'
                  || title[j] == '_'))
            ++j;
        if(j > i)
            return title.substr(j);
    }
    return title;
}

struct NeteaseSong {
    int64_t     id = 0;
    std::string name;
    std::string artist;
    int64_t     durationMs = 0;
};

std::vector<NeteaseSong> ParseNeteaseSearch(const std::string& body) {
    std::vector<NeteaseSong> out;
    cJSON* root = cJSON_Parse(body.c_str());
    if(root == nullptr)
        return out;
    cJSON* result = cJSON_GetObjectItemCaseSensitive(root, "result");
    cJSON* songs = result != nullptr
        ? cJSON_GetObjectItemCaseSensitive(result, "songs") : nullptr;
    if(cJSON_IsArray(songs)) {
        cJSON* s = nullptr;
        cJSON_ArrayForEach(s, songs) {
            NeteaseSong song;
            cJSON* v = cJSON_GetObjectItemCaseSensitive(s, "id");
            if(cJSON_IsNumber(v))
                song.id = static_cast<int64_t>(v->valuedouble);
            v = cJSON_GetObjectItemCaseSensitive(s, "name");
            if(cJSON_IsString(v) && v->valuestring != nullptr)
                song.name = v->valuestring;
            cJSON* artists = cJSON_GetObjectItemCaseSensitive(s, "artists");
            if(cJSON_IsArray(artists)) {
                cJSON* a = cJSON_GetArrayItem(artists, 0);
                cJSON* an = a != nullptr
                    ? cJSON_GetObjectItemCaseSensitive(a, "name") : nullptr;
                if(cJSON_IsString(an) && an->valuestring != nullptr)
                    song.artist = an->valuestring;
            }
            v = cJSON_GetObjectItemCaseSensitive(s, "duration");
            if(cJSON_IsNumber(v))
                song.durationMs = static_cast<int64_t>(v->valuedouble);
            if(song.id > 0)
                out.push_back(song);
        }
    }
    cJSON_Delete(root);
    return out;
}

std::string ParseNeteaseLyric(const std::string& body) {
    cJSON* root = cJSON_Parse(body.c_str());
    if(root == nullptr)
        return std::string();
    cJSON* lrc = cJSON_GetObjectItemCaseSensitive(root, "lrc");
    cJSON* lyric = lrc != nullptr ? cJSON_GetObjectItemCaseSensitive(lrc, "lyric") : nullptr;
    std::string out = (cJSON_IsString(lyric) && lyric->valuestring != nullptr)
        ? lyric->valuestring : "";
    cJSON_Delete(root);
    return out;
}

/** 候选里挑最匹配的一首（标题/歌手/时长综合打分） */
NeteaseSong PickBestNetease(const std::vector<NeteaseSong>& list, const std::string& title,
                            const std::string& artist, int64_t durationMs) {
    NeteaseSong best;
    int bestScore = 0;
    const std::string t = LrcLower(title);
    const std::string a = LrcLower(artist);
    for(const auto& s : list) {
        int score = 0;
        const std::string n = LrcLower(s.name);
        if(!t.empty() && !n.empty()
           && (n == t || n.find(t) != std::string::npos
               || t.find(n) != std::string::npos))
            score += 3;
        if(!a.empty() && !s.artist.empty()) {
            const std::string sa = LrcLower(s.artist);
            if(sa.find(a) != std::string::npos || a.find(sa) != std::string::npos)
                score += 2;
        }
        if(durationMs > 0 && s.durationMs > 0
           && std::llabs(durationMs - s.durationMs) < 8000)
            score += 2;
        if(score > bestScore) {
            bestScore = score;
            best = s;
        }
    }
    return best;
}

/** 创建已启用 TLS + 系统 CA 的 HTTP 客户端（歌词刮削用） */
std::shared_ptr<uvNetPlus::Http::CHttpClient> MakeLyricsClient(CApplication* app) {
    auto client = app->Net()->CreateHttpClient(1, 1, 15, 2);
    if(!client)
        return nullptr;
    client->SetTimeout(15000);
    client->UseTls(true);
    const std::string ca = LoadSystemCaFile();
    if(!ca.empty()) {
        const char* paths[2] = {ca.c_str(), nullptr};
        client->SetTlsCaFile(paths);
    }
    return client;
}

} // namespace


namespace {

/*==================== 内嵌字幕提取（后台线程 + 磁盘缓存） ====================*/

/** 字幕缓存目录（CConfig Video.subtitleDir，默认 ./data/subtitles） */
std::string SubtitleCacheDir() {
    const std::string dir = CConfig::Get("Video", "subtitleDir", "./data/subtitles");
    std::error_code ec;
    fs::create_directories(dir, ec);
    const fs::path abs = fs::weakly_canonical(fs::path(dir), ec);
    return ec ? fs::absolute(fs::path(dir)).lexically_normal().string() : abs.string();
}

std::string SubtitleCachePath(int64_t videoId, int track) {
    return SubtitleCacheDir() + "/v" + std::to_string(videoId) + "-t"
           + std::to_string(track) + ".vtt";
}

/** 提取任务状态（大文件要顺序读完整部片，必须后台跑，不能阻塞事件循环） */
struct SubtitleExtractJob {
    bool        done = false;
    bool        ok = false;
    std::string error;
};

std::mutex g_subtitleJobMutex;
std::map<std::string, std::shared_ptr<SubtitleExtractJob>> g_subtitleJobs;  // path → job

/** 确保某部片的内嵌字幕已开始提取（按路径去重；已有缓存则跳过；结果写磁盘缓存）。 */
std::shared_ptr<SubtitleExtractJob> EnsureSubtitleJob(const CVideoStore::Item& item) {
    std::lock_guard<std::mutex> lock(g_subtitleJobMutex);
    const auto it = g_subtitleJobs.find(item.path);
    if(it != g_subtitleJobs.end())
        return it->second;
    auto job = std::make_shared<SubtitleExtractJob>();
    g_subtitleJobs[item.path] = job;
    // 已有全部文本字幕缓存 → 不用再提取
    bool needExtract = false;
    for(const auto& es : ProbeEmbeddedSubtitles(item.path)) {
        if(es.codec == "hdmv_pgs_subtitle" || es.codec == "dvd_subtitle"
           || es.codec == "dvb_subtitle")
            continue;
        if(!fs::exists(SubtitleCachePath(item.id, es.streamIndex))) {
            needExtract = true;
            break;
        }
    }
    if(!needExtract) {
        job->done = true;
        job->ok = true;
        return job;
    }
    const std::string path = item.path;
    const int64_t id = item.id;
    const std::string dir = SubtitleCacheDir();
    std::thread([job, path, id, dir]() {
        std::map<int, std::string> subs;
        std::string err;
        const bool ok = ExtractTextSubtitles(path, subs, err);
        if(ok) {
            for(const auto& kv : subs) {
                std::ofstream f(dir + "/v" + std::to_string(id) + "-t"
                                    + std::to_string(kv.first) + ".vtt",
                                std::ios::binary | std::ios::trunc);
                if(f.is_open())
                    f.write(kv.second.data(),
                            static_cast<std::streamsize>(kv.second.size()));
            }
        }
        std::lock_guard<std::mutex> guard(g_subtitleJobMutex);
        job->done = true;
        job->ok = ok;
        job->error = err;
    }).detach();
    return job;
}

} // namespace


namespace {
std::vector<std::string> AllowedVideoRoots(CVideoLibrary& video, CAuthManager* auth,
                                          const User& user, const std::string& feature,
                                          bool audio) {
    const auto& all = audio ? video.AudioRoots() : video.Roots();
    std::vector<std::string> out;
    for(const auto& root : all) {
        if(auth == nullptr || auth->ResourceAllowed(feature, root, user.name, user.role))
            out.push_back(root);
    }
    return out;
}

cJSON* AclToJson(const Acl& acl) {
    cJSON* node = cJSON_CreateObject();
    cJSON* g = cJSON_CreateArray();
    for(const auto& v : acl.groups)
        cJSON_AddItemToArray(g, cJSON_CreateString(v.c_str()));
    cJSON_AddItemToObject(node, "groups", g);
    cJSON* u = cJSON_CreateArray();
    for(const auto& v : acl.users)
        cJSON_AddItemToArray(u, cJSON_CreateString(v.c_str()));
    cJSON_AddItemToObject(node, "users", u);
    return node;
}

bool ItemAllowed(CAuthManager* auth, const User& user, const CVideoStore::Item& item) {
    if(auth == nullptr)
        return true;
    const std::string feature = (item.kind == "audio") ? "music" : "video";
    return auth->FeatureAllowed(feature, user.name, user.role)
        && auth->ResourceAllowed(feature, item.root, user.name, user.role);
}

bool AudioAllowed(CAuthManager* auth, const User& user, const CAudioStore::Item& item) {
    if(auth == nullptr)
        return true;
    return auth->FeatureAllowed("music", user.name, user.role)
        && auth->ResourceAllowed("music", item.root, user.name, user.role);
}

/** 元数据请求专用 HTTP 客户端（TLS 校验 + 代理），与 /api/videos/discover 一致 */
std::shared_ptr<uvNetPlus::Http::CHttpClient> MakeMetadataClient(
        CApplication* app, const CVideoScraper::Config& config,
        const std::string& url) {
    auto client = app->Net()->CreateHttpClient(1, 1, 20, 2);
    if(!client)
        return client;
    client->SetTimeout(20000);
    client->SetFollowRedirects(true);
    // 只有 https 才启用 TLS；http:// 的自建镜像/本地 mock 不能用 CONNECT 代理
    if(url.rfind("https://", 0) == 0) {
        client->UseTls(true);
        std::string ca = config.tlsCaFile.empty()
            ? std::string("/etc/ssl/certs/ca-certificates.crt") : config.tlsCaFile;
        std::error_code ec;
        if(!fs::exists(ca, ec))
            ca = "/etc/ssl/certs/ca-certificates.crt";
        const char* paths[2] = {ca.c_str(), nullptr};
        client->SetTlsCaFile(paths);
    }
    std::string proxy;
    bool fallback = false;
    std::string proxyError;
    if(CVideoScraper::ResolveProxy(config, proxy, fallback, proxyError) && !proxy.empty()) {
        client->SetProxy(proxy);
        client->SetProxyFallback(fallback);
    }
    return client;
}
} // namespace

void CApiServer::HandleVideos(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                              const std::string& query,
                              uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    auto* video = dynamic_cast<CVideoLibrary*>(m_app->FindModule("video"));
    if(video == nullptr) {
        SendError(response, 503, "video module not available");
        return;
    }
    auto& store = video->Store();
    auto& audioStore = video->AudioStore();
    User user;
    std::string authQuery = query;
    if(!Authorize(msg, authQuery, user) && m_authRequired) {
        SendError(response, 401, "unauthorized");
        return;
    }
    const std::string me = user.name.empty() ? std::string("guest") : user.name;
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    const bool videoFeature = auth == nullptr
        || auth->FeatureAllowed("video", me, user.role);
    const bool musicFeature = auth == nullptr
        || auth->FeatureAllowed("music", me, user.role);
    auto videoRoots = AllowedVideoRoots(*video, auth, user, "video", false);
    auto musicRoots = AllowedVideoRoots(*video, auth, user, "music", true);

    if(path == "/api/videos/status") {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "scanning", video->Scanning());
        cJSON_AddNumberToObject(root, "progress", video->Progress());
        cJSON_AddNumberToObject(root, "movies", static_cast<double>(store.Count("movie")));
        cJSON_AddNumberToObject(root, "episodes", static_cast<double>(store.Count("episode")));
        cJSON_AddNumberToObject(root, "roots", static_cast<double>(video->Roots().size()));
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    const std::string requestedRoot = UrlDecode(QueryValue(query, "root"));
    auto selectRoots = [&requestedRoot](const std::vector<std::string>& base,
                                        std::vector<std::string>& out) {
        if(requestedRoot.empty()) {
            out = base;
            return true;
        }
        if(std::find(base.begin(), base.end(), requestedRoot) == base.end())
            return false;
        out = {requestedRoot};
        return true;
    };
    auto forbiddenRoot = [&response]() {
        SendError(response, 403, "无权访问该库路径");
    };

    // 按路径分类：返回当前用户可见的根目录与条目数
    if(path == "/api/videos/paths") {
        const std::string kind = UrlDecode(QueryValue(query, "kind"));
        if(kind == "audio" ? !musicFeature : !videoFeature) {
            SendError(response, 403, kind == "audio" ? "无权访问音乐库" : "无权访问影视库");
            return;
        }
        const auto& roots = (kind == "audio") ? musicRoots : videoRoots;
        cJSON* root = cJSON_CreateArray();
        for(const auto& p : roots) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "path", p.c_str());
            if(kind == "audio") {
                cJSON_AddNumberToObject(item, "count", audioStore.CountByRoot(p));
                cJSON_AddStringToObject(item, "kind", "audio");
            } else {
                const long long movies = store.CountByRoot(p, "movie");
                const long long episodes = store.CountByRoot(p, "episode");
                cJSON_AddNumberToObject(item, "count", movies + episodes);
                cJSON_AddNumberToObject(item, "movies", movies);
                cJSON_AddNumberToObject(item, "episodes", episodes);
                cJSON_AddStringToObject(item, "kind", "video");
            }
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/videos/roots") {
        if(user.role != "admin") {
            SendError(response, 403, "仅管理员可管理库路径");
            return;
        }
        auto addRoots = [](cJSON* obj, const char* key,
                           const std::vector<std::string>& roots) {
            cJSON* arr = cJSON_CreateArray();
            for(const auto& root : roots)
                cJSON_AddItemToArray(arr, cJSON_CreateString(root.c_str()));
            cJSON_AddItemToObject(obj, key, arr);
        };
        if(msg.method == METHOD::GET) {
            cJSON* root = cJSON_CreateObject();
            addRoots(root, "video", video->Roots());
            addRoots(root, "audio", video->AudioRoots());
            cJSON* vacuum = cJSON_CreateObject();
            if(auth != nullptr) {
                for(const auto& kv : auth->ListResourceAcls("video"))
                    cJSON_AddItemToObject(vacuum, kv.first.c_str(), AclToJson(kv.second));
            }
            cJSON_AddItemToObject(root, "videoAcl", vacuum);
            cJSON* aac = cJSON_CreateObject();
            if(auth != nullptr) {
                for(const auto& kv : auth->ListResourceAcls("music"))
                    cJSON_AddItemToObject(aac, kv.first.c_str(), AclToJson(kv.second));
            }
            cJSON_AddItemToObject(root, "audioAcl", aac);
            cJSON_AddBoolToObject(root, "scanning", video->Scanning());
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        if(msg.method != METHOD::POST) {
            SendError(response, 405, "method not allowed");
            return;
        }
        if(video->Scanning()) {
            SendError(response, 409, "扫描进行中，请稍后再修改库路径");
            return;
        }
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr || !cJSON_IsObject(body)) {
            cJSON_Delete(body);
            SendError(response, 400, "请求体必须是 JSON 对象");
            return;
        }
        std::vector<std::string> videoRoots = video->Roots();
        std::vector<std::string> audioRoots = video->AudioRoots();
        std::string error;
        auto readRoots = [&body, &error](const char* key,
                                         std::vector<std::string>& out) -> bool {
            cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
            if(item == nullptr)
                return true;                       // 未提供则保留原有列表
            if(!cJSON_IsArray(item)) {
                error = std::string(key) + " 必须是路径数组";
                return false;
            }
            out.clear();
            cJSON* entry = nullptr;
            cJSON_ArrayForEach(entry, item) {
                if(!cJSON_IsString(entry)) {
                    error = std::string(key) + " 只能包含字符串路径";
                    return false;
                }
                std::string raw = entry->valuestring ? entry->valuestring : "";
                const size_t begin = raw.find_first_not_of(" \t\r\n");
                const size_t end = raw.find_last_not_of(" \t\r\n");
                raw = begin == std::string::npos ? std::string()
                                                 : raw.substr(begin, end - begin + 1);
                if(raw.empty()) {
                    error = "库路径不能为空";
                    return false;
                }
                if(raw.find(',') != std::string::npos) {
                    error = "库路径不能包含逗号: " + raw;
                    return false;
                }
                if(out.size() >= 64) {
                    error = "每组最多 64 个库路径";
                    return false;
                }
                std::error_code ec;
                if(!fs::is_directory(raw, ec)) {
                    error = "路径不存在或不是目录: " + raw;
                    return false;
                }
                fs::path canonical = fs::weakly_canonical(fs::path(raw), ec);
                if(ec)
                    canonical = fs::absolute(fs::path(raw)).lexically_normal();
                const std::string normalized = canonical.string();
                if(normalized == "/") {
                    error = "不允许把文件系统根目录作为库路径";
                    return false;
                }
                if(std::find(out.begin(), out.end(), normalized) != out.end()) {
                    error = "库路径重复: " + normalized;
                    return false;
                }
                out.push_back(normalized);
            }
            return true;
        };
        if(!readRoots("video", videoRoots) || !readRoots("audio", audioRoots)) {
            cJSON_Delete(body);
            SendError(response, 400, error.c_str());
            return;
        }
        cJSON_Delete(body);

        const std::vector<std::string> oldVideo = video->Roots();
        const std::vector<std::string> oldAudio = video->AudioRoots();
        if(!video->UpdateRoots(videoRoots, audioRoots, error)) {
            SendError(response, 409, error.c_str());
            return;
        }
        auto join = [](const std::vector<std::string>& roots) {
            std::string out;
            for(const auto& root : roots) {
                if(!out.empty())
                    out += ',';
                out += root;
            }
            return out;
        };
        std::vector<CConfigWriter::SectionValues> values;
        values.push_back({"Video", {{"roots", join(videoRoots)}}});
        values.push_back({"Audio", {{"roots", join(audioRoots)}}});
        if(!CConfig::SetRuntimeValues(values, error)) {
            video->UpdateRoots(oldVideo, oldAudio, error);   // 回滚运行时列表
            SendError(response, 500, error.c_str());
            return;
        }
        CConfig::Reload();
        AuditAdmin("video.roots", "update", true,
                   "影视 " + std::to_string(videoRoots.size()) + " 个，音乐 "
                   + std::to_string(audioRoots.size()) + " 个");
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        addRoots(root, "video", videoRoots);
        addRoots(root, "audio", audioRoots);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/videos/scrape/status") {
        const auto status = video->GetScrapeStatus();
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "enabled", status.enabled);
        cJSON_AddBoolToObject(root, "running", status.running);
        cJSON_AddStringToObject(root, "provider", status.provider.c_str());
        cJSON_AddNumberToObject(root, "total", status.total);
        cJSON_AddNumberToObject(root, "done", status.done);
        cJSON_AddNumberToObject(root, "failed", status.failed);
        if(!status.lastError.empty())
            cJSON_AddStringToObject(root, "lastError", status.lastError.c_str());
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/videos/scrape" && msg.method == METHOD::POST) {
        bool missingOnly = true;
        int limit = 200;
        {
            cJSON* body = cJSON_Parse(msg.content.c_str());
            if(body != nullptr) {
                cJSON* item = cJSON_GetObjectItemCaseSensitive(body, "missingOnly");
                if(cJSON_IsBool(item))
                    missingOnly = cJSON_IsTrue(item);
                item = cJSON_GetObjectItemCaseSensitive(body, "limit");
                if(cJSON_IsNumber(item))
                    limit = static_cast<int>(item->valuedouble);
                cJSON_Delete(body);
            }
        }
        std::string error;
        if(!video->StartScrape(missingOnly, limit, error)) {
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("video.scrape", "start", true,
                   missingOnly ? "仅缺元数据" : "全部重刮");
        SendOk(response, 202, "started");
        return;
    }

    if(path == "/api/videos/scrape/item" && msg.method == METHOD::POST) {
        const int64_t id = static_cast<int64_t>(JsonUint(msg.content, "id"));
        std::string error;
        if(!video->ScrapeItem(id, error)) {
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("video.scrape.item", std::to_string(id), true);
        SendOk(response, 202, "started");
        return;
    }

    // 手动匹配：按用户输入的名字搜索候选（只返回列表，不写库）
    if(path == "/api/videos/scrape/search" && msg.method == METHOD::GET) {
        const int64_t id = std::strtoll(UrlDecode(QueryValue(query, "id")).c_str(),
                                        nullptr, 10);
        CVideoStore::Item item;
        if(id <= 0 || !store.Get(id, item) || !ItemAllowed(auth, user, item)) {
            SendError(response, 404, "not found");
            return;
        }
        auto config = CVideoScraper::LoadConfig();
        if(!CVideoScraper::Enabled(config)) {
            SendError(response, 400, "未启用元数据刮削");
            return;
        }
        ScrapeQuery q;
        q.title = UrlDecode(QueryValue(query, "q"));
        if(q.title.empty())
            q.title = item.kind == "episode" ? item.seriesName : item.title;
        q.year = QueryInt(query, "year", item.year);
        q.isSeries = item.kind == "episode";
        CVideoScraper::Request request;
        std::string buildError;
        if(!CVideoScraper::BuildSearchRequest(config, q, request, buildError)) {
            SendError(response, 400, buildError.c_str());
            return;
        }
        auto client = MakeMetadataClient(m_app, config, request.url);
        if(!client) {
            SendError(response, 500, "创建 HTTP 客户端失败");
            return;
        }
        response.async = true;
        auto* resp = &response;
        client->Request(request.url, std::any{},
            [client, resp, config, q, request](
                uvNetPlus::Http::CHttpRequest& req, const std::any&,
                std::string_view err) {
                if(!err.empty()) {
                    SendError(*resp, 502, std::string(err).c_str());
                    return;
                }
                req.method = uvNetPlus::Http::METHOD::GET;
                req.SetHeader("Accept", request.accept.empty() ? "application/json"
                                                               : request.accept);
                if(!request.userAgent.empty())
                    req.SetHeader("User-Agent", request.userAgent);
                if(!request.authorization.empty())
                    req.SetHeader("Authorization", request.authorization);
                req.OnError = [resp](uvNetPlus::Http::CHttpRequest&,
                                     uvNetPlus::ErrorCode,
                                     std::string_view e) {
                    SendError(*resp, 502, std::string(e).c_str());
                };
                req.OnResponse = [resp, config, q](uvNetPlus::Http::CHttpRequest&,
                                                   uvNetPlus::Http::CHttpMsg& res) {
                    if(res.statusCode < 200 || res.statusCode >= 300) {
                        const std::string httpError =
                            "provider 返回 HTTP " + std::to_string(res.statusCode);
                        SendError(*resp, 502, httpError.c_str());
                        return;
                    }
                    std::vector<ScrapeCandidate> list;
                    std::string parseError;
                    if(!CVideoScraper::ParseSearchCandidates(
                           config, q.isSeries, res.content, list, parseError)) {
                        SendError(*resp, 404, parseError.c_str());
                        return;
                    }
                    cJSON* arr = cJSON_CreateArray();
                    for(const auto& c : list) {
                        cJSON* node = cJSON_CreateObject();
                        cJSON_AddNumberToObject(node, "id", c.id);
                        cJSON_AddStringToObject(node, "title", c.title.c_str());
                        if(!c.originalTitle.empty())
                            cJSON_AddStringToObject(node, "originalTitle",
                                                    c.originalTitle.c_str());
                        if(c.year > 0)
                            cJSON_AddNumberToObject(node, "year", c.year);
                        if(!c.overview.empty())
                            cJSON_AddStringToObject(node, "overview", c.overview.c_str());
                        if(c.rating > 0)
                            cJSON_AddNumberToObject(node, "rating", c.rating);
                        if(!c.posterUrl.empty())
                            cJSON_AddStringToObject(node, "posterUrl",
                                                    c.posterUrl.c_str());
                        cJSON_AddItemToArray(arr, node);
                    }
                    SendJson(*resp, arr);
                    cJSON_Delete(arr);
                };
                req.End();
            });
        return;
    }

    // 手动匹配：应用选中的 TMDB 条目（电影=单条；剧集=整剧所有集）
    if(path == "/api/videos/scrape/apply" && msg.method == METHOD::POST) {
        const int64_t id = static_cast<int64_t>(JsonUint(msg.content, "id"));
        const int tmdbId = static_cast<int>(JsonUint(msg.content, "tmdbId"));
        CVideoStore::Item item;
        if(id <= 0 || !store.Get(id, item) || !ItemAllowed(auth, user, item)) {
            SendError(response, 404, "not found");
            return;
        }
        auto config = CVideoScraper::LoadConfig();
        if(!CVideoScraper::Enabled(config)) {
            SendError(response, 400, "未启用元数据刮削");
            return;
        }
        const bool isSeries = item.kind == "episode";
        std::string detailUrl;
        std::string authorization;
        std::string buildError;
        if(!CVideoScraper::BuildDetailRequest(config, tmdbId, isSeries, detailUrl,
                                              authorization, buildError)) {
            SendError(response, 400, buildError.c_str());
            return;
        }
        auto client = MakeMetadataClient(m_app, config, detailUrl);
        if(!client) {
            SendError(response, 500, "创建 HTTP 客户端失败");
            return;
        }
        response.async = true;
        auto* resp = &response;
        auto* authPtr = auth;
        const User userCopy = user;
        client->Request(detailUrl, std::any{},
            [this, client, resp, config, authorization, isSeries, item, id, authPtr,
             userCopy](uvNetPlus::Http::CHttpRequest& req, const std::any&,
                       std::string_view err) {
                if(!err.empty()) {
                    SendError(*resp, 502, std::string(err).c_str());
                    return;
                }
                req.method = uvNetPlus::Http::METHOD::GET;
                req.SetHeader("Accept", "application/json");
                if(!authorization.empty())
                    req.SetHeader("Authorization", authorization);
                req.OnError = [resp](uvNetPlus::Http::CHttpRequest&,
                                     uvNetPlus::ErrorCode,
                                     std::string_view e) {
                    SendError(*resp, 502, std::string(e).c_str());
                };
                req.OnResponse = [this, client, resp, config, isSeries, item, id, authPtr,
                                  userCopy](uvNetPlus::Http::CHttpRequest&,
                                            uvNetPlus::Http::CHttpMsg& res) {
                    if(res.statusCode < 200 || res.statusCode >= 300) {
                        const std::string httpError =
                            "provider 返回 HTTP " + std::to_string(res.statusCode);
                        SendError(*resp, 502, httpError.c_str());
                        return;
                    }
                    ScrapeData data;
                    data.provider = config.provider;
                    data.ok = true;                 // 详情接口本身就是选中条目，解析成功即可用
                    std::string parseError;
                    if(!CVideoScraper::ParseDetailResponse(config, res.content, data,
                                                           parseError)
                       || !data.ok) {
                        SendError(*resp, 502,
                                  parseError.empty() ? "详情解析失败" : parseError.c_str());
                        return;
                    }
                    auto* video = dynamic_cast<CVideoLibrary*>(
                        this->m_app->FindModule("video"));
                    if(video == nullptr) {
                        SendError(*resp, 503, "video module not available");
                        return;
                    }
                    std::vector<int64_t> ids;
                    if(isSeries)
                        ids = video->Store().EpisodeIds(item.seriesKey);
                    else
                        ids.push_back(id);
                    if(ids.empty()) {
                        SendError(*resp, 404, "没有可更新的条目");
                        return;
                    }
                    auto applyAll = [video, resp, data, isSeries, ids, authPtr, userCopy](
                                        const std::string& posterFile) {
                        int updated = 0;
                        for(int64_t target : ids) {
                            CVideoStore::Item targetItem;
                            if(!video->Store().Get(target, targetItem)
                               || !ItemAllowed(authPtr, userCopy, targetItem))
                                continue;
                            const std::string title = isSeries ? std::string() : data.title;
                            if(video->Store().SetScraped(target, data.provider, title,
                                                         data.plot, data.genres, data.year,
                                                         data.rating, posterFile))
                                updated++;
                        }
                        cJSON* obj = cJSON_CreateObject();
                        cJSON_AddBoolToObject(obj, "ok", updated > 0);
                        cJSON_AddNumberToObject(obj, "updated", updated);
                        SendJson(*resp, obj);
                        cJSON_Delete(obj);
                    };
                    if(data.posterUrl.empty()) {
                        applyAll("");
                        return;
                    }
                    auto posterClient = MakeMetadataClient(this->m_app, config, data.posterUrl);
                    if(!posterClient) {
                        applyAll("");
                        return;
                    }
                    const int64_t anchor = ids.front();
                    posterClient->Request(data.posterUrl, std::any{},
                        [posterClient, data, anchor, applyAll, video](
                            uvNetPlus::Http::CHttpRequest& pReq, const std::any&,
                            std::string_view pErr) {
                            if(!pErr.empty()) {
                                applyAll("");
                                return;
                            }
                            pReq.method = uvNetPlus::Http::METHOD::GET;
                            pReq.OnError = [applyAll](uvNetPlus::Http::CHttpRequest&,
                                                      uvNetPlus::ErrorCode,
                                                      std::string_view) {
                                applyAll("");
                            };
                            pReq.OnResponse = [applyAll, anchor, data, video](
                                                  uvNetPlus::Http::CHttpRequest&,
                                                  uvNetPlus::Http::CHttpMsg& pRes) mutable {
                                std::string saved;
                                if(pRes.statusCode >= 200 && pRes.statusCode < 300
                                   && pRes.content.size() > 512) {
                                    const std::string ext =
                                        pRes.content.compare(0, 8, "\x89PNG\r\n\x1a\n") == 0
                                            ? ".png" : ".jpg";
                                    const std::string file =
                                        (fs::path(video->PosterDir())
                                         / ("s-" + std::to_string(anchor) + ext)).string();
                                    std::ofstream out(file,
                                                      std::ios::binary | std::ios::trunc);
                                    if(out.is_open()) {
                                        out.write(pRes.content.data(),
                                                  static_cast<std::streamsize>(
                                                      pRes.content.size()));
                                        out.close();
                                        saved = file;
                                    }
                                }
                                applyAll(saved);
                            };
                            pReq.End();
                        });
                };
                req.End();
            });
        return;
    }

    if(path == "/api/videos/rescan" && msg.method == METHOD::POST) {
        if(!video->ScanNow()) {
            SendError(response, 409, "扫描已在进行中");
            return;
        }
        AuditAdmin("video.rescan", "all", true);
        SendOk(response, 202, "started");
        return;
    }

    if(path == "/api/videos/series") {
        std::vector<std::string> seriesRoots;
        if(!selectRoots(videoRoots, seriesRoots)) {
            forbiddenRoot();
            return;
        }
        cJSON* root = cJSON_CreateArray();
        for(const auto& row : store.ListSeries(
                UrlDecode(QueryValue(query, "q")), QueryInt(query, "limit", 200),
                &seriesRoots, UrlDecode(QueryValue(query, "genre")),
                QueryInt(query, "year", 0), UrlDecode(QueryValue(query, "sort")))) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "key", row.seriesKey.c_str());
            cJSON_AddStringToObject(node, "name", row.seriesName.c_str());
            cJSON_AddNumberToObject(node, "episodeCount",
                                    static_cast<double>(row.episodeCount));
            cJSON_AddNumberToObject(node, "seasonCount", row.seasonCount);
            cJSON_AddNumberToObject(node, "latestAdded",
                                    static_cast<double>(row.latestAdded));
            if(row.rating > 0)
                cJSON_AddNumberToObject(node, "rating", row.rating);
            cJSON_AddBoolToObject(node, "hasPoster", !row.poster.empty());
            cJSON_AddStringToObject(
                node, "posterUrl",
                ("/api/videos/series/poster?key=" + UrlEncode(row.seriesKey)).c_str());
            cJSON_AddItemToArray(root, node);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path.rfind("/api/videos/series/poster", 0) == 0) {
        const std::string key = UrlDecode(QueryValue(query, "key"));
        for(const auto& row : store.ListSeries(key, 200)) {
            if(row.seriesKey != key || row.poster.empty())
                continue;
            std::error_code ec;
            if(!fs::is_regular_file(row.poster, ec))
                break;
            std::string body;
            if(!ReadFile(row.poster, body))
                break;
            const std::string ext = fs::path(row.poster).extension().string();
            SendBinary(response, 200, ext == ".png" ? "image/png" : "image/jpeg", body);
            return;
        }
        SendError(response, 404, "poster not found");
        return;
    }

    if(path.rfind("/api/videos/series/", 0) == 0) {
        if(!videoFeature) {
            SendError(response, 403, "无权访问影视库");
            return;
        }
        std::vector<std::string> seriesRoots;
        if(!selectRoots(videoRoots, seriesRoots)) {
            forbiddenRoot();
            return;
        }
        const std::string key = UrlDecode(path.substr(std::string("/api/videos/series/").size()));
        const auto episodes = store.ListEpisodes(key, &seriesRoots);
        if(episodes.empty()) {
            SendError(response, 404, "series not found");
            return;
        }
        std::vector<int64_t> ids;
        for(const auto& item : episodes)
            ids.push_back(item.id);
        const auto progress = store.ProgressFor(me, ids);
        std::string plot, genres;
        double rating = 0.0;
        int year = 0;
        int64_t nextId = 0;
        for(const auto& ep : episodes) {
            if(plot.empty() && !ep.plot.empty())
                plot = ep.plot;
            if(genres.empty() && !ep.genres.empty())
                genres = ep.genres;
            if(rating == 0.0 && ep.rating > 0)
                rating = ep.rating;
            if(year == 0 && ep.year > 0)
                year = ep.year;
            auto it = progress.find(ep.id);
            if(nextId == 0 && (it == progress.end() || !it->second.watched))
                nextId = ep.id;
        }
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "key", key.c_str());
        cJSON_AddStringToObject(root, "name", episodes.front().seriesName.c_str());
        cJSON_AddBoolToObject(root, "watchlisted", store.IsSeriesWatchlisted(me, key));
        if(!plot.empty())
            cJSON_AddStringToObject(root, "plot", plot.c_str());
        if(!genres.empty())
            cJSON_AddStringToObject(root, "genres", genres.c_str());
        if(rating > 0)
            cJSON_AddNumberToObject(root, "rating", rating);
        if(year > 0)
            cJSON_AddNumberToObject(root, "year", year);
        if(nextId > 0)
            cJSON_AddNumberToObject(root, "nextEpisodeId", static_cast<double>(nextId));
        cJSON* arr = cJSON_CreateArray();
        for(const auto& item : episodes) {
            cJSON* node = VideoToJson(item);
            auto it = progress.find(item.id);
            if(it != progress.end())
                AttachProgress(node, it->second);
            cJSON_AddItemToArray(arr, node);
        }
        cJSON_AddItemToObject(root, "episodes", arr);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/videos/albums") {
        if(!musicFeature) {
            SendError(response, 403, "无权访问音乐库");
            return;
        }
        const std::string by = UrlDecode(QueryValue(query, "by"));
        std::vector<std::string> albumRoots;
        if(!selectRoots(musicRoots, albumRoots)) {
            forbiddenRoot();
            return;
        }
        cJSON* root = cJSON_CreateArray();
        for(const auto& group : audioStore.Groups(by == "artist" ? "artist" : "album",
                                                  QueryInt(query, "limit", 200),
                                                  &albumRoots)) {
            const bool untagged = group.key == CAudioStore::kUntaggedKey;
            const std::string name = !untagged ? group.key
                : (by == "artist" ? std::string("未知歌手") : std::string("未分类"));
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "key", group.key.c_str());
            cJSON_AddStringToObject(node, "name", name.c_str());
            cJSON_AddStringToObject(node, "artist", group.artist.c_str());
            cJSON_AddNumberToObject(node, "trackCount",
                                    static_cast<double>(group.trackCount));
            cJSON_AddBoolToObject(node, "hasPoster", !group.poster.empty());
            if(!group.poster.empty()) {
                // 封面取该分组里第一张真正带海报的曲目（按专辑只看 album，按歌手只看 artist）
                const int64_t coverId = audioStore.FirstCoverId(
                    by == "artist" ? std::string() : group.key,
                    by == "artist" ? group.key : std::string(),
                    &albumRoots);
                if(coverId > 0)
                    cJSON_AddNumberToObject(node, "coverId", static_cast<double>(coverId));
            }
            cJSON_AddItemToArray(root, node);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/videos/recent") {
        const std::string recentKind = UrlDecode(QueryValue(query, "kind"));
        const bool audioRecent = recentKind == "audio";
        if(audioRecent ? !musicFeature : !videoFeature) {
            SendError(response, 403, audioRecent ? "无权访问音乐库" : "无权访问影视库");
            return;
        }
        std::vector<std::string> recentRoots;
        if(!selectRoots(audioRecent ? musicRoots : videoRoots, recentRoots)) {
            forbiddenRoot();
            return;
        }
        cJSON* root = cJSON_CreateArray();
        if(audioRecent) {
            for(const auto& item : audioStore.ListRecent(QueryInt(query, "days", 30),
                                                         QueryInt(query, "limit", 24),
                                                         &recentRoots))
                cJSON_AddItemToArray(root, AudioToJson(item));
        } else {
            for(const auto& item : store.ListRecent(QueryInt(query, "days", 30),
                                                    QueryInt(query, "limit", 24),
                                                    &recentRoots))
                cJSON_AddItemToArray(root, VideoToJson(item));
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/videos/played") {
        const std::string playedKind = UrlDecode(QueryValue(query, "kind"));
        const bool audioPlayed = playedKind == "audio";
        if(audioPlayed ? !musicFeature : !videoFeature) {
            SendError(response, 403, audioPlayed ? "无权访问音乐库" : "无权访问影视库");
            return;
        }
        std::vector<std::string> playedRoots;
        if(!selectRoots(audioPlayed ? musicRoots : videoRoots, playedRoots)) {
            forbiddenRoot();
            return;
        }
        cJSON* root = cJSON_CreateArray();
        if(audioPlayed) {
            for(const auto& item : audioStore.ListPlayed(me, QueryInt(query, "limit", 40),
                                                         &playedRoots)) {
                cJSON* node = AudioToJson(item);
                CAudioStore::Progress progress;
                if(audioStore.GetProgress(item.id, me, progress))
                    AttachAudioProgress(node, progress);
                cJSON_AddItemToArray(root, node);
            }
        } else {
            for(const auto& item : store.ListPlayed(me, QueryInt(query, "limit", 40),
                                                    &playedRoots)) {
                cJSON* node = VideoToJson(item);
                CVideoStore::Progress progress;
                if(store.GetProgress(item.id, me, progress))
                    AttachProgress(node, progress);
                cJSON_AddItemToArray(root, node);
            }
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/videos/continue") {
        const std::string continueKind = UrlDecode(QueryValue(query, "kind"));
        const bool audioContinue = continueKind == "audio";
        if(audioContinue ? !musicFeature : !videoFeature) {
            SendError(response, 403, audioContinue ? "无权访问音乐库" : "无权访问影视库");
            return;
        }
        std::vector<std::string> continueRoots;
        if(!selectRoots(audioContinue ? musicRoots : videoRoots, continueRoots)) {
            forbiddenRoot();
            return;
        }
        cJSON* root = cJSON_CreateArray();
        if(audioContinue) {
            for(const auto& item : audioStore.ListContinue(me, QueryInt(query, "limit", 20),
                                                           &continueRoots)) {
                cJSON* node = AudioToJson(item);
                CAudioStore::Progress progress;
                if(audioStore.GetProgress(item.id, me, progress))
                    AttachAudioProgress(node, progress);
                cJSON_AddItemToArray(root, node);
            }
        } else {
            for(const auto& item : store.ListContinue(me, QueryInt(query, "limit", 20),
                                                      &continueRoots)) {
                cJSON* node = VideoToJson(item);
                CVideoStore::Progress progress;
                if(store.GetProgress(item.id, me, progress))
                    AttachProgress(node, progress);
                cJSON_AddItemToArray(root, node);
            }
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/videos/discover" && msg.method == METHOD::GET) {
        // 详情页：TMDB 演职员 / 预告片 / 相似推荐（按需查询，不落库）
        const int64_t id = std::strtoll(UrlDecode(QueryValue(query, "id")).c_str(),
                                        nullptr, 10);
        CVideoStore::Item item;
        if(id <= 0 || !store.Get(id, item) || !ItemAllowed(auth, user, item)) {
            SendError(response, 404, "not found");
            return;
        }
        auto config = CVideoScraper::LoadConfig();
        if(!CVideoScraper::Enabled(config)) {
            SendError(response, 400, "未启用元数据刮削");
            return;
        }
        ScrapeQuery queryData;
        queryData.title = item.kind == "episode" ? item.seriesName : item.title;
        queryData.isSeries = item.kind == "episode";
        queryData.year = item.year;
        CVideoScraper::Request search;
        std::string buildError;
        if(!CVideoScraper::BuildSearchRequest(config, queryData, search, buildError)) {
            SendError(response, 400, buildError.c_str());
            return;
        }
        auto* resp = &response;
        auto makeClient = [this, config]() {
            auto client = m_app->Net()->CreateHttpClient(1, 1, 20, 2);
            if(!client)
                return client;
            client->SetTimeout(20000);
            client->SetFollowRedirects(true);
            client->UseTls(true);
            std::string ca = config.tlsCaFile.empty()
                ? std::string("/etc/ssl/certs/ca-certificates.crt") : config.tlsCaFile;
            std::error_code ec;
            if(!fs::exists(ca, ec))
                ca = "/etc/ssl/certs/ca-certificates.crt";
            const char* paths[2] = {ca.c_str(), nullptr};
            client->SetTlsCaFile(paths);
            std::string proxy;
            bool fallback = false;
            std::string proxyError;
            if(CVideoScraper::ResolveProxy(config, proxy, fallback, proxyError)
               && !proxy.empty()) {
                client->SetProxy(proxy);
                client->SetProxyFallback(fallback);
            }
            return client;
        };
        auto jstr = [](cJSON* obj, const char* key) -> std::string {
            cJSON* v = obj ? cJSON_GetObjectItemCaseSensitive(obj, key) : nullptr;
            return cJSON_IsString(v) && v->valuestring ? v->valuestring : std::string();
        };
        auto jnum = [](cJSON* obj, const char* key) -> double {
            cJSON* v = obj ? cJSON_GetObjectItemCaseSensitive(obj, key) : nullptr;
            return cJSON_IsNumber(v) ? v->valuedouble : 0.0;
        };
        response.async = true;
        auto client = makeClient();
        if(!client) {
            SendError(response, 500, "创建 HTTP 客户端失败");
            return;
        }
        client->Request(search.url, std::any{},
            [this, client, resp, config, queryData, search, makeClient, jstr, jnum](
                uvNetPlus::Http::CHttpRequest& req, const std::any&,
                std::string_view err) {
            if(!err.empty()) {
                SendError(*resp, 502, err.empty() ? "请求失败" : std::string(err).c_str());
                return;
            }
            req.method = uvNetPlus::Http::METHOD::GET;
            req.SetHeader("Accept", "application/json");
            if(!search.authorization.empty())
                req.SetHeader("Authorization", search.authorization);
            req.OnError = [resp](uvNetPlus::Http::CHttpRequest&, uvNetPlus::ErrorCode,
                                 std::string_view e) {
                SendError(*resp, 502, std::string(e).c_str());
            };
            req.OnResponse = [this, client, resp, config, queryData, makeClient, jstr, jnum](
                                  uvNetPlus::Http::CHttpRequest&,
                                  uvNetPlus::Http::CHttpMsg& res) {
                if(!res.complete)
                    return;
                if(res.statusCode < 200 || res.statusCode >= 300) {
                    SendError(*resp, 502,
                              ("TMDB 搜索 HTTP " + std::to_string(res.statusCode)).c_str());
                    return;
                }
                ScrapeData data;
                std::string detailUrl;
                std::string parseError;
                if(!CVideoScraper::ParseSearchResponse(config, queryData, res.content,
                                                       data, detailUrl, parseError)) {
                    SendError(*resp, 404, parseError.c_str());
                    return;
                }
                if(detailUrl.empty()) {
                    SendError(*resp, 404, "没有可用的详情地址");
                    return;
                }
                // secondUrl 已带 language（及 api_key），只追加需要的子资源
                detailUrl += (detailUrl.find('?') == std::string::npos ? "?" : "&");
                detailUrl += "append_to_response=credits,videos,similar";
                auto detail = makeClient();
                if(!detail) {
                    SendError(*resp, 500, "创建 HTTP 客户端失败");
                    return;
                }
                detail->Request(detailUrl, std::any{},
                    [resp, config, detail, jstr, jnum](uvNetPlus::Http::CHttpRequest& dr,
                                                       const std::any&, std::string_view derr) {
                    if(!derr.empty()) {
                        SendError(*resp, 502, std::string(derr).c_str());
                        return;
                    }
                    dr.method = uvNetPlus::Http::METHOD::GET;
                    dr.SetHeader("Accept", "application/json");
                    if(!config.tmdbAccessToken.empty())
                        dr.SetHeader("Authorization", "Bearer " + config.tmdbAccessToken);
                    dr.OnError = [resp](uvNetPlus::Http::CHttpRequest&,
                                        uvNetPlus::ErrorCode, std::string_view e) {
                        SendError(*resp, 502, std::string(e).c_str());
                    };
                    dr.OnResponse = [resp, config, jstr, jnum](
                                        uvNetPlus::Http::CHttpRequest&,
                                        uvNetPlus::Http::CHttpMsg& res) {
                        if(!res.complete)
                            return;
                        if(res.statusCode < 200 || res.statusCode >= 300) {
                            SendError(*resp, 502,
                                      ("TMDB 详情 HTTP "
                                       + std::to_string(res.statusCode)).c_str());
                            return;
                        }
                        cJSON* root = cJSON_Parse(res.content.c_str());
                        if(root == nullptr) {
                            SendError(*resp, 502, "TMDB 响应不是合法 JSON");
                            return;
                        }
                        cJSON* out = cJSON_CreateObject();
                        cJSON* castOut = cJSON_CreateArray();
                        cJSON* credits = cJSON_GetObjectItemCaseSensitive(root, "credits");
                        cJSON* cast = credits
                            ? cJSON_GetObjectItemCaseSensitive(credits, "cast") : nullptr;
                        if(cJSON_IsArray(cast)) {
                            const int count = cJSON_GetArraySize(cast);
                            for(int i = 0; i < count && i < 12; ++i) {
                                cJSON* c = cJSON_GetArrayItem(cast, i);
                                const std::string name = jstr(c, "name");
                                if(name.empty())
                                    continue;
                                cJSON* node = cJSON_CreateObject();
                                cJSON_AddStringToObject(node, "name", name.c_str());
                                const std::string role = jstr(c, "character");
                                if(!role.empty())
                                    cJSON_AddStringToObject(node, "role", role.c_str());
                                cJSON_AddItemToArray(castOut, node);
                            }
                        }
                        cJSON_AddItemToObject(out, "cast", castOut);
                        cJSON* videos = cJSON_GetObjectItemCaseSensitive(root, "videos");
                        cJSON* vlist = videos
                            ? cJSON_GetObjectItemCaseSensitive(videos, "results") : nullptr;
                        if(cJSON_IsArray(vlist)) {
                            const int count = cJSON_GetArraySize(vlist);
                            cJSON* chosen = nullptr;
                            for(int i = 0; i < count; ++i) {
                                cJSON* v = cJSON_GetArrayItem(vlist, i);
                                if(jstr(v, "site") != "YouTube")
                                    continue;
                                const std::string type = jstr(v, "type");
                                if(type == "Trailer") { chosen = v; break; }
                                if(chosen == nullptr) chosen = v;
                            }
                            if(chosen != nullptr) {
                                cJSON* t = cJSON_CreateObject();
                                cJSON_AddStringToObject(t, "name", jstr(chosen, "name").c_str());
                                cJSON_AddStringToObject(
                                    t, "url",
                                    ("https://www.youtube.com/watch?v="
                                     + jstr(chosen, "key")).c_str());
                                cJSON_AddItemToObject(out, "trailer", t);
                            }
                        }
                        cJSON* similar = cJSON_GetObjectItemCaseSensitive(root, "similar");
                        cJSON* slist = similar
                            ? cJSON_GetObjectItemCaseSensitive(similar, "results") : nullptr;
                        cJSON* simOut = cJSON_CreateArray();
                        if(cJSON_IsArray(slist)) {
                            const int count = cJSON_GetArraySize(slist);
                            const std::string base = config.tmdbImageBase;
                            for(int i = 0; i < count && i < 12; ++i) {
                                cJSON* s = cJSON_GetArrayItem(slist, i);
                                std::string title = jstr(s, "title");
                                if(title.empty())
                                    title = jstr(s, "name");
                                if(title.empty())
                                    continue;
                                cJSON* node = cJSON_CreateObject();
                                cJSON_AddNumberToObject(node, "id", jnum(s, "id"));
                                cJSON_AddStringToObject(node, "title", title.c_str());
                                const std::string date = jstr(s, "release_date").empty()
                                    ? jstr(s, "first_air_date") : jstr(s, "release_date");
                                if(date.size() >= 4)
                                    cJSON_AddNumberToObject(node, "year",
                                                            std::atoi(date.substr(0, 4).c_str()));
                                if(jnum(s, "vote_average") > 0)
                                    cJSON_AddNumberToObject(node, "rating",
                                                            jnum(s, "vote_average"));
                                const std::string poster = jstr(s, "poster_path");
                                if(!poster.empty())
                                    cJSON_AddStringToObject(
                                        node, "poster",
                                        (base + "/w342" + poster).c_str());
                                cJSON_AddItemToArray(simOut, node);
                            }
                        }
                        cJSON_AddItemToObject(out, "similar", simOut);
                        SendJson(*resp, out);
                        cJSON_Delete(out);
                        cJSON_Delete(root);
                    };
                    dr.End();
                });
            };
            req.End();
        });
        return;
    }

    if(path == "/api/videos/facets") {
        if(!videoFeature && !musicFeature) {
            SendError(response, 403, "无权访问媒体库");
            return;
        }
        const std::string facetKind = UrlDecode(QueryValue(query, "kind"));
        std::vector<std::string> facetRoots;
        if(!selectRoots(facetKind == "audio" ? musicRoots : videoRoots, facetRoots)) {
            forbiddenRoot();
            return;
        }
        std::vector<std::string> genres;
        std::vector<int> years;
        if(facetKind != "audio")            // 音乐没有类型/年份分面
            store.Facets(facetKind, &facetRoots, genres, years);
        cJSON* root = cJSON_CreateObject();
        cJSON* g = cJSON_CreateArray();
        for(const auto& genre : genres)
            cJSON_AddItemToArray(g, cJSON_CreateString(genre.c_str()));
        cJSON_AddItemToObject(root, "genres", g);
        cJSON* y = cJSON_CreateArray();
        for(int year : years)
            cJSON_AddItemToArray(y, cJSON_CreateNumber(year));
        cJSON_AddItemToObject(root, "years", y);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/videos/watchlist") {
        if(!videoFeature && !musicFeature) {
            SendError(response, 403, "无权访问媒体库");
            return;
        }
        std::vector<std::string> wlRoots;
        if(!selectRoots(videoRoots, wlRoots)) {
            forbiddenRoot();
            return;
        }
        const std::string wlKind = UrlDecode(QueryValue(query, "kind"));
        if(msg.method == METHOD::GET && wlKind == "series") {
            cJSON* root = cJSON_CreateArray();
            for(const auto& row : store.ListSeriesWatchlist(
                    me, QueryInt(query, "limit", 200), &wlRoots)) {
                cJSON* node = cJSON_CreateObject();
                cJSON_AddStringToObject(node, "key", row.seriesKey.c_str());
                cJSON_AddStringToObject(node, "name", row.seriesName.c_str());
                cJSON_AddNumberToObject(node, "episodeCount",
                                        static_cast<double>(row.episodeCount));
                cJSON_AddNumberToObject(node, "seasonCount", row.seasonCount);
                if(row.rating > 0)
                    cJSON_AddNumberToObject(node, "rating", row.rating);
                cJSON_AddBoolToObject(node, "hasPoster", !row.poster.empty());
                cJSON_AddItemToArray(root, node);
            }
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        if(msg.method == METHOD::GET) {
            const auto items = store.ListWatchlist(me, QueryInt(query, "limit", 200), &wlRoots);
            std::vector<int64_t> ids;
            for(const auto& item : items)
                ids.push_back(item.id);
            const auto progress = store.ProgressFor(me, ids);
            cJSON* root = cJSON_CreateArray();
            for(const auto& item : items) {
                cJSON* node = VideoToJson(item);
                auto it = progress.find(item.id);
                if(it != progress.end())
                    AttachProgress(node, it->second);
                cJSON_AddItemToArray(root, node);
            }
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        if(msg.method == METHOD::POST) {
            const std::string seriesKey = JsonString(msg.content, "seriesKey");
            const bool add = JsonUint(msg.content, "add") != 0;
            if(!seriesKey.empty()) {
                if(!store.SetSeriesWatchlist(me, seriesKey, add)) {
                    SendError(response, 500, "保存剧集片单失败");
                    return;
                }
                SendOk(response, 200, add ? "added" : "removed");
                return;
            }
            const int64_t id = static_cast<int64_t>(JsonUint(msg.content, "id"));
            CVideoStore::Item item;
            if(id <= 0 || !store.Get(id, item) || !ItemAllowed(auth, user, item)) {
                SendError(response, 404, "not found");
                return;
            }
            if(!store.SetWatchlist(me, id, add)) {
                SendError(response, 500, "保存片单失败");
                return;
            }
            SendOk(response, 200, add ? "added" : "removed");
            return;
        }
        SendError(response, 405, "method not allowed");
        return;
    }

    if(path == "/api/videos/item") {
        const int64_t id = std::strtoll(UrlDecode(QueryValue(query, "id")).c_str(), nullptr, 10);
        if(UrlDecode(QueryValue(query, "kind")) == "audio") {
            CAudioStore::Item audioItem;
            if(!audioStore.Get(id, audioItem) || !AudioAllowed(auth, user, audioItem)) {
                SendError(response, 404, "not found");
                return;
            }
            cJSON* root = AudioToJson(audioItem);
            CAudioStore::Progress progress;
            if(audioStore.GetProgress(id, me, progress))
                AttachAudioProgress(root, progress);
            cJSON_AddBoolToObject(root, "watchlisted", false);
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        CVideoStore::Item item;
        if(!store.Get(id, item) || !ItemAllowed(auth, user, item)) {
            SendError(response, 404, "not found");
            return;
        }
        cJSON* root = VideoToJson(item);
        // 音轨编码探测：TrueHD/DTS/AC3 等 HTML5 <video> 解不了（画面正常但无声），
        // 前端据此默认切到「视频直通 + 音频转 AAC」通道
        {
            const std::string audioCodec = ProbeAudioCodecName(item.path);
            bool supported = true;
            if(!audioCodec.empty()) {
                static const char* const kBrowserAudio[] = {"aac", "mp3", "opus",
                                                            "vorbis", "flac"};
                supported = false;
                for(const char* ok : kBrowserAudio)
                    if(audioCodec == ok) {
                        supported = true;
                        break;
                    }
            }
            cJSON_AddStringToObject(root, "audioCodec", audioCodec.c_str());
            cJSON_AddBoolToObject(root, "audioUnsupported", !supported);
        }
        // 多音轨清单（客户端选择声道用）
        {
            cJSON* tracks = cJSON_CreateArray();
            for(const auto& track : ProbeAudioTracks(item.path)) {
                cJSON* node = cJSON_CreateObject();
                cJSON_AddNumberToObject(node, "streamIndex", track.streamIndex);
                cJSON_AddStringToObject(node, "codec", track.codec.c_str());
                if(!track.language.empty())
                    cJSON_AddStringToObject(node, "language", track.language.c_str());
                if(!track.title.empty())
                    cJSON_AddStringToObject(node, "title", track.title.c_str());
                cJSON_AddNumberToObject(node, "channels", track.channels);
                cJSON_AddNumberToObject(node, "sampleRate", track.sampleRate);
                cJSON_AddBoolToObject(node, "browserSupported", track.browserSupported);
                cJSON_AddItemToArray(tracks, node);
            }
            cJSON_AddItemToObject(root, "audioTracks", tracks);
        }
        CVideoStore::Progress progress;
        if(store.GetProgress(id, me, progress))
            AttachProgress(root, progress);
        cJSON_AddBoolToObject(root, "watchlisted", store.IsWatchlisted(me, id));
        int64_t nextId = 0;
        if(store.NextEpisode(id, nextId, &videoRoots) && nextId > 0) {
            CVideoStore::Item next;
            if(store.Get(nextId, next)) {
                cJSON_AddNumberToObject(root, "nextEpisodeId", static_cast<double>(nextId));
                cJSON_AddStringToObject(root, "nextEpisodeLabel",
                                        (std::string("S") + (next.season < 10 ? "0" : "")
                                         + std::to_string(next.season) + "E"
                                         + (next.episode < 10 ? "0" : "")
                                         + std::to_string(next.episode)).c_str());
            }
        }
        cJSON* subs = cJSON_CreateArray();
        int index = 0;
        for(const auto& sub : FindSubtitles(item.path)) {
            const std::string ext = fs::path(sub).extension().string();
            std::string lower = ext;
            for(char& c : lower)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "kind", "file");
            cJSON_AddNumberToObject(node, "index", index);
            cJSON_AddStringToObject(node, "name", fs::path(sub).filename().string().c_str());
            cJSON_AddStringToObject(node, "format", lower.c_str());
            cJSON_AddBoolToObject(node, "webPlayable",
                                  lower == ".srt" || lower == ".vtt"
                                  || lower == ".ass" || lower == ".ssa");
            cJSON_AddStringToObject(
                node, "url",
                ("/api/videos/subtitle?id=" + std::to_string(id) + "&index="
                 + std::to_string(index)).c_str());
            cJSON_AddItemToArray(subs, node);
            index++;
        }
        // 容器内嵌字幕（mkv 多语言多字幕轨）：图形字幕无法转文本，跳过
        const auto embeddedSubs = ProbeEmbeddedSubtitles(item.path);
        if(!embeddedSubs.empty())
            EnsureSubtitleJob(item);        // 预热：打开播放器时后台开始提取（结果落缓存）
        for(const auto& es : embeddedSubs) {
            const bool bitmap = es.codec == "hdmv_pgs_subtitle"
                                || es.codec == "dvd_subtitle"
                                || es.codec == "dvb_subtitle";
            const std::string langName = SubtitleLangName(es.language);
            std::string name = "内嵌·" + (langName.empty() ? std::string("未知语言")
                                                           : langName);
            if(!es.title.empty())
                name += " " + es.title;
            name += "（" + es.codec + "）";
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "kind", "embedded");
            cJSON_AddNumberToObject(node, "track", es.streamIndex);
            cJSON_AddStringToObject(node, "name", name.c_str());
            cJSON_AddStringToObject(node, "lang", es.language.c_str());
            cJSON_AddStringToObject(node, "format", es.codec.c_str());
            cJSON_AddBoolToObject(node, "webPlayable", !bitmap);
            cJSON_AddStringToObject(
                node, "url",
                ("/api/videos/subtitle?id=" + std::to_string(id) + "&track="
                 + std::to_string(es.streamIndex)).c_str());
            cJSON_AddItemToArray(subs, node);
        }
        cJSON_AddItemToObject(root, "subtitles", subs);
        // 播放器进度条需要总时长（DB 里可能没探测到）
        double durationSec = item.durationMs > 0
                                 ? static_cast<double>(item.durationMs) / 1000.0
                                 : ProbeDurationSeconds(item.path);
        cJSON_AddNumberToObject(root, "durationSec", durationSec);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/videos/poster") {
        const int64_t id = std::strtoll(UrlDecode(QueryValue(query, "id")).c_str(), nullptr, 10);
        const bool audioPoster = UrlDecode(QueryValue(query, "kind")) == "audio";
        std::string posterPath;
        if(audioPoster) {
            CAudioStore::Item audioItem;
            if(!audioStore.Get(id, audioItem) || !AudioAllowed(auth, user, audioItem)
               || audioItem.poster.empty()) {
                SendError(response, 404, "poster not found");
                return;
            }
            posterPath = audioItem.poster;
        } else {
            CVideoStore::Item item;
            if(!store.Get(id, item) || !ItemAllowed(auth, user, item) || item.poster.empty()) {
                SendError(response, 404, "poster not found");
                return;
            }
            posterPath = item.poster;
        }
        std::string body;
        if(!ReadFile(posterPath, body)) {
            SendError(response, 404, "poster unreadable");
            return;
        }
        std::string ext = fs::path(posterPath).extension().string();
        for(char& c : ext)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        SendBinary(response, 200, ext == ".png" ? "image/png" : "image/jpeg", body);
        return;
    }

    if(path == "/api/videos/episode-thumb") {
        const int64_t id = std::strtoll(UrlDecode(QueryValue(query, "id")).c_str(),
                                        nullptr, 10);
        CVideoStore::Item item;
        if(!store.Get(id, item) || !ItemAllowed(auth, user, item)
           || item.kind != "episode") {
            SendError(response, 404, "thumb not found");
            return;
        }
        const std::string cached = (fs::path(video->PosterDir())
                                    / ("e-" + std::to_string(id) + ".png")).string();
        std::string body;
        if(ReadFile(cached, body)) {
            SendBinary(response, 200, "image/png", body);
            return;
        }
        // 首次访问：先返回剧集海报，同时异步抽帧；下次（带缓存破坏参数）即可看到单集画面
        video->QueueEpisodeThumb(id);
        if(item.poster.empty() || !ReadFile(item.poster, body)) {
            SendError(response, 404, "thumb not ready");
            return;
        }
        std::string ext = fs::path(item.poster).extension().string();
        for(char& c : ext)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        SendBinary(response, 200, ext == ".png" ? "image/png" : "image/jpeg", body);
        return;
    }

    if(path == "/api/videos/transcode") {
        const int64_t id = std::strtoll(UrlDecode(QueryValue(query, "id")).c_str(), nullptr, 10);
        if(UrlDecode(QueryValue(query, "kind")) == "audio") {
            // 音频无需转码：直接按原文件提供（Range 由 ServeFileWithRange 处理）
            CAudioStore::Item audioItem;
            if(!audioStore.Get(id, audioItem) || !AudioAllowed(auth, user, audioItem)) {
                SendError(response, 404, "not found");
                return;
            }
            ServeFileWithRange(msg, response, audioItem.path, MimeType(audioItem.path));
            return;
        }
        CVideoStore::Item item;
        if(!store.Get(id, item) || !ItemAllowed(auth, user, item)) {
            SendError(response, 404, "not found");
            return;
        }
        CTranscodeSession::Options options;
        const int maxHeight = QueryInt(query, "maxHeight", 720);
        options.maxHeight = maxHeight > 0 ? maxHeight : 0;
        // 视频直通（只转音轨）：画面浏览器能解、音轨（TrueHD/DTS/AC3）不能解时用，
        // CPU 开销几乎为零且画质无损；maxHeight 直通模式下忽略
        options.copyVideo = (UrlDecode(QueryValue(query, "video")) == "copy");
        // 码率随分辨率缩放（客户端未显式指定时）：弱网下选低画质才真正省带宽
        // （此前恒为 2000kbps，480p 和 1080p 同样占 2Mbps，换档位无意义）
        int defaultBitrate = 2000;
        if(options.maxHeight > 0 && options.maxHeight <= 480)
            defaultBitrate = 800;
        else if(options.maxHeight > 0 && options.maxHeight <= 720)
            defaultBitrate = 1500;
        else if(options.maxHeight >= 1080)
            defaultBitrate = 3000;
        options.videoBitrateKbps = std::max(200, QueryInt(query, "vBitrate", defaultBitrate));
        options.audioBitrateKbps = std::max(32, QueryInt(query, "aBitrate", 192));
        const std::string start = QueryValue(query, "start");
        options.startSec = start.empty() ? 0.0 : std::strtod(start.c_str(), nullptr);
        options.audioStreamIndex = QueryInt(query, "audioStream", -1);

        // 并发上限：转码是纯 CPU 软编（占满所有核），不限并发会被单个用户打满
        const int maxTranscode = std::max(1, CConfig::GetInt("Video", "maxConcurrentTranscodes", 2));
        if(m_transcodeActive.load() >= maxTranscode) {
            SendError(response, 503, "too many concurrent transcodes");
            return;
        }
        std::string transcodeError;
        auto session = CTranscodeSession::Create(item.path, options, transcodeError);
        if(!session) {
            // 无编码器/无 ffmpeg：明确告诉客户端，前端据此提示"这台机器不支持转码"
            SendError(response, 501, transcodeError.empty() ? "transcode unavailable"
                                                            : transcodeError.c_str());
            return;
        }
        m_transcodeActive.fetch_add(1);
        if(options.copyVideo)
            LINAS_INFO("在线转码（视频直通+音频 %dkbps）：%s（进行中 %d）",
                       options.audioBitrateKbps, item.path.c_str(),
                       m_transcodeActive.load());
        else
            LINAS_INFO("在线转码开始：%s（%dp, %dkbps，进行中 %d）", item.path.c_str(),
                       options.maxHeight, options.videoBitrateKbps,
                       m_transcodeActive.load());
        response.async = true;
        response.chunked = true;          // 必须同时置位：否则连接会在处理函数返回时结束
        response.WriteHead(200, "OK",
                           "Content-Type: video/mp4\r\n"
                           "Transfer-Encoding: chunked\r\n"
                           "Cache-Control: no-store\r\n"
                           "Accept-Ranges: none\r\n" + SecurityHeaders());
        auto timerId = std::make_shared<uint64_t>(0);
        auto finished = std::make_shared<bool>(false);
        session->Start();
        // 连接断开时：让转码线程停下**并停掉定时器**
        // （否则定时器会继续访问已被销毁的 response 对象 → use-after-free）
        response.OnClose = [this, session, timerId, finished](uvNetPlus::Http::CHttpResponse&) {
            session->Cancel();
            *finished = true;
            if(*timerId != 0) {
                m_app->Scheduler().Cancel(*timerId);
                *timerId = 0;
            }
            m_transcodeActive.fetch_sub(1);
        };
        *timerId = m_app->Scheduler().Every(15, [this, session, timerId, finished, &response]() {
            if(*finished)
                return;
            for(int i = 0; i < 8; ++i) {
                if(response.PendingBytes() >= 2 * 1024 * 1024)
                    return;                        // 背压：等发送队列排空
                auto chunk = session->Take(256 * 1024);
                if(!chunk.data.empty())
                    response.Write(chunk.data);
                if(chunk.finished) {
                    *finished = true;
                    if(*timerId != 0) {
                        m_app->Scheduler().Cancel(*timerId);
                        *timerId = 0;
                    }
                    if(!chunk.error.empty())
                        LINAS_WARN("在线转码中断：%s", chunk.error.c_str());
                    response.End();
                    m_transcodeActive.fetch_sub(1);
                    return;
                }
                if(chunk.data.empty())
                    return;                        // 生产者还没产出，下个 tick 再来
            }
        });
        return;
    }

    if(path == "/api/videos/stream") {
        const int64_t id = std::strtoll(UrlDecode(QueryValue(query, "id")).c_str(), nullptr, 10);
        if(UrlDecode(QueryValue(query, "kind")) == "audio") {
            CAudioStore::Item audioItem;
            if(!audioStore.Get(id, audioItem) || !AudioAllowed(auth, user, audioItem)) {
                SendError(response, 404, "not found");
                return;
            }
            if(auto* provider = GetAclProvider();
               provider != nullptr && provider->AclConfigured("music", audioItem.root)
               && !provider->AclAllowed("music", audioItem.root, user.name, user.role,
                                        kAclDownload)) {
                SendError(response, 403, "forbidden");
                return;
            }
            ServeFileWithRange(msg, response, audioItem.path, MimeType(audioItem.path));
            return;
        }
        CVideoStore::Item item;
        if(!store.Get(id, item) || !ItemAllowed(auth, user, item)) {
            SendError(response, 404, "not found");
            return;
        }
        if(auto* provider = GetAclProvider();
           provider != nullptr && provider->AclConfigured("video", item.root)
           && !provider->AclAllowed("video", item.root, user.name, user.role,
                                    kAclDownload)) {
            SendError(response, 403, "forbidden");
            return;
        }
        ServeFileWithRange(msg, response, item.path, MimeType(item.path));
        return;
    }

    if(path == "/api/videos/subtitle") {
        const int64_t id = std::strtoll(UrlDecode(QueryValue(query, "id")).c_str(), nullptr, 10);
        const int index = QueryInt(query, "index", 0);
        CVideoStore::Item item;
        if(!store.Get(id, item) || !ItemAllowed(auth, user, item)) {
            SendError(response, 404, "not found");
            return;
        }
        // 内嵌字幕：?track=<流序号> → 解码转 WebVTT（缓存优先；未缓存则后台提取后异步返回）
        // offset=<秒>：转码/续播的流从 0 开始计时，字幕整体平移对齐
        const std::string trackParam = UrlDecode(QueryValue(query, "track"));
        if(!trackParam.empty()) {
            const int track = std::atoi(trackParam.c_str());
            const std::string offsetParam = UrlDecode(QueryValue(query, "offset"));
            const int64_t offsetMs = offsetParam.empty()
                ? 0 : static_cast<int64_t>(std::atof(offsetParam.c_str()) * 1000.0);
            std::string cached;
            if(ReadFile(SubtitleCachePath(item.id, track), cached) && !cached.empty()) {
                if(offsetMs > 0)
                    cached = ShiftVtt(cached, offsetMs);
                response.async = true;
                response.WriteHead(200, "OK",
                                   "Content-Type: text/vtt; charset=utf-8\r\n"
                                   "Cache-Control: max-age=86400\r\n"
                                   "Content-Length: " + std::to_string(cached.size())
                                   + "\r\n" + SecurityHeaders());
                response.Write(cached);
                response.End();
                return;
            }
            auto job = EnsureSubtitleJob(item);
            response.async = true;
            auto timerId = std::make_shared<uint64_t>(0);
            auto finished = std::make_shared<bool>(false);
            response.OnClose = [this, timerId, finished](uvNetPlus::Http::CHttpResponse&) {
                *finished = true;
                if(*timerId != 0) {
                    m_app->Scheduler().Cancel(*timerId);
                    *timerId = 0;
                }
            };
            const int64_t videoId = item.id;
            *timerId = m_app->Scheduler().Every(
                300, [this, job, timerId, finished, &response, videoId, track, offsetMs]() {
                    if(*finished)
                        return;
                    bool done = false, ok = false;
                    std::string err;
                    {
                        std::lock_guard<std::mutex> lock(g_subtitleJobMutex);
                        done = job->done;
                        ok = job->ok;
                        err = job->error;
                    }
                    if(!done)
                        return;
                    *finished = true;
                    if(*timerId != 0) {
                        m_app->Scheduler().Cancel(*timerId);
                        *timerId = 0;
                    }
                    std::string body;
                    if(ok && ReadFile(SubtitleCachePath(videoId, track), body)
                       && !body.empty()) {
                        if(offsetMs > 0)
                            body = ShiftVtt(body, offsetMs);
                        response.WriteHead(200, "OK",
                                           "Content-Type: text/vtt; charset=utf-8\r\n"
                                           "Cache-Control: max-age=86400\r\n"
                                           "Content-Length: " + std::to_string(body.size())
                                           + "\r\n" + SecurityHeaders());
                        response.Write(body);
                        response.End();
                    } else {
                        SendError(response, 404,
                                  err.empty() ? "subtitle unavailable" : err.c_str());
                    }
                });
            return;
        }
        const auto subs = FindSubtitles(item.path);
        if(index < 0 || index >= static_cast<int>(subs.size())) {
            SendError(response, 404, "subtitle not found");
            return;
        }
        std::string body;
        if(!ReadFile(subs[static_cast<size_t>(index)], body)) {
            SendError(response, 404, "subtitle unreadable");
            return;
        }
        std::string ext = fs::path(subs[static_cast<size_t>(index)]).extension().string();
        for(char& c : ext)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if(ext == ".srt") {
            body = SrtToVtt(body);              // 浏览器 <track> 需要 VTT
        } else if(ext == ".ass" || ext == ".ssa") {
            // 外挂 ASS/SSA：用字幕解码器转 WebVTT（文件小，同步转换无压力）
            std::map<int, std::string> tracks;
            std::string assError;
            if(ExtractTextSubtitles(subs[static_cast<size_t>(index)], tracks, assError)
               && !tracks.empty())
                body = tracks.begin()->second;
            else
                body.clear();
            if(body.empty()) {
                SendError(response, 404, assError.empty() ? "subtitle unreadable"
                                                          : assError.c_str());
                return;
            }
        }
        response.async = true;
        response.WriteHead(200, "OK",
                           "Content-Type: text/vtt; charset=utf-8\r\n"
                           "Cache-Control: no-cache\r\n"
                           "Content-Length: " + std::to_string(body.size()) + "\r\n"
                           + SecurityHeaders());
        response.Write(body);
        response.End();
        return;
    }

    // ---- 音频歌词：读取 / 网易云刮削 ----
    if(path == "/api/videos/lyrics") {
        const int64_t id = std::strtoll(UrlDecode(QueryValue(query, "id")).c_str(),
                                        nullptr, 10);
        CAudioStore::Item item;
        if(!audioStore.Get(id, item) || !AudioAllowed(auth, user, item)) {
            SendError(response, 404, "not found");
            return;
        }
        std::string lyrics = item.lyrics;
        std::string source = item.lyricsSource;
        if(lyrics.empty()) {
            // 同名 .lrc 文件
            const fs::path audio(item.path);
            const fs::path lrc = audio.parent_path() / (audio.stem().string() + ".lrc");
            std::string body;
            if(fs::exists(lrc) && ReadFile(lrc.string(), body) && !body.empty()) {
                lyrics = body;
                source = "file";
            }
        }
        cJSON* root = cJSON_CreateObject();
        cJSON_AddNumberToObject(root, "id", static_cast<double>(id));
        cJSON_AddStringToObject(root, "lyrics", lyrics.c_str());
        cJSON_AddStringToObject(root, "source", source.c_str());
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/videos/lyrics/scrape") {
        if(msg.method != METHOD::POST) {
            SendError(response, 405, "method not allowed");
            return;
        }
        int64_t id = 0;
        {
            cJSON* body = cJSON_Parse(msg.content.c_str());
            if(body != nullptr) {
                cJSON* v = cJSON_GetObjectItemCaseSensitive(body, "id");
                if(cJSON_IsNumber(v))
                    id = static_cast<int64_t>(v->valuedouble);
                cJSON_Delete(body);
            }
        }
        CAudioStore::Item item;
        if(id <= 0 || !audioStore.Get(id, item) || !AudioAllowed(auth, user, item)) {
            SendError(response, 404, "not found");
            return;
        }
        const std::string title = CleanTrackTitle(item.title);
        const std::string keyword = title
            + (item.artist.empty() ? std::string() : " " + item.artist);
        const std::string searchUrl =
            "https://music.163.com/api/search/get?s=" + UrlEncode(keyword)
            + "&type=1&limit=6&offset=0";
        auto* audioPtr = &audioStore;
        auto client = MakeLyricsClient(m_app);
        if(!client) {
            SendError(response, 503, "http client unavailable");
            return;
        }
        response.async = true;
        auto alive = std::make_shared<bool>(true);
        response.OnClose = [alive](uvNetPlus::Http::CHttpResponse&) { *alive = false; };
        client->Request(searchUrl, std::any{},
                        [this, client, item, title, audioPtr, alive, &response](
                            uvNetPlus::Http::CHttpRequest& req, const std::any&,
                            std::string_view err) {
            if(!*alive)
                return;
            if(!err.empty()) {
                SendError(response, 502, ("请求网易云失败: " + std::string(err)).c_str());
                return;
            }
            req.method = uvNetPlus::Http::METHOD::GET;
            req.SetHeader("Accept", "application/json");
            req.SetHeader("User-Agent", "Mozilla/5.0");
            req.SetHeader("Referer", "https://music.163.com/");
            req.OnError = [alive, &response](uvNetPlus::Http::CHttpRequest&,
                                             uvNetPlus::ErrorCode,
                                             std::string_view errorText) {
                if(*alive)
                    SendError(response, 502,
                              ("请求网易云失败: " + std::string(errorText)).c_str());
            };
            req.OnResponse = [this, item, title, audioPtr, alive, &response](
                                 uvNetPlus::Http::CHttpRequest&,
                                 uvNetPlus::Http::CHttpMsg& res) {
                if(!*alive)
                    return;
                if(res.statusCode < 200 || res.statusCode >= 300) {
                    SendError(response, 502, "网易云返回错误");
                    return;
                }
                const auto songs = ParseNeteaseSearch(res.content);
                const NeteaseSong best =
                    PickBestNetease(songs, title, item.artist, item.durationMs);
                if(best.id <= 0) {
                    SendError(response, 404, "没有找到匹配的歌曲");
                    return;
                }
                const std::string lyricUrl =
                    "https://music.163.com/api/song/lyric?id="
                    + std::to_string(best.id) + "&lv=1&kv=1&tv=-1";
                auto lc = MakeLyricsClient(m_app);
                if(!lc) {
                    SendError(response, 503, "http client unavailable");
                    return;
                }
                lc->Request(lyricUrl, std::any{},
                            [this, lc, item, best, audioPtr, alive, &response](
                                uvNetPlus::Http::CHttpRequest& lreq, const std::any&,
                                std::string_view lerr) {
                    if(!*alive)
                        return;
                    if(!lerr.empty()) {
                        SendError(response, 502, "请求歌词失败");
                        return;
                    }
                    lreq.method = uvNetPlus::Http::METHOD::GET;
                    lreq.SetHeader("Accept", "application/json");
                    lreq.SetHeader("User-Agent", "Mozilla/5.0");
                    lreq.SetHeader("Referer", "https://music.163.com/");
                    lreq.OnError = [alive, &response](uvNetPlus::Http::CHttpRequest&,
                                                      uvNetPlus::ErrorCode,
                                                      std::string_view) {
                        if(*alive)
                            SendError(response, 502, "请求歌词失败");
                    };
                    lreq.OnResponse = [this, item, best, audioPtr, alive, &response](
                                          uvNetPlus::Http::CHttpRequest&,
                                          uvNetPlus::Http::CHttpMsg& lres) {
                        if(!*alive)
                            return;
                        const std::string lrc = ParseNeteaseLyric(lres.content);
                        if(lrc.empty()) {
                            SendError(response, 404, "该歌曲没有歌词");
                            return;
                        }
                        audioPtr->SetLyrics(item.id, lrc, "netease");
                        cJSON* root = cJSON_CreateObject();
                        cJSON_AddNumberToObject(root, "id", static_cast<double>(item.id));
                        cJSON_AddStringToObject(root, "lyrics", lrc.c_str());
                        cJSON_AddStringToObject(root, "source", "netease");
                        cJSON* matched = cJSON_CreateObject();
                        cJSON_AddStringToObject(matched, "title", best.name.c_str());
                        cJSON_AddStringToObject(matched, "artist", best.artist.c_str());
                        cJSON_AddItemToObject(root, "matched", matched);
                        SendJson(response, root);
                        cJSON_Delete(root);
                    };
                });
            };
        });
        return;
    }

    if(path == "/api/videos/progress") {
        if(msg.method != METHOD::POST) {
            SendError(response, 405, "method not allowed");
            return;
        }
        int64_t id = 0;
        int64_t position = 0;
        int64_t duration = 0;
        bool watched = false;
        std::string progressKind;
        {
            cJSON* body = cJSON_Parse(msg.content.c_str());
            if(body == nullptr) {
                SendError(response, 400, "invalid json");
                return;
            }
            cJSON* item = cJSON_GetObjectItemCaseSensitive(body, "id");
            if(cJSON_IsNumber(item))
                id = static_cast<int64_t>(item->valuedouble);
            item = cJSON_GetObjectItemCaseSensitive(body, "kind");
            if(cJSON_IsString(item) && item->valuestring != nullptr)
                progressKind = item->valuestring;
            item = cJSON_GetObjectItemCaseSensitive(body, "positionMs");
            if(cJSON_IsNumber(item))
                position = static_cast<int64_t>(item->valuedouble);
            item = cJSON_GetObjectItemCaseSensitive(body, "durationMs");
            if(cJSON_IsNumber(item))
                duration = static_cast<int64_t>(item->valuedouble);
            item = cJSON_GetObjectItemCaseSensitive(body, "watched");
            watched = cJSON_IsTrue(item);
            cJSON_Delete(body);
        }
        if(!watched && duration > 0 && position > duration * 95 / 100)
            watched = true;                     // 看到 95% 视为看完
        if(progressKind == "audio") {
            CAudioStore::Item audioItem;
            if(!audioStore.Get(id, audioItem) || !AudioAllowed(auth, user, audioItem)) {
                SendError(response, 404, "not found");
                return;
            }
            if(!audioStore.SetProgress(id, me, position, duration, watched)) {
                SendError(response, 500, "写入失败");
                return;
            }
            SendOk(response, 200, "saved");
            return;
        }
        CVideoStore::Item video_item;
        if(!store.Get(id, video_item) || !ItemAllowed(auth, user, video_item)) {
            SendError(response, 404, "not found");
            return;
        }
        if(!store.SetProgress(id, me, position, duration, watched)) {
            SendError(response, 500, "写入失败");
            return;
        }
        SendOk(response, 200, "saved");
        return;
    }

    // 列表（默认）
    const std::string kind = UrlDecode(QueryValue(query, "kind"));
    const std::string q = UrlDecode(QueryValue(query, "q"));
    const std::string sort = UrlDecode(QueryValue(query, "sort"));
    const int limit = QueryInt(query, "limit", 60);
    const int offset = QueryInt(query, "offset", 0);
    long long total = 0;

    // 音乐：独立 audio_items 表，与影视互不查询
    if(kind == "audio") {
        if(!musicFeature) {
            SendError(response, 403, "无权访问音乐库");
            return;
        }
        std::vector<std::string> listRoots = musicRoots;
        if(!selectRoots(listRoots, listRoots)) {
            forbiddenRoot();
            return;
        }
        const auto items = audioStore.List(q, sort, limit, offset, total,
                                           UrlDecode(QueryValue(query, "album")),
                                           UrlDecode(QueryValue(query, "artist")),
                                           &listRoots);
        std::vector<int64_t> ids;
        for(const auto& item : items)
            ids.push_back(item.id);
        const auto progress = audioStore.ProgressFor(me, ids);
        cJSON* root = cJSON_CreateObject();
        cJSON_AddNumberToObject(root, "total", static_cast<double>(total));
        cJSON* arr = cJSON_CreateArray();
        for(const auto& item : items) {
            cJSON* node = AudioToJson(item);
            auto it = progress.find(item.id);
            if(it != progress.end())
                AttachAudioProgress(node, it->second);
            cJSON_AddItemToArray(arr, node);
        }
        cJSON_AddItemToObject(root, "items", arr);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(!videoFeature) {
        SendError(response, 403, "无权访问影视库");
        return;
    }
    std::vector<std::string> listRoots = videoRoots;
    if(!selectRoots(listRoots, listRoots)) {
        forbiddenRoot();
        return;
    }
    const auto items = store.List(kind, q, sort, limit, offset, total, &listRoots,
                                  UrlDecode(QueryValue(query, "genre")),
                                  QueryInt(query, "year", 0));
    std::vector<int64_t> ids;
    for(const auto& item : items)
        ids.push_back(item.id);
    const auto progress = store.ProgressFor(me, ids);
    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "total", static_cast<double>(total));
    cJSON* arr = cJSON_CreateArray();
    for(const auto& item : items) {
        cJSON* node = VideoToJson(item);
        auto it = progress.find(item.id);
        if(it != progress.end())
            AttachProgress(node, it->second);
        cJSON_AddItemToArray(arr, node);
    }
    cJSON_AddItemToObject(root, "items", arr);
    SendJson(response, root);
    cJSON_Delete(root);
}

} // namespace linas

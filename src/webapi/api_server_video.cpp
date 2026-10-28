#include "api_server.h"
#include "api_server_util.h"

#include "api_server.h"
#include "module_registry.h"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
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
    if(item.kind == "audio") {
        if(!item.artist.empty())
            cJSON_AddStringToObject(node, "artist", item.artist.c_str());
        if(!item.album.empty())
            cJSON_AddStringToObject(node, "album", item.album.c_str());
        if(item.trackNo > 0)
            cJSON_AddNumberToObject(node, "trackNo", item.trackNo);
    }
    cJSON_AddBoolToObject(node, "hasPoster", !item.poster.empty());
    cJSON_AddNumberToObject(node, "durationMs", static_cast<double>(item.durationMs));
    cJSON_AddNumberToObject(node, "size", static_cast<double>(item.size));
    cJSON_AddNumberToObject(node, "addedAt", static_cast<double>(item.addedAt));
    cJSON_AddStringToObject(node, "streamUrl",
                            ("/api/videos/stream?id=" + std::to_string(item.id)).c_str());
    return node;
}

void AttachProgress(cJSON* node, const CVideoStore::Progress& progress) {
    cJSON_AddNumberToObject(node, "positionMs", static_cast<double>(progress.positionMs));
    cJSON_AddBoolToObject(node, "watched", progress.watched);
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
    std::vector<std::string> allRoots = videoRoots;
    allRoots.insert(allRoots.end(), musicRoots.begin(), musicRoots.end());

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
                cJSON_AddNumberToObject(item, "count", store.CountByRoot(p, "audio"));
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
        if(!CConfigWriter::SetValues(CConfig::File(), values, error)) {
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
        for(const auto& row : store.ListSeries(UrlDecode(QueryValue(query, "q")),
                                                QueryInt(query, "limit", 200),
                                                &seriesRoots)) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "key", row.seriesKey.c_str());
            cJSON_AddStringToObject(node, "name", row.seriesName.c_str());
            cJSON_AddNumberToObject(node, "episodeCount",
                                    static_cast<double>(row.episodeCount));
            cJSON_AddNumberToObject(node, "seasonCount", row.seasonCount);
            cJSON_AddNumberToObject(node, "latestAdded",
                                    static_cast<double>(row.latestAdded));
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
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "key", key.c_str());
        cJSON_AddStringToObject(root, "name", episodes.front().seriesName.c_str());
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
        for(const auto& group : store.ListAudioGroups(by == "artist" ? "artist" : "album",
                                                      QueryInt(query, "limit", 200),
                                                      &albumRoots)) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "key", group.key.c_str());
            cJSON_AddStringToObject(node, "name", group.key.c_str());
            cJSON_AddStringToObject(node, "artist", group.artist.c_str());
            cJSON_AddNumberToObject(node, "trackCount",
                                    static_cast<double>(group.trackCount));
            cJSON_AddBoolToObject(node, "hasPoster", !group.poster.empty());
            if(!group.poster.empty()) {
                CVideoStore::Item first;
                long long total = 0;
                auto items = store.List("audio", "", "title", 1, 0, total, group.key,
                                        by == "artist" ? group.key : std::string(),
                                        &albumRoots);
                if(!items.empty())
                    cJSON_AddNumberToObject(node, "coverId", static_cast<double>(items[0].id));
            }
            cJSON_AddItemToArray(root, node);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/videos/recent") {
        if(!videoFeature && !musicFeature) {
            SendError(response, 403, "无权访问媒体库");
            return;
        }
        std::vector<std::string> recentRoots;
        if(!selectRoots(allRoots, recentRoots)) {
            forbiddenRoot();
            return;
        }
        const auto items = store.ListRecent(QueryInt(query, "days", 30),
                                            QueryInt(query, "limit", 24), &recentRoots);
        cJSON* root = cJSON_CreateArray();
        for(const auto& item : items)
            cJSON_AddItemToArray(root, VideoToJson(item));
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/videos/played") {
        if(!videoFeature && !musicFeature) {
            SendError(response, 403, "无权访问媒体库");
            return;
        }
        std::vector<std::string> playedRoots;
        if(!selectRoots(allRoots, playedRoots)) {
            forbiddenRoot();
            return;
        }
        cJSON* root = cJSON_CreateArray();
        for(const auto& item : store.ListPlayed(me, QueryInt(query, "limit", 40), &playedRoots)) {
            cJSON* node = VideoToJson(item);
            CVideoStore::Progress progress;
            if(store.GetProgress(item.id, me, progress))
                AttachProgress(node, progress);
            cJSON_AddItemToArray(root, node);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/videos/continue") {
        if(!videoFeature && !musicFeature) {
            SendError(response, 403, "无权访问媒体库");
            return;
        }
        std::vector<std::string> continueRoots;
        if(!selectRoots(allRoots, continueRoots)) {
            forbiddenRoot();
            return;
        }
        cJSON* root = cJSON_CreateArray();
        for(const auto& item : store.ListContinue(me, QueryInt(query, "limit", 20), &continueRoots)) {
            cJSON* node = VideoToJson(item);
            CVideoStore::Progress progress;
            if(store.GetProgress(item.id, me, progress))
                AttachProgress(node, progress);
            cJSON_AddItemToArray(root, node);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/videos/item") {
        const int64_t id = std::strtoll(UrlDecode(QueryValue(query, "id")).c_str(), nullptr, 10);
        CVideoStore::Item item;
        if(!store.Get(id, item) || !ItemAllowed(auth, user, item)) {
            SendError(response, 404, "not found");
            return;
        }
        cJSON* root = VideoToJson(item);
        CVideoStore::Progress progress;
        if(store.GetProgress(id, me, progress))
            AttachProgress(root, progress);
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
            cJSON_AddNumberToObject(node, "index", index);
            cJSON_AddStringToObject(node, "name", fs::path(sub).filename().string().c_str());
            cJSON_AddStringToObject(node, "format", lower.c_str());
            cJSON_AddBoolToObject(node, "webPlayable",
                                  lower == ".srt" || lower == ".vtt");
            cJSON_AddStringToObject(
                node, "url",
                ("/api/videos/subtitle?id=" + std::to_string(id) + "&index="
                 + std::to_string(index)).c_str());
            cJSON_AddItemToArray(subs, node);
            index++;
        }
        cJSON_AddItemToObject(root, "subtitles", subs);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/videos/poster") {
        const int64_t id = std::strtoll(UrlDecode(QueryValue(query, "id")).c_str(), nullptr, 10);
        CVideoStore::Item item;
        if(!store.Get(id, item) || !ItemAllowed(auth, user, item) || item.poster.empty()) {
            SendError(response, 404, "poster not found");
            return;
        }
        std::string body;
        if(!ReadFile(item.poster, body)) {
            SendError(response, 404, "poster unreadable");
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
        CVideoStore::Item item;
        if(!store.Get(id, item) || !ItemAllowed(auth, user, item)) {
            SendError(response, 404, "not found");
            return;
        }
        CTranscodeSession::Options options;
        const int maxHeight = QueryInt(query, "maxHeight", 720);
        options.maxHeight = maxHeight > 0 ? maxHeight : 0;
        options.videoBitrateKbps = std::max(200, QueryInt(query, "vBitrate", 2000));
        options.audioBitrateKbps = std::max(32, QueryInt(query, "aBitrate", 128));
        const std::string start = QueryValue(query, "start");
        options.startSec = start.empty() ? 0.0 : std::strtod(start.c_str(), nullptr);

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
        CVideoStore::Item item;
        if(!store.Get(id, item) || !ItemAllowed(auth, user, item)) {
            SendError(response, 404, "not found");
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
        if(ext == ".srt")
            body = SrtToVtt(body);              // 浏览器 <track> 需要 VTT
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

    if(path == "/api/videos/progress") {
        if(msg.method != METHOD::POST) {
            SendError(response, 405, "method not allowed");
            return;
        }
        int64_t id = 0;
        int64_t position = 0;
        int64_t duration = 0;
        bool watched = false;
        {
            cJSON* body = cJSON_Parse(msg.content.c_str());
            if(body == nullptr) {
                SendError(response, 400, "invalid json");
                return;
            }
            cJSON* item = cJSON_GetObjectItemCaseSensitive(body, "id");
            if(cJSON_IsNumber(item))
                id = static_cast<int64_t>(item->valuedouble);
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
        CVideoStore::Item video_item;
        if(!store.Get(id, video_item) || !ItemAllowed(auth, user, video_item)) {
            SendError(response, 404, "not found");
            return;
        }
        if(!watched && duration > 0 && position > duration * 95 / 100)
            watched = true;                     // 看到 95% 视为看完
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
    std::vector<std::string> listRoots;
    if(kind == "audio") {
        if(!musicFeature) {
            SendError(response, 403, "无权访问音乐库");
            return;
        }
        listRoots = musicRoots;
    } else if(kind == "movie" || kind == "episode") {
        if(!videoFeature) {
            SendError(response, 403, "无权访问影视库");
            return;
        }
        listRoots = videoRoots;
    } else {
        if(!videoFeature && !musicFeature) {
            SendError(response, 403, "无权访问媒体库");
            return;
        }
        listRoots = allRoots;
    }
    if(!selectRoots(listRoots, listRoots)) {
        forbiddenRoot();
        return;
    }
    long long total = 0;
    const auto items = store.List(kind, q, sort, QueryInt(query, "limit", 60),
                                  QueryInt(query, "offset", 0), total,
                                  UrlDecode(QueryValue(query, "album")),
                                  UrlDecode(QueryValue(query, "artist")), &listRoots);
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

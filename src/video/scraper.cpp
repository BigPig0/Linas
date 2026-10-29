#include "scraper.h"

#include <cctype>
#include <cstdlib>
#include <cstring>

#include "cJSON.h"
#include "config.h"
#include "log.h"

namespace linas {

namespace {

std::string JsonString(cJSON* obj, const char* key) {
    if(obj == nullptr)
        return std::string();
    cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsString(item) ? item->valuestring : std::string();
}

double JsonNumber(cJSON* obj, const char* key, double fallback = 0.0) {
    if(obj == nullptr)
        return fallback;
    cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsNumber(item) ? item->valuedouble : fallback;
}

/** 从 "1999-03-30" / "2011-04-17" / "2019" 里取年份 */
int YearOf(const std::string& date) {
    if(date.size() < 4)
        return 0;
    const int year = std::atoi(date.substr(0, 4).c_str());
    return (year >= 1900 && year <= 2100) ? year : 0;
}

std::string UrlEncode(const std::string& text) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    for(unsigned char c : text) {
        if((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')
           || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

std::string TrimSlash(std::string text) {
    while(!text.empty() && text.back() == '/')
        text.pop_back();
    return text;
}

} // namespace

CVideoScraper::Config CVideoScraper::LoadConfig() {
    Config config;
    config.provider = CConfig::Get("Metadata", "provider", "off");
    config.tmdbApiBase = CConfig::Get("Metadata", "tmdbApiBase",
                                      "https://api.themoviedb.org/3");
    config.tmdbImageBase = CConfig::Get("Metadata", "tmdbImageBase",
                                        "https://image.tmdb.org/t/p");
    config.tmdbApiKey = CConfig::Get("Metadata", "tmdbApiKey", "");
    config.tmdbAccessToken = CConfig::Get("Metadata", "tmdbAccessToken", "");
    config.tmdbLanguage = CConfig::Get("Metadata", "tmdbLanguage", "zh-CN");
    config.bangumiApiBase = CConfig::Get("Metadata", "bangumiApiBase",
                                         "https://api.bgm.tv");
    config.bangumiUserAgent = CConfig::Get("Metadata", "bangumiUserAgent",
                                           "linas/0.1 (nas; metadata scraper)");
    config.proxy = CConfig::Get("Metadata", "proxy", "auto");
    for(char& c : config.provider)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return config;
}

bool CVideoScraper::Enabled(const Config& config) {
    if(config.provider == "tmdb")
        return (!config.tmdbAccessToken.empty() || !config.tmdbApiKey.empty())
               && !config.tmdbApiBase.empty();
    if(config.provider == "bangumi")
        return !config.bangumiApiBase.empty();
    return false;
}

bool CVideoScraper::ResolveProxy(const Config& config, std::string& url, bool& fallback,
                                 std::string& error) {
    error.clear();
    url.clear();
    fallback = false;

    auto trim = [](std::string text) {
        size_t begin = 0;
        while(begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin])))
            ++begin;
        size_t end = text.size();
        while(end > begin && std::isspace(static_cast<unsigned char>(text[end - 1])))
            --end;
        return text.substr(begin, end - begin);
    };
    auto lower = [](std::string text) {
        for(char& c : text)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return text;
    };

    std::string mode = trim(config.proxy);
    std::string modeLower = lower(mode);
    if(mode.empty() || modeLower == "auto") {
        url = "http://127.0.0.1:7890";
        fallback = true;
        return true;
    }
    if(modeLower == "direct" || modeLower == "off" || modeLower == "none")
        return true;

    if(modeLower == "env") {
        // 只读取进程环境；NO_PROXY 暂不实现，出站代理 v1 统一走同一个代理。
        static const char* kNames[] = {"HTTPS_PROXY", "https_proxy", "HTTP_PROXY",
                                       "http_proxy", "ALL_PROXY", "all_proxy"};
        for(const char* name : kNames) {
            const char* value = std::getenv(name);
            if(value != nullptr && *value != '\0') {
                mode = trim(value);
                break;
            }
        }
        if(mode.empty() || lower(mode) == "env") {
            error = "[Metadata] proxy=env 但未设置 HTTPS_PROXY/HTTP_PROXY/ALL_PROXY";
            return false;
        }
        modeLower = lower(mode);
    }

    if(modeLower.rfind("http://", 0) == 0) {
        url = mode;
        return true;
    }
    if(modeLower.rfind("https://", 0) == 0 || modeLower.rfind("socks", 0) == 0) {
        error = "代理 v1 仅支持 http://[user:pass@]host:port";
        return false;
    }
    error = "[Metadata] proxy 配置无效（auto|direct|env|http://[user:pass@]host:port）";
    return false;
}

bool CVideoScraper::BuildSearchRequest(const Config& config, const ScrapeQuery& query,
                                       Request& out, std::string& error) {
    error.clear();
    const std::string base = TrimSlash(config.tmdbApiBase);
    if(config.provider == "tmdb") {
        if(config.tmdbAccessToken.empty() && config.tmdbApiKey.empty()) {
            error = "TMDB 需要配置 [Metadata] tmdbAccessToken 或 tmdbApiKey（二选一）";
            return false;
        }
        out.url = TrimSlash(config.tmdbApiBase) + (query.isSeries ? "/search/tv" : "/search/movie")
                  + "?language=" + UrlEncode(config.tmdbLanguage)
                  + "&query=" + UrlEncode(query.title);
        // v4 Bearer Token 优先；没有令牌时才使用 v3 API Key。
        if(config.tmdbAccessToken.empty())
            out.url += "&api_key=" + UrlEncode(config.tmdbApiKey);
        if(!query.isSeries && query.year > 0)
            out.url += "&year=" + std::to_string(query.year);
        if(query.isSeries && query.year > 0)
            out.url += "&first_air_date_year=" + std::to_string(query.year);
        if(!config.tmdbAccessToken.empty())
            out.authorization = "Bearer " + config.tmdbAccessToken;
        out.accept = "application/json";
        return true;
    }
    if(config.provider == "bangumi") {
        // bgm.tv 老接口：/search/subject/{kw}?type=2(动画)|6(三次元)
        out.url = TrimSlash(config.bangumiApiBase) + "/search/subject/"
                  + UrlEncode(query.title) + "?type=" + (query.isSeries ? "2" : "6")
                  + "&responseGroup=small&max_results=5";
        out.accept = "application/json";
        out.userAgent = config.bangumiUserAgent;
        return true;
    }
    (void)base;
    error = "未启用元数据刮削（[Metadata] provider=tmdb|bangumi）";
    return false;
}

bool CVideoScraper::ParseSearchResponse(const Config& config, const ScrapeQuery& query,
                                        const std::string& body, ScrapeData& out,
                                        std::string& secondRequestUrl, std::string& error) {
    error.clear();
    secondRequestUrl.clear();
    cJSON* root = cJSON_Parse(body.c_str());
    if(root == nullptr) {
        error = "响应不是合法 JSON";
        return false;
    }
    out.provider = config.provider;

    if(config.provider == "tmdb") {
        cJSON* results = cJSON_GetObjectItemCaseSensitive(root, "results");
        cJSON* first = cJSON_IsArray(results) ? cJSON_GetArrayItem(results, 0) : nullptr;
        if(first == nullptr) {
            cJSON_Delete(root);
            error = "未找到匹配条目";
            return false;
        }
        // 搜索结果的字段不够（缺 genres），再取一次详情
        const int id = static_cast<int>(JsonNumber(first, "id"));
        if(id <= 0) {
            cJSON_Delete(root);
            error = "搜索结果缺少 id";
            return false;
        }
        // 先用搜索结果填基础字段（详情请求失败时也能用）
        out.title = JsonString(first, query.isSeries ? "name" : "title");
        out.plot = JsonString(first, "overview");
        out.year = YearOf(JsonString(first, query.isSeries ? "first_air_date"
                                                           : "release_date"));
        out.rating = JsonNumber(first, "vote_average");
        out.posterUrl = PosterUrl(config, JsonString(first, "poster_path"));
        out.ok = true;
        secondRequestUrl = TrimSlash(config.tmdbApiBase) + (query.isSeries ? "/tv/" : "/movie/")
                           + std::to_string(id) + "?language=" + UrlEncode(config.tmdbLanguage);
        if(config.tmdbAccessToken.empty())
            secondRequestUrl += "&api_key=" + UrlEncode(config.tmdbApiKey);
        cJSON_Delete(root);
        return true;
    }

    if(config.provider == "bangumi") {
        cJSON* list = cJSON_GetObjectItemCaseSensitive(root, "list");
        cJSON* first = cJSON_IsArray(list) ? cJSON_GetArrayItem(list, 0) : nullptr;
        if(first == nullptr) {
            cJSON_Delete(root);
            error = "未找到匹配条目";
            return false;
        }
        const std::string nameCn = JsonString(first, "name_cn");
        out.title = nameCn.empty() ? JsonString(first, "name") : nameCn;
        out.plot = JsonString(first, "summary");
        out.year = YearOf(JsonString(first, "air_date"));
        cJSON* rating = cJSON_GetObjectItemCaseSensitive(first, "rating");
        out.rating = JsonNumber(rating, "score");
        cJSON* images = cJSON_GetObjectItemCaseSensitive(first, "images");
        std::string poster = JsonString(images, "large");
        if(poster.empty())
            poster = JsonString(images, "common");
        out.posterUrl = poster;
        // 类型标签（动画/三次元）当题材
        cJSON* tags = cJSON_GetObjectItemCaseSensitive(first, "tags");
        if(cJSON_IsArray(tags)) {
            const int count = cJSON_GetArraySize(tags);
            for(int i = 0; i < count && i < 3; ++i) {
                cJSON* tag = cJSON_GetArrayItem(tags, i);
                const std::string name = cJSON_IsString(tag) ? tag->valuestring
                                                             : JsonString(tag, "name");
                if(name.empty())
                    continue;
                if(!out.genres.empty())
                    out.genres += " / ";
                out.genres += name;
            }
        }
        out.ok = true;
        cJSON_Delete(root);
        return true;
    }

    cJSON_Delete(root);
    error = "未知 provider";
    return false;
}

bool CVideoScraper::ParseDetailResponse(const Config& config, const std::string& body,
                                        ScrapeData& out, std::string& error) {
    error.clear();
    cJSON* root = cJSON_Parse(body.c_str());
    if(root == nullptr) {
        error = "详情响应不是合法 JSON";
        return false;
    }
    if(config.provider != "tmdb") {
        cJSON_Delete(root);
        return true;                       // 其它 provider 不需要详情
    }
    const std::string title = JsonString(root, "title");
    const std::string name = JsonString(root, "name");
    if(!title.empty())
        out.title = title;
    else if(!name.empty())
        out.title = name;
    const std::string overview = JsonString(root, "overview");
    if(!overview.empty())
        out.plot = overview;
    const std::string date = JsonString(root, "release_date");
    if(!date.empty()) {
        const int year = YearOf(date);
        if(year > 0)
            out.year = year;
    }
    const double rating = JsonNumber(root, "vote_average");
    if(rating > 0)
        out.rating = rating;
    const std::string posterPath = JsonString(root, "poster_path");
    if(!posterPath.empty())
        out.posterUrl = PosterUrl(config, posterPath);
    cJSON* genres = cJSON_GetObjectItemCaseSensitive(root, "genres");
    if(cJSON_IsArray(genres)) {
        const int count = cJSON_GetArraySize(genres);
        for(int i = 0; i < count; ++i) {
            const std::string name = JsonString(cJSON_GetArrayItem(genres, i), "name");
            if(name.empty())
                continue;
            if(!out.genres.empty())
                out.genres += " / ";
            out.genres += name;
        }
    }
    cJSON_Delete(root);
    return true;
}

std::string CVideoScraper::PosterUrl(const Config& config, const std::string& path) {
    if(path.empty())
        return std::string();
    if(path.rfind("http://", 0) == 0 || path.rfind("https://", 0) == 0)
        return path;                       // bgm 直接给完整 URL
    return TrimSlash(config.tmdbImageBase) + "/w500" + path;
}

} // namespace linas

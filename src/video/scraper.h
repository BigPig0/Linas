#pragma once

#include <string>
#include <vector>

namespace linas {

/**
 * 影视元数据刮削（在线）。
 *
 * 设计要点：
 * - **provider 可切换**：`[Metadata] provider=tmdb|bangumi|off`；
 * - **base URL 可替换**：TMDB/Bangumi 的 API 与图片地址都可指向镜像/自建反代，
 *   便于在"站点被墙"的环境里用国内镜像；
 * - **不内置任何私钥**：TMDB 需要用户自己填 `tmdbAccessToken` 或 `tmdbApiKey`；
 * - 解析层是纯函数（`ParseTmdbSearch` 等），可用本地 mock 服务端做端到端验证。
 */
struct ScrapeQuery {
    std::string title;      // 电影片名 / 剧名
    int         year = 0;
    bool        isSeries = false;
};

/** 手动匹配时展示的候选项（TMDB 搜索结果） */
struct ScrapeCandidate {
    int         id = 0;
    std::string title;
    std::string originalTitle;
    std::string overview;
    std::string posterUrl;
    int         year = 0;
    double      rating = 0.0;
};

struct ScrapeData {
    bool        ok = false;
    std::string provider;   // tmdb / bangumi
    std::string title;
    std::string plot;
    std::string genres;     // "动作 / 科幻"
    std::string posterUrl;  // 完整 URL（下载后写入 video_items.poster）
    int         year = 0;
    double      rating = 0.0;
};

class CVideoScraper {
public:
    struct Config {
        std::string provider;        // tmdb | bangumi | off
        std::string tmdbApiBase;     // 例如 https://api.themoviedb.org/3
        std::string tmdbImageBase;   // 例如 https://image.tmdb.org/t/p
        std::string tmdbApiKey;       // v3 API Key（api_key 查询参数）
        std::string tmdbAccessToken;  // v4 Bearer Token（与 tmdbApiKey 二选一，优先）
        std::string tmdbLanguage;    // zh-CN
        std::string bangumiApiBase;  // 例如 https://api.bgm.tv
        std::string bangumiUserAgent;
        std::string proxy;           // auto（默认本机 7890）| direct | env | http://...
        std::string tlsCaFile;       // 出站 HTTPS 校验用的 CA 文件（默认系统 CA）
    };

    /** 从 CConfig 读取（[Metadata] 段） */
    static Config LoadConfig();
    static bool Enabled(const Config& config);

    /**
     * 解析出站代理配置。
     * @param url 为空表示直连；auto 默认 http://127.0.0.1:7890
     * @param fallback 仅 auto 为 true：代理 TCP 连接失败时允许直连重试
     */
    static bool ResolveProxy(const Config& config, std::string& url, bool& fallback,
                             std::string& error);

    /**
     * 生成搜索请求：返回完整 URL 与请求头（provider 相关）。
     * 纯函数，便于单测。
     */
    struct Request {
        std::string url;
        std::string accept;
        std::string userAgent;
        std::string authorization;    // 非空时写入 Authorization 头（Bearer Token）
    };
    static bool BuildSearchRequest(const Config& config, const ScrapeQuery& query,
                                   Request& out, std::string& error);

    /** 解析搜索响应；secondRequestUrl 非空表示还需要再取一次详情（TMDB） */
    static bool ParseSearchResponse(const Config& config, const ScrapeQuery& query,
                                    const std::string& body, ScrapeData& out,
                                    std::string& secondRequestUrl, std::string& error);

    /** 手动匹配：解析全部搜索结果（TMDB），按接口原始顺序返回 */
    static bool ParseSearchCandidates(const Config& config, bool isSeries,
                                      const std::string& body,
                                      std::vector<ScrapeCandidate>& out,
                                      std::string& error);

    /** 按 TMDB id 生成详情请求（手动匹配选中所用） */
    static bool BuildDetailRequest(const Config& config, int tmdbId, bool isSeries,
                                   std::string& url, std::string& authorization,
                                   std::string& error);

    /** 解析详情响应（TMDB /movie|tv/{id}） */
    static bool ParseDetailResponse(const Config& config, const std::string& body,
                                    ScrapeData& out, std::string& error);

    /** 由相对路径拼出海报完整 URL（TMDB 的 poster_path → /w500/xxx.jpg） */
    static std::string PosterUrl(const Config& config, const std::string& path);
};

} // namespace linas

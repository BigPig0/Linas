#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

#include "module.h"
#include "scraper.h"
#include "audio_store.h"
#include "video_store.h"

namespace linas {

class CApplication;

/**
 * 影视库模块（Plex 式：电影 / 剧集 / 观看进度）。
 *
 * - 只扫描 [Video] roots（与相册、网盘完全分开）；
 * - 元数据来源：文件名/目录名解析（video_parser） + 本地 NFO + 本地海报；
 *   没有海报时用 ffmpeg 抽帧生成（<posterDir>/v-<hash>.png）；
 * - 不联网刮削（部署环境无外网；需要时可用 NFO 导入）。
 */
class CVideoLibrary : public IModule {
public:
    const char* Name() const override { return "video"; }
    bool Init(CApplication& app) override;
    void Start() override;
    void Stop() override;

    /** 触发一次后台扫描（正在扫描时返回 false） */
    bool ScanNow();
    bool Scanning() const { return m_scanning.load(); }
    /** 清理 data/posters 中不再被数据库引用的孤儿海报（跳过 2 小时内的新文件）。 */
    void CleanupOrphanPosters();
    /** 更新扫描根目录（影视/音乐）；失败时返回错误描述。 */
    bool UpdateRoots(const std::vector<std::string>& videoRoots,
                     const std::vector<std::string>& audioRoots,
                     std::string& error);

    CVideoStore& Store() { return m_store; }
    CAudioStore& AudioStore() { return m_audioStore; }
    const std::string& PosterDir() const { return m_posterDir; }
    /** 按需生成单集缩略图（e-<id>.png；异步串行，不阻塞请求） */
    void QueueEpisodeThumb(int64_t id);
    const std::vector<std::string>& Roots() const { return m_roots; }
    const std::vector<std::string>& AudioRoots() const { return m_audioRoots; }
    /** 路径是否属于影视库根（用于播放/字幕的越权校验） */
    bool IsUnderRoots(const std::string& path) const;
    /** 采样进度（0..100） */
    int Progress() const { return m_progress.load(); }

    /*---------- 元数据刮削（在线，可选）----------*/
    struct ScrapeStatus {
        bool        running = false;
        std::string provider;
        int         total = 0;
        int         done = 0;
        int         failed = 0;
        std::string lastError;
        bool        enabled = false;
    };
    /** 启动一次刮削（missingOnly=true 只处理没刮过的）；返回 false 时 error 给原因 */
    bool StartScrape(bool missingOnly, int limit, std::string& error);
    /** 只刮削单个条目（详情页「刷新元数据」） */
    bool ScrapeItem(int64_t id, std::string& error);
    ScrapeStatus GetScrapeStatus() const;

private:
    void OnScanFinished(std::vector<CVideoStore::Item> items,
                        std::vector<CAudioStore::Item> audioItems, bool ok,
                        const std::vector<std::string>& failedRoots = {});
    /** 缺封面的条目后台抽帧生成海报 */
    void QueuePosters();
    void GenerateOnePoster();
    void GenerateOneThumb();

    /*---------- 刮削内部 ----------*/
    void ScrapeTick();
    void ScrapeFetchPoster(int64_t id, const ScrapeData& data);
    void ScrapeFinishItem(int64_t id, const ScrapeData& data, const std::string& posterFile);
    void ScrapeStop(const std::string& error);

    CApplication*                  m_app = nullptr;
    CVideoStore                    m_store;
    CAudioStore                    m_audioStore;
    std::vector<std::string>       m_roots;
    std::vector<std::string>       m_audioRoots;
    std::string                    m_posterDir;
    unsigned                       m_interval = 3600;
    uint64_t                       m_scanTimer = 0;
    std::atomic<bool>              m_scanning{false};
    std::atomic<int>               m_progress{0};
    bool                           m_posterRunning = false;
    std::vector<int64_t>           m_posterQueue;
    bool                           m_thumbRunning = false;
    std::deque<int64_t>            m_thumbQueue;

    CVideoScraper::Config          m_scrapeConfig;
    std::atomic<bool>              m_scrapeRunning{false};
    bool                           m_scrapeInFlight = false;
    int64_t                        m_scrapeInFlightSince = 0;
    uint64_t                       m_scrapeTimer = 0;
    std::vector<int64_t>           m_scrapeQueue;
    int                            m_scrapeTotal = 0;
    int                            m_scrapeDone = 0;
    int                            m_scrapeFailed = 0;
    std::string                    m_scrapeLastError;
};

} // namespace linas

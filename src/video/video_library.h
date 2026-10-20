#pragma once

#include <atomic>
#include <string>
#include <vector>

#include "module.h"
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

    CVideoStore& Store() { return m_store; }
    const std::string& PosterDir() const { return m_posterDir; }
    const std::vector<std::string>& Roots() const { return m_roots; }
    /** 路径是否属于影视库根（用于播放/字幕的越权校验） */
    bool IsUnderRoots(const std::string& path) const;
    /** 采样进度（0..100） */
    int Progress() const { return m_progress.load(); }

private:
    void OnScanFinished(std::vector<CVideoStore::Item> items, bool ok);
    /** 缺封面的条目后台抽帧生成海报 */
    void QueuePosters();
    void GenerateOnePoster();

    CApplication*                  m_app = nullptr;
    CVideoStore                    m_store;
    std::vector<std::string>       m_roots;
    std::string                    m_posterDir;
    unsigned                       m_interval = 3600;
    uint64_t                       m_scanTimer = 0;
    std::atomic<bool>              m_scanning{false};
    std::atomic<int>               m_progress{0};
    bool                           m_posterRunning = false;
    std::vector<int64_t>           m_posterQueue;
};

} // namespace linas

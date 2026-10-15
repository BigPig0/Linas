#pragma once

#include <memory>
#include <string>

#include "application.h"
#include "media_scanner.h"
#include "metadata.h"
#include "module.h"

namespace linas {

/**
 * 媒体库模块。
 *
 * 周期性扫描配置的媒体目录，识别媒体文件并将元数据（含 EXIF 信息）
 * 落库到 sqlite，供 Web API 等其它模块查询。
 *
 * 配置（linas.conf）：
 *   [Database] file         = ./data/linas.db
 *   [Media]    scanDir      = ./media
 *   [Media]    scanInterval = 300   # 秒
 */
class CMediaLibrary : public IModule {
public:
    const char* Name() const override { return "media"; }

    bool Init(CApplication& app) override;
    void Start() override;
    void Stop() override;

    /** 立即触发一次扫描（若已在扫描则忽略）。 */
    void ScanNow();
    bool Scanning() const;

    CMetadataStore& Store() { return m_store; }

private:
    void OnFile(const MediaFile& file);
    void OnScanDone();

    CApplication*                  m_app = nullptr;
    CMetadataStore                 m_store;
    std::unique_ptr<CMediaScanner> m_scanner;
    uint64_t                       m_scanTimer = 0;
    std::string                    m_root;
    unsigned                       m_interval = 300;
    size_t                         m_indexed = 0;
};

} // namespace linas

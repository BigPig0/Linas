#include "media_library.h"

#include <filesystem>

#include "config.h"
#include "log.h"

namespace linas {

bool CMediaLibrary::Init(CApplication& app) {
    m_app = &app;

    std::string dbFile = CConfig::Get("Database", "file", "./data/linas.db");
    m_root = CConfig::Get("Media", "scanDir", "./media");
    m_interval = static_cast<unsigned>(CConfig::GetInt("Media", "scanInterval", 300));

    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(dbFile).parent_path(), ec);

    if(!m_store.Open(dbFile)) {
        LINAS_ERROR("媒体元数据存储打开失败: %s", dbFile.c_str());
        return false;
    }

    m_scanner = std::make_unique<CMediaScanner>(app.Loop());
    LINAS_INFO("媒体库已就绪，扫描目录=%s 周期=%us", m_root.c_str(), m_interval);
    return true;
}

void CMediaLibrary::Start() {
    ScanNow();
    if(m_interval > 0) {
        m_scanTimer = m_app->Scheduler().Every(
            static_cast<uint64_t>(m_interval) * 1000,
            [this]() { ScanNow(); });
    }
}

void CMediaLibrary::Stop() {
    if(m_scanTimer != 0) {
        m_app->Scheduler().Cancel(m_scanTimer);
        m_scanTimer = 0;
    }
    m_store.Close();
}

void CMediaLibrary::ScanNow() {
    if(m_scanner == nullptr || m_scanner->Busy())
        return;
    m_indexed = 0;
    m_scanner->Scan(m_root,
        [this](const MediaFile& file) { OnFile(file); },
        [this]() { OnScanDone(); });
}

bool CMediaLibrary::Scanning() const {
    return m_scanner != nullptr && m_scanner->Busy();
}

void CMediaLibrary::OnFile(const MediaFile& file) {
    if(m_store.UpsertMedia(ToRecord(file)))
        m_indexed++;
}

void CMediaLibrary::OnScanDone() {
    LINAS_INFO("媒体库索引完成，本次入库 %zu 个媒体文件", m_indexed);
}

} // namespace linas

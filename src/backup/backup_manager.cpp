#include "backup_manager.h"
#include "module_registry.h"

#include <filesystem>

#include "application.h"
#include "config.h"
#include "log.h"

namespace fs = std::filesystem;

namespace linas {

bool CBackupManager::Init(CApplication& app) {
    m_app = &app;
    m_enable = CConfig::GetBool("Backup", "enable", false);
    m_source = CConfig::Get("Backup", "source", "./media");
    m_target = CConfig::Get("Backup", "target", "./backup");
    m_interval = static_cast<unsigned>(CConfig::GetInt("Backup", "interval", 3600));
    return true;
}

void CBackupManager::Start() {
    if(!m_enable) {
        LINAS_INFO("备份模块未启用");
        return;
    }

    RunOnce();
    if(m_interval > 0) {
        m_timer = m_app->Scheduler().Every(
            static_cast<uint64_t>(m_interval) * 1000,
            [this]() { Execute(); });
    }
}

void CBackupManager::Stop() {
    if(m_timer != 0) {
        m_app->Scheduler().Cancel(m_timer);
        m_timer = 0;
    }
}

void CBackupManager::RunOnce() {
    if(m_enable)
        Execute();
}

void CBackupManager::Execute() {
    std::error_code ec;
    if(!fs::exists(m_source, ec)) {
        LINAS_WARN("备份源目录不存在: %s", m_source.c_str());
        return;
    }

    fs::create_directories(m_target, ec);
    size_t copied = 0;
    for(const auto& entry : fs::recursive_directory_iterator(m_source, ec)) {
        if(!entry.is_regular_file(ec))
            continue;
        fs::path relative = fs::relative(entry.path(), m_source, ec);
        fs::path destination = fs::path(m_target) / relative;
        fs::create_directories(destination.parent_path(), ec);
        fs::copy_file(entry.path(), destination, fs::copy_options::overwrite_existing, ec);
        if(!ec)
            copied++;
    }
    LINAS_INFO("备份完成: %s -> %s，共同步 %zu 个文件", m_source.c_str(), m_target.c_str(), copied);
}

LINAS_REGISTER_MODULE("backup", CBackupManager);

} // namespace linas

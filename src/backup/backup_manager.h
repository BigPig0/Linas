#pragma once

#include <cstdint>
#include <string>

#include "module.h"

namespace linas {

class CApplication;

/**
 * 备份/同步模块。
 *
 * 周期性地把源目录同步到目标目录（覆盖式快照）。
 *
 * 配置（linas.conf）：
 *   [Backup] enable   = false
 *   [Backup] source   = ./media
 *   [Backup] target   = ./backup
 *   [Backup] interval = 3600   # 秒
 */
class CBackupManager : public IModule {
public:
    const char* Name() const override { return "backup"; }

    bool Init(CApplication& app) override;
    void Start() override;
    void Stop() override;

    /** 立即执行一次同步。 */
    void RunOnce();

private:
    void Execute();

    CApplication* m_app = nullptr;
    std::string   m_source;
    std::string   m_target;
    unsigned      m_interval = 3600;
    uint64_t      m_timer = 0;
    bool          m_enable = false;
};

} // namespace linas

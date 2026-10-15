#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "module.h"

namespace linas {

class CApplication;

/** 磁盘/挂载点信息。 */
struct DiskInfo {
    std::string name;
    std::string mountPoint;
    std::string fsType;
    uint64_t    totalBytes = 0;
    uint64_t    freeBytes = 0;
    bool        removable = false;
};

/**
 * 存储模块：发现系统磁盘/挂载点并统计容量。
 *
 * 配置（linas.conf）：
 *   [Storage] pollInterval = 30   # 秒，0 表示只在启动时采集
 */
class CDiskManager : public IModule {
public:
    const char* Name() const override { return "storage"; }

    bool Init(CApplication& app) override;
    void Start() override;
    void Stop() override;

    /** 最近一次采集到的磁盘列表。 */
    const std::vector<DiskInfo>& Disks() const { return m_disks; }
    void Refresh();

private:
    CApplication*         m_app = nullptr;
    std::vector<DiskInfo> m_disks;
    uint64_t              m_timer = 0;
    unsigned              m_interval = 30;
};

} // namespace linas

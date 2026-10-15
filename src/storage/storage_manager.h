#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "database.h"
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

/** 存储池：一个具名的存储根目录。 */
struct StoragePool {
    int         id = 0;
    std::string name;
    std::string path;
    uint64_t    totalBytes = 0;
    uint64_t    freeBytes = 0;
};

/** 存储卷：存储池下的一个目录。 */
struct StorageVolume {
    int         id = 0;
    std::string name;
    std::string pool;
    std::string path;
    uint64_t    totalBytes = 0;
    uint64_t    freeBytes = 0;
};

/**
 * 存储模块：磁盘发现 + 存储池/卷管理。
 *
 * * 磁盘：读取 /proc/mounts（Linux）或逻辑盘（Windows）并统计容量；
 * * 存储池：具名根目录，持久化于 sqlite；
 * * 存储卷：存储池下的目录，持久化于 sqlite，可创建/删除。
 *
 * 配置（linas.conf）：
 *   [Database] file          = ./data/linas.db
 *   [Storage]  pollInterval  = 30
 *   [Storage]  defaultPool   = ./data/pool   # 首次运行自动创建名为 default 的池（可空）
 */
class CStorageManager : public IModule {
public:
    const char* Name() const override { return "storage"; }

    bool Init(CApplication& app) override;
    void Start() override;
    void Stop() override;

    const std::vector<DiskInfo>& Disks() const { return m_disks; }
    void Refresh();

    bool CreatePool(const std::string& name, const std::string& path);
    bool RemovePool(const std::string& name);
    std::vector<StoragePool> ListPools();

    bool CreateVolume(const std::string& pool, const std::string& name);
    bool RemoveVolume(const std::string& name);
    std::vector<StorageVolume> ListVolumes();

private:
    bool InitSchema();
    static bool Capacity(const std::string& path, uint64_t& total, uint64_t& free);

    CApplication*         m_app = nullptr;
    CDatabase             m_db;
    std::vector<DiskInfo> m_disks;
    uint64_t              m_timer = 0;
    unsigned              m_interval = 30;
    std::string           m_defaultPool;
};

} // namespace linas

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

/** 磁盘 SMART 健康信息。 */
struct SmartInfo {
    std::string device;
    bool        available = false;   // 是否成功取到 SMART（如未安装 smartctl 则为 false）
    std::string health;              // PASSED / FAILED / UNKNOWN
    std::string detail;              // 原始输出摘要
};

/** 存储卷：存储池下的一个目录。 */
struct StorageVolume {
    int         id = 0;
    std::string name;
    std::string pool;
    std::string path;
    uint64_t    totalBytes = 0;   // 所在文件系统总容量
    uint64_t    freeBytes = 0;    // 所在文件系统可用容量
    uint64_t    quota = 0;        // 软配额（字节，0=不限）
    uint64_t    usedBytes = 0;    // 卷目录已用（递归统计）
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

    bool CreateVolume(const std::string& pool, const std::string& name, uint64_t quota = 0);
    bool RemoveVolume(const std::string& name);
    /** 设置卷的软配额（0=不限）。 */
    bool SetQuota(const std::string& name, uint64_t quota);
    std::vector<StorageVolume> ListVolumes();

    /** 读取磁盘 SMART 健康（依赖 smartctl；不可用时 available=false）。 */
    SmartInfo Smart(const std::string& device);

    /** 挂载设备（需要 root 权限）。 */
    bool Mount(const std::string& device, const std::string& mountPoint,
               const std::string& fsType, std::string& error);
    /** 卸载挂载点（需要 root 权限）。 */
    bool Unmount(const std::string& mountPoint, std::string& error);

private:
    bool InitSchema();
    static bool Capacity(const std::string& path, uint64_t& total, uint64_t& free);
    /** 递归统计目录下普通文件的总大小。 */
    static uint64_t DirectoryUsage(const std::string& path);

    CApplication*         m_app = nullptr;
    CDatabase             m_db;
    std::vector<DiskInfo> m_disks;
    uint64_t              m_timer = 0;
    unsigned              m_interval = 30;
    std::string           m_defaultPool;
};

} // namespace linas

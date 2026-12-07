#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "module.h"

namespace linas {

class CApplication;
class CPrivClient;

/** 磁盘/挂载点信息。 */
struct DiskInfo {
    std::string name;
    std::string mountPoint;
    std::string fsType;
    uint64_t    totalBytes = 0;
    uint64_t    freeBytes = 0;
    bool        removable = false;
};

/** 磁盘 SMART 健康信息（含常用明细属性）。 */
struct SmartInfo {
    std::string device;
    bool        available = false;   // 是否成功取到 SMART（如未安装 smartctl 则为 false）
    std::string health;              // PASSED / WARN / FAILED / UNKNOWN
    std::string detail;              // 原始输出摘要
    int         temperatureC = -1;   // 温度（-1 = 未知）
    int64_t     powerOnHours = -1;   // 通电小时（-1 = 未知）
    int64_t     reallocatedSectors = -1;   // 重映射扇区（ID 5）
    int64_t     pendingSectors = -1;       // 待映射扇区（ID 197）
    int64_t     crcErrors = -1;            // 接口 CRC 错误（ID 199）
    int64_t     mediaErrors = -1;          // NVMe 数据完整性错误
    std::string model;               // 型号（如可解析）
};

/**
 * 存储模块：磁盘发现与只读健康监控。
 *
 * * 磁盘：读取 /proc/mounts（Linux）或逻辑盘（Windows）并统计容量；
 * * 健康：后台按 [Storage] smartInterval 周期采样 SMART，`GET /api/storage/health`
 *   读取缓存，不阻塞事件循环；
 * * RAID：只读解析 /proc/mdstat 与 mdadm --detail --scan，不提供创建/重建等写操作。
 *
 * 配置（linas.conf）：
 *   [Storage]  pollInterval  = 30            # 磁盘容量刷新周期（秒）
 *   [Storage]  smartInterval = 0             # SMART 采样周期（秒；0=关闭）
 */
class CStorageManager : public IModule {
public:
    const char* Name() const override { return "storage"; }

    bool Init(CApplication& app) override;
    void Start() override;
    void Stop() override;

    const std::vector<DiskInfo>& Disks() const { return m_disks; }
    void Refresh();

    /** RAID 阵列信息（解析 /proc/mdstat + mdadm --detail --scan） */
    struct RaidArray {
        std::string name;
        std::string level;        // raid1 / raid5 / linear ...
        std::string status;       // active / degraded / inactive
        int         totalDevices = 0;
        int         activeDevices = 0;
        std::string detail;       // mdadm --detail 摘要（可选）
    };
    std::vector<RaidArray> ListRaid(std::string& error);
    /** 从指定 mdstat 文件解析（单测用；ListRaid 读取 [Storage] mdstatPath） */
    std::vector<RaidArray> ListRaidFrom(const std::string& mdstatPath, std::string& error);

    /**
     * 读取磁盘 SMART 健康与明细（smartctl -H -A；不可用时 available=false）。
     * 会阻塞调用线程（应在工作线程调用）。health = PASSED/WARN/FAILED/UNKNOWN，
     * WARN 由阈值（温度/重映射）判定。
     */
    SmartInfo Smart(const std::string& device);

    /** 解析 smartctl 输出（单测与 privd 返回的原始输出共用）。 */
    static SmartInfo ParseSmartOutput(const std::string& device, const std::string& output,
                                      int exitCode, int tempWarnC = 50, int tempCritC = 60,
                                      int64_t maxRealloc = 0);

    /** 特权助手可用（模块已加载且连接建立）。 */
    bool HasPrivilegedOps() const;
    /** 异步读取 SMART；助手离线时回落到进程内 smartctl（可能因权限不足显示不可测）。 */
    void SmartAsync(const std::string& device, std::function<void(const SmartInfo&)> cb);

    /**
     * 磁盘健康缓存：后台按 `intervalSec` 周期用工作线程采样（0 = 关闭），
     * 结果按设备名缓存，`GET /api/storage/health` 直接读取缓存（不阻塞事件循环）。
     */
    void SetSmartInterval(unsigned intervalSec);
    /** SMART 告警阈值（[Storage] smartTempWarnC/smartTempCritC/smartMaxReallocated） */
    void SetSmartThresholds(int tempWarnC, int tempCritC, int64_t maxReallocated);
    /** 取缓存的 SMART 结果；无缓存返回 available=false 且 detail 说明原因。 */
    SmartInfo CachedSmart(const std::string& device) const;
    /** 立即在后台线程采样一次（已采样中则忽略）。 */
    void SampleSmartNow();

    /** 运行时重读 [Storage] pollInterval/smartInterval 并重建定时器 */
    bool ReloadSettings(std::string& error);

private:
    static bool Capacity(const std::string& path, uint64_t& total, uint64_t& free);

    CPrivClient* Priv() const;

    CApplication*         m_app = nullptr;
    std::vector<DiskInfo> m_disks;
    std::map<std::string, SmartInfo> m_smartCache;   // device -> 采样结果
    unsigned              m_smartInterval = 0;       // 秒；0 = 不采样
    uint64_t              m_smartTimer = 0;          // 周期采样定时器
    bool                  m_smartSampling = false;   // 采样进行中（避免重入）
    int                   m_smartTempWarnC = 50;     // 温度告警阈值
    int                   m_smartTempCritC = 60;     // 温度严重阈值
    int64_t               m_smartMaxRealloc = 0;     // 重映射扇区上限（超过即告警）

    uint64_t              m_timer = 0;
    unsigned              m_interval = 30;
};

} // namespace linas

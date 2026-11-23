#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "database.h"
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

/** 存储池：一个具名的存储根目录。 */
struct StoragePool {
    int         id = 0;
    std::string name;
    std::string path;
    uint64_t    totalBytes = 0;
    uint64_t    freeBytes = 0;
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

/** 存储卷：存储池下的一个目录。 */
struct StorageVolume {
    int         id = 0;
    std::string name;
    std::string pool;
    std::string path;
    uint64_t    totalBytes = 0;   // 所在文件系统总容量
    uint64_t    freeBytes = 0;    // 所在文件系统可用容量
    uint64_t    quota = 0;        // 配额（字节，0=不限）
    bool        enforce = false;  // 硬配额：写入前校验（用量按所在文件系统统计）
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

    /** 打开数据库并建表（Init 与单元测试共用） */
    bool Open(const DbConfig& config);
    void Close();
    void Start() override;
    void Stop() override;

    const std::vector<DiskInfo>& Disks() const { return m_disks; }
    void Refresh();

    bool CreatePool(const std::string& name, const std::string& path);
    bool RemovePool(const std::string& name);
    std::vector<StoragePool> ListPools();

    bool CreateVolume(const std::string& pool, const std::string& name, uint64_t quota = 0);
    bool RemoveVolume(const std::string& name);
    /**
     * 卷改名：目录改名（同名目标已存在则失败）并更新库中 name/path。
     * newName 不得含路径分隔符或与现有卷重名。
     */
    bool RenameVolume(const std::string& name, const std::string& newName, std::string& error);
    /**
     * 卷换池：把卷目录移动到目标池目录下并更新库中 pool/path。
     * 同一文件系统用 rename；跨文件系统自动递归复制后删除源目录。
     */
    bool MoveVolume(const std::string& name, const std::string& newPool, std::string& error);
    /** 设置卷的软配额（0=不限）。 */
    bool SetQuota(const std::string& name, uint64_t quota, bool enforce = false);
    /**
     * 硬配额写入校验：找包含 path 的卷（最长前缀），若该卷启用硬配额且配额不足则拒绝。
     * 用量按**所在文件系统**统计（total-free；不依赖递归扫描，写入路径上开销恒定）。
     * @param addBytes 本次写入字节数；0 = 只检查是否有余量（大小未知时）。
     * @return 允许写入返回 true；否则 false 并给出 error（含配额/已用/剩余）。
     */
    bool CheckWriteAllowed(const std::string& path, uint64_t addBytes, std::string& error);
    /*================ 运维：SMART 自检 / 休眠 / RAID ================*/

    /** SMART 自检历史条目（smartctl -l selftest） */
    struct SelfTestEntry {
        int         index = 0;
        std::string type;
        std::string status;
        int         remainingPercent = -1;
        int64_t     lifeHours = -1;
    };
    /** 触发一次自检（short/long）；返回 false 时 error 给原因 */
    bool StartSelfTest(const std::string& device, const std::string& type, std::string& error);
    /** 读取自检历史（阻塞；调用方应在工作线程或接受短阻塞） */
    std::vector<SelfTestEntry> SelfTestHistory(const std::string& device, std::string& error);

    /** 让磁盘立即休眠（hdparm -y）；失败返回原因 */
    bool SleepDisk(const std::string& device, std::string& error);
    /** 唤醒磁盘（读一个块，触发 spin-up） */
    bool WakeDisk(const std::string& device, std::string& error);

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
    /** 解析 smartctl -l selftest 的文本（单测用） */
    static std::vector<SelfTestEntry> ParseSelfTestHistory(const std::string& text);

    /*================ 卷用量趋势采样 ================*/

    struct VolumeSample {
        int64_t     ts = 0;
        std::string volume;
        uint64_t    used = 0;
        uint64_t    total = 0;
    };
    /** 记录一次卷用量（按卷所在文件系统的 used/total） */
    bool AddVolumeSample(const std::string& volume, uint64_t used, uint64_t total);
    /** 取某卷从 fromTs 起的采样（升序） */
    std::vector<VolumeSample> ListVolumeSamples(const std::string& volume, int64_t fromTs,
                                               int limit = 20000);
    /** 清理过期采样，返回删除条数 */
    int PruneVolumeSamples(int64_t beforeTs);

    /** 卷配额余量（字节；UINT64_MAX = 不限）；用于服务端提示 */
    uint64_t VolumeQuotaRemaining(const std::string& path);
    std::vector<StorageVolume> ListVolumes();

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

    /*================ 特权操作（优先经 linas-privd） ================*/

    using PrivilegedCallback = std::function<void(bool ok, const std::string& error)>;

    /** 特权助手可用（模块已加载且连接建立）。 */
    bool HasPrivilegedOps() const;
    /** 异步挂载：助手可用时走 RPC，否则回落到进程内 mount(2)。 */
    void MountAsync(const std::string& device, const std::string& mountPoint,
                    const std::string& fsType, PrivilegedCallback cb);
    void UnmountAsync(const std::string& mountPoint, PrivilegedCallback cb);
    void SleepDiskAsync(const std::string& device, PrivilegedCallback cb);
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

    CPrivClient* Priv() const;

    CApplication*         m_app = nullptr;
    CDatabase             m_db;
    std::vector<DiskInfo> m_disks;
    std::map<std::string, SmartInfo> m_smartCache;   // device -> 采样结果
    unsigned              m_smartInterval = 0;       // 秒；0 = 不采样
    uint64_t              m_smartTimer = 0;          // 周期采样定时器
    bool                  m_smartSampling = false;   // 采样进行中（避免重入）
    int                   m_selfTestHours = 0;        // 周期自检间隔（小时；0=关）
    int                   m_smartTempWarnC = 50;     // 温度告警阈值
    int                   m_smartTempCritC = 60;     // 温度严重阈值
    int64_t               m_smartMaxRealloc = 0;     // 重映射扇区上限（超过即告警）

    /** 硬配额规则缓存（避免每次写入都查库；TTL 2 秒，SetQuota 后立即失效） */
    struct QuotaRule {
        std::string path;      // 卷目录（规范化）
        std::string name;
        uint64_t    quota = 0;
    };
    mutable std::vector<QuotaRule> m_quotaRules;
    mutable int64_t                m_quotaRulesMs = 0;
    mutable std::mutex             m_quotaMutex;
    /** 刷新硬配额规则（TTL 内复用） */
    void RefreshQuotaRules() const;
    /** 查找 path 所属的硬配额卷（最长前缀）；命中返回 true 并填充 out（拷贝，避免悬垂） */
    bool FindQuotaRule(const std::string& path, QuotaRule& out) const;
    uint64_t              m_timer = 0;
    unsigned              m_interval = 30;
    std::string           m_defaultPool;
};

} // namespace linas

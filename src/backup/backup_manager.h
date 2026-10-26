#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>

#include "bandwidth.h"
#include <vector>

#include "database.h"
#include "module.h"

namespace linas {

class CApplication;

/** 一个备份/同步任务。 */
struct BackupTask {
    int         id = 0;
    std::string name;                    // 唯一
    std::string source;                  // 源目录（多个用 , 或 ; 分隔）
    std::string target;                  // 目标目录（多个用 , 或 ; 分隔，逐个写入）
    unsigned    interval = 3600;         // 周期（秒）；0 = 仅手动执行
    bool        mirror = false;          // 同步模式下：删除目标中源已不存在的文件
    bool        snapshot = false;        // 版本化模式：每次执行复制到 target/<时间戳>/
    int         keepCount = 0;           // 版本化：保留份数（0 = 不限）
    int         retryCount = 0;          // 失败自动重试次数（0 = 不重试）
    int         retryDelaySec = 60;      // 重试间隔（秒）
    int64_t     maxBytesPerSec = 0;      // 写入限速（字节/秒；0 = 不限）
    bool        verify = false;          // 复制后做 SHA-1 校验（源/目标比对）
    bool        enabled = true;
    int64_t     lastRun = 0;             // 上次执行（unix 秒）；0 = 未执行
    int64_t     lastDurationMs = 0;      // 上次耗时
    int         lastRetries = 0;         // 上次执行触发的重试次数
    int64_t     lastBytes = 0;           // 上次复制字节数
    uint64_t    lastVerified = 0;        // 上次校验通过的文件数
    uint64_t    lastCopied = 0;          // 上次复制文件数
    uint64_t    lastSkipped = 0;         // 上次跳过（未变化）文件数
    uint64_t    lastDeleted = 0;         // 上次删除数（同步=文件；版本化=清理的版本目录）
    std::string lastError;               // 非空 = 上次失败原因
    bool        running = false;         // 运行时态（不入库）
};

/** 运行中备份任务的实时进度（运行时态，不入库） */
struct BackupProgress {
    bool        running = false;
    bool        cancelling = false;
    int64_t     started = 0;         // unix 秒
    uint64_t    files = 0;           // 已处理文件数（复制 + 跳过）
    int64_t     bytes = 0;           // 已复制字节
    std::string current;             // 当前文件（相对路径）
};

/** 取消产生的失败文案（用于区分「用户取消」与真实失败，不触发告警/重试） */
inline bool IsBackupCancelled(const std::string& error) {
    return error.rfind("已取消", 0) == 0;
}

/** 复制过程回调（内部实现用；工作线程调用） */
struct BackupHooks {
    std::function<bool()>                   cancelled;
    std::function<void(const std::string&)> file;
    std::function<void()>                   fileDone;
    std::function<void(int64_t)>            addBytes;
};

/** 运行中任务的原子进度/取消标志（定义在 backup_manager.cpp） */
struct RunFlags;

/**
 * 备份「完整校验」结果：只读目标文件并与差异清单里的 SHA-1 比对，
 * 不读取源目录（因此可离线/异地复核位翻转）。若目标带有块级清单，
 * 同时按固定大小块比对，问题行额外记录坏块偏移（`block\t路径\t偏移\t长度`）。
 *
 * 有问题的条目记在 problems（`<kind>\t<相对路径>`，最多 200 条），
 * 其余计入 problemsTruncated。
 */
struct VerifyResult {
    std::string task;
    bool        running = false;
    int64_t     started = 0;         // unix 秒
    int64_t     finished = 0;
    int64_t     durationMs = 0;
    uint64_t    total = 0;           // 清单条目总数
    uint64_t    checked = 0;         // 已处理条目
    uint64_t    ok = 0;              // SHA-1 一致
    uint64_t    mismatch = 0;        // SHA-1 不一致（位翻转/内容变化）
    uint64_t    missing = 0;         // 清单有、目标缺失
    uint64_t    sizeMismatch = 0;    // 尺寸与清单不一致
    uint64_t    noDigest = 0;        // 旧清单无摘要，无法校验
    uint64_t    unreadable = 0;      // 打不开/读失败
    uint64_t    extra = 0;           // 目标有、清单无
    uint64_t    badBlocks = 0;       // 块摘要不一致的块数（可定位坏块）
    uint64_t    blockChecked = 0;    // 实际比对的块数
    uint64_t    blockNoDigest = 0;   // 文件摘要不一致但缺块清单，无法定位坏块
    uint32_t    blockSize = 0;       // 块大小（0 = 无块级清单）
    int64_t     bytes = 0;           // 实际读取字节数
    uint64_t    problemsTruncated = 0;
    bool        okAll = false;
    std::string error;
    std::vector<std::string> problems;
};

/**
 * 备份/同步模块（多任务）。
 *
 * 任务持久化于 `backup_tasks` 表；每个启用且 `interval > 0` 的任务按周期在后台
 * 工作线程执行（uv_queue_work，不阻塞事件循环），执行结果（时间/耗时/文件数/错误）
 * 回写数据库并通过事件总线发布 `backup.task` 事件（webapi 转发给 WebSocket）。
 *
 * 兼容旧配置：数据库为空且 `[Backup] enable=true` 时，用
 * `[Backup] source/target/interval` 自动创建一个名为 `default` 的任务。
 *
 * 配置（linas.conf）：
 *   [Database] backend/file/...   见 CApplication::DatabaseConfig()
 *   [Backup]   enable/source/target/interval   仅用于首次迁移
 */
class CBackupManager : public IModule {
public:
    const char* Name() const override { return "backup"; }

    bool Init(CApplication& app) override;

    /** 打开数据库并建表（Init 与单元测试共用） */
    bool Open(const DbConfig& config);
    void Close();
    void Start() override;
    void Stop() override;

    /*---------- 系统状态导出 / 恢复 ----------*/
    /**
     * 导出系统状态（数据库 + 配置文件 + 清单）到 target 目录，
     * 生成 <target>/linas-system-<时间戳>/；返回导出目录路径。
     */
    bool ExportSystem(const std::string& target, std::string& outDir, std::string& error);
    /**
     * 准备恢复系统状态：校验导出目录，写入待恢复标记；
     * 实际替换在**下次启动**时完成（避免在数据库打开时替换文件）。
     */
    bool PrepareImportSystem(const std::string& dir, std::string& error);
    /** 是否存在待恢复的标记（启动时应用） */
    static bool HasPendingImport();
    /** 应用待恢复的标记（必须在打开数据库之前调用） */
    static std::string ApplyPendingImport();

    /*---------- 执行历史（DB） ----------*/
    /** 一次执行的历史记录（成功与失败都记） */
    struct HistoryEntry {
        int64_t     id = 0;
        std::string task;
        int64_t     started = 0;         // unix 秒
        int64_t     finished = 0;
        bool        ok = false;
        uint64_t    copied = 0;
        uint64_t    skipped = 0;
        uint64_t    deleted = 0;
        uint64_t    verified = 0;
        int64_t     bytes = 0;
        std::string error;
    };
    /*---------- 浏览 / 恢复 ----------*/
    struct BrowseEntry {
        std::string name;
        bool        isDir = false;
        uint64_t    size = 0;
        int64_t     mtime = 0;
    };
    /** 列出可浏览的版本（版本化任务为时间戳目录，同步任务返回空；targetIndex 选目标） */
    std::vector<std::string> ListVersions(const std::string& task, int targetIndex = 0);
    /**
     * 列出备份内容：version 为空且任务为版本化时返回空目录（只返回 versions），
     * 否则列出 contentRoot 下 path 的一层子项。targetIndex 选多目标中的第 N 个。
     */
    bool Browse(const std::string& task, const std::string& version, const std::string& path,
                std::vector<BrowseEntry>& out, std::string& contentRoot, std::string& error,
                int targetIndex = 0);
    /** 备份内容根的绝对路径（浏览/下载/恢复共用；含版本子目录；targetIndex 选目标） */
    bool ContentRoot(const std::string& task, const std::string& version, std::string& root,
                     std::string& error, int targetIndex = 0);

    /** 历史记录（task 为空 = 全部；倒序） */
    std::vector<HistoryEntry> ListHistory(const std::string& task, int limit, int offset);
    /** 清理早于保留期的历史（[Backup] historyRetentionDays，默认 90；0=永久） */
    int PruneHistory(int retentionDays);

    /*---------- 任务管理（DB） ----------*/
    std::vector<BackupTask> ListTasks();
    bool AddTask(const BackupTask& task, std::string& error);
    bool UpdateTask(const BackupTask& task, std::string& error);
    bool RemoveTask(const std::string& name, std::string& error);
    /** 立即执行（已启用/未启用都可手动执行；正在运行则返回 false） */
    bool RunTask(const std::string& name, std::string& error);
    /**
     * 请求取消正在执行的任务（协作式）：复制循环在文件/块边界退出，
     * 半成品文件被删除（已存在的目标文件保持不变），历史记为失败「已取消」。
     */
    bool CancelTask(const std::string& name, std::string& error);
    /** 运行中任务的实时进度（未运行返回 false） */
    bool RunState(const std::string& name, BackupProgress& out) const;
    bool AnyRunning() const;
    /** 该任务的运行状态（未找到返回 false） */
    bool TaskState(const std::string& name, bool& running, int64_t& lastRun,
                   uint64_t& copied, uint64_t& deleted, std::string& lastError) const;

    /*---------- 完整校验（只读目标） ----------*/
    /**
     * 启动后台完整校验：逐个目标读取 `<target>/.linas-backup-index` 的 SHA-1，
     * 回读目标文件比对；若有 `.linas-backup-blocks` 再按块定位坏块。
     * 多目标全部覆盖，不访问源目录；版本化任务没有清单，返回 false。
     */
    bool StartVerify(const std::string& name, std::string& error);
    /** 当前进度（running=true）或本次会话/数据库里的最近结果 */
    bool VerifyState(const std::string& name, VerifyResult& out);
    /** 校验历史（新→旧） */
    std::vector<VerifyResult> ListVerifyHistory(const std::string& task, int limit, int offset);
    bool IsVerifying(const std::string& name) const;

    /**
     * 纯函数：校验一个目标目录（单测可直接调用）。调用方负责设置
     * result.task/started；本函数只重置计数与错误字段。整文件 SHA-1 与
     * 块级清单同时核对；块级清单缺失时退化为整文件校验。
     * @param progress 每处理约 500ms/64 个条目回调一次（含工作线程）
     */
    static bool VerifyTarget(const std::string& target, VerifyResult& result,
                             int64_t maxBytesPerSec = 0,
                             const std::function<void(const VerifyResult&)>& progress = {});

private:
    bool InitSchema();
    void MigrateFromConfig();
    /** 按任务表重建周期定时器（CRUD 后调用） */
    void Reschedule();
    void Execute(const BackupTask& task);
    static bool CopyTree(const BackupTask& task, uint64_t& copied, uint64_t& deleted,
                         uint64_t& skipped, std::string& error, uint64_t& verified,
                         int64_t& bytes, CBandwidthLimiter* globalLimit = nullptr,
                         bool compareContent = false, const BackupHooks* hooks = nullptr);
    /** 单目标增量复制（CopyTree 内部按目标循环调用） */
    static bool CopyTreeTo(const BackupTask& task, const std::string& target,
                           uint64_t& copied, uint64_t& deleted, uint64_t& skipped,
                           std::string& error, uint64_t& verified, int64_t& bytes,
                           CBandwidthLimiter* globalLimit, bool compareContent,
                           const BackupHooks* hooks = nullptr);
    /** 版本化模式：复制到 target/<时间戳>/ 并按 keep_count 轮转（多目标共用版本名） */
    static bool SnapshotTree(const BackupTask& task, uint64_t& copied, uint64_t& deleted,
                             std::string& error, uint64_t& verified, int64_t& bytes,
                             CBandwidthLimiter* globalLimit = nullptr,
                             const BackupHooks* hooks = nullptr);
    /** 单目标版本化复制 + 轮转（SnapshotTree 内部按目标循环调用） */
    static bool SnapshotTreeTo(const BackupTask& task, const std::vector<std::string>& roots,
                               const std::string& target, const std::string& versionName,
                               uint64_t& copied, uint64_t& deleted, std::string& error,
                               uint64_t& verified, int64_t& bytes,
                               CBandwidthLimiter* globalLimit,
                               const BackupHooks* hooks = nullptr);
    /** 一次执行（含失败重试调度） */
    void StartRun(const BackupTask& task, int attempt);

    CApplication* m_app = nullptr;
    CDatabase     m_db;
    std::map<std::string, uint64_t> m_timers;      // task name -> timer id
    std::vector<std::string>        m_running;     // 正在运行的任务名
    std::map<std::string, std::shared_ptr<RunFlags>> m_runStates;  // 事件循环线程
    std::map<std::string, int>      m_retryTimers; // 任务名 -> 重试定时器 id
    std::map<std::string, int>      m_retriesDone; // 任务名 -> 已重试次数（供状态展示）
    int                             m_historyRetentionDays = 90;   // [Backup] historyRetentionDays
    CBandwidthLimiter               m_globalLimit;                 // [Backup] globalMaxBytesPerSec
    bool                            m_compareContent = false;      // [Backup] compareContent

    /* 完整校验：运行时态在事件循环线程读写；进度快照由工作线程更新 */
    std::set<std::string>                   m_verifyRunning;
    std::map<std::string, VerifyResult>     m_verifyProgress;
    std::map<std::string, VerifyResult>     m_verifyLast;
    int                                     m_verifyIntervalDays = 0; // [Backup] verifyIntervalDays
    int64_t                                 m_verifyMaxBps = 0;       // [Backup] verifyMaxBytesPerSec
    uint64_t                                m_verifyTimer = 0;

    void PersistVerify(const VerifyResult& result);
    int  PruneVerifyHistory(int retentionDays);
    void CheckScheduledVerify();

    bool          m_confEnable = false;
    std::string   m_confSource;
    std::string   m_confTarget;
    unsigned      m_confInterval = 3600;
};

} // namespace linas

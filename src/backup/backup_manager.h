#pragma once

#include <cstdint>
#include <map>
#include <memory>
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
    std::string source;                  // 源目录
    std::string target;                  // 目标目录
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
    /** 列出可浏览的版本（版本化任务为时间戳目录，同步任务返回空） */
    std::vector<std::string> ListVersions(const std::string& task);
    /**
     * 列出备份内容：version 为空且任务为版本化时返回空目录（只返回 versions），
     * 否则列出 contentRoot 下 path 的一层子项。
     */
    bool Browse(const std::string& task, const std::string& version, const std::string& path,
                std::vector<BrowseEntry>& out, std::string& contentRoot, std::string& error);
    /** 备份内容根的绝对路径（浏览/下载/恢复共用；含版本子目录） */
    bool ContentRoot(const std::string& task, const std::string& version, std::string& root,
                     std::string& error);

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
    bool AnyRunning() const;
    /** 该任务的运行状态（未找到返回 false） */
    bool TaskState(const std::string& name, bool& running, int64_t& lastRun,
                   uint64_t& copied, uint64_t& deleted, std::string& lastError) const;

private:
    bool InitSchema();
    void MigrateFromConfig();
    /** 按任务表重建周期定时器（CRUD 后调用） */
    void Reschedule();
    void Execute(const BackupTask& task);
    static bool CopyTree(const BackupTask& task, uint64_t& copied, uint64_t& deleted,
                         uint64_t& skipped, std::string& error, uint64_t& verified,
                         int64_t& bytes, CBandwidthLimiter* globalLimit = nullptr,
                         bool compareContent = false);
    /** 版本化模式：复制到 target/<时间戳>/ 并按 keep_count 轮转 */
    static bool SnapshotTree(const BackupTask& task, uint64_t& copied, uint64_t& deleted,
                             std::string& error, uint64_t& verified, int64_t& bytes,
                             CBandwidthLimiter* globalLimit = nullptr);
    /** 一次执行（含失败重试调度） */
    void StartRun(const BackupTask& task, int attempt);

    CApplication* m_app = nullptr;
    CDatabase     m_db;
    std::map<std::string, uint64_t> m_timers;      // task name -> timer id
    std::vector<std::string>        m_running;     // 正在运行的任务名
    std::map<std::string, int>      m_retryTimers; // 任务名 -> 重试定时器 id
    std::map<std::string, int>      m_retriesDone; // 任务名 -> 已重试次数（供状态展示）
    int                             m_historyRetentionDays = 90;   // [Backup] historyRetentionDays
    CBandwidthLimiter               m_globalLimit;                 // [Backup] globalMaxBytesPerSec
    bool                            m_compareContent = false;      // [Backup] compareContent
    bool          m_confEnable = false;
    std::string   m_confSource;
    std::string   m_confTarget;
    unsigned      m_confInterval = 3600;
};

} // namespace linas

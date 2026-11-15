#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "database.h"
#include "download_task.h"

namespace linas {

/**
 * download_tasks / download_files 的持久化（doc/download_design.md §5）。
 *
 * 只做 SQL 读写与状态迁移校验；不调度、不碰 libtorrent、不解析目标位置。
 * 状态迁移的合法性由 IsValidDownloadTransition 检查，非法迁移返回 false。
 */
class CDownloadStore {
public:
    explicit CDownloadStore(CDatabase& db) : m_db(db) {}

    /** 建表 + 建索引 + 记录 schema 版本（幂等）。 */
    bool EnsureSchema(std::string& error);

    /** 插入任务（不写 files），返回自增 id。 */
    int64_t Insert(const DownloadTask& task, std::string& error);

    /** 更新暂存/resume/种子文件路径（BT 元数据或 id 确定后调用）。 */
    bool UpdatePaths(int64_t id, const std::string& stagingPath,
                     const std::string& torrentPath, const std::string& resumePath);

    /** 状态迁移（含 started_at/finished_at 维护）。 */
    bool UpdateStatus(int64_t id, DownloadStatus status, std::string& error);

    /** 进度/速率快照（5 秒批量写用）。 */
    bool UpdateRuntime(const DownloadTask& task);

    /** BT 元数据到达后更新名称与总大小。 */
    bool UpdateMetadata(int64_t id, const std::string& infoHash, const std::string& name,
                        int64_t totalBytes);

    bool SetError(int64_t id, const std::string& error);

    /** 记录完成后落点（done 前调用）。 */
    bool UpdateFinalPath(int64_t id, const std::string& finalPath);

    /** 更新任务选项 JSON（限速等）。 */
    bool UpdateOptions(int64_t id, const std::string& optionsJson);

    /** 读取单条任务（不含 files）。 */
    bool Get(int64_t id, DownloadTask& out);

    /**
     * 任务列表。
     * @param owner     为空表示不按 owner 过滤（管理员 scope=all）
     * @param status    非空时按状态过滤
     */
    bool List(const std::string& owner, const std::string& status,
              std::vector<DownloadTask>& out);

    /**
     * 任务列表（排序/分页）。
     * @param sort  id | name | status | progress | size | created | updated
     * @param order asc | desc（其它值按 desc）
     * @param limit ≤0 时按 500 处理（与旧 List 一致），最大 500
     * @param total 非空时回填过滤后的总数（忽略分页）
     */
    bool ListFiltered(const std::string& owner, const std::string& status,
                      const std::string& sort, const std::string& order,
                      int limit, int offset, std::vector<DownloadTask>& out,
                      int* total = nullptr);

    /** 按状态列出（重启恢复用）。 */
    bool ListByStatus(const std::string& status, std::vector<DownloadTask>& out);

    /** 同一 owner 下相同 info_hash 的活动任务。 */
    bool FindActiveByInfoHash(const std::string& owner, const std::string& infoHash,
                              int64_t& id);

    /** 活动任务计数（owner 为空 = 全局）。 */
    bool CountActive(const std::string& owner, int& count);

    bool Remove(int64_t id);

    /** 整表替换种子内文件清单（BT 元数据到达时）。 */
    bool ReplaceFiles(int64_t id, const std::vector<DownloadFileEntry>& files);
    bool ListFiles(int64_t id, std::vector<DownloadFileEntry>& out);

private:
    CDatabase& m_db;
};

} // namespace linas

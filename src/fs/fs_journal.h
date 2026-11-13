#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "database.h"

namespace linas {

/** 变更日志条目（fs_changes 一行）。`seq` 是同步游标。 */
struct FsChange {
    int64_t     seq = 0;
    std::string root;
    std::string owner;
    std::string relPath;
    std::string oldRelPath;      // move/rename 的原路径
    int64_t     entryId = 0;
    std::string op;              // create/update/delete/move/restore/trash/purge
    int64_t     version = 0;
    int64_t     size = 0;
    std::string contentHash;
    std::string source;          // web/api/sync:<device>/share:webdav/scan/download
    std::string deviceId;
    int64_t     ts = 0;
};

/**
 * 文件变更日志（fs_changes）。
 *
 * 同步端按 `(root, owner)` 的 `seq` 游标增量拉取；条目/目录活动页也从这里读。
 * 日志保留期与墓碑保留期一致（默认 30 天），过期由 Prune 清理。
 */
class CFsJournal {
public:
    explicit CFsJournal(CDatabase& db) : m_db(db) {}

    /** 建表与索引（幂等）。 */
    static bool EnsureSchema(CDatabase& db);

    /** op 是否合法（防止把任意字符串写进游标日志）。 */
    static bool IsValidOp(const std::string& op);

    /** 追加一条日志；成功时回填 seq。 */
    bool Append(FsChange& change, std::string& error);

    /** 游标之后（不含）的变更，按 seq 升序。 */
    bool Since(const std::string& root, const std::string& owner, int64_t afterSeq,
               int limit, std::vector<FsChange>& out);

    /** 当前游标（无记录返回 0）。 */
    int64_t LastSeq(const std::string& root, const std::string& owner);

    /** 删除 `ts < beforeTs` 的日志；返回是否成功。 */
    bool Prune(int64_t beforeTs, std::string& error);

    /** 某条目的版本历史（活动/版本页用）。 */
    bool ForEntry(int64_t entryId, int limit, std::vector<FsChange>& out);

private:
    CDatabase& m_db;
};

} // namespace linas

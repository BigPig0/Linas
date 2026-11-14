#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "database.h"
#include "fs_index.h"

namespace linas {

/** 版本快照（fs_versions 一行）。 */
struct FsVersion {
    int64_t     id = 0;
    int64_t     entryId = 0;
    int64_t     version = 0;
    int64_t     size = 0;
    std::string contentHash;
    std::string storagePath;     // 相对根：.linas-versions/<entry_id>/<version>_<name>
    std::string createdBy;
    std::string reason;          // overwrite/delete/purge/restore/sync/manual
    int64_t     createdAt = 0;
};

/**
 * 文件版本快照（fs_versions）。
 *
 * 存储布局：`<root>/.linas-versions/<entry_id>/<version>_<safeName>`。
 * 同盘优先硬链接（覆盖写时旧 inode 仍被版本目录引用，几乎无额外开销），
 * 失败退化为复制。保留策略：maxVersions（数量）+ maxAgeDays（天数）。
 */
class CFsVersion {
public:
    explicit CFsVersion(CDatabase& db) : m_db(db) {}

    /** 建表与索引（幂等）。 */
    static bool EnsureSchema(CDatabase& db);

    /**
     * 为条目当前内容生成版本快照。
     *
     * @param rootAbs     根绝对路径
     * @param entry       条目（使用 id/version/name/contentHash/size）
     * @param source      当前文件绝对路径
     * @param reason      overwrite/delete/purge/restore/sync/manual
     * @param createdBy   操作者（用户名/设备）
     */
    bool Snapshot(const std::string& rootAbs, const FsEntry& entry,
                  const std::filesystem::path& source, const std::string& reason,
                  const std::string& createdBy, int maxVersions, int maxAgeDays,
                  std::string& error);

    /** 列出条目的版本（新版本在前）。 */
    bool List(int64_t entryId, std::vector<FsVersion>& out);

    /** 按版本记录 id 取详情。 */
    bool Get(int64_t id, FsVersion& out);

    /** 按数量/天数清理条目旧版本（删除文件与记录）。 */
    bool Prune(const std::string& rootAbs, int64_t entryId, int maxVersions,
               int maxAgeDays, std::string& error);

    /** 删除条目的全部版本（永久删除条目时调用）。 */
    bool RemoveAllForEntry(const std::string& rootAbs, int64_t entryId,
                           std::string& error);

    /** 版本文件的绝对路径。 */
    static std::filesystem::path AbsolutePath(const std::string& rootAbs,
                                              const std::string& storagePath);

private:
    bool PruneLocked(const std::string& rootAbs, const std::vector<FsVersion>& versions,
                     int maxVersions, int maxAgeDays, std::string& error);

    CDatabase& m_db;
};

} // namespace linas

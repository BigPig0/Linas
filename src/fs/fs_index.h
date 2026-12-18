#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "database.h"

namespace linas {

/** 条目类型。 */
enum class FsKind : int {
    File = 1,
    Dir  = 2,
};
/** 路径键哈希状态（内容 SHA-256 懒计算）。 */
enum class FsHashState : int {
    None     = 0,   // 未计算
    Pending  = 1,   // 计算中
    Complete = 2,   // 完整
};

/** 文件索引条目（fs_entries 一行）。 */
struct FsEntry {
    int64_t     id = 0;
    std::string root;                    // @private | share:<名>
    std::string owner;                   // 仅 @private 有值
    std::string relPath;                 // 正斜杠、无前导 /
    std::string parentPath;              // 父目录相对路径（根目录为空）
    std::string name;                    // 最后一段名字
    int         kind = static_cast<int>(FsKind::File);
    int64_t     size = 0;
    int64_t     mtime = 0;               // unix 秒
    std::string inode;                   // dev:ino（改名识别）
    std::string contentHash;             // SHA-256（懒计算）
    int         hashState = static_cast<int>(FsHashState::None);
    int64_t     version = 0;
    bool        deleted = false;         // 墓碑，供同步识别删除
    int64_t     createdAt = 0;
    int64_t     updatedAt = 0;
    std::string modifiedBy;              // 最近写入方（设备名/web/webdav；扫描保留原值）
};

/**
 * 文件索引（fs_entries）。
 *
 * 路径唯一键使用 `path_hash = SHA1(root|owner|rel_path)`，避免在 MySQL 上
 * 给长 `rel_path` 建唯一索引；`parent_hash` 同样用于目录列举。
 * `id` 在改名/移动后保持不变（改名识别依赖 inode）。
 */
class CFsIndex {
public:
    explicit CFsIndex(CDatabase& db) : m_db(db) {}

    /** 建表与索引（幂等）。 */
    static bool EnsureSchema(CDatabase& db);

    /** 按 (root, owner, relPath) 查找；未找到返回 false。 */
    bool Find(const std::string& root, const std::string& owner,
              const std::string& relPath, FsEntry& out, bool includeDeleted = false);

    /** 按主键查找。 */
    bool GetById(int64_t id, FsEntry& out, bool includeDeleted = true);

    /**
     * 按 inode 查找同根条目（对账时的改名识别）。
     * 空 inode 直接返回 false。
     */
    bool FindByInode(const std::string& root, const std::string& owner,
                     const std::string& inode, FsEntry& out, bool includeDeleted = false);

    /**
     * 插入或更新条目。
     *
     * 以 (root, owner, relPath) 为逻辑键：存在则更新并保留 id/createdAt；
     * 不存在则插入并回填 id。`version` 为 0 时：插入记为 1，更新保持原版本
     * （是否递增由调用方在确认内容变化后显式设置）。
     */
    bool Upsert(FsEntry& entry, std::string& error);

    /** 列出目录直属子项（kind 降序：目录在前；再按名字不区分大小写）。 */
    bool ListChildren(const std::string& root, const std::string& owner,
                      const std::string& parentPath, std::vector<FsEntry>& out,
                      bool includeDeleted = false);

    /** 列出某路径下的所有后代（不含自身）。 */
    bool ListSubtree(const std::string& root, const std::string& owner,
                     const std::string& relPath, std::vector<FsEntry>& out,
                     bool includeDeleted = false);

    /**
     * 索引检索：按名字/相对路径子串匹配（大小写不敏感的 ASCII，中文按字节精确）。
     *
     * @param query      关键字（非空；`%_!` 由内部转义）
     * @param pathPrefix 限定目录（空 = 整根；同时匹配目录自身与后代）
     * @param kind       FsKind（0 = 不限）
     * @param limit/offset 分页（limit <= 0 时按 100 处理）
     * @param total      可选：满足条件的总数
     */
    bool Search(const std::string& root, const std::string& owner,
                const std::string& query, const std::string& pathPrefix,
                int kind, int limit, int offset, std::vector<FsEntry>& out,
                int64_t* total = nullptr);

    /** 标记墓碑（deleted=1，version+1）。 */
    bool MarkDeleted(int64_t id, std::string& error);

    /** 物理删除索引行（仅用于改名覆盖时腾出目标路径）。 */
    bool Remove(int64_t id, std::string& error);

    /** 改名/移动：更新路径相关列（version+1）。 */
    bool UpdatePath(int64_t id, const std::string& newRelPath, std::string& error);

    /** 统计根/用户下的条目数（不含墓碑）。 */
    bool Count(const std::string& root, const std::string& owner,
               int64_t& files, int64_t& dirs, int64_t& bytes);

private:
    CDatabase& m_db;
};

} // namespace linas

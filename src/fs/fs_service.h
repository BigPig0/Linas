#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "database.h"
#include "fs_blocks.h"
#include "fs_index.h"
#include "fs_journal.h"
#include "fs_notify.h"
#include "fs_version.h"
#include "module.h"

namespace linas {

class CApplication;

/** 文件服务配置（[Files] 段）。 */
struct FsConfig {
    std::string filesRoot = "./files";   // 公共空间根（用户网盘恒可写）
    bool        versionQuota = true;     // 版本/回收站是否计入配额
    int         maxVersions = 10;        // 每文件保留版本数
    int         maxVersionAgeDays = 30;  // 版本保留天数
    std::string trashDir = ".linas-trash"; // 回收站目录名（与 [Share] trashDir 共用）
};

/** 收藏 / 最近访问条目（含索引信息；索引缺失时 size/mtime 为 0）。 */
struct FsUserEntry {
    std::string root;
    std::string owner;
    std::string relPath;
    int         kind = static_cast<int>(FsKind::File);
    int64_t     size = 0;
    int64_t     mtime = 0;
    int64_t     version = 0;
    int64_t     markedAt = 0;       // 收藏时间 / 最近访问时间
    std::string contentHash;
};

/**
 * 统一文件服务（CFileService）。
 *
 * 文件系统是内容的事实来源，`fs_entries` / `fs_changes` 是索引与变更日志缓存：
 *   * 新写入一律经本服务（后续 P3.1），保证索引/日志/版本/配额同步更新；
 *   * 旧协议直接写盘后通过 IFileChangeSink 上报，漏报由定期对账兜底；
 *   * 根解析与权限通过 IRootPolicy 注入，避免 `fs ↔ share` 循环依赖。
 *
 * 本类同时是 `fs` 模块（IModule）：`Init` 读取 [Files] 配置、打开数据库并建表。
 */
class CFileService : public IModule, public IFileChangeSink {
public:
    CFileService();
    ~CFileService() override;

    // ---- IModule ----
    const char* Name() const override { return "fs"; }
    bool Init(CApplication& app) override;
    void Stop() override;

    // ---- 生命周期（Init 与单元测试共用） ----
    /** 打开数据库并建立/迁移 fs 表。 */
    bool Open(const DbConfig& config, std::string& error);
    void Close();
    bool IsOpen() const { return m_db.IsOpen(); }

    // ---- 配置与策略 ----
    void SetConfig(const FsConfig& config) { m_config = config; }
    const FsConfig& Config() const { return m_config; }
    /** 注入根/ACL 策略（不取得所有权；传 nullptr 恢复内置默认规则）。 */
    void SetRootPolicy(IRootPolicy* policy) { m_policy = policy; }

    /**
     * 解析根键 → 绝对目录。
     * @param owner @private 的用户名（可由调用方按当前登录用户补齐）
     */
    bool ResolveRoot(const std::string& rootKey, const std::string& owner,
                     std::string& absPath, std::string& error);

    /**
     * 解析根内路径 → 绝对路径（含内部目录拒绝、ACL 与越界检查）。
     * @param forWrite true 时要求父目录真实路径在根内且目标不是符号链接
     */
    bool ResolvePath(const std::string& rootKey, const std::string& owner,
                     const std::string& relPath, std::filesystem::path& absPath,
                     std::string& error, bool forWrite = false);

    /** 列出目录（索引优先；目录未索引/已变化时按磁盘同步）。 */
    bool List(const std::string& rootKey, const std::string& owner,
              const std::string& relPath, std::vector<FsEntry>& out,
              std::string& error);

    /** 单条目详情（索引缺失时按磁盘补录）。 */
    bool Stat(const std::string& rootKey, const std::string& owner,
              const std::string& relPath, FsEntry& out, std::string& error);

    /** 索引统计（文件数/目录数/字节数）。 */
    bool Stats(const std::string& rootKey, const std::string& owner,
               int64_t& files, int64_t& dirs, int64_t& bytes);

    /**
     * 文件检索（索引优先；按名字/相对路径子串匹配）。
     * @param pathPrefix 限定目录（空 = 整根）
     * @param kind       FsKind（0 = 不限）
     */
    bool Search(const std::string& rootKey, const std::string& owner,
                const std::string& query, const std::string& pathPrefix, int kind,
                int limit, int offset, std::vector<FsEntry>& out, int64_t& total,
                std::string& error);

    // ---- 活动（P3.2）----

    /** 条目/目录活动（来自 fs_changes，按 seq 倒序）。 */
    bool Activity(const std::string& rootKey, const std::string& owner,
                  const std::string& relPath, int limit, std::vector<FsChange>& out,
                  std::string& error);

    // ---- 写路径（P3.1） ----
    /** 新建目录（父目录必须存在）。 */
    bool Mkdir(const std::string& rootKey, const std::string& owner,
               const std::string& relPath, FsEntry* out, std::string& error);

    /**
     * 原子写入文件：临时文件 + fsync + rename；覆盖前把旧内容快照到版本目录。
     * @param contentHash 已知的 SHA-256（空则自动计算）
     */
    bool WriteFile(const std::string& rootKey, const std::string& owner,
                   const std::string& relPath, const std::string& data,
                   const std::string& contentHash, FsEntry* out, std::string& error);

    /** 把已落盘的临时文件原子提交到目标路径（分块上传完成时使用）。 */
    bool CommitFile(const std::string& rootKey, const std::string& owner,
                    const std::string& relPath, const std::string& tempPath,
                    const std::string& contentHash, FsEntry* out, std::string& error,
                    const std::string& changeOp = "");

    /**
     * 改名/移动（同根内）。
     * @param overwrite true 时允许覆盖已存在的普通文件（先快照旧内容）
     */
    bool Rename(const std::string& rootKey, const std::string& owner,
                const std::string& fromRelPath, const std::string& toRelPath,
                bool overwrite, FsEntry* out, std::string& error);

    /**
     * 删除文件/目录。
     * @param permanent true = 永久删除（文件先快照版本）；false = 移入回收站
     */
    bool Delete(const std::string& rootKey, const std::string& owner,
                const std::string& relPath, bool permanent, std::string& error);

    /** 列出条目的历史版本。 */
    bool ListVersions(const std::string& rootKey, const std::string& owner,
                      const std::string& relPath, std::vector<FsVersion>& out,
                      std::string& error);

    /**
     * 定位某个历史版本的物理文件（读/下载用）。
     * @param absPath 版本文件绝对路径（位于 `<root>/.linas-versions/...`）
     */
    bool FindVersionFile(const std::string& rootKey, const std::string& owner,
                         const std::string& relPath, int64_t version,
                         std::filesystem::path& absPath, FsVersion& info,
                         std::string& error);

    /**
     * 恢复历史版本到当前路径：复制版本文件 → 统一写路径（当前内容先快照）。
     * @param changeOp 变更日志动作（默认 restore）
     */
    bool RestoreVersion(const std::string& rootKey, const std::string& owner,
                        const std::string& relPath, int64_t version,
                        FsEntry* out, std::string& error);

    /**
     * 扫描已存在的文件/目录树并写入索引与变更日志（离线下载落位后调用）。
     * 已索引且 inode/大小/mtime 未变的条目直接跳过，不重复记日志。
     * @param indexed 可选：返回本次新建/更新的条目数
     * @param system  true = 内部服务调用（跳过 ACL；调用方已完成鉴权）
     */
    bool IndexTree(const std::string& rootKey, const std::string& owner,
                   const std::string& relPath, int64_t* indexed, std::string& error,
                   bool system = false);

    /**
     * 把暂存文件/目录整体搬入根内并索引（离线下载完成时使用）。
     * 目标已存在时失败（调用方负责重名后缀），跨盘退化为复制后删除源。
     */
    bool ImportTree(const std::string& rootKey, const std::string& owner,
                    const std::string& relPath, const std::string& stagingPath,
                    FsEntry* out, std::string& error);

    // ---- IFileChangeSink ----
    void OnFileChanged(const std::string& rootKey, const std::string& owner,
                       const std::string& relPath, const std::string& op,
                       const std::string& source,
                       const std::string& oldRelPath) override;

    // ---- 供上层/对账使用 ----
    CDatabase& Db() { return m_db; }
    CFsIndex& Index() { return m_index; }
    CFsJournal& Journal() { return m_journal; }

    // ---- 块索引（S3 块级同步）----
    /** 保存条目的块清单（先删后插；content_hash 作为复用标记）。 */
    bool StoreBlocks(int64_t entryId, const std::string& contentHash, int blockSize,
                     const std::vector<FsBlock>& blocks, std::string& error);
    /** 读取条目的块清单（blockSize=0 表示尚无块索引）。 */
    bool LoadBlocks(int64_t entryId, int& blockSize, std::vector<FsBlock>& out,
                    std::string& error);
    /** 无块索引时按需计算并落库（懒回填；失败不阻断调用方）。 */
    bool EnsureBlocks(const FsEntry& entry, const std::filesystem::path& absPath,
                      std::string& error);

    // ---- 最近写入方（S4 modifiedBy）----
    /** 注入 actor 提供者（webapi 用当前请求的设备名；测试可注入固定值）。 */
    void SetActorProvider(std::function<std::string()> provider) {
        m_actorProvider = std::move(provider);
    }

    /**
     * 例行维护：清理过期变更日志与失效块索引（同步模块每日调度）。
     * @param journalCutoffTs 早于该时间戳的 fs_changes 行删除
     */
    bool Maintain(int64_t journalCutoffTs, std::string& error);

    /** 同步一个目录的直属子项到索引（供对账复用）。 */
    bool SyncDirectory(const std::string& rootKey, const std::string& owner,
                       const std::string& relPath, std::string& error);

private:
    bool InitSchema(std::string& error);
    std::function<std::string()> m_actorProvider;   // 当前请求写入方（设备名）

    /** 规范化 (根键, 用户名)：share 的 owner 一律置空。 */
    bool NormalizeRootOwner(const std::string& rootKey, const std::string& owner,
                            std::string& outRoot, std::string& outOwner,
                            std::string& error);

    /** 内置默认根解析（未注入 IRootPolicy 时）。 */
    bool ResolveRootFallback(const std::string& rootKey, const std::string& owner,
                             std::string& absPath, std::string& error);

    /** 内部目录/ACL 检查。 */
    bool CheckAccess(const std::string& rootKey, const std::string& owner,
                     const std::string& relPath, bool forWrite, std::string& error);

    /** 补录父目录条目（逐级）。 */
    bool EnsureAncestors(const std::string& rootKey, const std::string& owner,
                         const std::string& absRoot, const std::string& relPath,
                         std::string& error);

    /** 磁盘元信息 → 条目（不含 id/version）。 */
    bool ReadDiskEntry(const std::filesystem::path& absPath, const std::string& relPath,
                       const std::string& rootKey, const std::string& owner,
                       FsEntry& entry);

    /** 追加变更日志（失败只记日志，不影响调用方）。actor 取当前请求上下文。 */
    bool RecordChange(const FsEntry& entry, const std::string& op,
                      const std::string& oldRelPath, const std::string& source,
                      std::string& error);

    /** 覆盖/删除前生成版本快照。 */
    bool SnapshotExisting(const std::string& rootAbs, const FsEntry& entry,
                          const std::filesystem::path& absPath, const std::string& reason,
                          std::string& error);

    /** 把已落盘的目标重新索引并记日志（写/提交成功后）。 */
    bool IndexCommitted(const std::string& rootKey, const std::string& owner,
                        const std::string& rootAbs, const std::string& relPath,
                        const std::string& contentHash, bool existed,
                        FsEntry* out, std::string& error,
                        const std::string& changeOp = "");

    /** 标记某路径及其所有后代为墓碑，并记录日志。 */
    bool TombstoneSubtree(const std::string& root, const std::string& owner,
                          const std::string& relPath, const std::string& op,
                          std::string& error);

    /** 目录改名后同步索引中的后代路径。 */
    bool MoveSubtree(const std::string& root, const std::string& owner,
                     const std::string& fromRelPath, const std::string& toRelPath,
                     std::string& error);

    CDatabase  m_db;
    CFsIndex   m_index{m_db};
    CFsJournal m_journal{m_db};
    CFsVersion m_versions{m_db};
    FsConfig   m_config;
    IRootPolicy* m_policy = nullptr;
};

} // namespace linas

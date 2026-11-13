#include "fs_service.h"

#include <chrono>
#include <ctime>
#include <set>
#include <system_error>

#include "application.h"
#include "config.h"
#include "fs_path.h"
#include "log.h"
#include "module_registry.h"
#include "schema.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

int64_t UnixSeconds(const std::filesystem::path& path) {
    std::error_code ec;
    const auto ftime = fs::last_write_time(path, ec);
    if(ec)
        return 0;
    const auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        ftime - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
    return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::seconds>(
        sctp.time_since_epoch()).count());
}

bool IsDeleteOp(const std::string& op) {
    return op == "delete" || op == "trash" || op == "purge";
}

bool IsMoveOp(const std::string& op) {
    return op == "move" || op == "rename";
}

} // namespace

CFileService::CFileService() = default;

CFileService::~CFileService() {
    Close();
}

bool CFileService::Init(CApplication& app) {
    (void)app;
    m_config.filesRoot = CConfig::Get("Files", "root", m_config.filesRoot);
    m_config.writable = CConfig::GetBool("Files", "writable", m_config.writable);
    m_config.versionQuota =
        CConfig::GetBool("Files", "versionQuota", m_config.versionQuota);
    m_config.maxVersions = CConfig::GetInt("Files", "maxVersions", m_config.maxVersions);
    m_config.maxVersionAgeDays =
        CConfig::GetInt("Files", "maxVersionAgeDays", m_config.maxVersionAgeDays);

    std::string error;
    if(!Open(CApplication::DatabaseConfig(), error)) {
        LINAS_ERROR("文件服务初始化失败: %s", error.c_str());
        return false;
    }
    LINAS_INFO("文件服务已就绪（公共空间 %s，%s）", m_config.filesRoot.c_str(),
               m_config.writable ? "可写" : "只读");
    return true;
}

void CFileService::Stop() {
    Close();
}

bool CFileService::Open(const DbConfig& config, std::string& error) {
    error.clear();
    Close();
    if(!m_db.Open(config)) {
        error = "打开数据库失败";
        return false;
    }
    if(!InitSchema(error)) {
        m_db.Close();
        return false;
    }
    return true;
}

void CFileService::Close() {
    m_db.Close();
}

bool CFileService::InitSchema(std::string& error) {
    std::vector<CSchema::Step> steps = {
        [](CDatabase& db) {
            return CFsIndex::EnsureSchema(db) && CFsJournal::EnsureSchema(db);
        },
    };
    return CSchema::Migrate(m_db, "fs", steps, error);
}

bool CFileService::NormalizeRootOwner(const std::string& rootKey,
                                      const std::string& owner,
                                      std::string& outRoot, std::string& outOwner,
                                      std::string& error) {
    outRoot.clear();
    outOwner.clear();
    std::string parsedOwner;
    if(!CFsPath::ParseRoot(rootKey, outRoot, parsedOwner, error))
        return false;

    if(outRoot == "@private") {
        if(owner.empty()) {
            error = "私人空间缺少用户名";
            return false;
        }
        if(!CFsPath::IsValidOwner(owner)) {
            error = "用户名非法";
            return false;
        }
        outOwner = owner;
    }
    return true;
}

bool CFileService::ResolveRoot(const std::string& rootKey, const std::string& owner,
                               std::string& absPath, std::string& error) {
    std::string root;
    std::string own;
    if(!NormalizeRootOwner(rootKey, owner, root, own, error))
        return false;

    if(m_policy != nullptr) {
        if(!m_policy->ResolveRoot(root, own, absPath, error))
            return false;
    } else if(!ResolveRootFallback(root, own, absPath, error)) {
        return false;
    }

    if(absPath.empty()) {
        error = "根目录为空";
        return false;
    }
    absPath = fs::path(absPath).lexically_normal().string();
    return true;
}

bool CFileService::ResolveRootFallback(const std::string& rootKey, const std::string& owner,
                                       std::string& absPath, std::string& error) {
    error.clear();
    if(rootKey == "@public") {
        absPath = m_config.filesRoot;
        return true;
    }
    if(rootKey == "@private") {
        if(!CFsPath::IsValidOwner(owner)) {
            error = "私人空间用户名非法";
            return false;
        }
        absPath = (fs::path(m_config.filesRoot) / ".users" / owner).string();
        return true;
    }
    error = "未注入共享根策略，无法解析 " + rootKey;
    return false;
}

bool CFileService::CheckAccess(const std::string& rootKey, const std::string& owner,
                               const std::string& relPath, bool forWrite,
                               std::string& error) {
    if(m_policy != nullptr) {
        const bool allowed = forWrite ? m_policy->CanWrite(rootKey, owner, relPath)
                                      : m_policy->CanRead(rootKey, owner, relPath);
        if(!allowed) {
            error = "无权访问该路径";
            return false;
        }
        return true;
    }

    // 内置规则：@public 受 [Files] writable 控制；@private 仅本人（owner 已校验）。
    if(rootKey == "@public" && forWrite && !m_config.writable) {
        error = "公共空间为只读";
        return false;
    }
    return true;
}

bool CFileService::ResolvePath(const std::string& rootKey, const std::string& owner,
                               const std::string& relPath, std::filesystem::path& absPath,
                               std::string& error, bool forWrite) {
    absPath.clear();
    error.clear();

    std::string root;
    std::string own;
    if(!NormalizeRootOwner(rootKey, owner, root, own, error))
        return false;

    std::string rel;
    if(!CFsPath::NormalizeRel(relPath, rel, error))
        return false;
    if(CFsPath::IsInternal(rel)) {
        error = "内部目录不对外可见";
        return false;
    }
    if(!CheckAccess(root, own, rel, forWrite, error))
        return false;

    std::string absRoot;
    if(!ResolveRoot(root, own, absRoot, error))
        return false;

    if(!CFsPath::Join(absRoot, rel, absPath, error))
        return false;

    const bool safe = forWrite ? CFsPath::IsSafeWritePath(absRoot, absPath)
                               : CFsPath::IsPathWithinRoot(absRoot, absPath);
    if(!safe) {
        error = "路径越界（符号链接指向根外或无权限）";
        return false;
    }
    return true;
}

bool CFileService::ReadDiskEntry(const std::filesystem::path& absPath,
                                 const std::string& relPath,
                                 const std::string& rootKey, const std::string& owner,
                                 FsEntry& entry) {
    std::error_code ec;
    const fs::file_status status = fs::status(absPath, ec);
    if(ec || !fs::exists(status))
        return false;

    entry = FsEntry();
    entry.root = rootKey;
    entry.owner = owner;
    entry.relPath = relPath;
    entry.parentPath = CFsPath::ParentOf(relPath);
    entry.name = CFsPath::NameOf(relPath);
    entry.kind = static_cast<int>(fs::is_directory(status) ? FsKind::Dir : FsKind::File);
    entry.mtime = UnixSeconds(absPath);
    entry.inode = CFsPath::InodeOf(absPath);

    if(entry.kind == static_cast<int>(FsKind::File)) {
        const auto size = fs::file_size(absPath, ec);
        entry.size = ec ? 0 : static_cast<int64_t>(size);
    }
    return true;
}

bool CFileService::RecordChange(const FsEntry& entry, const std::string& op,
                                const std::string& oldRelPath, const std::string& source,
                                const std::string& deviceId, std::string& error) {
    FsChange change;
    change.root = entry.root;
    change.owner = entry.owner;
    change.relPath = entry.relPath;
    change.oldRelPath = oldRelPath;
    change.entryId = entry.id;
    change.op = op;
    change.version = entry.version;
    change.size = entry.size;
    change.contentHash = entry.contentHash;
    change.source = source.empty() ? "api" : source;
    change.deviceId = deviceId;
    if(!m_journal.Append(change, error)) {
        LINAS_WARN("文件变更日志写入失败（%s %s）: %s", op.c_str(),
                   entry.relPath.c_str(), error.c_str());
        return false;
    }
    return true;
}

bool CFileService::EnsureAncestors(const std::string& rootKey, const std::string& owner,
                                   const std::string& absRoot, const std::string& relPath,
                                   std::string& error) {
    const std::vector<std::string> parts = CFsPath::Split(relPath);
    if(parts.size() <= 1)
        return true;

    std::string current;
    for(size_t i = 0; i + 1 < parts.size(); ++i) {
        if(i > 0)
            current.push_back('/');
        current += parts[i];

        FsEntry existing;
        if(m_index.Find(rootKey, owner, current, existing, false))
            continue;

        fs::path absPath;
        if(!CFsPath::Join(absRoot, current, absPath, error))
            return false;

        FsEntry entry;
        if(!ReadDiskEntry(absPath, current, rootKey, owner, entry))
            return false;               // 中间目录不存在（调用方随后会报错）
        entry.version = 1;
        if(!m_index.Upsert(entry, error))
            return false;
        RecordChange(entry, "create", "", "scan", "", error);
    }
    return true;
}

bool CFileService::SyncDirectory(const std::string& rootKey, const std::string& owner,
                                 const std::string& relPath, std::string& error) {
    error.clear();

    std::string root;
    std::string own;
    if(!NormalizeRootOwner(rootKey, owner, root, own, error))
        return false;

    std::string rel;
    if(!CFsPath::NormalizeRel(relPath, rel, error))
        return false;

    std::string absRoot;
    if(!ResolveRoot(root, own, absRoot, error))
        return false;

    fs::path dir;
    if(!CFsPath::Join(absRoot, rel, dir, error))
        return false;

    std::error_code ec;
    fs::directory_iterator it(dir, ec);
    if(ec) {
        error = "读取目录失败: " + ec.message();
        return false;
    }

    std::set<std::string> seen;
    for(fs::directory_iterator end; it != end; it.increment(ec)) {
        if(ec) {
            error = "遍历目录失败: " + ec.message();
            return false;
        }
        const std::string name = it->path().filename().string();
        if(CFsPath::IsInternalName(name))
            continue;                   // 内部目录永不进索引
        seen.insert(name);

        const std::string childRel = rel.empty() ? name : (rel + "/" + name);
        FsEntry disk;
        if(!ReadDiskEntry(it->path(), childRel, root, own, disk))
            continue;

        FsEntry existing;
        if(!m_index.Find(root, own, childRel, existing, true)) {
            disk.version = 1;
            if(!m_index.Upsert(disk, error))
                return false;
            RecordChange(disk, "create", "", "scan", "", error);
            continue;
        }

        const bool changed = existing.deleted || existing.kind != disk.kind
                             || existing.size != disk.size || existing.mtime != disk.mtime;
        if(!changed)
            continue;

        disk.id = existing.id;
        disk.createdAt = existing.createdAt;
        disk.contentHash = existing.contentHash;
        disk.hashState = existing.hashState;
        disk.version = existing.version + 1;
        if(!m_index.Upsert(disk, error))
            return false;
        RecordChange(disk, existing.deleted ? "restore" : "update", "", "scan", "", error);
    }

    // 索引里有、磁盘上已不存在的直属子项 → 墓碑（供同步端识别删除）
    std::vector<FsEntry> indexed;
    if(!m_index.ListChildren(root, own, rel, indexed, false)) {
        error = "读取目录索引失败";
        return false;
    }
    for(FsEntry& entry : indexed) {
        if(CFsPath::IsInternalName(entry.name) || seen.count(entry.name) != 0)
            continue;
        if(!m_index.MarkDeleted(entry.id, error))
            return false;
        entry.deleted = true;
        entry.version += 1;
        RecordChange(entry, "delete", "", "scan", "", error);
    }
    return true;
}

bool CFileService::List(const std::string& rootKey, const std::string& owner,
                        const std::string& relPath, std::vector<FsEntry>& out,
                        std::string& error) {
    out.clear();
    if(!m_db.IsOpen()) {
        error = "文件服务未打开";
        return false;
    }

    std::string root;
    std::string own;
    if(!NormalizeRootOwner(rootKey, owner, root, own, error))
        return false;

    std::string rel;
    if(!CFsPath::NormalizeRel(relPath, rel, error))
        return false;
    if(CFsPath::IsInternal(rel)) {
        error = "内部目录不对外可见";
        return false;
    }
    if(!CheckAccess(root, own, rel, false, error))
        return false;

    fs::path absPath;
    if(!ResolvePath(root, own, rel, absPath, error, false))
        return false;

    std::error_code ec;
    if(!fs::is_directory(absPath, ec)) {
        error = "目录不存在";
        return false;
    }

    if(!SyncDirectory(root, own, rel, error))
        return false;

    if(!m_index.ListChildren(root, own, rel, out, false)) {
        error = "读取目录索引失败";
        return false;
    }
    return true;
}

bool CFileService::Stat(const std::string& rootKey, const std::string& owner,
                        const std::string& relPath, FsEntry& out, std::string& error) {
    out = FsEntry();
    if(!m_db.IsOpen()) {
        error = "文件服务未打开";
        return false;
    }

    std::string root;
    std::string own;
    if(!NormalizeRootOwner(rootKey, owner, root, own, error))
        return false;

    std::string rel;
    if(!CFsPath::NormalizeRel(relPath, rel, error))
        return false;
    if(CFsPath::IsInternal(rel)) {
        error = "内部目录不对外可见";
        return false;
    }
    if(!CheckAccess(root, own, rel, false, error))
        return false;

    fs::path absPath;
    if(!ResolvePath(root, own, rel, absPath, error, false))
        return false;

    if(m_index.Find(root, own, rel, out, false))
        return true;

    std::string absRoot;
    if(!ResolveRoot(root, own, absRoot, error))
        return false;
    if(!EnsureAncestors(root, own, absRoot, rel, error))
        return false;

    FsEntry entry;
    if(!ReadDiskEntry(absPath, rel, root, own, entry)) {
        error = "路径不存在";
        return false;
    }
    entry.version = 1;
    if(!m_index.Upsert(entry, error))
        return false;
    RecordChange(entry, "create", "", "scan", "", error);
    out = entry;
    return true;
}

bool CFileService::Stats(const std::string& rootKey, const std::string& owner,
                         int64_t& files, int64_t& dirs, int64_t& bytes) {
    files = dirs = bytes = 0;
    std::string error;
    std::string root;
    std::string own;
    if(!NormalizeRootOwner(rootKey, owner, root, own, error))
        return false;
    return m_index.Count(root, own, files, dirs, bytes);
}

void CFileService::OnFileChanged(const std::string& rootKey, const std::string& owner,
                                 const std::string& relPath, const std::string& op,
                                 const std::string& source, const std::string& oldRelPath) {
    if(!m_db.IsOpen())
        return;

    std::string error;
    std::string root;
    std::string own;
    if(!NormalizeRootOwner(rootKey, owner, root, own, error)) {
        LINAS_WARN("文件变更上报被忽略（%s）: %s", rootKey.c_str(), error.c_str());
        return;
    }

    std::string rel;
    if(!CFsPath::NormalizeRel(relPath, rel, error) || CFsPath::IsInternal(rel))
        return;

    if(IsDeleteOp(op)) {
        FsEntry entry;
        if(!m_index.Find(root, own, rel, entry, false))
            return;
        if(!m_index.MarkDeleted(entry.id, error)) {
            LINAS_WARN("标记删除失败 %s: %s", rel.c_str(), error.c_str());
            return;
        }
        entry.deleted = true;
        entry.version += 1;
        RecordChange(entry, op, "", source, "", error);
        return;
    }

    std::string absRoot;
    if(!ResolveRoot(root, own, absRoot, error))
        return;
    EnsureAncestors(root, own, absRoot, rel, error);

    fs::path absPath;
    if(!CFsPath::Join(absRoot, rel, absPath, error))
        return;

    FsEntry disk;
    if(!ReadDiskEntry(absPath, rel, root, own, disk))
        return;                         // 文件已被移走/删除，交由对账处理

    FsEntry existing;
    std::string oldRel;
    if(IsMoveOp(op) && !oldRelPath.empty()
       && CFsPath::NormalizeRel(oldRelPath, oldRel, error)
       && m_index.Find(root, own, oldRel, existing, true)) {
        disk.id = existing.id;
        disk.createdAt = existing.createdAt;
        disk.contentHash = existing.contentHash;
        disk.hashState = existing.hashState;
        disk.version = existing.version + 1;
        if(!m_index.Upsert(disk, error)) {
            LINAS_WARN("移动索引更新失败 %s: %s", rel.c_str(), error.c_str());
            return;
        }
        RecordChange(disk, op, oldRel, source, "", error);
        return;
    }

    if(m_index.Find(root, own, rel, existing, true)) {
        const bool changed = existing.deleted || existing.kind != disk.kind
                             || existing.size != disk.size || existing.mtime != disk.mtime;
        disk.id = existing.id;
        disk.createdAt = existing.createdAt;
        disk.contentHash = existing.contentHash;
        disk.hashState = existing.hashState;
        disk.version = changed ? existing.version + 1 : existing.version;
        if(!m_index.Upsert(disk, error)) {
            LINAS_WARN("文件索引更新失败 %s: %s", rel.c_str(), error.c_str());
            return;
        }
        if(changed)
            RecordChange(disk, existing.deleted ? "restore" : "update", "", source, "", error);
        return;
    }

    disk.version = 1;
    if(!m_index.Upsert(disk, error)) {
        LINAS_WARN("文件索引新增失败 %s: %s", rel.c_str(), error.c_str());
        return;
    }
    RecordChange(disk, "create", "", source, "", error);
}

LINAS_REGISTER_MODULE("fs", CFileService);

} // namespace linas

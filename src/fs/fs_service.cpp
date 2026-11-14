#include "fs_service.h"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <set>
#include <system_error>

#ifndef _WIN32
#include <unistd.h>
#else
#include <io.h>
#endif

#include <cJSON.h>

#include "application.h"
#include "config.h"
#include "event_bus.h"
#include "fs_path.h"
#include "fs_trash.h"
#include "log.h"
#include "module_registry.h"
#include "random.h"
#include "schema.h"
#include "sha1.h"
#include "sha256.h"
#include "sql.h"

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

std::string SqlEscape(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for(char c : value) {
        if(c == '\'')
            out += "''";
        else
            out.push_back(c);
    }
    return out;
}

/** 收藏/最近的唯一键：SHA1(user|root|owner|rel_path)。 */
std::string UserPathHash(const std::string& user, const std::string& root,
                         const std::string& owner, const std::string& relPath) {
    const std::string key = user + "|" + root + "|" + owner + "|" + relPath;
    return crypto::SHA1::ComputeHex(reinterpret_cast<const uint8_t*>(key.data()),
                                    key.size());
}

/** 写临时文件并刷盘（原子 rename 前必须落盘）。 */
bool WriteAndSync(const std::filesystem::path& path, const std::string& data,
                  std::string& error) {
    std::FILE* file = std::fopen(path.string().c_str(), "wb");
    if(file == nullptr) {
        error = "创建临时文件失败";
        return false;
    }
    bool ok = true;
    if(!data.empty() && std::fwrite(data.data(), 1, data.size(), file) != data.size()) {
        error = "写入临时文件失败";
        ok = false;
    }
    if(ok && std::fflush(file) != 0) {
        error = "刷新临时文件失败";
        ok = false;
    }
#ifdef _WIN32
    if(ok && _commit(_fileno(file)) != 0) {
        error = "临时文件落盘失败";
        ok = false;
    }
#else
    if(ok && ::fsync(::fileno(file)) != 0) {
        error = "临时文件落盘失败";
        ok = false;
    }
#endif
    if(std::fclose(file) != 0 && ok) {
        error = "关闭临时文件失败";
        ok = false;
    }
    return ok;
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
    // 回收站目录与共享侧共用同一个配置键，便于两个模块看到同一批批次
    m_config.trashDir = CConfig::Get("Files", "trashDir",
                                     CConfig::Get("Share", "trashDir", m_config.trashDir));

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
        [](CDatabase& db) { return CFsVersion::EnsureSchema(db); },   // v2：版本快照
        [](CDatabase& db) {                                           // v3：收藏/最近
            const SqlDialect sql(db.Backend());
            const std::string autoPk = sql.AutoIncrementPk();
            if(!db.Execute(
                   "CREATE TABLE IF NOT EXISTS fs_favorites ("
                   "  id         " + autoPk + ","
                   "  user       VARCHAR(128) NOT NULL,"
                   "  root       VARCHAR(32)  NOT NULL,"
                   "  owner      VARCHAR(128) NOT NULL DEFAULT '',"
                   "  rel_path   VARCHAR(2048) NOT NULL,"
                   "  path_hash  CHAR(40)     NOT NULL,"
                   "  created_at BIGINT       NOT NULL DEFAULT 0"
                   ");"))
                return false;
            if(!db.Execute(
                   "CREATE TABLE IF NOT EXISTS fs_recent ("
                   "  id          " + autoPk + ","
                   "  user        VARCHAR(128) NOT NULL,"
                   "  root        VARCHAR(32)  NOT NULL,"
                   "  owner       VARCHAR(128) NOT NULL DEFAULT '',"
                   "  rel_path    VARCHAR(2048) NOT NULL,"
                   "  path_hash   CHAR(40)     NOT NULL,"
                   "  accessed_at BIGINT       NOT NULL DEFAULT 0"
                   ");"))
                return false;
            return EnsureIndex(db, "idx_fs_favorites_user", "fs_favorites",
                               "user,path_hash")
                   && EnsureIndex(db, "idx_fs_recent_user", "fs_recent",
                                  "user,path_hash");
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
    // 进程内事件：同步客户端 WS 推送 / Web 实时刷新
    cJSON* event = cJSON_CreateObject();
    if(event != nullptr) {
        cJSON_AddNumberToObject(event, "seq", static_cast<double>(change.seq));
        cJSON_AddStringToObject(event, "root", change.root.c_str());
        cJSON_AddStringToObject(event, "owner", change.owner.c_str());
        cJSON_AddStringToObject(event, "path", change.relPath.c_str());
        if(!change.oldRelPath.empty())
            cJSON_AddStringToObject(event, "oldPath", change.oldRelPath.c_str());
        cJSON_AddStringToObject(event, "op", change.op.c_str());
        cJSON_AddNumberToObject(event, "version", static_cast<double>(change.version));
        cJSON_AddNumberToObject(event, "size", static_cast<double>(change.size));
        cJSON_AddStringToObject(event, "hash", change.contentHash.c_str());
        cJSON_AddStringToObject(event, "source", change.source.c_str());
        cJSON_AddStringToObject(event, "deviceId", change.deviceId.c_str());
        cJSON_AddNumberToObject(event, "ts", static_cast<double>(std::time(nullptr)));
        char* text = cJSON_PrintUnformatted(event);
        if(text != nullptr) {
            CEventBus::Instance().Publish("fs.change", text);
            cJSON_free(text);
        }
        cJSON_Delete(event);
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

bool CFileService::Search(const std::string& rootKey, const std::string& owner,
                          const std::string& query, const std::string& pathPrefix,
                          int kind, int limit, int offset, std::vector<FsEntry>& out,
                          int64_t& total, std::string& error) {
    out.clear();
    total = 0;

    std::string root;
    std::string own;
    if(!NormalizeRootOwner(rootKey, owner, root, own, error))
        return false;

    std::string keyword;
    for(char c : query) {
        if(c == '\r' || c == '\n' || c == '\t')
            keyword.push_back(' ');
        else
            keyword.push_back(c);
    }
    // 去掉首尾空白（按字节即可，不影响多字节字符）
    while(!keyword.empty() && keyword.front() == ' ')
        keyword.erase(keyword.begin());
    while(!keyword.empty() && keyword.back() == ' ')
        keyword.pop_back();
    if(keyword.empty()) {
        error = "关键字不能为空";
        return false;
    }
    if(keyword.size() > 256)
        keyword.resize(256);

    std::string prefix;
    if(!CFsPath::NormalizeRel(pathPrefix, prefix, error))
        return false;
    if(!prefix.empty() && CFsPath::IsInternal(prefix)) {
        error = "内部目录不对外可见";
        return false;
    }
    if(m_policy != nullptr && !m_policy->CanRead(root, own, prefix)) {
        error = "无权访问该路径";
        return false;
    }

    if(limit <= 0)
        limit = 100;
    if(limit > 200)
        limit = 200;
    if(offset < 0)
        offset = 0;

    if(!m_index.Search(root, own, keyword, prefix, kind, limit, offset, out, &total)) {
        error = "检索失败";
        return false;
    }
    return true;
}

bool CFileService::SnapshotExisting(const std::string& rootAbs, const FsEntry& entry,
                                    const std::filesystem::path& absPath,
                                    const std::string& reason, std::string& error) {
    if(entry.id <= 0 || entry.version <= 0)
        return true;
    return m_versions.Snapshot(rootAbs, entry, absPath, reason, "api",
                               m_config.maxVersions, m_config.maxVersionAgeDays, error);
}

bool CFileService::IndexCommitted(const std::string& rootKey, const std::string& owner,
                                  const std::string& rootAbs, const std::string& relPath,
                                  const std::string& contentHash, bool existed,
                                  FsEntry* out, std::string& error,
                                  const std::string& changeOp) {
    fs::path absPath;
    if(!CFsPath::Join(rootAbs, relPath, absPath, error))
        return false;

    FsEntry existing;
    const bool found = m_index.Find(rootKey, owner, relPath, existing, true);

    FsEntry disk;
    if(!ReadDiskEntry(absPath, relPath, rootKey, owner, disk)) {
        error = "读取写入结果失败";
        return false;
    }

    if(found) {
        disk.id = existing.id;
        disk.createdAt = existing.createdAt;
        disk.version = existing.version + 1;
    } else {
        disk.version = 1;
    }
    disk.contentHash = contentHash;
    disk.hashState = contentHash.empty() ? static_cast<int>(FsHashState::None)
                                         : static_cast<int>(FsHashState::Complete);

    if(!m_index.Upsert(disk, error))
        return false;

    std::string op;
    if(!changeOp.empty()) {
        op = changeOp;
    } else if(found) {
        op = existing.deleted ? "restore" : "update";
    } else {
        op = "create";
    }
    (void)existed;
    RecordChange(disk, op, "", "api", "", error);
    if(out != nullptr)
        *out = disk;
    return true;
}

bool CFileService::Mkdir(const std::string& rootKey, const std::string& owner,
                         const std::string& relPath, FsEntry* out, std::string& error) {
    std::string root;
    std::string own;
    if(!NormalizeRootOwner(rootKey, owner, root, own, error))
        return false;

    std::string rel;
    if(!CFsPath::NormalizeRel(relPath, rel, error))
        return false;
    if(rel.empty()) {
        error = "目标是根目录";
        return false;
    }

    fs::path absPath;
    if(!ResolvePath(root, own, rel, absPath, error, true))
        return false;

    std::error_code ec;
    if(fs::exists(absPath, ec)) {
        error = "目标已存在";
        return false;
    }
    if(!fs::is_directory(absPath.parent_path(), ec)) {
        error = "父目录不存在";
        return false;
    }

    std::string absRoot;
    if(!ResolveRoot(root, own, absRoot, error))
        return false;
    if(!EnsureAncestors(root, own, absRoot, rel, error))
        return false;

    if(!fs::create_directory(absPath, ec)) {
        error = "创建目录失败: " + ec.message();
        return false;
    }
    return IndexCommitted(root, own, absRoot, rel, "", false, out, error);
}

bool CFileService::WriteFile(const std::string& rootKey, const std::string& owner,
                             const std::string& relPath, const std::string& data,
                             const std::string& contentHash, FsEntry* out,
                             std::string& error) {
    std::string root;
    std::string own;
    if(!NormalizeRootOwner(rootKey, owner, root, own, error))
        return false;

    std::string rel;
    if(!CFsPath::NormalizeRel(relPath, rel, error))
        return false;
    if(rel.empty()) {
        error = "目标是根目录";
        return false;
    }

    fs::path absPath;
    if(!ResolvePath(root, own, rel, absPath, error, true))
        return false;

    std::error_code ec;
    if(fs::is_directory(absPath, ec)) {
        error = "目标是目录";
        return false;
    }
    if(!fs::is_directory(absPath.parent_path(), ec)) {
        error = "父目录不存在";
        return false;
    }

    std::string absRoot;
    if(!ResolveRoot(root, own, absRoot, error))
        return false;
    if(!EnsureAncestors(root, own, absRoot, rel, error))
        return false;

    FsEntry existing;
    const bool found = m_index.Find(root, own, rel, existing, true);
    if(found && fs::is_regular_file(absPath, ec)) {
        if(!SnapshotExisting(absRoot, existing, absPath, "overwrite", error))
            return false;
    }

    const fs::path tempDir = fs::path(absRoot) / ".linas-tmp";
    fs::create_directories(tempDir, ec);
    if(ec) {
        error = "创建写入暂存目录失败: " + ec.message();
        return false;
    }
    const fs::path temp = tempDir / ("w-" + CryptoRandomHex(16));
    if(!WriteAndSync(temp, data, error)) {
        fs::remove(temp, ec);
        return false;
    }

    fs::rename(temp, absPath, ec);
    if(ec) {
        // Windows 上 rename 不覆盖已存在文件；版本已快照，先删后改名
        ec.clear();
        fs::remove(absPath, ec);
        ec.clear();
        fs::rename(temp, absPath, ec);
        if(ec) {
            fs::remove(temp, ec);
            error = "写入目标失败: " + ec.message();
            return false;
        }
    }

    std::string hash = contentHash;
    if(hash.empty())
        hash = crypto::SHA256::ComputeHex(reinterpret_cast<const uint8_t*>(data.data()),
                                          data.size());
    return IndexCommitted(root, own, absRoot, rel, hash, found, out, error);
}

bool CFileService::CommitFile(const std::string& rootKey, const std::string& owner,
                              const std::string& relPath, const std::string& tempPath,
                              const std::string& contentHash, FsEntry* out,
                              std::string& error, const std::string& changeOp) {
    std::string root;
    std::string own;
    if(!NormalizeRootOwner(rootKey, owner, root, own, error))
        return false;

    std::string rel;
    if(!CFsPath::NormalizeRel(relPath, rel, error))
        return false;
    if(rel.empty()) {
        error = "目标是根目录";
        return false;
    }

    const fs::path temp(tempPath);
    std::error_code ec;
    if(temp.empty() || !fs::is_regular_file(temp, ec)) {
        error = "临时文件不存在";
        return false;
    }

    fs::path absPath;
    if(!ResolvePath(root, own, rel, absPath, error, true))
        return false;
    if(fs::is_directory(absPath, ec)) {
        error = "目标是目录";
        return false;
    }
    if(!fs::is_directory(absPath.parent_path(), ec)) {
        error = "父目录不存在";
        return false;
    }

    std::string absRoot;
    if(!ResolveRoot(root, own, absRoot, error))
        return false;
    if(!EnsureAncestors(root, own, absRoot, rel, error))
        return false;

    FsEntry existing;
    const bool found = m_index.Find(root, own, rel, existing, true);
    if(found && fs::is_regular_file(absPath, ec)) {
        if(!SnapshotExisting(absRoot, existing, absPath, "overwrite", error))
            return false;
    }

    fs::rename(temp, absPath, ec);
    if(ec) {
        ec.clear();
        fs::copy_file(temp, absPath, fs::copy_options::overwrite_existing, ec);
        if(ec) {
            error = "提交临时文件失败: " + ec.message();
            return false;
        }
        fs::remove(temp, ec);
    }

    std::string hash = contentHash;
    if(hash.empty())
        hash = crypto::SHA256::FileHex(absPath.string().c_str());
    return IndexCommitted(root, own, absRoot, rel, hash, found, out, error, changeOp);
}

bool CFileService::MoveSubtree(const std::string& root, const std::string& owner,
                               const std::string& fromRelPath,
                               const std::string& toRelPath, std::string& error) {
    std::vector<FsEntry> children;
    if(!m_index.ListSubtree(root, owner, fromRelPath, children, false))
        return false;

    const std::string prefix = fromRelPath + "/";
    for(const FsEntry& child : children) {
        if(child.relPath.rfind(prefix, 0) != 0)
            continue;
        FsEntry moved = child;
        moved.relPath = toRelPath + child.relPath.substr(fromRelPath.size());
        moved.parentPath = CFsPath::ParentOf(moved.relPath);
        moved.name = CFsPath::NameOf(moved.relPath);
        moved.version = child.version + 1;
        if(!m_index.Upsert(moved, error))
            return false;
        RecordChange(moved, "move", child.relPath, "api", "", error);
    }
    return true;
}

bool CFileService::Rename(const std::string& rootKey, const std::string& owner,
                          const std::string& fromRelPath, const std::string& toRelPath,
                          bool overwrite, FsEntry* out, std::string& error) {
    std::string root;
    std::string own;
    if(!NormalizeRootOwner(rootKey, owner, root, own, error))
        return false;

    std::string fromRel;
    std::string toRel;
    if(!CFsPath::NormalizeRel(fromRelPath, fromRel, error)
       || !CFsPath::NormalizeRel(toRelPath, toRel, error))
        return false;
    if(fromRel.empty() || toRel.empty()) {
        error = "不能改名根目录";
        return false;
    }
    if(fromRel == toRel) {
        FsEntry same;
        if(!Stat(root, own, toRel, same, error))
            return false;
        if(out != nullptr)
            *out = same;
        return true;
    }
    if(toRel.rfind(fromRel + "/", 0) == 0) {
        error = "不能移动到自身的子目录";
        return false;
    }

    fs::path fromAbs;
    fs::path toAbs;
    if(!ResolvePath(root, own, fromRel, fromAbs, error, false))
        return false;
    if(!ResolvePath(root, own, toRel, toAbs, error, true))
        return false;

    std::error_code ec;
    if(!fs::exists(fromAbs, ec)) {
        error = "源路径不存在";
        return false;
    }
    if(!fs::is_directory(toAbs.parent_path(), ec)) {
        error = "目标父目录不存在";
        return false;
    }

    std::string absRoot;
    if(!ResolveRoot(root, own, absRoot, error))
        return false;

    FsEntry destEntry;
    const bool destIndexed = m_index.Find(root, own, toRel, destEntry, true);
    FsEntry fromEntry;
    const bool fromIndexed = m_index.Find(root, own, fromRel, fromEntry, true);
    if(fs::exists(toAbs, ec)) {
        if(!overwrite) {
            error = "目标已存在";
            return false;
        }
        if(!fs::is_regular_file(fromAbs, ec) || !fs::is_regular_file(toAbs, ec)) {
            error = "只能覆盖普通文件";
            return false;
        }
        if(destIndexed) {
            // 目标条目随后会被移出索引，版本快照改挂在保留的源条目 id 下，
            // 这样 ListVersions(目标路径) 能看到被覆盖的旧内容。
            FsEntry snapshot = destEntry;
            if(fromIndexed) {
                snapshot.id = fromEntry.id;
                snapshot.version = fromEntry.version;
            }
            if(!SnapshotExisting(absRoot, snapshot, toAbs, "overwrite", error))
                return false;
        }
        fs::remove(toAbs, ec);
        if(ec) {
            error = "删除目标失败: " + ec.message();
            return false;
        }
    }
    // 目标路径若有旧索引（含墓碑），先腾出唯一键，避免改名后 hash 冲突
    if(destIndexed && !m_index.Remove(destEntry.id, error))
        return false;

    fs::rename(fromAbs, toAbs, ec);
    if(ec) {
        error = "改名失败: " + ec.message();
        return false;
    }

    if(!fromIndexed)
        return IndexCommitted(root, own, absRoot, toRel, "", false, out, error);

    FsEntry disk;
    if(!ReadDiskEntry(toAbs, toRel, root, own, disk)) {
        error = "读取改名结果失败";
        return false;
    }
    disk.id = fromEntry.id;
    disk.createdAt = fromEntry.createdAt;
    disk.contentHash = fromEntry.contentHash;
    disk.hashState = fromEntry.hashState;
    disk.version = fromEntry.version + 1;
    if(!m_index.Upsert(disk, error))
        return false;
    RecordChange(disk, "rename", fromRel, "api", "", error);

    if(fromEntry.kind == static_cast<int>(FsKind::Dir)
       && !MoveSubtree(root, own, fromRel, toRel, error))
        return false;

    if(out != nullptr)
        *out = disk;
    return true;
}

bool CFileService::TombstoneSubtree(const std::string& root, const std::string& owner,
                                    const std::string& relPath, const std::string& op,
                                    std::string& error) {
    FsEntry self;
    if(!m_index.Find(root, owner, relPath, self, false))
        return true;

    std::vector<FsEntry> descendants;
    m_index.ListSubtree(root, owner, relPath, descendants, false);

    std::vector<FsEntry> all;
    all.reserve(descendants.size() + 1);
    all.push_back(self);
    for(const auto& child : descendants)
        all.push_back(child);

    for(FsEntry& entry : all) {
        if(!m_index.MarkDeleted(entry.id, error))
            return false;
        entry.deleted = true;
        entry.version += 1;
        RecordChange(entry, op, "", "api", "", error);
    }
    return true;
}

bool CFileService::Delete(const std::string& rootKey, const std::string& owner,
                          const std::string& relPath, bool permanent,
                          std::string& error) {
    std::string root;
    std::string own;
    if(!NormalizeRootOwner(rootKey, owner, root, own, error))
        return false;

    std::string rel;
    if(!CFsPath::NormalizeRel(relPath, rel, error))
        return false;
    if(rel.empty()) {
        error = "不能删除根目录";
        return false;
    }

    fs::path absPath;
    if(!ResolvePath(root, own, rel, absPath, error, false))
        return false;

    std::error_code ec;
    if(!fs::exists(absPath, ec)) {
        error = "路径不存在";
        return false;
    }

    FsEntry entry;
    if(!m_index.Find(root, own, rel, entry, false)) {
        if(!Stat(root, own, rel, entry, error))
            return false;
    }

    std::string absRoot;
    if(!ResolveRoot(root, own, absRoot, error))
        return false;

    if(permanent) {
        if(entry.kind == static_cast<int>(FsKind::File)) {
            if(!SnapshotExisting(absRoot, entry, absPath, "purge", error))
                return false;
        } else {
            std::vector<FsEntry> descendants;
            if(m_index.ListSubtree(root, own, rel, descendants, false)) {
                for(const auto& child : descendants) {
                    if(child.kind != static_cast<int>(FsKind::File))
                        continue;
                    fs::path childAbs;
                    if(!CFsPath::Join(absRoot, child.relPath, childAbs, error))
                        return false;
                    if(!SnapshotExisting(absRoot, child, childAbs, "purge", error))
                        return false;
                }
            }
        }
        fs::remove_all(absPath, ec);
        if(ec) {
            error = "删除失败: " + ec.message();
            return false;
        }
    } else {
        std::string batchId;
        if(!CFsTrash::MoveToTrash(absRoot, rel, m_config.trashDir, batchId, error))
            return false;
    }

    return TombstoneSubtree(root, own, rel, permanent ? "purge" : "trash", error);
}

bool CFileService::ListVersions(const std::string& rootKey, const std::string& owner,
                                const std::string& relPath, std::vector<FsVersion>& out,
                                std::string& error) {
    out.clear();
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

    FsEntry entry;
    if(!m_index.Find(root, own, rel, entry, false)
       && !m_index.Find(root, own, rel, entry, true)) {
        if(!Stat(root, own, rel, entry, error))
            return false;
    }
    if(!m_versions.List(entry.id, out)) {
        error = "读取版本列表失败";
        return false;
    }
    return true;
}

bool CFileService::FindVersionFile(const std::string& rootKey, const std::string& owner,
                                   const std::string& relPath, int64_t version,
                                   std::filesystem::path& absPath, FsVersion& info,
                                   std::string& error) {
    absPath.clear();
    info = FsVersion();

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

    std::filesystem::path target;
    if(!ResolvePath(root, own, rel, target, error, false))
        return false;

    FsEntry entry;
    if(!m_index.Find(root, own, rel, entry, false)
       && !m_index.Find(root, own, rel, entry, true)) {
        if(!Stat(root, own, rel, entry, error))
            return false;
    }

    std::vector<FsVersion> versions;
    if(!m_versions.List(entry.id, versions)) {
        error = "读取版本列表失败";
        return false;
    }
    const FsVersion* found = nullptr;
    for(const auto& item : versions) {
        if(item.version == version) {
            found = &item;
            break;
        }
    }
    if(found == nullptr) {
        error = "版本不存在";
        return false;
    }

    std::string absRoot;
    if(!ResolveRoot(root, own, absRoot, error))
        return false;
    absPath = CFsVersion::AbsolutePath(absRoot, found->storagePath);

    std::error_code ec;
    if(!std::filesystem::is_regular_file(absPath, ec)) {
        error = "版本文件缺失";
        return false;
    }
    info = *found;
    return true;
}

bool CFileService::RestoreVersion(const std::string& rootKey, const std::string& owner,
                                  const std::string& relPath, int64_t version,
                                  FsEntry* out, std::string& error) {
    std::filesystem::path source;
    FsVersion info;
    if(!FindVersionFile(rootKey, owner, relPath, version, source, info, error))
        return false;

    std::string root;
    std::string own;
    if(!NormalizeRootOwner(rootKey, owner, root, own, error))
        return false;

    std::string rel;
    if(!CFsPath::NormalizeRel(relPath, rel, error))
        return false;

    std::filesystem::path target;
    if(!ResolvePath(root, own, rel, target, error, true))
        return false;

    std::string absRoot;
    if(!ResolveRoot(root, own, absRoot, error))
        return false;

    std::error_code ec;
    const std::filesystem::path tempDir = std::filesystem::path(absRoot) / ".linas-tmp";
    std::filesystem::create_directories(tempDir, ec);
    if(ec) {
        error = "创建写入暂存目录失败: " + ec.message();
        return false;
    }
    const std::filesystem::path temp = tempDir / ("r-" + CryptoRandomHex(16));
    std::filesystem::copy_file(source, temp, std::filesystem::copy_options::overwrite_existing,
                               ec);
    if(ec) {
        error = "复制版本文件失败: " + ec.message();
        return false;
    }

    const bool ok = CommitFile(rootKey, owner, rel, temp.string(), info.contentHash, out,
                               error, "restore");
    if(!ok)
        std::filesystem::remove(temp, ec);
    return ok;
}

bool CFileService::IndexTree(const std::string& rootKey, const std::string& owner,
                             const std::string& relPath, int64_t* indexed,
                             std::string& error, bool system) {
    if(indexed != nullptr)
        *indexed = 0;

    std::string root;
    std::string own;
    if(!NormalizeRootOwner(rootKey, owner, root, own, error))
        return false;

    std::string rel;
    if(!CFsPath::NormalizeRel(relPath, rel, error))
        return false;
    if(rel.empty() || CFsPath::IsInternal(rel)) {
        error = "内部目录不对外可见";
        return false;
    }

    std::filesystem::path absPath;
    std::string absRoot;
    if(!ResolveRoot(root, own, absRoot, error))
        return false;
    if(system) {
        // 服务端内部调用（如离线下载落位）：权限在任务创建时已校验，
        // 这里只做路径安全校验，不要求请求级用户上下文。
        if(!CFsPath::Join(absRoot, rel, absPath, error))
            return false;
        if(!CFsPath::IsPathWithinRoot(absRoot, absPath)) {
            error = "路径越界（符号链接指向根外或无权限）";
            return false;
        }
    } else if(!ResolvePath(root, own, rel, absPath, error, false)) {
        return false;
    }

    std::error_code ec;
    if(!std::filesystem::exists(absPath, ec)) {
        error = "导入路径不存在";
        return false;
    }

    if(!EnsureAncestors(root, own, absRoot, rel, error))
        return false;

    int64_t count = 0;
    std::vector<std::pair<std::filesystem::path, std::string>> stack;
    stack.emplace_back(absPath, rel);
    while(!stack.empty()) {
        const auto item = stack.back();
        stack.pop_back();

        FsEntry disk;
        if(!ReadDiskEntry(item.first, item.second, root, own, disk))
            continue;

        FsEntry existing;
        const bool found = m_index.Find(root, own, item.second, existing, true);
        std::string op = "create";
        if(found) {
            const bool unchanged = !existing.deleted && existing.kind == disk.kind
                                   && existing.size == disk.size
                                   && existing.mtime == disk.mtime
                                   && existing.inode == disk.inode
                                   && !existing.inode.empty();
            if(unchanged)
                continue;               // 已索引且未变化：不重复记日志
            disk.id = existing.id;
            disk.createdAt = existing.createdAt;
            disk.version = existing.version + 1;
            disk.contentHash = existing.contentHash;
            disk.hashState = existing.hashState;
            op = existing.deleted ? "restore" : "update";
        } else {
            disk.version = 1;
        }
        disk.deleted = false;

        if(!m_index.Upsert(disk, error))
            return false;
        RecordChange(disk, op, "", "download", "", error);
        ++count;

        if(disk.kind == static_cast<int>(FsKind::Dir)) {
            std::error_code dirEc;
            for(std::filesystem::directory_iterator it(item.first, dirEc), end;
                it != end; it.increment(dirEc)) {
                if(dirEc)
                    break;
                const std::string childRel = item.second + "/"
                                             + it->path().filename().string();
                stack.emplace_back(it->path(), childRel);
            }
        }
    }

    if(indexed != nullptr)
        *indexed = count;
    return true;
}

bool CFileService::ImportTree(const std::string& rootKey, const std::string& owner,
                              const std::string& relPath, const std::string& stagingPath,
                              FsEntry* out, std::string& error) {
    std::string root;
    std::string own;
    if(!NormalizeRootOwner(rootKey, owner, root, own, error))
        return false;

    std::string rel;
    if(!CFsPath::NormalizeRel(relPath, rel, error))
        return false;
    if(rel.empty() || CFsPath::IsInternal(rel)) {
        error = "内部目录不对外可见";
        return false;
    }

    const std::filesystem::path staging(stagingPath);
    std::error_code ec;
    if(staging.empty() || !std::filesystem::exists(staging, ec)) {
        error = "暂存文件不存在";
        return false;
    }

    std::filesystem::path target;
    if(!ResolvePath(root, own, rel, target, error, true))
        return false;
    if(std::filesystem::exists(target, ec)) {
        error = "目标已存在";
        return false;
    }

    std::string absRoot;
    if(!ResolveRoot(root, own, absRoot, error))
        return false;
    if(target.has_parent_path()) {
        std::filesystem::create_directories(target.parent_path(), ec);
        if(ec) {
            error = "创建目标目录失败: " + ec.message();
            return false;
        }
    }
    if(!EnsureAncestors(root, own, absRoot, rel, error))
        return false;

    std::filesystem::rename(staging, target, ec);
    if(ec) {
        // 跨文件系统：复制后删除源
        ec.clear();
        if(std::filesystem::is_directory(staging, ec)) {
            std::filesystem::copy(staging, target,
                                  std::filesystem::copy_options::recursive
                                      | std::filesystem::copy_options::copy_symlinks,
                                  ec);
        } else {
            std::filesystem::copy_file(staging, target,
                                       std::filesystem::copy_options::overwrite_existing,
                                       ec);
        }
        if(ec) {
            error = "搬入目标位置失败: " + ec.message();
            return false;
        }
        std::error_code removeEc;
        std::filesystem::remove_all(staging, removeEc);
    }

    if(!IndexTree(rootKey, owner, rel, nullptr, error)) {
        std::error_code cleanupEc;
        std::filesystem::remove_all(target, cleanupEc);
        return false;
    }

    if(out != nullptr) {
        if(!Stat(rootKey, owner, rel, *out, error))
            return false;
    }
    return true;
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

bool CFileService::SetFavorite(const std::string& user, const std::string& rootKey,
                               const std::string& owner, const std::string& relPath,
                               bool favorite, std::string& error) {
    error.clear();
    std::string root;
    std::string own;
    if(!NormalizeRootOwner(rootKey, owner, root, own, error))
        return false;
    std::string rel;
    if(!CFsPath::NormalizeRel(relPath, rel, error))
        return false;
    if(rel.empty() || CFsPath::IsInternal(rel)) {
        error = "路径不可收藏";
        return false;
    }

    FsEntry entry;
    if(!Stat(root, own, rel, entry, error))
        return false;

    const std::string hash = UserPathHash(user, root, own, rel);
    auto del = m_db.Query("DELETE FROM fs_favorites WHERE user='" + SqlEscape(user)
                          + "' AND path_hash='" + hash + "';");
    if(del == nullptr && !favorite) {
        error = "取消收藏失败";
        return false;
    }
    if(!favorite)
        return true;

    if(!m_db.Execute("INSERT INTO fs_favorites(user,root,owner,rel_path,path_hash,"
                     "created_at) VALUES('" + SqlEscape(user) + "','" + SqlEscape(root)
                     + "','" + SqlEscape(own) + "','" + SqlEscape(rel) + "','" + hash
                     + "'," + std::to_string(static_cast<long long>(std::time(nullptr)))
                     + ");")) {
        error = "收藏失败";
        return false;
    }
    return true;
}

bool CFileService::IsFavorite(const std::string& user, const std::string& rootKey,
                              const std::string& owner, const std::string& relPath) {
    std::string root;
    std::string own;
    std::string error;
    if(!NormalizeRootOwner(rootKey, owner, root, own, error))
        return false;
    std::string rel;
    if(!CFsPath::NormalizeRel(relPath, rel, error))
        return false;
    const std::string hash = UserPathHash(user, root, own, rel);
    auto row = m_db.Query("SELECT 1 FROM fs_favorites WHERE user='" + SqlEscape(user)
                          + "' AND path_hash='" + hash + "';");
    return row != nullptr && row->Next();
}

bool CFileService::ListFavorites(const std::string& user, std::vector<FsUserEntry>& out,
                                 std::string& error) {
    out.clear();
    error.clear();
    auto rows = m_db.Query(
        "SELECT f.root,f.owner,f.rel_path,COALESCE(e.kind,1),COALESCE(e.size,0),"
        "COALESCE(e.mtime,0),COALESCE(e.version,0),f.created_at,"
        "COALESCE(e.content_hash,'') FROM fs_favorites f LEFT JOIN fs_entries e "
        "ON e.root=f.root AND e.owner=f.owner AND e.rel_path=f.rel_path "
        "WHERE f.user='" + SqlEscape(user) + "' ORDER BY f.created_at DESC LIMIT 500;");
    if(rows == nullptr) {
        error = "读取收藏失败";
        return false;
    }
    while(rows->Next()) {
        FsUserEntry item;
        item.root = rows->GetString(1);
        item.owner = rows->GetString(2);
        item.relPath = rows->GetString(3);
        item.kind = rows->GetInt(4);
        item.size = rows->GetInt64(5);
        item.mtime = rows->GetInt64(6);
        item.version = rows->GetInt64(7);
        item.markedAt = rows->GetInt64(8);
        item.contentHash = rows->GetString(9);
        if(m_policy != nullptr && !m_policy->CanRead(item.root, item.owner, item.relPath))
            continue;
        out.push_back(item);
    }
    return true;
}

bool CFileService::TouchRecent(const std::string& user, const std::string& rootKey,
                               const std::string& owner, const std::string& relPath,
                               std::string& error) {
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

    const std::string hash = UserPathHash(user, root, own, rel);
    m_db.Execute("DELETE FROM fs_recent WHERE user='" + SqlEscape(user)
                 + "' AND path_hash='" + hash + "';");
    if(!m_db.Execute("INSERT INTO fs_recent(user,root,owner,rel_path,path_hash,"
                     "accessed_at) VALUES('" + SqlEscape(user) + "','" + SqlEscape(root)
                     + "','" + SqlEscape(own) + "','" + SqlEscape(rel) + "','" + hash
                     + "'," + std::to_string(static_cast<long long>(std::time(nullptr)))
                     + ");")) {
        error = "记录最近访问失败";
        return false;
    }
    // 每用户最多保留 200 条
    m_db.Execute("DELETE FROM fs_recent WHERE user='" + SqlEscape(user)
                 + "' AND id NOT IN (SELECT id FROM (SELECT id FROM fs_recent WHERE user='"
                 + SqlEscape(user) + "' ORDER BY accessed_at DESC LIMIT 200) t);");
    return true;
}

bool CFileService::ListRecent(const std::string& user, int limit,
                              std::vector<FsUserEntry>& out, std::string& error) {
    out.clear();
    error.clear();
    if(limit <= 0)
        limit = 50;
    if(limit > 200)
        limit = 200;
    auto rows = m_db.Query(
        "SELECT r.root,r.owner,r.rel_path,COALESCE(e.kind,1),COALESCE(e.size,0),"
        "COALESCE(e.mtime,0),COALESCE(e.version,0),r.accessed_at,"
        "COALESCE(e.content_hash,'') FROM fs_recent r LEFT JOIN fs_entries e "
        "ON e.root=r.root AND e.owner=r.owner AND e.rel_path=r.rel_path "
        "WHERE r.user='" + SqlEscape(user) + "' ORDER BY r.accessed_at DESC LIMIT "
        + std::to_string(limit) + ";");
    if(rows == nullptr) {
        error = "读取最近访问失败";
        return false;
    }
    while(rows->Next()) {
        FsUserEntry item;
        item.root = rows->GetString(1);
        item.owner = rows->GetString(2);
        item.relPath = rows->GetString(3);
        item.kind = rows->GetInt(4);
        item.size = rows->GetInt64(5);
        item.mtime = rows->GetInt64(6);
        item.version = rows->GetInt64(7);
        item.markedAt = rows->GetInt64(8);
        item.contentHash = rows->GetString(9);
        if(m_policy != nullptr && !m_policy->CanRead(item.root, item.owner, item.relPath))
            continue;
        out.push_back(item);
    }
    return true;
}

bool CFileService::Activity(const std::string& rootKey, const std::string& owner,
                            const std::string& relPath, int limit,
                            std::vector<FsChange>& out, std::string& error) {
    out.clear();
    error.clear();
    std::string root;
    std::string own;
    if(!NormalizeRootOwner(rootKey, owner, root, own, error))
        return false;
    std::string rel;
    if(!CFsPath::NormalizeRel(relPath, rel, error))
        return false;
    if(!rel.empty() && CFsPath::IsInternal(rel)) {
        error = "内部目录不对外可见";
        return false;
    }
    if(m_policy != nullptr && !m_policy->CanRead(root, own, rel)) {
        error = "无权访问该路径";
        return false;
    }
    if(limit <= 0)
        limit = 50;
    if(limit > 200)
        limit = 200;

    std::string where = " WHERE root='" + SqlEscape(root) + "' AND owner='"
                        + SqlEscape(own) + "'";
    if(!rel.empty()) {
        std::string pattern;
        for(char c : rel) {
            if(c == '!' || c == '%' || c == '_')
                pattern.push_back('!');
            pattern.push_back(c);
        }
        where += " AND (rel_path='" + SqlEscape(rel) + "' OR rel_path LIKE '"
                 + SqlEscape(pattern) + "/%' ESCAPE '!' OR old_rel_path='"
                 + SqlEscape(rel) + "' OR old_rel_path LIKE '" + SqlEscape(pattern)
                 + "/%' ESCAPE '!')";
    }

    auto rows = m_db.Query(
        "SELECT seq,root,owner,rel_path,old_rel_path,entry_id,op,version,size,"
        "content_hash,source,device_id,ts FROM fs_changes" + where
        + " ORDER BY seq DESC LIMIT " + std::to_string(limit) + ";");
    if(rows == nullptr) {
        error = "读取活动失败";
        return false;
    }
    while(rows->Next()) {
        FsChange change;
        change.seq = rows->GetInt64(1);
        change.root = rows->GetString(2);
        change.owner = rows->GetString(3);
        change.relPath = rows->GetString(4);
        change.oldRelPath = rows->GetString(5);
        change.entryId = rows->GetInt64(6);
        change.op = rows->GetString(7);
        change.version = rows->GetInt64(8);
        change.size = rows->GetInt64(9);
        change.contentHash = rows->GetString(10);
        change.source = rows->GetString(11);
        change.deviceId = rows->GetString(12);
        change.ts = rows->GetInt64(13);
        out.push_back(change);
    }
    return true;
}

LINAS_REGISTER_MODULE("fs", CFileService);

} // namespace linas

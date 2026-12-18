#include "sync_service.h"

#include <algorithm>
#include <ctime>

#include "application.h"
#include "auth_manager.h"
#include "config.h"
#include "crypto/sha256.h"
#include "fs_path.h"
#include "fs_service.h"
#include "log.h"
#include "module_registry.h"
#include "random.h"
#include "schema.h"
#include "sql.h"
#include "sync_ignore.h"

namespace linas {

namespace {

std::string Escape(const std::string& value) {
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

int64_t Now() {
    return static_cast<int64_t>(std::time(nullptr));
}

/** 同连接内自增主键（CDatabase 单连接、无连接池）。 */
int64_t LastInsertId(CDatabase& db) {
    auto r = db.Query(db.IsSqlite() ? "SELECT last_insert_rowid();"
                                    : "SELECT LAST_INSERT_ID();");
    if(r == nullptr || !r->Next())
        return 0;
    return r->GetInt64(1);
}

/** LIKE 前缀模式（'!' 转义，与 fs_index 一致）。 */
std::string PrefixPattern(const std::string& prefix) {
    std::string escaped;
    escaped.reserve(prefix.size() + 8);
    for(char c : prefix) {
        if(c == '!' || c == '%' || c == '_')
            escaped.push_back('!');
        escaped.push_back(c);
    }
    return escaped;
}

bool ValidDirection(const std::string& direction) {
    return direction == "two-way" || direction == "up" || direction == "down";
}

} // namespace

CSyncService::CSyncService() = default;
CSyncService::~CSyncService() {
    Close();
}

bool CSyncService::Init(CApplication& app) {
    m_app = &app;
    // 同步范围固定为用户网盘 @private；不再支持 share: 等共享根
    m_config.maxFoldersPerUser = CConfig::GetInt("Sync", "maxFoldersPerUser",
                                                 m_config.maxFoldersPerUser);
    // 网盘内固定同步根目录（相对 @private；拒绝含路径分隔符/内部名）
    {
        std::string root = CConfig::Get("Sync", "root", m_config.syncRoot);
        while(!root.empty() && (root.back() == '/' || root.back() == ' '))
            root.pop_back();
        if(root.empty() || root.find('/') != std::string::npos
           || root == "." || root == ".." || CFsPath::IsInternal(root))
            root = "Sync";
        m_config.syncRoot = root;
    }
    const int chunk = CConfig::GetInt("Sync", "chunkSize",
                                      static_cast<int>(m_config.chunkSize));
    if(chunk >= 256 * 1024)
        m_config.chunkSize = static_cast<uint64_t>(chunk);
    m_config.uploadExpireHours = CConfig::GetInt("Sync", "uploadExpireHours",
                                                 m_config.uploadExpireHours);
    m_config.changeRetentionDays = CConfig::GetInt("Sync", "changeRetentionDays",
                                                   m_config.changeRetentionDays);
    m_config.downloadLimit = static_cast<uint64_t>(
        CConfig::GetInt("Sync", "downloadLimit", static_cast<int>(m_config.downloadLimit)));
    m_config.uploadLimit = static_cast<uint64_t>(
        CConfig::GetInt("Sync", "uploadLimit", static_cast<int>(m_config.uploadLimit)));

    std::string error;
    if(!Open(CApplication::DatabaseConfig(), error)) {
        LINAS_ERROR("同步模块初始化失败: %s", error.c_str());
        return false;
    }
    // 每日例行维护（变更日志保留清理 + 块索引清理）；retention 与本模块一致
    if(auto* fs = dynamic_cast<CFileService*>(app.FindModule("fs"))) {
        m_maintTimer = app.Scheduler().Every(
            24ULL * 3600 * 1000, [fs, this]() {
                std::string maintError;
                const int64_t cutoff = Now() - static_cast<int64_t>(
                    std::max(1, m_config.changeRetentionDays)) * 86400;
                if(!fs->Maintain(cutoff, maintError))
                    LINAS_WARN("同步例行维护失败: %s", maintError.c_str());
            },
            5ULL * 60 * 1000);
    }
    LINAS_INFO("同步模块就绪：分块 %llu 字节，保留 %d 天",
               static_cast<unsigned long long>(m_config.chunkSize),
               m_config.changeRetentionDays);
    return true;
}

void CSyncService::Stop() {
    if(m_maintTimer != 0 && m_app != nullptr) {
        m_app->Scheduler().Cancel(m_maintTimer);
        m_maintTimer = 0;
    }
    Close();
}

bool CSyncService::Open(const DbConfig& config, std::string& error) {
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
    m_opened = true;
    return true;
}

void CSyncService::Close() {
    if(m_opened) {
        m_db.Close();
        m_opened = false;
    }
}

bool CSyncService::InitSchema(std::string& error) {
    std::vector<CSchema::Step> steps = {
        [](CDatabase& db) {
            const SqlDialect sql(db.Backend());
            const std::string autoPk = sql.AutoIncrementPk();
            const bool ok = db.Execute(
                "CREATE TABLE IF NOT EXISTS sync_devices ("
                "  id         " + autoPk + ","
                "  user       VARCHAR(128) NOT NULL,"
                "  name       VARCHAR(128) NOT NULL,"
                "  platform   VARCHAR(32)  NOT NULL DEFAULT '',"
                "  token_hash CHAR(64)     NOT NULL,"
                "  created_at BIGINT       NOT NULL DEFAULT 0,"
                "  last_seen  BIGINT       NOT NULL DEFAULT 0,"
                "  revoked    INTEGER      NOT NULL DEFAULT 0"
                ");");
            if(!ok)
                return false;
            if(!db.Execute(
                   "CREATE TABLE IF NOT EXISTS sync_folders ("
                   "  id          " + autoPk + ","
                   "  owner       VARCHAR(128) NOT NULL,"
                   "  name        VARCHAR(128) NOT NULL,"
                   "  root        VARCHAR(32)  NOT NULL,"
                   "  rel_path    VARCHAR(2048) NOT NULL DEFAULT '',"
                   "  direction   VARCHAR(16)  NOT NULL,"
                   "  ignore_json VARCHAR(4096) NOT NULL DEFAULT '[]',"
                   "  created_at  BIGINT       NOT NULL DEFAULT 0"
                   ");"))
                return false;
            if(!db.Execute(
                   "CREATE TABLE IF NOT EXISTS sync_folder_users ("
                   "  folder_id INTEGER NOT NULL,"
                   "  user      VARCHAR(128) NOT NULL,"
                   "  can_write INTEGER NOT NULL DEFAULT 1,"
                   "  PRIMARY KEY(folder_id, user)"
                   ");"))
                return false;
            if(!db.Execute(
                   "CREATE TABLE IF NOT EXISTS sync_cursors ("
                   "  device_id  INTEGER NOT NULL,"
                   "  folder_id  INTEGER NOT NULL,"
                   "  cursor     BIGINT  NOT NULL DEFAULT 0,"
                   "  updated_at BIGINT  NOT NULL DEFAULT 0,"
                   "  PRIMARY KEY(device_id, folder_id)"
                   ");"))
                return false;
            return EnsureIndex(db, "idx_sync_devices_token", "sync_devices",
                               "token_hash")
                   && EnsureIndex(db, "idx_sync_folders_owner", "sync_folders",
                                  "owner,root,rel_path")
                   && EnsureIndex(db, "idx_sync_folder_users_user", "sync_folder_users",
                                  "user");
        },
        // v2：对齐 Syncthing 文件夹管理 —— 暂停与 IgnoreDelete
        [](CDatabase& db) {
            // 列已存在时 ADD COLUMN 报错，无需迁移，忽略即可
            db.Execute("ALTER TABLE sync_folders ADD COLUMN paused INTEGER NOT NULL DEFAULT 0;");
            db.Execute("ALTER TABLE sync_folders ADD COLUMN ignore_delete INTEGER NOT NULL DEFAULT 0;");
            return true;
        },
    };
    return CSchema::Migrate(m_db, "sync", steps, error);
}

bool CSyncService::CreateDevice(const std::string& user, const std::string& name,
                                const std::string& platform, std::string& token,
                                SyncDevice& out, std::string& error) {
    error.clear();
    token.clear();
    out = SyncDevice();
    if(user.empty()) {
        error = "缺少用户名";
        return false;
    }
    std::string deviceName = name;
    if(deviceName.empty())
        deviceName = "device";
    if(deviceName.size() > 128)
        deviceName.resize(128);

    token = CryptoRandomHex(32);
    const std::string hash =
        crypto::SHA256::ComputeHex(reinterpret_cast<const uint8_t*>(token.data()),
                                   token.size());
    const int64_t now = Now();
    if(!m_db.Execute("INSERT INTO sync_devices(user,name,platform,token_hash,"
                     "created_at,last_seen,revoked) VALUES('"
                     + Escape(user) + "','" + Escape(deviceName) + "','"
                     + Escape(platform) + "','" + hash + "'," + std::to_string(now)
                     + "," + std::to_string(now) + ",0);")) {
        error = "创建设备失败";
        return false;
    }
    const int64_t id = LastInsertId(m_db);
    if(id <= 0) {
        error = "回读设备 id 失败";
        return false;
    }
    out.id = id;
    out.user = user;
    out.name = deviceName;
    out.platform = platform;
    out.tokenHash = hash;
    out.createdAt = now;
    out.lastSeen = now;
    out.revoked = false;
    return true;
}

bool CSyncService::VerifyDeviceToken(const std::string& token, SyncDevice& out,
                                     std::string& error) {
    error.clear();
    out = SyncDevice();
    if(token.empty()) {
        error = "缺少设备令牌";
        return false;
    }
    const std::string hash =
        crypto::SHA256::ComputeHex(reinterpret_cast<const uint8_t*>(token.data()),
                                   token.size());
    auto row = m_db.Query("SELECT id,user,name,platform,token_hash,created_at,last_seen,"
                          "revoked FROM sync_devices WHERE token_hash='" + hash
                          + "' AND revoked=0;");
    if(row == nullptr || !row->Next()) {
        error = "设备令牌无效";
        return false;
    }
    out.id = row->GetInt64(1);
    out.user = row->GetString(2);
    out.name = row->GetString(3);
    out.platform = row->GetString(4);
    out.tokenHash = row->GetString(5);
    out.createdAt = row->GetInt64(6);
    out.lastSeen = row->GetInt64(7);
    out.revoked = row->GetInt(8) != 0;
    m_db.Execute("UPDATE sync_devices SET last_seen=" + std::to_string(Now())
                 + " WHERE id=" + std::to_string(out.id) + ";");
    out.lastSeen = Now();
    return true;
}

bool CSyncService::RevokeDevice(const std::string& user, int64_t id, std::string& error) {
    error.clear();
    if(!m_db.Execute("UPDATE sync_devices SET revoked=1 WHERE id=" + std::to_string(id)
                     + " AND user='" + Escape(user) + "';")) {
        error = "吊销设备失败";
        return false;
    }
    return true;
}

bool CSyncService::ListDevices(const std::string& user, std::vector<SyncDevice>& out,
                               std::string& error) {
    out.clear();
    error.clear();
    auto rows = m_db.Query("SELECT id,user,name,platform,token_hash,created_at,last_seen,"
                           "revoked FROM sync_devices WHERE user='" + Escape(user)
                           + "' ORDER BY id ASC;");
    if(rows == nullptr)
        return false;
    while(rows->Next()) {
        SyncDevice device;
        device.id = rows->GetInt64(1);
        device.user = rows->GetString(2);
        device.name = rows->GetString(3);
        device.platform = rows->GetString(4);
        device.tokenHash = rows->GetString(5);
        device.createdAt = rows->GetInt64(6);
        device.lastSeen = rows->GetInt64(7);
        device.revoked = rows->GetInt(8) != 0;
        out.push_back(device);
    }
    return true;
}

bool CSyncService::ListAllDevices(std::vector<SyncDevice>& out, std::string& error) {
    out.clear();
    error.clear();
    auto rows = m_db.Query("SELECT id,user,name,platform,token_hash,created_at,last_seen,"
                           "revoked FROM sync_devices ORDER BY user ASC, id ASC;");
    if(rows == nullptr)
        return false;
    while(rows->Next()) {
        SyncDevice device;
        device.id = rows->GetInt64(1);
        device.user = rows->GetString(2);
        device.name = rows->GetString(3);
        device.platform = rows->GetString(4);
        device.tokenHash = rows->GetString(5);
        device.createdAt = rows->GetInt64(6);
        device.lastSeen = rows->GetInt64(7);
        device.revoked = rows->GetInt(8) != 0;
        out.push_back(device);
    }
    return true;
}

bool CSyncService::CreateFolder(const std::string& user, const std::string& name,
                                const std::string& rootKey, const std::string& relPath,
                                const std::string& direction, const std::string& ignoreJson,
                                SyncFolder& out, std::string& error) {
    error.clear();
    out = SyncFolder();
    if(user.empty()) {
        error = "缺少用户名";
        return false;
    }
    if(!ValidDirection(direction)) {
        error = "direction 必须是 two-way/up/down";
        return false;
    }
    // 同步范围固定为用户网盘 @private（不支持共享根/整机目录）
    if(rootKey != "@private") {
        error = "同步只能在用户网盘(@private)内: " + rootKey;
        return false;
    }
    std::string rel;
    if(!CFsPath::NormalizeRel(relPath, rel, error))
        return false;
    if(!rel.empty() && CFsPath::IsInternal(rel)) {
        error = "内部目录不可同步";
        return false;
    }
    if(!rel.empty() && rel == "..") {
        error = "路径越界";
        return false;
    }
    // 配对必须位于固定同步根目录内（网盘根/其它目录不可配对）
    if(!(rel == m_config.syncRoot || rel.rfind(m_config.syncRoot + "/", 0) == 0)) {
        error = "同步配对必须在同步文件夹内: " + m_config.syncRoot;
        return false;
    }

    auto countRow = m_db.Query("SELECT COUNT(*) FROM sync_folders WHERE owner='"
                               + Escape(user) + "';");
    if(countRow != nullptr && countRow->Next()
       && countRow->GetInt64(1) >= m_config.maxFoldersPerUser) {
        error = "同步文件夹数量已达到上限";
        return false;
    }
    auto dup = m_db.Query("SELECT id FROM sync_folders WHERE owner='" + Escape(user)
                          + "' AND root='" + Escape(rootKey) + "' AND rel_path='"
                          + Escape(rel) + "';");
    if(dup != nullptr && dup->Next()) {
        error = "该目录已配对";
        return false;
    }

    std::string folderName = name;
    if(folderName.empty())
        folderName = rel.empty() ? rootKey : CFsPath::NameOf(rel);
    if(folderName.size() > 128)
        folderName.resize(128);
    // ignore 统一存 .stignore 文本（请求可为 JSON 数组，写入前归一化）
    std::string ignore = CSyncIgnore::ColumnToText(
        ignoreJson.empty() ? "[]" : ignoreJson);
    if(ignore.size() > 4000)
        ignore.resize(4000);

    const int64_t now = Now();
    if(!m_db.Execute("INSERT INTO sync_folders(owner,name,root,rel_path,direction,"
                     "ignore_json,created_at) VALUES('"
                     + Escape(user) + "','" + Escape(folderName) + "','"
                     + Escape(rootKey) + "','" + Escape(rel) + "','" + Escape(direction)
                     + "','" + Escape(ignore) + "'," + std::to_string(now) + ");")) {
        error = "创建同步文件夹失败";
        return false;
    }
    const int64_t id = LastInsertId(m_db);
    if(id <= 0) {
        error = "回读文件夹 id 失败";
        return false;
    }
    m_db.Execute("INSERT INTO sync_folder_users(folder_id,user,can_write) VALUES("
                 + std::to_string(id) + ",'" + Escape(user) + "',"
                 + (direction == "down" ? "0" : "1") + ");");
    out.id = id;
    out.owner = user;
    out.name = folderName;
    out.root = rootKey;
    out.relPath = rel;
    out.direction = direction;
    out.ignoreJson = ignore;
    out.createdAt = now;
    out.cursor = 0;
    out.paused = false;
    out.ignoreDelete = false;
    out.canWrite = direction != "down";
    return true;
}

bool CSyncService::ListFolders(const std::string& user, int64_t deviceId,
                               std::vector<SyncFolder>& out, std::string& error) {
    out.clear();
    error.clear();
    // 本人拥有的配对；can_write 为请求者视角（owner 行由 CreateFolder 写入）
    auto rows = m_db.Query(
        "SELECT f.id,f.owner,f.name,f.root,f.rel_path,f.direction,f.ignore_json,"
        "f.created_at,COALESCE(c.cursor,0),COALESCE(f.paused,0),COALESCE(f.ignore_delete,0),"
        "COALESCE(u.can_write,1) "
        "FROM sync_folders f "
        "LEFT JOIN sync_cursors c ON c.folder_id=f.id AND c.device_id="
        + std::to_string(deviceId)
        + " LEFT JOIN sync_folder_users u ON u.folder_id=f.id AND u.user='"
        + Escape(user) + "'"
        + " WHERE f.owner='" + Escape(user) + "' ORDER BY f.id ASC;");
    if(rows == nullptr)
        return false;
    while(rows->Next()) {
        SyncFolder folder;
        folder.id = rows->GetInt64(1);
        folder.owner = rows->GetString(2);
        folder.name = rows->GetString(3);
        folder.root = rows->GetString(4);
        folder.relPath = rows->GetString(5);
        folder.direction = rows->GetString(6);
        folder.ignoreJson = rows->GetString(7);
        folder.createdAt = rows->GetInt64(8);
        folder.cursor = rows->GetInt64(9);
        folder.paused = rows->GetInt(10) != 0;
        folder.ignoreDelete = rows->GetInt(11) != 0;
        folder.canWrite = rows->GetInt(12) != 0;
        out.push_back(folder);
    }
    return true;
}

bool CSyncService::GetFolder(const std::string& user, int64_t deviceId, int64_t folderId,
                             SyncFolder& out, std::string& error) {
    out = SyncFolder();
    std::vector<SyncFolder> folders;
    if(!ListFolders(user, deviceId, folders, error))
        return false;
    for(const auto& folder : folders) {
        if(folder.id == folderId) {
            out = folder;
            return true;
        }
    }
    error = "同步文件夹不存在";
    return false;
}

bool CSyncService::DeleteFolder(const std::string& user, int64_t id, std::string& error) {
    error.clear();
    if(!m_db.Execute("DELETE FROM sync_folders WHERE id=" + std::to_string(id)
                     + " AND owner='" + Escape(user) + "';")) {
        error = "删除同步文件夹失败";
        return false;
    }
    m_db.Execute("DELETE FROM sync_folder_users WHERE folder_id=" + std::to_string(id)
                 + ";");
    m_db.Execute("DELETE FROM sync_cursors WHERE folder_id=" + std::to_string(id) + ";");
    return true;
}

bool CSyncService::UpdateFolder(const std::string& user, int64_t folderId,
                                const SyncFolderPatch& patch, SyncFolder& out,
                                std::string& error) {
    error.clear();
    out = SyncFolder();
    SyncFolder current;
    if(!GetFolder(user, 0, folderId, current, error))
        return false;
    if(current.owner != user) {
        error = "仅 owner 可修改配对";
        return false;
    }
    if(patch.hasPaused)
        current.paused = patch.paused;
    if(!patch.direction.empty()) {
        if(!ValidDirection(patch.direction)) {
            error = "direction 必须是 two-way/up/down";
            return false;
        }
        current.direction = patch.direction;
    }
    if(!patch.ignoreJson.empty()) {
        // 统一存 .stignore 文本（请求可为 JSON 数组，写入前归一化）
        std::string ignore = CSyncIgnore::ColumnToText(patch.ignoreJson);
        if(ignore.size() > 4000)
            ignore.resize(4000);
        current.ignoreJson = ignore;
    }
    if(!m_db.Execute("UPDATE sync_folders SET paused="
                     + std::to_string(current.paused ? 1 : 0) + ",direction='"
                     + Escape(current.direction) + "',ignore_json='"
                     + Escape(current.ignoreJson) + "' WHERE id="
                     + std::to_string(folderId) + " AND owner='" + Escape(user) + "';")) {
        error = "更新同步文件夹失败";
        return false;
    }
    // 方向变化时同步 owner 的写权限行（down = 只收不发）
    if(m_db.Execute("UPDATE sync_folder_users SET can_write="
                    + std::to_string(current.direction == "down" ? 0 : 1)
                    + " WHERE folder_id=" + std::to_string(folderId) + " AND user='"
                    + Escape(user) + "';"))
        current.canWrite = current.direction != "down";
    out = current;
    return true;
}

bool CSyncService::LoadSyncCursor(int64_t deviceId, int64_t folderId, int64_t& cursor) {
    cursor = 0;
    auto row = m_db.Query("SELECT cursor FROM sync_cursors WHERE device_id="
                          + std::to_string(deviceId) + " AND folder_id="
                          + std::to_string(folderId) + ";");
    if(row == nullptr || !row->Next())
        return false;
    cursor = row->GetInt64(1);
    return true;
}

bool CSyncService::SaveCursor(int64_t deviceId, int64_t folderId, int64_t cursor) {
    // 先删后插：SQLite/MySQL 对「UPDATE 未命中行」同样返回成功，
    // 用 UPDATE-then-INSERT 会永远插不进去。
    m_db.Execute("DELETE FROM sync_cursors WHERE device_id=" + std::to_string(deviceId)
                 + " AND folder_id=" + std::to_string(folderId) + ";");
    return m_db.Execute("INSERT INTO sync_cursors(device_id,folder_id,cursor,updated_at) "
                        "VALUES(" + std::to_string(deviceId) + ","
                        + std::to_string(folderId) + "," + std::to_string(cursor) + ","
                        + std::to_string(Now()) + ");");
}

int64_t CSyncService::OldestRetainedSeq() {
    const int64_t cutoff =
        Now() - static_cast<int64_t>(std::max(1, m_config.changeRetentionDays)) * 86400;
    auto row = m_db.Query("SELECT COALESCE(MIN(seq),0) FROM fs_changes WHERE ts>="
                          + std::to_string(cutoff) + ";");
    if(row == nullptr || !row->Next())
        return 0;
    return row->GetInt64(1);
}

bool CSyncService::Changes(const SyncDevice& device, int64_t folderId, int64_t cursor,
                           int limit, std::vector<SyncChangeItem>& out,
                           int64_t& nextCursor, bool& hasMore, bool& reset,
                           std::string& error) {
    out.clear();
    hasMore = false;
    reset = false;
    error.clear();

    SyncFolder folder;
    if(!GetFolder(device.user, device.id, folderId, folder, error))
        return false;
    if(folder.paused) {
        // 配对休眠：游标不动，返回空（客户端保持现状）
        nextCursor = cursor;
        return true;
    }

    if(cursor <= 0)
        LoadSyncCursor(device.id, folderId, cursor);
    if(cursor < 0)
        cursor = 0;
    if(limit <= 0)
        limit = 200;
    if(limit > 1000)
        limit = 1000;

    const int64_t oldest = OldestRetainedSeq();
    if(cursor > 0 && (oldest == 0 || cursor + 1 < oldest)) {
        // 日志已清理：让客户端改走 manifest 全量对比
        reset = true;
        nextCursor = cursor;
        return true;
    }

    const std::string owner = folder.root == "@private" ? folder.owner : std::string();
    std::string where = " WHERE c.root='" + Escape(folder.root) + "' AND c.owner='"
                        + Escape(owner) + "'";
    if(!folder.relPath.empty()) {
        const std::string prefix = PrefixPattern(folder.relPath);
        where += " AND (c.rel_path='" + Escape(folder.relPath) + "' OR c.rel_path LIKE '"
                 + Escape(prefix) + "/%' ESCAPE '!' OR c.old_rel_path='"
                 + Escape(folder.relPath) + "' OR c.old_rel_path LIKE '"
                 + Escape(prefix) + "/%' ESCAPE '!')";
    }
    where += " AND c.seq>";

    // 忽略规则在服务层过滤：游标仍按消费到的 seq 推进（被忽略的行也计进度）
    CSyncIgnore ignore;
    ignore.Parse(folder.ignoreJson);

    const std::string base = "SELECT c.seq,c.op,c.rel_path,c.old_rel_path,c.version,"
                             "c.size,c.content_hash,c.device_id,c.source,COALESCE(e.kind,0),"
                             "COALESCE(e.size,0),COALESCE(e.mtime,0) "
                             "FROM fs_changes c LEFT JOIN fs_entries e ON "
                             "e.root=c.root AND e.owner=c.owner AND "
                             "e.rel_path=c.rel_path";
    int64_t since = cursor;
    bool anyConsumed = false;
    while(true) {
        auto rows = m_db.Query(base + where + std::to_string(since)
                               + " ORDER BY c.seq ASC LIMIT "
                               + std::to_string(limit + 1) + ";");
        if(rows == nullptr) {
            error = "读取变更失败";
            return false;
        }
        int fetched = 0;
        while(rows->Next()) {
            ++fetched;
            since = rows->GetInt64(1);
            anyConsumed = true;
            if(static_cast<int>(out.size()) >= limit) {
                hasMore = true;
                break;
            }
            SyncChangeItem item;
            item.seq = rows->GetInt64(1);
            item.op = rows->GetString(2);
            item.relPath = rows->GetString(3);
            item.oldRelPath = rows->GetString(4);
            item.version = rows->GetInt64(5);
            item.size = rows->GetInt64(6);
            item.contentHash = rows->GetString(7);
            item.by = rows->GetString(8);
            item.source = rows->GetString(9);
            const int kind = rows->GetInt(10);
            if(kind != 0)
                item.isDir = kind == 2;
            if(rows->GetInt64(11) != 0)
                item.size = rows->GetInt64(11);
            item.mtime = rows->GetInt64(12);
            // 1 = 命中忽略；-1 = 反选命中（不忽略）；0 = 不匹配
            if(ignore.Match(item.relPath) == 1)
                continue;
            out.push_back(item);
        }
        if(hasMore || fetched < limit + 1)
            break;
    }

    nextCursor = anyConsumed ? since : cursor;
    if(nextCursor > cursor)
        SaveCursor(device.id, folderId, nextCursor);
    return true;
}

bool CSyncService::Manifest(const SyncDevice& device, int64_t folderId,
                            const std::string& after, int limit,
                            std::vector<SyncManifestItem>& out, std::string& nextAfter,
                            bool& hasMore, std::string& error) {
    out.clear();
    nextAfter.clear();
    hasMore = false;
    error.clear();

    SyncFolder folder;
    if(!GetFolder(device.user, device.id, folderId, folder, error))
        return false;

    std::string afterRel;
    if(!CFsPath::NormalizeRel(after, afterRel, error))
        return false;
    if(limit <= 0)
        limit = 500;
    if(limit > 2000)
        limit = 2000;

    const std::string owner = folder.root == "@private" ? folder.owner : std::string();
    std::string where = " WHERE e.root='" + Escape(folder.root) + "' AND e.owner='"
                        + Escape(owner) + "' AND e.deleted=0";
    if(!folder.relPath.empty()) {
        const std::string prefix = PrefixPattern(folder.relPath);
        where += " AND (e.rel_path='" + Escape(folder.relPath) + "' OR e.rel_path LIKE '"
                 + Escape(prefix) + "/%' ESCAPE '!')";
    }

    CSyncIgnore ignore;
    ignore.Parse(folder.ignoreJson);

    std::string page = afterRel;
    while(true) {
        auto rows = m_db.Query(
            "SELECT e.rel_path,e.version,e.size,e.mtime,e.content_hash,e.modified_by,"
            "e.kind,COALESCE(bm.block_size,0) FROM fs_entries e "
            "LEFT JOIN fs_block_meta bm ON bm.entry_id=e.id" + where
            + (page.empty() ? std::string()
                            : " AND e.rel_path>'" + Escape(page) + "'")
            + " ORDER BY e.rel_path ASC LIMIT "
            + std::to_string(limit + 1) + ";");
        if(rows == nullptr) {
            error = "读取清单失败";
            return false;
        }
        int fetched = 0;
        while(rows->Next()) {
            ++fetched;
            page = rows->GetString(1);
            if(static_cast<int>(out.size()) >= limit) {
                hasMore = true;
                break;
            }
            SyncManifestItem item;
            item.relPath = rows->GetString(1);
            item.version = rows->GetInt64(2);
            item.size = rows->GetInt64(3);
            item.mtime = rows->GetInt64(4);
            item.contentHash = rows->GetString(5);
            item.by = rows->GetString(6);
            item.isDir = rows->GetInt(7) == 2;
            item.blockSize = rows->GetInt(8);
            if(ignore.Match(item.relPath) == 1)
                continue;
            out.push_back(item);
        }
        if(hasMore || fetched < limit + 1)
            break;
    }
    if(!out.empty())
        nextAfter = out.back().relPath;
    return true;
}

bool CSyncService::FolderStats(const SyncDevice& device, int64_t folderId,
                               SyncFolderStats& out, std::string& error) {
    out = SyncFolderStats();
    SyncFolder folder;
    if(!GetFolder(device.user, device.id, folderId, folder, error))
        return false;

    const std::string owner = folder.root == "@private" ? folder.owner : std::string();
    std::string prefixWhere;
    if(!folder.relPath.empty()) {
        const std::string prefix = PrefixPattern(folder.relPath);
        prefixWhere = " AND (rel_path='" + Escape(folder.relPath)
                      + "' OR rel_path LIKE '" + Escape(prefix) + "/%' ESCAPE '!')";
    }
    auto stats = m_db.Query("SELECT COUNT(*),COALESCE(SUM(size),0) FROM fs_entries "
                            "WHERE root='" + Escape(folder.root) + "' AND owner='"
                            + Escape(owner) + "' AND deleted=0 AND kind=1"
                            + prefixWhere + ";");
    if(stats != nullptr && stats->Next()) {
        out.globalFiles = stats->GetInt64(1);
        out.globalBytes = stats->GetInt64(2);
    }

    // 未拉取变更：与 Changes 同口径（前缀 + old_rel_path）
    int64_t cursor = 0;
    LoadSyncCursor(device.id, folderId, cursor);
    std::string pendingWhere =
        " WHERE c.root='" + Escape(folder.root) + "' AND c.owner='" + Escape(owner)
        + "' AND c.seq>" + std::to_string(cursor);
    if(!folder.relPath.empty()) {
        const std::string prefix = PrefixPattern(folder.relPath);
        pendingWhere += " AND (c.rel_path='" + Escape(folder.relPath)
                        + "' OR c.rel_path LIKE '" + Escape(prefix) + "/%' ESCAPE '!'"
                        + " OR c.old_rel_path='" + Escape(folder.relPath)
                        + "' OR c.old_rel_path LIKE '" + Escape(prefix)
                        + "/%' ESCAPE '!')";
    }
    auto pending = m_db.Query("SELECT COUNT(*) FROM fs_changes c" + pendingWhere + ";");
    if(pending != nullptr && pending->Next())
        out.pendingChanges = pending->GetInt64(1);
    return true;
}

LINAS_REGISTER_MODULE("sync", CSyncService);

} // namespace linas

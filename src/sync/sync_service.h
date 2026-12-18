#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "database.h"
#include "module.h"

namespace linas {

class CApplication;

/** 同步配置（[Sync] 段）。 */
struct SyncConfig {
    std::vector<std::string> roots{"@private"};   // 允许同步的根白名单
    int      maxFoldersPerUser = 20;
    uint64_t chunkSize = 8ull * 1024 * 1024;
    int      uploadExpireHours = 24;
    int      changeRetentionDays = 30;
    uint64_t downloadLimit = 0;
    uint64_t uploadLimit = 0;
};

/** 同步设备（客户端）。token 只在注册时返回一次，库中仅存 SHA-256。 */
struct SyncDevice {
    int64_t     id = 0;
    std::string user;
    std::string name;
    std::string platform;
    std::string tokenHash;
    int64_t     createdAt = 0;
    int64_t     lastSeen = 0;
    bool        revoked = false;
};

/** 同步文件夹配对（服务端视角）。 */
struct SyncFolder {
    int64_t     id = 0;
    std::string owner;
    std::string name;
    std::string root;         // @private | share:<名称>
    std::string relPath;
    std::string direction;    // two-way / up / down
    std::string ignoreJson;
    int64_t     createdAt = 0;
    int64_t     cursor = 0;   // 该设备上次拉取到的 seq
    bool        paused = false;      // 配对休眠：changes 不再返回内容
    bool        ignoreDelete = false; // 对齐 Syncthing IgnoreDelete：仅通知不删
    bool        canWrite = true;     // 请求者对该配对的写权限（含共享只读）
};

/** 文件夹属性修改（PATCH /folders/{id}）。字段为空/未置位 = 不变。 */
struct SyncFolderPatch {
    bool        hasPaused = false;
    bool        paused = false;
    std::string direction;      // 为空 = 不变
    std::string ignoreJson;     // 为空 = 不变
};

/** 增量变更（对应 fs_changes 一行）。 */
struct SyncChangeItem {
    int64_t     seq = 0;
    std::string op;
    std::string relPath;
    std::string oldRelPath;
    int64_t     version = 0;
    int64_t     size = 0;
    int64_t     mtime = 0;
    std::string contentHash;
    std::string source;
    bool        isDir = false;
};

/** 初始清单条目。 */
struct SyncManifestItem {
    std::string relPath;
    int64_t     version = 0;
    int64_t     size = 0;
    int64_t     mtime = 0;
    std::string contentHash;
    bool        isDir = false;
};

/**
 * 同步服务（P4.0 骨架）。
 *
 * 负责设备令牌、文件夹配对与游标、增量变更/初始清单查询；
 * 上传/删除/移动等写入沿用 `CFileService` 与 `fs_changes`（P4.1 接入）。
 *
 * 设备 token：`CryptoRandomHex(32)` 生成，仅返回一次；库中存 SHA-256 hex。
 */
class CSyncService : public IModule {
public:
    CSyncService();
    ~CSyncService() override;

    // ---- IModule ----
    const char* Name() const override { return "sync"; }
    bool Init(CApplication& app) override;
    void Stop() override;

    // ---- 生命周期（Init 与单元测试共用） ----
    bool Open(const DbConfig& config, std::string& error);
    void Close();
    bool InitSchema(std::string& error);

    const SyncConfig& Config() const { return m_config; }
    void SetConfig(const SyncConfig& config) { m_config = config; }

    // ---- 设备 ----
    /** 注册设备：返回明文 token（仅此一次），库中保存 SHA-256。 */
    bool CreateDevice(const std::string& user, const std::string& name,
                      const std::string& platform, std::string& token,
                      SyncDevice& out, std::string& error);
    bool VerifyDeviceToken(const std::string& token, SyncDevice& out,
                           std::string& error);
    bool RevokeDevice(const std::string& user, int64_t id, std::string& error);
    bool ListDevices(const std::string& user, std::vector<SyncDevice>& out,
                     std::string& error);
    /** 管理员：列出所有用户的设备（含 user 字段）。 */
    bool ListAllDevices(std::vector<SyncDevice>& out, std::string& error);

    // ---- 文件夹 ----
    bool CreateFolder(const std::string& user, const std::string& name,
                      const std::string& rootKey, const std::string& relPath,
                      const std::string& direction, const std::string& ignoreJson,
                      SyncFolder& out, std::string& error);
    bool ListFolders(const std::string& user, int64_t deviceId,
                     std::vector<SyncFolder>& out, std::string& error);
    bool GetFolder(const std::string& user, int64_t deviceId, int64_t folderId,
                   SyncFolder& out, std::string& error);
    bool DeleteFolder(const std::string& user, int64_t id, std::string& error);
    /** PATCH /folders/{id}：paused / direction / ignore（仅 owner 可改）。 */
    bool UpdateFolder(const std::string& user, int64_t folderId,
                      const SyncFolderPatch& patch, SyncFolder& out,
                      std::string& error);

    // ---- 文件夹共享（对齐 Syncthing 文件夹分享给其他设备/用户）----
    /** owner 把文件夹共享给 targetUser（targetUser 校验由 API 层做）。 */
    bool ShareFolder(const std::string& owner, int64_t folderId,
                     const std::string& targetUser, bool canWrite,
                     std::string& error);
    bool UnshareFolder(const std::string& owner, int64_t folderId,
                       const std::string& targetUser, std::string& error);
    bool ListFolderUsers(const std::string& owner, int64_t folderId,
                         std::vector<std::pair<std::string, bool>>& out,
                         std::string& error);

    // ---- 增量 ----
    /**
     * 游标之后的变更（按文件夹根/前缀过滤）。
     * @param cursor    0 = 使用该设备已保存的游标
     * @param nextCursor 本次返回的最大 seq（无变更时保持原游标）
     * @param reset      游标早于日志保留期（客户端应改走 manifest）
     */
    bool Changes(const SyncDevice& device, int64_t folderId, int64_t cursor, int limit,
                 std::vector<SyncChangeItem>& out, int64_t& nextCursor, bool& hasMore,
                 bool& reset, std::string& error);

    /** 初始清单：按 rel_path 升序分页（after 为空 = 从头）。 */
    bool Manifest(const SyncDevice& device, int64_t folderId, const std::string& after,
                  int limit, std::vector<SyncManifestItem>& out, std::string& nextAfter,
                  bool& hasMore, std::string& error);

    CDatabase& Db() { return m_db; }

private:
    bool SaveCursor(int64_t deviceId, int64_t folderId, int64_t cursor);
    bool LoadSyncCursor(int64_t deviceId, int64_t folderId, int64_t& cursor);
    int64_t OldestRetainedSeq();

    CDatabase m_db;
    SyncConfig m_config;
    bool m_opened = false;
};

} // namespace linas

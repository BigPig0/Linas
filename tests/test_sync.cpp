/**
 * 同步服务（src/sync）单元测试：设备令牌、文件夹配对、增量/清单游标。
 */
#include "test_framework.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "database.h"
#include "fs_service.h"
#include "sync_service.h"

#ifndef _WIN32
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace linas;

namespace {

std::string TempRoot() {
#ifndef _WIN32
    return "/tmp/linas_test_sync_" + std::to_string(static_cast<long>(::getpid()));
#else
    return "/tmp/linas_test_sync_win";
#endif
}

void ResetDir(const std::string& path) {
    std::error_code ec;
    fs::remove_all(path, ec);
    fs::create_directories(path, ec);
}

void WriteFile(const std::string& path, const std::string& content) {
    std::error_code ec;
    fs::create_directories(fs::path(path).parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << content;
}

std::string ReadAll(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

DbConfig SqliteConfig(const std::string& file) {
    DbConfig config;
    config.backend = DbBackend::Sqlite;
    config.file = file;
    return config;
}

/** 同步服务 + 文件服务共用同一个 sqlite 文件（各自一条连接）。 */
class ScopedEnv {
public:
    ScopedEnv() {
        root = TempRoot();
        ResetDir(root);
        std::error_code ec;
        for(const char* suffix : {"", "-wal", "-shm"})
            fs::remove(root + ".db" + suffix, ec);

        fs::create_directories(root + "/.users/admin", ec);

        const DbConfig db = SqliteConfig(root + ".db");

        FsConfig fsConfig;
        fsConfig.filesRoot = root;
        fs.SetConfig(fsConfig);
        std::string error;
        fsOk = fs.Open(db, error);

        SyncConfig syncConfig;
        syncConfig.roots = {"@private"};
        sync.SetConfig(syncConfig);
        syncOk = sync.Open(db, error);
    }

    ~ScopedEnv() {
        sync.Close();
        fs.Close();
        std::error_code ec;
        fs::remove_all(root, ec);
        for(const char* suffix : {"", "-wal", "-shm"})
            fs::remove(root + ".db" + suffix, ec);
    }

    std::string root;
    CFileService fs;
    CSyncService sync;
    bool fsOk = false;
    bool syncOk = false;
};

} // namespace

TEST_CASE(Sync_Device_Token_Lifecycle) {
    ScopedEnv env;
    CHECK(env.syncOk);

    std::string token;
    SyncDevice device;
    std::string error;
    CHECK(env.sync.CreateDevice("admin", "laptop", "linux", token, device, error));
    CHECK_EQ(device.user, std::string("admin"));
    CHECK_EQ(device.name, std::string("laptop"));
    CHECK_EQ(device.platform, std::string("linux"));
    CHECK_EQ(token.size(), static_cast<size_t>(64));
    CHECK(device.id > 0);

    SyncDevice verified;
    CHECK(env.sync.VerifyDeviceToken(token, verified, error));
    CHECK_EQ(verified.id, device.id);
    CHECK_EQ(verified.user, std::string("admin"));

    SyncDevice wrong;
    CHECK(!env.sync.VerifyDeviceToken(std::string(64, 'a'), wrong, error));

    std::vector<SyncDevice> devices;
    CHECK(env.sync.ListDevices("admin", devices, error));
    CHECK_EQ(devices.size(), static_cast<size_t>(1));
    CHECK_EQ(devices[0].name, std::string("laptop"));

    CHECK(env.sync.RevokeDevice("admin", device.id, error));
    CHECK(!env.sync.VerifyDeviceToken(token, verified, error));
    CHECK(env.sync.ListDevices("admin", devices, error));
    CHECK(devices[0].revoked);

    // 不能吊销别人的设备
    std::string otherToken;
    SyncDevice other;
    CHECK(env.sync.CreateDevice("bob", "pc", "windows", otherToken, other, error));
    CHECK(env.sync.RevokeDevice("admin", other.id, error));   // 无效但成功
    SyncDevice bobDevice;
    CHECK(env.sync.VerifyDeviceToken(otherToken, bobDevice, error));
}

TEST_CASE(Sync_Folder_Validation) {
    ScopedEnv env;
    CHECK(env.syncOk);

    std::string token;
    SyncDevice device;
    std::string error;
    CHECK(env.sync.CreateDevice("admin", "laptop", "linux", token, device, error));

    SyncFolder folder;
    CHECK(env.sync.CreateFolder("admin", "notes", "@private", "notes",
                                        "two-way", "[]", folder, error));
    CHECK(folder.id > 0);
    CHECK_EQ(folder.root, std::string("@private"));
    CHECK_EQ(folder.relPath, std::string("notes"));
    CHECK_EQ(folder.name, std::string("notes"));

    // 重复配对 / 非白名单根 / 非法方向
    CHECK(!env.sync.CreateFolder("admin", "dup", "@private", "notes", "two-way",
                                         "", folder, error));
    CHECK(!env.sync.CreateFolder("admin", "bad", "share:nope", "", "down", "",
                                         folder, error));
    CHECK(!env.sync.CreateFolder("admin", "bad", "@private", "", "sideways", "",
                                         folder, error));
    CHECK(!env.sync.CreateFolder("admin", "bad", "@private", ".linas-tmp", "down",
                                         "", folder, error));

    std::vector<SyncFolder> folders;
    CHECK(env.sync.ListFolders("admin", device.id, folders, error));
    CHECK_EQ(folders.size(), static_cast<size_t>(1));
    CHECK_EQ(folders[0].cursor, static_cast<int64_t>(0));

    // 每人上限 1：再建即失败
    SyncConfig config = env.sync.Config();
    config.maxFoldersPerUser = 1;
    env.sync.SetConfig(config);
    CHECK(!env.sync.CreateFolder("admin", "second", "@private", "", "down", "",
                                         folder, error));

    // 删除后游标与配对一起清掉
    CHECK(env.sync.DeleteFolder("admin", folders[0].id, error));
    CHECK(env.sync.ListFolders("admin", device.id, folders, error));
    CHECK(folders.empty());
}

TEST_CASE(Sync_Folder_Pause_And_Update) {
    ScopedEnv env;
    CHECK(env.syncOk);

    std::string token;
    SyncDevice device;
    std::string error;
    CHECK(env.sync.CreateDevice("admin", "laptop", "linux", token, device, error));
    SyncFolder folder;
    CHECK(env.sync.CreateFolder("admin", "notes", "@private", "notes", "two-way",
                                "[]", folder, error));

    // PATCH：暂停
    SyncFolderPatch patch;
    patch.hasPaused = true;
    patch.paused = true;
    SyncFolder updated;
    CHECK(env.sync.UpdateFolder("admin", folder.id, patch, updated, error));
    CHECK(updated.paused);

    // 暂停后 changes 返回空、游标不动
    CHECK(env.fs.Mkdir("@private", "admin", "notes", nullptr, error));
    CHECK(env.fs.WriteFile("@private", "admin", "notes/a.txt", "aaa", "", nullptr, error));
    std::vector<SyncChangeItem> changes;
    int64_t cursor = 0;
    bool hasMore = false;
    bool reset = false;
    CHECK(env.sync.Changes(device, folder.id, 0, 100, changes, cursor, hasMore,
                           reset, error));
    CHECK(changes.empty());
    CHECK_EQ(cursor, static_cast<int64_t>(0));

    // 恢复后能拉到
    patch.hasPaused = true;
    patch.paused = false;
    CHECK(env.sync.UpdateFolder("admin", folder.id, patch, updated, error));
    CHECK(!updated.paused);
    CHECK(env.sync.Changes(device, folder.id, 0, 100, changes, cursor, hasMore, reset,
                           error));
    CHECK(!changes.empty());

    // 方向改 down → owner 自己也变只读；非法方向被拒
    patch = SyncFolderPatch();
    patch.direction = "down";
    CHECK(env.sync.UpdateFolder("admin", folder.id, patch, updated, error));
    CHECK_EQ(updated.direction, std::string("down"));
    CHECK(!updated.canWrite);
    patch.direction = "sideways";
    CHECK(!env.sync.UpdateFolder("admin", folder.id, patch, updated, error));

    // 非 owner 不能改
    patch = SyncFolderPatch();
    patch.hasPaused = true;
    CHECK(!env.sync.UpdateFolder("bob", folder.id, patch, updated, error));
}

TEST_CASE(Sync_Folder_Sharing) {
    ScopedEnv env;
    CHECK(env.syncOk);

    std::string error;
    CHECK(env.fs.Mkdir("@private", "admin", "docs", nullptr, error));
    CHECK(env.fs.WriteFile("@private", "admin", "docs/a.txt", "aaa", "", nullptr, error));

    std::string token;
    SyncDevice adminDevice;
    CHECK(env.sync.CreateDevice("admin", "laptop", "linux", token, adminDevice, error));
    std::string bobToken;
    SyncDevice bobDevice;
    CHECK(env.sync.CreateDevice("bob", "pc", "linux", bobToken, bobDevice, error));

    SyncFolder folder;
    CHECK(env.sync.CreateFolder("admin", "docs", "@private", "docs", "two-way", "[]",
                                folder, error));

    // 共享前 bob 看不到
    std::vector<SyncFolder> bobFolders;
    CHECK(env.sync.ListFolders("bob", bobDevice.id, bobFolders, error));
    CHECK(bobFolders.empty());

    // 非 owner 不能共享；共享未知用户名不做校验（API 层职责）
    CHECK(!env.sync.ShareFolder("bob", folder.id, "admin", true, error));
    CHECK(env.sync.ShareFolder("admin", folder.id, "bob", false, error));

    // bob 可见（只读），且能拉增量与清单
    CHECK(env.sync.ListFolders("bob", bobDevice.id, bobFolders, error));
    CHECK_EQ(bobFolders.size(), static_cast<size_t>(1));
    CHECK_EQ(bobFolders[0].owner, std::string("admin"));
    CHECK(!bobFolders[0].canWrite);

    std::vector<SyncChangeItem> changes;
    int64_t cursor = 0;
    bool hasMore = false;
    bool reset = false;
    CHECK(env.sync.Changes(bobDevice, folder.id, 0, 100, changes, cursor, hasMore,
                           reset, error));
    CHECK(!changes.empty());
    std::vector<SyncManifestItem> items;
    std::string nextAfter;
    CHECK(env.sync.Manifest(bobDevice, folder.id, "", 100, items, nextAfter, hasMore,
                            error));
    bool hasA = false;
    for(const auto& item : items) {
        if(item.relPath == "docs/a.txt")
            hasA = true;
    }
    CHECK(hasA);

    // 共享列表与取消共享
    std::vector<std::pair<std::string, bool>> users;
    CHECK(env.sync.ListFolderUsers("admin", folder.id, users, error));
    CHECK_EQ(users.size(), static_cast<size_t>(1));
    CHECK_EQ(users[0].first, std::string("bob"));
    CHECK(!users[0].second);
    CHECK(env.sync.UnshareFolder("admin", folder.id, "bob", error));
    CHECK(env.sync.ListFolders("bob", bobDevice.id, bobFolders, error));
    CHECK(bobFolders.empty());

    // 删除配对时共享行一并清理
    CHECK(env.sync.ShareFolder("admin", folder.id, "bob", true, error));
    CHECK(env.sync.DeleteFolder("admin", folder.id, error));
    auto rows = env.sync.Db().Query(
        "SELECT COUNT(*) FROM sync_folder_users WHERE folder_id="
        + std::to_string(folder.id) + ";");
    CHECK(rows != nullptr && rows->Next());
    CHECK_EQ(rows->GetInt64(1), static_cast<int64_t>(0));
}

TEST_CASE(Sync_Changes_And_Manifest) {
    ScopedEnv env;
    CHECK(env.fsOk);
    CHECK(env.syncOk);

    std::string error;
    CHECK(env.fs.Mkdir("@private", "admin", "sub", nullptr, error));
    CHECK(env.fs.WriteFile("@private", "admin", "a.txt", "aaa", "", nullptr, error));
    CHECK(env.fs.WriteFile("@private", "admin", "sub/b.txt", "bbb", "", nullptr, error));

    std::string token;
    SyncDevice device;
    CHECK(env.sync.CreateDevice("admin", "laptop", "linux", token, device, error));
    SyncFolder folder;
    CHECK(env.sync.CreateFolder("admin", "sub", "@private", "sub", "two-way",
                                        "[]", folder, error));

    // 清单：只含 sub 前缀，按路径升序
    std::vector<SyncManifestItem> items;
    std::string nextAfter;
    bool hasMore = false;
    CHECK(env.sync.Manifest(device, folder.id, "", 100, items, nextAfter, hasMore,
                                    error));
    CHECK(!hasMore);
    bool hasB = false;
    bool hasA = false;
    for(const auto& item : items) {
        if(item.relPath == "sub/b.txt") {
            hasB = true;
            CHECK(!item.isDir);
            CHECK_EQ(item.contentHash.size(), static_cast<size_t>(64));
        }
        if(item.relPath == "a.txt")
            hasA = true;
    }
    CHECK(hasB);
    CHECK(!hasA);

    // 分页：limit=1
    CHECK(env.sync.Manifest(device, folder.id, "", 1, items, nextAfter, hasMore,
                                    error));
    CHECK_EQ(items.size(), static_cast<size_t>(1));
    CHECK(hasMore);
    const std::string first = nextAfter;
    CHECK(!first.empty());

    // 增量：create（sub、sub/b.txt）+ 覆盖写 update
    CHECK(env.fs.WriteFile("@private", "admin", "sub/b.txt", "bbb2", "", nullptr, error));
    std::vector<SyncChangeItem> changes;
    int64_t cursor = 0;
    bool reset = false;
    CHECK(env.sync.Changes(device, folder.id, 0, 100, changes, cursor, hasMore,
                                   reset, error));
    CHECK(!reset);
    CHECK(!changes.empty());
    CHECK(cursor > 0);
    bool sawUpdate = false;
    for(const auto& item : changes) {
        CHECK(item.relPath.rfind("sub", 0) == 0);
        if(item.relPath == "sub/b.txt" && item.op == "update")
            sawUpdate = true;
    }
    CHECK(sawUpdate);
    CHECK_EQ(changes.back().seq, cursor);

    // 游标保存：下次不传 cursor 也能续上
    std::vector<SyncChangeItem> again;
    int64_t next = 0;
    CHECK(env.sync.Changes(device, folder.id, 0, 100, again, next, hasMore, reset,
                                   error));
    CHECK(again.empty());
    CHECK_EQ(next, cursor);

    // 改名：old_rel_path 也命中前缀
    CHECK(env.fs.Rename("@private", "admin", "sub/b.txt", "sub/c.txt", false, nullptr, error));
    CHECK(env.sync.Changes(device, folder.id, cursor, 100, changes, cursor,
                                   hasMore, reset, error));
    bool sawRename = false;
    for(const auto& item : changes) {
        if(item.op == "rename") {
            sawRename = true;
            CHECK_EQ(item.oldRelPath, std::string("sub/b.txt"));
            CHECK_EQ(item.relPath, std::string("sub/c.txt"));
        }
    }
    CHECK(sawRename);

    // 日志过期 → reset
    {
        CDatabase db;
        DbConfig config = SqliteConfig(env.root + ".db");
        CHECK(db.Open(config));
        CHECK(db.Execute("UPDATE fs_changes SET ts=1;"));
        db.Close();
    }
    SyncConfig syncConfig = env.sync.Config();
    syncConfig.changeRetentionDays = 1;
    env.sync.SetConfig(syncConfig);
    CHECK(env.sync.Changes(device, folder.id, cursor, 100, changes, next, hasMore,
                                   reset, error));
    CHECK(reset);
}

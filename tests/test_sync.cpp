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
#include "fs_blocks.h"
#include "fs_service.h"
#include "sync_ignore.h"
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
    CHECK(env.sync.CreateFolder("admin", "notes", "@private", "Sync/notes",
                                        "two-way", "[]", folder, error));
    CHECK(folder.id > 0);
    CHECK_EQ(folder.root, std::string("@private"));
    CHECK_EQ(folder.relPath, std::string("Sync/notes"));
    CHECK_EQ(folder.name, std::string("notes"));

    // 重复配对 / 非法根 / 非法方向 / 必须在同步文件夹内
    CHECK(!env.sync.CreateFolder("admin", "dup", "@private", "Sync/notes", "two-way",
                                         "", folder, error));
    // 同步只能在用户网盘 @private 内（不支持共享根）
    CHECK(!env.sync.CreateFolder("admin", "bad", "share:nope", "", "down", "",
                                         folder, error));
    CHECK(!env.sync.CreateFolder("admin", "bad", "@private", "", "sideways", "",
                                         folder, error));
    CHECK(!env.sync.CreateFolder("admin", "bad", "@private", ".linas-tmp", "down",
                                         "", folder, error));
    // 网盘根与同步文件夹外的目录不可配对；同步根本身可以
    CHECK(!env.sync.CreateFolder("admin", "bad", "@private", "notes", "down", "",
                                         folder, error));
    CHECK(!env.sync.CreateFolder("admin", "bad", "@private", "Other/sub", "down", "",
                                         folder, error));
    CHECK(env.sync.CreateFolder("admin", "all", "@private", "Sync", "down", "",
                                         folder, error));
    CHECK(env.sync.DeleteFolder("admin", folder.id, error));

    std::vector<SyncFolder> folders;
    CHECK(env.sync.ListFolders("admin", device.id, folders, error));
    CHECK_EQ(folders.size(), static_cast<size_t>(1));
    CHECK_EQ(folders[0].cursor, static_cast<int64_t>(0));

    // 每人上限 1：再建即失败
    SyncConfig config = env.sync.Config();
    config.maxFoldersPerUser = 1;
    env.sync.SetConfig(config);
    CHECK(!env.sync.CreateFolder("admin", "second", "@private", "Sync/second", "down",
                                         "", folder, error));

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
    CHECK(env.sync.CreateFolder("admin", "notes", "@private", "Sync/notes", "two-way",
                                "[]", folder, error));

    // PATCH：暂停
    SyncFolderPatch patch;
    patch.hasPaused = true;
    patch.paused = true;
    SyncFolder updated;
    CHECK(env.sync.UpdateFolder("admin", folder.id, patch, updated, error));
    CHECK(updated.paused);

    // 暂停后 changes 返回空、游标不动
    CHECK(env.fs.Mkdir("@private", "admin", "Sync", nullptr, error));
    CHECK(env.fs.Mkdir("@private", "admin", "Sync/notes", nullptr, error));
    CHECK(env.fs.WriteFile("@private", "admin", "Sync/notes/a.txt", "aaa", "", nullptr, error));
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

TEST_CASE(Sync_Ignore_Matcher) {
    using linas::CSyncIgnore;
    CSyncIgnore ignore;
    ignore.Parse("// 注释\n\n!keep.log\n*.log\n.git\n(?d)temp\n(?i)readme\n"
                 "/rootonly.txt\na?c\n[!x]y\n[z-a]\n**/deep.txt\n~$office.xlsx\n"
                 ".DS_Store\nThumbs.db\n");
    CHECK_EQ(ignore.Lines().size(), static_cast<size_t>(13));
    bool sawBad = false;
    for(const auto& line : ignore.Lines()) {
        if(!line.ok)
            sawBad = true;
    }
    CHECK(sawBad);                                    // [z-a] 反向区间 → 跳过

    CHECK_EQ(ignore.Match("a.log"), 1);               // *.log 任意层级
    CHECK_EQ(ignore.Match("sub/a.log"), 1);
    CHECK_EQ(ignore.Match("keep.log"), -1);           // 反选在前：显式不忽略
    CHECK_EQ(ignore.Match("sub/keep.log"), -1);
    CHECK_EQ(ignore.Match(".git/x"), 1);              // .git 目录 → 子树忽略
    CHECK_EQ(ignore.Match(".git/sub/x"), 1);
    CHECK_EQ(ignore.Match(".git"), 1);                // 目录本身也忽略
    CHECK_EQ(ignore.Match(".gitignore"), 0);          // 不误伤
    CHECK_EQ(ignore.Match("temp/f"), 1);              // (?d) 目录 → 子树忽略
    CHECK_EQ(ignore.Match("temp"), 1);
    CHECK_EQ(ignore.Match("README"), 1);              // (?i)
    CHECK_EQ(ignore.Match("readme"), 1);
    CHECK_EQ(ignore.Match("rootonly.txt"), 1);        // / 锚定根
    CHECK_EQ(ignore.Match("sub/rootonly.txt"), 0);
    CHECK_EQ(ignore.Match("abc"), 1);                 // a?c
    CHECK_EQ(ignore.Match("a/c"), 0);                 // ? 不跨 /
    CHECK_EQ(ignore.Match("by"), 1);                  // [!x]y
    CHECK_EQ(ignore.Match("xy"), 0);
    CHECK_EQ(ignore.Match("x/deep.txt"), 1);          // **/deep.txt
    CHECK_EQ(ignore.Match("deep.txt"), 1);
    CHECK_EQ(ignore.Match("~$office.xlsx"), 1);       // 内置
    CHECK_EQ(ignore.Match("x/.DS_Store"), 1);
    CHECK_EQ(ignore.Match("Thumbs.db"), 1);
    CHECK_EQ(ignore.Match("normal.txt"), 0);

    // 旧 JSON 数组列格式兼容
    CHECK_EQ(CSyncIgnore::ColumnToText("[\"*.log\",\"x\"]"),
             std::string("*.log\nx"));
    CHECK_EQ(CSyncIgnore::ColumnToText("*.log"), std::string("*.log"));}

TEST_CASE(Sync_Ignore_Filtering) {
    ScopedEnv env;
    CHECK(env.fsOk);
    CHECK(env.syncOk);

    std::string error;
    CHECK(env.fs.Mkdir("@private", "admin", "Sync", nullptr, error));
    CHECK(env.fs.Mkdir("@private", "admin", "Sync/w", nullptr, error));
    CHECK(env.fs.WriteFile("@private", "admin", "Sync/w/keep.txt", "k", "", nullptr, error));
    CHECK(env.fs.WriteFile("@private", "admin", "Sync/w/drop.log", "d", "", nullptr, error));
    CHECK(env.fs.Mkdir("@private", "admin", "Sync/w/.git", nullptr, error));
    CHECK(env.fs.WriteFile("@private", "admin", "Sync/w/.git/x", "x", "", nullptr, error));

    std::string token;
    SyncDevice device;
    CHECK(env.sync.CreateDevice("admin", "laptop", "linux", token, device, error));
    SyncFolder folder;
    // 旧 JSON 数组格式（兼容既有客户端）
    CHECK(env.sync.CreateFolder("admin", "w", "@private", "Sync/w", "two-way",
                                "[\"*.log\",\".git\"]", folder, error));

    // 清单：忽略项被过滤（保留配对根目录行与普通文件）
    std::vector<SyncManifestItem> items;
    std::string nextAfter;
    bool hasMore = false;
    CHECK(env.sync.Manifest(device, folder.id, "", 100, items, nextAfter, hasMore,
                            error));
    CHECK(!hasMore);
    CHECK_EQ(items.size(), static_cast<size_t>(2));
    for(const auto& item : items) {
        CHECK(item.relPath != std::string("Sync/w/drop.log"));
        CHECK(item.relPath != std::string("Sync/w/.git"));
    }

    // 增量：忽略项被过滤，但游标推进到最新
    CHECK(env.fs.WriteFile("@private", "admin", "Sync/w/more.txt", "m", "", nullptr, error));
    std::vector<SyncChangeItem> changes;
    int64_t cursor = 0;
    bool reset = false;
    CHECK(env.sync.Changes(device, folder.id, 0, 100, changes, cursor, hasMore, reset,
                           error));
    CHECK(!reset);
    CHECK(cursor > 0);
    // 可见变更 = 目录 + keep.txt + more.txt；drop.log/.git 被过滤
    CHECK_EQ(changes.size(), static_cast<size_t>(3));
    for(const auto& item : changes) {
        CHECK(item.relPath == std::string("Sync/w")
              || item.relPath == std::string("Sync/w/keep.txt")
              || item.relPath == std::string("Sync/w/more.txt"));
    }

    // 分页不漏项：新设备从头、limit=1（含被过滤行）逐页取完
    std::string token2;
    SyncDevice device2;
    CHECK(env.sync.CreateDevice("admin", "pc", "linux", token2, device2, error));
    std::vector<SyncChangeItem> paged;
    int64_t pageCursor = 0;
    bool pageMore = false;
    int pages = 0;
    int64_t prev = -1;
    CHECK(env.sync.Changes(device2, folder.id, 0, 1, paged, pageCursor, pageMore,
                           reset, error));
    ++pages;
    while(pageMore && pages < 50) {
        prev = pageCursor;
        CHECK(env.sync.Changes(device2, folder.id, pageCursor, 1, paged, pageCursor,
                               pageMore, reset, error));
        CHECK(paged.empty() || paged.back().seq > prev);
        ++pages;
    }
    CHECK(!pageMore);
    CHECK(pages >= 2);

    // PATCH 成 .stignore 文本格式后同样生效
    SyncFolderPatch patch;
    patch.ignoreJson = "*.log\nmore.txt";
    SyncFolder updated;
    CHECK(env.sync.UpdateFolder("admin", folder.id, patch, updated, error));
    CHECK_EQ(updated.ignoreJson, std::string("*.log\nmore.txt"));
    CHECK(env.sync.Manifest(device, folder.id, "", 100, items, nextAfter, hasMore,
                            error));
    // 新规则只滤 *.log 与 more.txt；.git 不再被忽略
    CHECK_EQ(items.size(), static_cast<size_t>(4));
    for(const auto& item : items) {
        CHECK(item.relPath != std::string("Sync/w/more.txt"));
        CHECK(item.relPath != std::string("Sync/w/drop.log"));
    }
}

TEST_CASE(Sync_Blocks_And_Delta) {
    using linas::BlockSizeFor;
    using linas::ComputeBlocks;
    using linas::AssembleDelta;
    std::string error;

    // 块尺寸阶梯（对齐 Syncthing BlockSize：≤2000 块，128K–16M）
    CHECK_EQ(BlockSizeFor(100 * 1024), 128 * 1024);
    CHECK_EQ(BlockSizeFor(300LL * 1024 * 1024), 256 * 1024);
    CHECK_EQ(BlockSizeFor(1024LL * 1024 * 1024), 1024 * 1024);
    CHECK_EQ(BlockSizeFor(10LL * 1024 * 1024 * 1024), 8 * 1024 * 1024);
    // 保留规则：新旧相差 ≤2× 沿用旧档
    CHECK_EQ(BlockSizeFor(1024LL * 1024 * 1024, 512 * 1024), 512 * 1024);
    CHECK_EQ(BlockSizeFor(300LL * 1024 * 1024, 128 * 1024), 128 * 1024);
    CHECK_EQ(BlockSizeFor(4096LL * 1024 * 1024, 512 * 1024), 4 * 1024 * 1024);

    const std::string root = "/tmp/linas_test_blocks_" +
                             std::to_string(static_cast<long>(::getpid()));
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root, ec);

    // 构造 1MB + 17 字节文件：块 128K → 9 块（8×128K + 17B）
    const int bs = 128 * 1024;
    std::string big(128 * 1024 * 8 + 17, '\0');
    for(size_t i = 0; i < big.size(); ++i)
        big[i] = static_cast<char>((i * 31 + (i / 7919)) % 251);
    const std::string basisFile = root + "/basis.bin";
    WriteFile(basisFile, big);

    std::vector<FsBlock> basisBlocks;
    std::string basisHash;
    CHECK(ComputeBlocks(basisFile, bs, basisBlocks, basisHash, error));
    CHECK_EQ(basisBlocks.size(), static_cast<size_t>(9));
    CHECK_EQ(basisBlocks.back().size, 17);
    CHECK_EQ(basisBlocks.back().offset,
             static_cast<int64_t>(bs) * 8);
    CHECK_EQ(basisHash.size(), static_cast<size_t>(64));

    // 目标：改第 2 块与第 8 块，其余与 basis 相同
    std::string target = big;
    for(size_t i = 128 * 1024 * 2; i < 128 * 1024 * 3; ++i)
        target[i] = static_cast<char>((i * 7) % 241);
    for(size_t i = 128 * 1024 * 8; i < 128 * 1024 * 8 + 17; ++i)
        target[i] = static_cast<char>((i * 13) % 233);
    const std::string targetFile = root + "/target.bin";
    WriteFile(targetFile, target);

    std::vector<FsBlock> targetBlocks;
    std::string targetHash;
    CHECK(ComputeBlocks(targetFile, bs, targetBlocks, targetHash, error));
    CHECK_EQ(targetHash.size(), static_cast<size_t>(64));
    CHECK(targetHash != basisHash);
    int sameCount = 0;
    for(size_t i = 0; i < targetBlocks.size(); ++i) {
        if(targetBlocks[i].hash == basisBlocks[i].hash)
            ++sameCount;
    }
    CHECK_EQ(sameCount, 7);                       // 只改了 2 块

    // 模拟增量：上传流 = 目标缺失块（idx 2 与 8）拼接
    const std::string streamFile = root + "/stream.bin";
    std::string stream;
    stream += target.substr(128 * 1024 * 2, 128 * 1024);
    stream += target.substr(128 * 1024 * 8, 17);
    WriteFile(streamFile, stream);

    const std::string outPath = root + "/assembled.bin";
    std::vector<FsBlock> targets = targetBlocks;   // 服务器按 tsize/bs 推算尺寸
    for(auto& t : targets) {
        t.offset = static_cast<int64_t>(t.idx) * bs;
        t.size = static_cast<int>(std::min<int64_t>(static_cast<int64_t>(bs),
                                                    static_cast<int64_t>(target.size())
                                                        - t.offset));
    }
    CHECK(AssembleDelta(basisFile, basisBlocks, targets, streamFile, outPath,
                        targetHash, error));
    CHECK_EQ(ReadAll(outPath), target);

    // 篡改流内容 → 哈希校验失败
    std::string bad = stream;
    bad[0] = static_cast<char>(bad[0] + 1);
    WriteFile(streamFile, bad);
    CHECK(!AssembleDelta(basisFile, basisBlocks, targets, streamFile, outPath,
                         targetHash, error));

    // 整文件哈希不符（basis 被换）→ 失败
    WriteFile(streamFile, stream);
    std::vector<FsBlock> wrongBasis;
    const std::string wrongFile = root + "/wrong.bin";
    WriteFile(wrongFile, std::string(128 * 1024 * 8 + 17, 'z'));
    std::string ignore;
    CHECK(ComputeBlocks(wrongFile, bs, wrongBasis, ignore, error));
    CHECK(!AssembleDelta(wrongFile, wrongBasis, targets, streamFile, outPath,
                         targetHash, error));

    fs::remove_all(root, ec);
}

TEST_CASE(Sync_Blocks_Index_Backfill) {
    ScopedEnv env;
    CHECK(env.fsOk);
    CHECK(env.syncOk);

    std::string error;
    CHECK(env.fs.Mkdir("@private", "admin", "Sync", nullptr, error));
    CHECK(env.fs.Mkdir("@private", "admin", "Sync/d", nullptr, error));
    CHECK(env.fs.WriteFile("@private", "admin", "Sync/d/f.bin", std::string(500 * 1024, 'x'),
                           "", nullptr, error));

    // 写路径自动生成块索引
    FsEntry entry;
    CHECK(env.fs.Stat("@private", "admin", "Sync/d/f.bin", entry, error));
    CHECK(entry.id > 0);
    int blockSize = 0;
    std::vector<FsBlock> blocks;
    CHECK(env.fs.LoadBlocks(entry.id, blockSize, blocks, error));
    CHECK_EQ(blockSize, 128 * 1024);
    CHECK_EQ(blocks.size(), static_cast<size_t>(4));   // 500K / 128K = 4 块
    CHECK_EQ(blocks.back().size, 500 * 1024 - 128 * 1024 * 3);
    CHECK_EQ(entry.contentHash.size(), static_cast<size_t>(64));
    CHECK_EQ(blocks.front().hash.size(), static_cast<size_t>(64));

    // manifest 带 blockSize
    std::string token;
    SyncDevice device;
    CHECK(env.sync.CreateDevice("admin", "laptop", "linux", token, device, error));
    SyncFolder folder;
    CHECK(env.sync.CreateFolder("admin", "d", "@private", "Sync/d", "two-way", "[]",
                                folder, error));
    std::vector<SyncManifestItem> items;
    std::string nextAfter;
    bool hasMore = false;
    CHECK(env.sync.Manifest(device, folder.id, "", 100, items, nextAfter, hasMore,
                            error));
    bool sawFile = false;
    for(const auto& item : items) {
        if(item.relPath == "Sync/d/f.bin") {
            sawFile = true;
            CHECK_EQ(item.blockSize, 128 * 1024);
        }
    }
    CHECK(sawFile);

    // 改名后条目 id 不变、块索引复用（不重算）
    CHECK(env.fs.Rename("@private", "admin", "Sync/d/f.bin", "Sync/d/g.bin", false, nullptr,
                        error));
    FsEntry moved;
    CHECK(env.fs.Stat("@private", "admin", "Sync/d/g.bin", moved, error));
    CHECK_EQ(moved.id, entry.id);
    std::vector<FsBlock> blocks2;
    int bs2 = 0;
    CHECK(env.fs.LoadBlocks(moved.id, bs2, blocks2, error));
    CHECK_EQ(bs2, 128 * 1024);
    CHECK_EQ(blocks2.size(), blocks.size());
}

TEST_CASE(Sync_ModifiedBy) {
    ScopedEnv env;
    CHECK(env.fsOk);
    CHECK(env.syncOk);

    // 注入 actor：模拟设备令牌请求上下文
    env.fs.SetActorProvider([]() -> std::string { return "laptop"; });

    std::string error;
    CHECK(env.fs.Mkdir("@private", "admin", "Sync", nullptr, error));
    CHECK(env.fs.Mkdir("@private", "admin", "Sync/m", nullptr, error));
    CHECK(env.fs.WriteFile("@private", "admin", "Sync/m/a.txt", "aaa", "", nullptr, error));

    // fs_entries.modified_by 记录设备名
    FsEntry entry;
    CHECK(env.fs.Stat("@private", "admin", "Sync/m/a.txt", entry, error));
    CHECK_EQ(entry.modifiedBy, std::string("laptop"));

    // fs_changes.device_id 同步记录
    std::string token;
    SyncDevice device;
    CHECK(env.sync.CreateDevice("admin", "laptop", "linux", token, device, error));
    SyncFolder folder;
    CHECK(env.sync.CreateFolder("admin", "m", "@private", "Sync/m", "two-way", "[]",
                                folder, error));
    std::vector<SyncChangeItem> changes;
    int64_t cursor = 0;
    bool hasMore = false;
    bool reset = false;
    CHECK(env.sync.Changes(device, folder.id, 0, 100, changes, cursor, hasMore, reset,
                           error));
    int sawBy = 0;
    for(const auto& item : changes) {
        if(!item.by.empty()) {
            CHECK_EQ(item.by, std::string("laptop"));
            ++sawBy;
        }
    }
    CHECK(sawBy > 0);

    // 扫描/对账路径（无 actor）不覆盖原值
    env.fs.SetActorProvider([]() -> std::string { return ""; });
    FsEntry out;
    int64_t indexed = 0;
    CHECK(env.fs.IndexTree("@private", "admin", "Sync/m", &indexed, error));
    FsEntry again;
    CHECK(env.fs.Stat("@private", "admin", "Sync/m/a.txt", again, error));
    // 未变条目不重建索引；内容一致时 modified_by 保持 laptop
    CHECK_EQ(again.modifiedBy, std::string("laptop"));

    // manifest 带 by
    std::vector<SyncManifestItem> items;
    std::string nextAfter;
    CHECK(env.sync.Manifest(device, folder.id, "", 100, items, nextAfter, hasMore,
                            error));
    bool sawManifestBy = false;
    for(const auto& item : items) {
        if(item.relPath == "Sync/m/a.txt") {
            CHECK_EQ(item.by, std::string("laptop"));
            sawManifestBy = true;
        }
    }
    CHECK(sawManifestBy);

    // 版本历史 by：设备覆盖写产生快照，createdBy=设备名
    env.fs.SetActorProvider([]() -> std::string { return "laptop"; });
    CHECK(env.fs.WriteFile("@private", "admin", "Sync/m/a.txt", "aaa2", "", nullptr,
                           error));
    std::vector<FsVersion> versions;
    CHECK(env.fs.ListVersions("@private", "admin", "Sync/m/a.txt", versions, error));
    CHECK(!versions.empty());
    CHECK_EQ(versions.back().createdBy, std::string("laptop"));
}

TEST_CASE(Sync_Folder_Stats) {
    ScopedEnv env;
    CHECK(env.fsOk);
    CHECK(env.syncOk);

    std::string error;
    CHECK(env.fs.Mkdir("@private", "admin", "Sync", nullptr, error));
    CHECK(env.fs.Mkdir("@private", "admin", "Sync/s", nullptr, error));
    CHECK(env.fs.WriteFile("@private", "admin", "Sync/s/a.txt", "1", "", nullptr, error));
    CHECK(env.fs.WriteFile("@private", "admin", "Sync/s/b.txt", "22", "", nullptr, error));
    CHECK(env.fs.WriteFile("@private", "admin", "Sync/s/c.bin", std::string(100, '3'), "",
                           nullptr, error));

    std::string token;
    SyncDevice device;
    CHECK(env.sync.CreateDevice("admin", "laptop", "linux", token, device, error));
    SyncFolder folder;
    CHECK(env.sync.CreateFolder("admin", "s", "@private", "Sync/s", "two-way", "[]",
                                folder, error));

    // 初始：全局 3 文件 / 103 字节；未拉取 = mkdir + 3 写入 = 4 条
    CSyncService::SyncFolderStats stats;
    CHECK(env.sync.FolderStats(device, folder.id, stats, error));
    CHECK_EQ(stats.globalFiles, static_cast<int64_t>(3));
    CHECK_EQ(stats.globalBytes, static_cast<int64_t>(103));
    CHECK_EQ(stats.pendingChanges, static_cast<int64_t>(4));

    // 拉完后 pending 归零；前缀外不影响
    std::vector<SyncChangeItem> changes;
    int64_t cursor = 0;
    bool hasMore = false;
    bool reset = false;
    CHECK(env.sync.Changes(device, folder.id, 0, 100, changes, cursor, hasMore, reset,
                           error));
    CHECK(env.fs.WriteFile("@private", "admin", "outside.txt", "x", "", nullptr, error));
    CHECK(env.sync.FolderStats(device, folder.id, stats, error));
    CHECK_EQ(stats.pendingChanges, static_cast<int64_t>(0));

    // 日志保留期过期 → pending 仍为 0（游标语义不变）
    CHECK(env.sync.DeleteFolder("admin", folder.id, error));
    CHECK(env.sync.FolderStats(device, folder.id, stats, error) == false);
}

TEST_CASE(Sync_Changes_And_Manifest) {
    ScopedEnv env;
    CHECK(env.fsOk);
    CHECK(env.syncOk);

    std::string error;
    CHECK(env.fs.Mkdir("@private", "admin", "Sync", nullptr, error));
    CHECK(env.fs.Mkdir("@private", "admin", "Sync/sub", nullptr, error));
    CHECK(env.fs.WriteFile("@private", "admin", "a.txt", "aaa", "", nullptr, error));
    CHECK(env.fs.WriteFile("@private", "admin", "Sync/sub/b.txt", "bbb", "", nullptr, error));

    std::string token;
    SyncDevice device;
    CHECK(env.sync.CreateDevice("admin", "laptop", "linux", token, device, error));
    SyncFolder folder;
    CHECK(env.sync.CreateFolder("admin", "sub", "@private", "Sync/sub", "two-way",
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
        if(item.relPath == "Sync/sub/b.txt") {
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
    CHECK(env.fs.WriteFile("@private", "admin", "Sync/sub/b.txt", "bbb2", "", nullptr, error));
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
        CHECK(item.relPath.rfind("Sync/sub", 0) == 0);
        if(item.relPath == "Sync/sub/b.txt" && item.op == "update")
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
    CHECK(env.fs.Rename("@private", "admin", "Sync/sub/b.txt", "Sync/sub/c.txt", false, nullptr, error));
    CHECK(env.sync.Changes(device, folder.id, cursor, 100, changes, cursor,
                                   hasMore, reset, error));
    bool sawRename = false;
    for(const auto& item : changes) {
        if(item.op == "rename") {
            sawRename = true;
            CHECK_EQ(item.oldRelPath, std::string("Sync/sub/b.txt"));
            CHECK_EQ(item.relPath, std::string("Sync/sub/c.txt"));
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

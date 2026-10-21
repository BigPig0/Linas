/**
 * 备份相关单元测试：差异清单读写、多源拆分、跳过判定。
 */
#include "test_framework.h"

#include <filesystem>
#include <fstream>

#include "backup_index.h"
#include "backup_manager.h"
#include "bandwidth.h"

namespace fs = std::filesystem;
using namespace linas;

namespace {

void WriteText(const std::string& path, const std::string& text) {
    std::ofstream out(path);
    out << text;
}

std::string ReadText(const std::string& path) {
    std::ifstream in(path);
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

const std::string kIndexPath = "/tmp/linas_test_index.tsv";

} // namespace

TEST_CASE(Backup_IndexPathUnderTarget) {
    const std::string path = CBackupIndex::IndexPath("/data/backup");
    CHECK_CONTAINS(path, "/data/backup/");
    CHECK_CONTAINS(path, ".linas-backup-index");
}

TEST_CASE(Backup_IndexSaveAndLoadRoundTrip) {
    CBackupIndex::Map index;
    index["a.txt"] = {1000, 5, ""};
    index["dir/b.bin"] = {2000, 123456, "0123456789abcdef0123456789abcdef01234567"};
    CHECK(CBackupIndex::Save(kIndexPath, index));

    CBackupIndex::Map loaded;
    CHECK(CBackupIndex::Load(kIndexPath, loaded));
    CHECK_EQ(loaded.size(), static_cast<size_t>(2));
    CHECK_EQ(loaded["a.txt"].mtime, static_cast<int64_t>(1000));
    CHECK_EQ(loaded["a.txt"].size, static_cast<uint64_t>(5));
    CHECK_EQ(loaded["a.txt"].sha1, std::string(""));   // 无摘要 → 不写该列
    CHECK_EQ(loaded["dir/b.bin"].size, static_cast<uint64_t>(123456));
    CHECK_EQ(loaded["dir/b.bin"].sha1,
             std::string("0123456789abcdef0123456789abcdef01234567"));
    CHECK(!fs::exists(kIndexPath + ".tmp"));           // 原子写：无残留
    fs::remove(kIndexPath);
}

TEST_CASE(Backup_IndexLoadsLegacyFormatWithoutSha1) {
    // 旧清单只有 mtime\tsize\tpath：升级后必须照旧能读（否则会全量重传）
    WriteText(kIndexPath, "1700000000\t42\tphotos/old.jpg\n");
    CBackupIndex::Map loaded;
    CHECK(CBackupIndex::Load(kIndexPath, loaded));
    CHECK_EQ(loaded.size(), static_cast<size_t>(1));
    CHECK_EQ(loaded["photos/old.jpg"].mtime, static_cast<int64_t>(1700000000));
    CHECK_EQ(loaded["photos/old.jpg"].size, static_cast<uint64_t>(42));
    CHECK(loaded["photos/old.jpg"].sha1.empty());
    fs::remove(kIndexPath);
}

TEST_CASE(Backup_IndexMissingIsEmptyNotError) {
    CBackupIndex::Map loaded;
    CHECK(!CBackupIndex::Load("/tmp/linas_test_index_missing.tsv", loaded));
    CHECK(loaded.empty());
}

TEST_CASE(Backup_IndexSkipsMalformedLines) {
    WriteText(kIndexPath,
              "1000\t5\ta.txt\n"
              "bad-line-without-tabs\n"
              "2000\t7\tb.txt\n");
    CBackupIndex::Map loaded;
    CHECK(CBackupIndex::Load(kIndexPath, loaded));
    CHECK_EQ(loaded.size(), static_cast<size_t>(2));
    CHECK(loaded.count("a.txt") == 1);
    CHECK(loaded.count("b.txt") == 1);
    fs::remove(kIndexPath);
}

TEST_CASE(Backup_SourceRoots_SplitsAndTrims) {
    const auto roots = CBackupIndex::SourceRoots(" /a/b , /c/d ;  /e  ,,");
    CHECK_EQ(roots.size(), static_cast<size_t>(3));
    CHECK_EQ(roots[0], std::string("/a/b"));
    CHECK_EQ(roots[1], std::string("/c/d"));
    CHECK_EQ(roots[2], std::string("/e"));
}

TEST_CASE(Backup_SourceRoots_Single) {
    const auto roots = CBackupIndex::SourceRoots("/only/one");
    CHECK_EQ(roots.size(), static_cast<size_t>(1));
    CHECK_EQ(roots[0], std::string("/only/one"));
}

TEST_CASE(Backup_SourceRoots_Empty) {
    CHECK(CBackupIndex::SourceRoots("").empty());
    CHECK(CBackupIndex::SourceRoots("  ,  ;  ").empty());
}

TEST_CASE(Backup_NeedCopy_FirstRun) {
    CHECK(CBackupIndex::NeedCopy(false, nullptr, 100, 5));          // 目标不存在
}

TEST_CASE(Backup_NeedCopy_UnchangedSkips) {
    const CBackupIndex::Entry prev{100, 5};
    CHECK(!CBackupIndex::NeedCopy(true, &prev, 100, 5));            // 完全一致 → 跳过
}

TEST_CASE(Backup_NeedCopy_MtimeChanged) {
    const CBackupIndex::Entry prev{100, 5};
    CHECK(CBackupIndex::NeedCopy(true, &prev, 101, 5));             // mtime 变了 → 复制
}

TEST_CASE(Backup_NeedCopy_SizeChanged) {
    const CBackupIndex::Entry prev{100, 5};
    CHECK(CBackupIndex::NeedCopy(true, &prev, 100, 6));             // 大小变了 → 复制
}

TEST_CASE(Backup_NeedCopy_NoPreviousEntry) {
    CHECK(CBackupIndex::NeedCopy(true, nullptr, 100, 5));           // 目标在但无清单记录
}


/*==================== 备份浏览 / 恢复（列表与路径防护）====================*/

namespace {

bool OpenBackup(CBackupManager& backup) {
    std::error_code ec;
    const std::string file = "/tmp/linas_test_backup.db";
    fs::remove(file, ec);
    fs::remove(file + "-wal", ec);
    fs::remove(file + "-shm", ec);
    DbConfig cfg;
    cfg.backend = DbBackend::Sqlite;
    cfg.file = file;
    return backup.Open(cfg);
}

BackupTask MakeTask(const std::string& name, const std::string& source,
                    const std::string& target, bool snapshot) {
    BackupTask task;
    task.name = name;
    task.source = source;
    task.target = target;
    task.interval = 0;
    task.snapshot = snapshot;
    task.keepCount = 2;
    return task;
}

/** 造一个版本化任务的目录结构（模拟已执行过的备份） */
void MakeVersion(const std::string& target, const std::string& version) {
    std::error_code ec;
    fs::create_directories(target + "/" + version + "/sub", ec);
    { std::ofstream out(target + "/" + version + "/a.txt"); out << "A"; }
    { std::ofstream out(target + "/" + version + "/sub/b.txt"); out << "B"; }
    { std::ofstream out(target + "/" + version + "/.linas-backup-index"); out << "idx"; }
}

} // namespace

TEST_CASE(Backup_Browse_GuardsAndContent) {
    CBackupManager backup;
    CHECK(OpenBackup(backup));
    const std::string src = "/tmp/linas_test_bk_src";
    const std::string dst = "/tmp/linas_test_bk_dst";
    std::error_code ec;
    fs::remove_all(src, ec);
    fs::remove_all(dst, ec);
    fs::create_directories(src, ec);
    fs::create_directories(dst + "/sub", ec);
    { std::ofstream out(dst + "/a.txt"); out << "hello"; }
    { std::ofstream out(dst + "/.linas-backup-index"); out << "idx"; }

    std::string error;
    CHECK(backup.AddTask(MakeTask("sync", src, dst, false), error));

    std::vector<CBackupManager::BrowseEntry> entries;
    std::string contentRoot;
    CHECK(backup.Browse("sync", "", "", entries, contentRoot, error));
    bool hasA = false, hasIndex = false, hasSub = false;
    for(const auto& item : entries) {
        if(item.name == "a.txt")
            hasA = true;
        if(item.name == ".linas-backup-index")
            hasIndex = true;
        if(item.name == "sub")
            hasSub = true;
    }
    CHECK(hasA);
    CHECK(hasSub);
    CHECK(!hasIndex);                                  // 内部清单不出现在浏览结果

    // 越界路径必须被拒绝
    CHECK(!backup.Browse("sync", "", "../../etc", entries, contentRoot, error));
    CHECK_CONTAINS(error, "越界");
    // 不存在任务
    CHECK(!backup.ContentRoot("nope", "", contentRoot, error));
    CHECK_CONTAINS(error, "不存在");
    backup.Close();
    fs::remove_all(src, ec);
    fs::remove_all(dst, ec);
}

TEST_CASE(Backup_Versions_ListAndContentRoot) {
    CBackupManager backup;
    CHECK(OpenBackup(backup));
    const std::string src = "/tmp/linas_test_bk_src2";
    const std::string dst = "/tmp/linas_test_bk_dst2";
    std::error_code ec;
    fs::remove_all(src, ec);
    fs::remove_all(dst, ec);
    fs::create_directories(src, ec);
    fs::create_directories(dst, ec);
    MakeVersion(dst, "20261001-010101");
    MakeVersion(dst, "20261002-010101");

    std::string error;
    CHECK(backup.AddTask(MakeTask("snap", src, dst, true), error));
    auto versions = backup.ListVersions("snap");
    CHECK_EQ(versions.size(), static_cast<size_t>(2));
    CHECK_EQ(versions[0], std::string("20261002-010101"));   // 新 → 旧

    std::string root;
    CHECK(backup.ContentRoot("snap", "20261001-010101", root, error));
    CHECK_CONTAINS(root, "20261001-010101");
    // 版本化任务不给版本 → 报错（由 API 转成"请选择版本"）
    CHECK(!backup.ContentRoot("snap", "", root, error));
    CHECK_CONTAINS(error, "version");
    // 不存在的版本
    CHECK(!backup.ContentRoot("snap", "20200101-000000", root, error));
    backup.Close();
    fs::remove_all(src, ec);
    fs::remove_all(dst, ec);
}

TEST_CASE(Backup_Versions_NonSnapshotEmpty) {
    CBackupManager backup;
    CHECK(OpenBackup(backup));
    std::string error;
    CHECK(backup.AddTask(MakeTask("sync2", "/tmp/linas_test_bk_src3",
                                  "/tmp/linas_test_bk_dst3", false), error));
    CHECK(backup.ListVersions("sync2").empty());
    CHECK(backup.ListVersions("nope").empty());
    backup.Close();
}


/*==================== 全局限速 ====================*/

TEST_CASE(Backup_Bandwidth_DisabledIsNoop) {
    CBandwidthLimiter limiter;
    limiter.Configure(0);
    CHECK_EQ(limiter.Limit(), static_cast<int64_t>(0));
    const auto start = std::chrono::steady_clock::now();
    limiter.Account(10 * 1024 * 1024);                 // 不限速：应立即返回
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
    CHECK(ms < 50);
}

TEST_CASE(Backup_Bandwidth_Throttles) {
    CBandwidthLimiter limiter;
    // 1 MB/s：记 300KB 应约耗 300ms（允许一定误差）
    limiter.Configure(1024 * 1024);
    const auto start = std::chrono::steady_clock::now();
    limiter.Account(300 * 1024);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
    CHECK(ms >= 200);
    CHECK(ms < 1200);
}

TEST_CASE(Backup_Bandwidth_SharedAcrossCallers) {
    // 两个「任务」共享同一限速器：第二个调用应被第一个消耗的额度拖慢
    CBandwidthLimiter limiter;
    limiter.Configure(1024 * 1024);
    const auto start = std::chrono::steady_clock::now();
    limiter.Account(200 * 1024);                       // 约 200ms
    limiter.Account(200 * 1024);                       // 再约 200ms（累计 400ms）
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
    CHECK(ms >= 300);
}

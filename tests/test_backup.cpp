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
    // Windows 的 path::string() 用 '\\'；用 fs::path 比较（平台无关）
    CHECK_EQ(fs::path(path).parent_path().lexically_normal(),
             fs::path("/data/backup").lexically_normal());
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


/*==================== 完整校验（只读目标 + 清单 SHA-1） ====================*/

namespace {

const char* kShaHello = "aaf4c61ddcc5e8a2dabede0f3b482cd9aea9434d";
const char* kShaWorld = "7c211433f02071597741e6ff5a8ea34789abbf43";

bool HasProblem(const VerifyResult& result, const std::string& needle) {
    for(const auto& item : result.problems) {
        if(item.find(needle) != std::string::npos)
            return true;
    }
    return false;
}

} // namespace

TEST_CASE(Backup_Verify_TargetAllGood) {
    const std::string dir = "/tmp/linas_test_verify_ok";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir + "/sub", ec);
    WriteText(dir + "/a.txt", "hello");
    WriteText(dir + "/sub/b.txt", "world");

    CBackupIndex::Map index;
    index["a.txt"] = {1000, 5, kShaHello};
    index["sub/b.txt"] = {2000, 5, kShaWorld};
    CHECK(CBackupIndex::Save(CBackupIndex::IndexPath(dir), index));

    VerifyResult result;
    result.task = "sync";
    CHECK(CBackupManager::VerifyTarget(dir, result));
    CHECK_EQ(result.total, static_cast<uint64_t>(2));
    CHECK_EQ(result.checked, static_cast<uint64_t>(2));
    CHECK_EQ(result.ok, static_cast<uint64_t>(2));
    CHECK_EQ(result.mismatch, static_cast<uint64_t>(0));
    CHECK_EQ(result.missing, static_cast<uint64_t>(0));
    CHECK_EQ(result.sizeMismatch, static_cast<uint64_t>(0));
    CHECK_EQ(result.noDigest, static_cast<uint64_t>(0));
    CHECK_EQ(result.unreadable, static_cast<uint64_t>(0));
    CHECK_EQ(result.extra, static_cast<uint64_t>(0));
    CHECK_EQ(result.bytes, static_cast<int64_t>(10));
    CHECK(result.okAll);
    CHECK(result.problems.empty());
    fs::remove_all(dir, ec);
}

TEST_CASE(Backup_Verify_DetectsMismatchMissingSizeExtraNoDigest) {
    const std::string dir = "/tmp/linas_test_verify_bad";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    WriteText(dir + "/good.txt", "hello");
    WriteText(dir + "/bad.txt", "world");      // 清单里记的是 hello 的摘要
    WriteText(dir + "/size.txt", "hello");     // 清单尺寸 3
    WriteText(dir + "/old.txt", "A");          // 旧清单无摘要
    WriteText(dir + "/extra.txt", "B");        // 清单里没有

    CBackupIndex::Map index;
    index["good.txt"] = {1, 5, kShaHello};
    index["bad.txt"] = {1, 5, kShaHello};
    index["size.txt"] = {1, 3, kShaHello};
    index["old.txt"] = {1, 1, ""};
    index["gone.txt"] = {1, 4, kShaHello};
    CHECK(CBackupIndex::Save(CBackupIndex::IndexPath(dir), index));

    VerifyResult result;
    CHECK(CBackupManager::VerifyTarget(dir, result));
    CHECK_EQ(result.total, static_cast<uint64_t>(5));
    CHECK_EQ(result.checked, static_cast<uint64_t>(5));
    CHECK_EQ(result.ok, static_cast<uint64_t>(1));           // good.txt
    CHECK_EQ(result.mismatch, static_cast<uint64_t>(1));     // bad.txt
    CHECK_EQ(result.sizeMismatch, static_cast<uint64_t>(1)); // size.txt
    CHECK_EQ(result.noDigest, static_cast<uint64_t>(1));     // old.txt
    CHECK_EQ(result.missing, static_cast<uint64_t>(1));      // gone.txt
    CHECK_EQ(result.extra, static_cast<uint64_t>(1));        // extra.txt
    CHECK(!result.okAll);
    CHECK(HasProblem(result, std::string("mismatch\tbad.txt")));
    CHECK(HasProblem(result, std::string("size\tsize.txt")));
    CHECK(HasProblem(result, std::string("missing\tgone.txt")));
    CHECK(HasProblem(result, std::string("extra\textra.txt")));
    // 清单文件本身不算“多出”
    CHECK(!HasProblem(result, ".linas-backup-index"));
    fs::remove_all(dir, ec);
}

TEST_CASE(Backup_Verify_NoManifestFails) {
    const std::string dir = "/tmp/linas_test_verify_empty";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    VerifyResult result;
    CHECK(!CBackupManager::VerifyTarget(dir, result));
    CHECK(!result.error.empty());
    CHECK(!result.okAll);
    fs::remove_all(dir, ec);
}

TEST_CASE(Backup_Verify_EmptyManifestFails) {
    const std::string dir = "/tmp/linas_test_verify_emptymanifest";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    CBackupIndex::Map empty;
    CHECK(CBackupIndex::Save(CBackupIndex::IndexPath(dir), empty));
    VerifyResult result;
    CHECK(!CBackupManager::VerifyTarget(dir, result));
    CHECK(result.error.find("空") != std::string::npos);
    fs::remove_all(dir, ec);
}

TEST_CASE(Backup_Verify_ProblemsCapped) {
    const std::string dir = "/tmp/linas_test_verify_cap";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    CBackupIndex::Map index;
    for(int i = 0; i < 250; ++i)
        index["f" + std::to_string(i) + ".bin"] = {1, 1, kShaHello};
    CHECK(CBackupIndex::Save(CBackupIndex::IndexPath(dir), index));

    VerifyResult result;
    CHECK(CBackupManager::VerifyTarget(dir, result));
    CHECK_EQ(result.missing, static_cast<uint64_t>(250));
    CHECK_EQ(result.problems.size(), static_cast<size_t>(200));
    CHECK_EQ(result.problemsTruncated, static_cast<uint64_t>(50));
    fs::remove_all(dir, ec);
}

TEST_CASE(Backup_Verify_ProgressCallback) {
    const std::string dir = "/tmp/linas_test_verify_progress";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    CBackupIndex::Map index;
    for(int i = 0; i < 70; ++i)
        index["p" + std::to_string(i) + ".bin"] = {1, 1, kShaHello};
    CHECK(CBackupIndex::Save(CBackupIndex::IndexPath(dir), index));

    int calls = 0;
    uint64_t lastChecked = 0;
    VerifyResult result;
    CHECK(CBackupManager::VerifyTarget(dir, result, 0,
        [&](const VerifyResult& snap) {
            ++calls;
            lastChecked = snap.checked;
        }));
    CHECK(calls >= 1);
    CHECK_EQ(lastChecked, static_cast<uint64_t>(70));
    fs::remove_all(dir, ec);
}

TEST_CASE(Backup_Verify_RejectsUnsafeManifestPaths) {
    const std::string dir = "/tmp/linas_test_verify_unsafe";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    WriteText(dir + "/a.txt", "hello");
    CBackupIndex::Map index;
    index["a.txt"] = {1, 5, kShaHello};
    index["../outside.txt"] = {1, 5, kShaHello};      // 越界
    index["/etc/hostname"] = {1, 5, kShaHello};       // 绝对路径
    CHECK(CBackupIndex::Save(CBackupIndex::IndexPath(dir), index));

    VerifyResult result;
    CHECK(CBackupManager::VerifyTarget(dir, result));
    CHECK_EQ(result.total, static_cast<uint64_t>(3));
    CHECK_EQ(result.ok, static_cast<uint64_t>(1));
    CHECK_EQ(result.unreadable, static_cast<uint64_t>(2));
    CHECK(!result.okAll);
    CHECK(HasProblem(result, std::string("unreadable\t../outside.txt")));
    fs::remove_all(dir, ec);
}


/*==================== 多目标（异地）备份 ====================*/

TEST_CASE(Backup_MultiTarget_Validation) {
    CBackupManager backup;
    CHECK(OpenBackup(backup));
    std::error_code ec;
    const std::string src = "/tmp/linas_test_mt_src";
    fs::remove_all(src, ec);
    fs::remove_all("/tmp/linas_test_mt_t1", ec);
    fs::remove_all("/tmp/linas_test_mt_t2", ec);
    fs::create_directories(src, ec);
    { std::ofstream out(src + "/a.txt"); out << "A"; }

    std::string error;
    // 同一目标重复
    CHECK(!backup.AddTask(MakeTask("mt", src,
                                   "/tmp/linas_test_mt_t1,/tmp/linas_test_mt_t1", false),
                          error));
    CHECK_CONTAINS(error, "重复");
    // 目标互相包含（镜像清理会互删）
    CHECK(!backup.AddTask(MakeTask("mt", src,
                                   "/tmp/linas_test_mt_t1,/tmp/linas_test_mt_t1/sub", false),
                          error));
    CHECK_CONTAINS(error, "包含");
    // 目标在源内（无限递归）
    CHECK(!backup.AddTask(MakeTask("mt", src, src + "/backup", false), error));
    CHECK_CONTAINS(error, "包含");
    // 正常的多目标（, 与 ; 分隔都可以）
    std::string addError;                              // 成功路径不写 error，单独用新串
    CHECK(backup.AddTask(MakeTask("mt", src,
                                  "/tmp/linas_test_mt_t1;/tmp/linas_test_mt_t2", false),
                         addError));
    CHECK(addError.empty());
    CHECK_EQ(backup.ListTasks().size(), static_cast<size_t>(1));
    backup.Close();
    fs::remove_all(src, ec);
    fs::remove_all("/tmp/linas_test_mt_t1", ec);
    fs::remove_all("/tmp/linas_test_mt_t2", ec);
}

TEST_CASE(Backup_MultiTarget_ContentRootAndVersions) {
    CBackupManager backup;
    CHECK(OpenBackup(backup));
    const std::string src = "/tmp/linas_test_mt2_src";
    const std::string t1 = "/tmp/linas_test_mt2_a";
    const std::string t2 = "/tmp/linas_test_mt2_b";
    std::error_code ec;
    fs::remove_all(src, ec);
    fs::remove_all(t1, ec);
    fs::remove_all(t2, ec);
    fs::create_directories(src, ec);
    fs::create_directories(t1, ec);
    fs::create_directories(t2, ec);
    { std::ofstream out(t1 + "/one.txt"); out << "1"; }
    { std::ofstream out(t2 + "/two.txt"); out << "2"; }
    MakeVersion(t2, "20261001-010101");

    std::string error;
    CHECK(backup.AddTask(MakeTask("mt", src, t1 + "," + t2, false), error));

    std::string root;
    CHECK(backup.ContentRoot("mt", "", root, error, 0));
    CHECK_CONTAINS(root, "linas_test_mt2_a");
    CHECK(backup.ContentRoot("mt", "", root, error, 1));
    CHECK_CONTAINS(root, "linas_test_mt2_b");
    // 越界序号
    CHECK(!backup.ContentRoot("mt", "", root, error, 2));
    CHECK_CONTAINS(error, "越界");
    // 同步任务没有版本
    CHECK(backup.ListVersions("mt", 1).empty());

    // 版本化多目标：每个目标各自列版本
    backup.Close();
    CBackupManager snap;
    CHECK(OpenBackup(snap));
    CHECK(snap.AddTask(MakeTask("mts", src, t1 + ";" + t2, true), error));
    auto v1 = snap.ListVersions("mts", 0);
    auto v2 = snap.ListVersions("mts", 1);
    CHECK(v1.empty());                                 // t1 没有版本目录
    CHECK_EQ(v2.size(), static_cast<size_t>(1));
    CHECK_EQ(v2[0], std::string("20261001-010101"));
    CHECK(snap.ContentRoot("mts", "20261001-010101", root, error, 1));
    CHECK_CONTAINS(root, "20261001-010101");
    snap.Close();

    fs::remove_all(src, ec);
    fs::remove_all(t1, ec);
    fs::remove_all(t2, ec);
}

/*==================== 块级校验清单与坏块定位 ====================*/

TEST_CASE(Backup_BlockIndexRoundTrip) {
    const std::string path = "/tmp/linas_test_block_index.tsv";
    const std::string h1 = "0123456789abcdef0123456789abcdef01234567";
    const std::string h2 = "89abcdef0123456789abcdef0123456789abcdef";
    CBackupBlockIndex::Map index;
    index["dir/a.bin"] = {h1, h2};
    index["empty.bin"] = {};
    CHECK(CBackupBlockIndex::Save(path, 1024, index));

    uint32_t blockSize = 0;
    CBackupBlockIndex::Map loaded;
    CHECK(CBackupBlockIndex::Load(path, blockSize, loaded));
    CHECK_EQ(blockSize, static_cast<uint32_t>(1024));
    CHECK_EQ(loaded.size(), static_cast<size_t>(2));
    CHECK_EQ(loaded["dir/a.bin"].size(), static_cast<size_t>(2));
    CHECK_EQ(loaded["dir/a.bin"][0], h1);
    CHECK_EQ(loaded["dir/a.bin"][1], h2);
    CHECK(loaded["empty.bin"].empty());
    CHECK(!fs::exists(path + ".tmp"));
    fs::remove(path);
}

TEST_CASE(Backup_Verify_DetectsBadBlock) {
    const std::string dir = "/tmp/linas_test_verify_blocks";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    WriteText(dir + "/bad.txt", "world");
    CBackupIndex::Map index;
    index["bad.txt"] = {1, 5, kShaHello};
    CHECK(CBackupIndex::Save(CBackupIndex::IndexPath(dir), index));
    CBackupBlockIndex::Map blocks;
    blocks["bad.txt"] = {kShaHello};
    CHECK(CBackupBlockIndex::Save(CBackupBlockIndex::IndexPath(dir),
                                  CBackupBlockIndex::kBlockSize, blocks));

    VerifyResult result;
    CHECK(CBackupManager::VerifyTarget(dir, result));
    CHECK_EQ(result.mismatch, static_cast<uint64_t>(1));
    CHECK_EQ(result.badBlocks, static_cast<uint64_t>(1));
    CHECK_EQ(result.blockChecked, static_cast<uint64_t>(1));
    CHECK_EQ(result.blockNoDigest, static_cast<uint64_t>(0));
    CHECK_EQ(result.blockSize, CBackupBlockIndex::kBlockSize);
    CHECK(!result.okAll);
    CHECK(HasProblem(result, std::string("block\tbad.txt\t0\t5")));
    fs::remove_all(dir, ec);
}

TEST_CASE(Backup_Verify_CleanBlockManifestCountsBlocks) {
    const std::string dir = "/tmp/linas_test_verify_blocks_ok";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    WriteText(dir + "/good.txt", "hello");
    CBackupIndex::Map index;
    index["good.txt"] = {1, 5, kShaHello};
    CHECK(CBackupIndex::Save(CBackupIndex::IndexPath(dir), index));
    CBackupBlockIndex::Map blocks;
    blocks["good.txt"] = {kShaHello};
    CHECK(CBackupBlockIndex::Save(CBackupBlockIndex::IndexPath(dir),
                                  CBackupBlockIndex::kBlockSize, blocks));

    VerifyResult result;
    CHECK(CBackupManager::VerifyTarget(dir, result));
    CHECK_EQ(result.ok, static_cast<uint64_t>(1));
    CHECK_EQ(result.badBlocks, static_cast<uint64_t>(0));
    CHECK_EQ(result.blockChecked, static_cast<uint64_t>(1));
    CHECK(result.okAll);
    fs::remove_all(dir, ec);
}

TEST_CASE(Backup_Verify_MismatchWithoutBlockManifest) {
    const std::string dir = "/tmp/linas_test_verify_noblocks";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    WriteText(dir + "/bad.txt", "world");
    CBackupIndex::Map index;
    index["bad.txt"] = {1, 5, kShaHello};
    CHECK(CBackupIndex::Save(CBackupIndex::IndexPath(dir), index));

    VerifyResult result;
    CHECK(CBackupManager::VerifyTarget(dir, result));
    CHECK_EQ(result.mismatch, static_cast<uint64_t>(1));
    CHECK_EQ(result.badBlocks, static_cast<uint64_t>(0));
    CHECK_EQ(result.blockNoDigest, static_cast<uint64_t>(1));
    CHECK_EQ(result.blockSize, static_cast<uint32_t>(0));
    CHECK(!result.okAll);
    fs::remove_all(dir, ec);
}

TEST_CASE(Backup_Verify_BadBlockOffsetsAcrossChunks) {
    const std::string dir = "/tmp/linas_test_verify_block_offsets";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const std::string data(CBackupBlockIndex::kBlockSize + 1, '\0');
    WriteText(dir + "/multi.bin", data);
    CBackupIndex::Map index;
    index["multi.bin"] = {1, data.size(), std::string(40, '0')};
    CHECK(CBackupIndex::Save(CBackupIndex::IndexPath(dir), index));
    CBackupBlockIndex::Map blocks;
    blocks["multi.bin"] = {std::string(40, '0'), std::string(40, '0')};
    CHECK(CBackupBlockIndex::Save(CBackupBlockIndex::IndexPath(dir),
                                  CBackupBlockIndex::kBlockSize, blocks));

    VerifyResult result;
    CHECK(CBackupManager::VerifyTarget(dir, result));
    CHECK_EQ(result.mismatch, static_cast<uint64_t>(1));
    CHECK_EQ(result.badBlocks, static_cast<uint64_t>(2));
    CHECK_EQ(result.blockChecked, static_cast<uint64_t>(2));
    CHECK(HasProblem(result, "block\tmulti.bin\t0\t4194304"));
    CHECK(HasProblem(result, "block\tmulti.bin\t4194304\t1"));
    fs::remove_all(dir, ec);
}

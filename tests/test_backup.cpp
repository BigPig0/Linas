/**
 * 备份相关单元测试：差异清单读写、多源拆分、跳过判定。
 */
#include "test_framework.h"

#include <filesystem>
#include <fstream>

#include "backup_index.h"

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
    index["a.txt"] = {1000, 5};
    index["dir/b.bin"] = {2000, 123456};
    CHECK(CBackupIndex::Save(kIndexPath, index));

    CBackupIndex::Map loaded;
    CHECK(CBackupIndex::Load(kIndexPath, loaded));
    CHECK_EQ(loaded.size(), static_cast<size_t>(2));
    CHECK_EQ(loaded["a.txt"].first, static_cast<int64_t>(1000));
    CHECK_EQ(loaded["a.txt"].second, static_cast<uint64_t>(5));
    CHECK_EQ(loaded["dir/b.bin"].second, static_cast<uint64_t>(123456));
    CHECK(!fs::exists(kIndexPath + ".tmp"));           // 原子写：无残留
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

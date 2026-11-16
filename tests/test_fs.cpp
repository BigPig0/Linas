/**
 * 文件服务（src/fs）单元测试：路径安全、索引增量、变更日志游标。
 */
#include "test_framework.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "database.h"
#include "fs_index.h"
#include "fs_journal.h"
#include "fs_path.h"
#include "fs_service.h"
#include "fs_trash.h"
#include "fs_version.h"

#ifndef _WIN32
#include <unistd.h>
#endif

namespace fs = std::filesystem;
using namespace linas;

namespace {

std::string TempRoot() {
#ifndef _WIN32
    const std::string suffix = std::to_string(static_cast<long>(::getpid()));
#else
    const std::string suffix = "win";
#endif
    return "/tmp/linas_test_fs_" + suffix;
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

bool ContainsName(const std::vector<FsEntry>& entries, const std::string& name) {
    for(const auto& e : entries) {
        if(e.name == name)
            return true;
    }
    return false;
}

const FsEntry* FindName(const std::vector<FsEntry>& entries, const std::string& name) {
    for(const auto& e : entries) {
        if(e.name == name)
            return &e;
    }
    return nullptr;
}

/** 打开一个隔离的文件服务（临时目录 + 临时 sqlite）。 */
class ScopedService {
public:
    ScopedService() {
        root = TempRoot();
        ResetDir(root);
        std::error_code ec;
        fs::remove(fs::path(root + ".db"), ec);
        fs::remove(fs::path(root + ".db-wal"), ec);
        fs::remove(fs::path(root + ".db-shm"), ec);

        base = root + "/.users/alice";
        ResetDir(base);

        FsConfig config;
        config.filesRoot = root;
        service.SetConfig(config);

        DbConfig db;
        db.backend = DbBackend::Sqlite;
        db.file = root + ".db";
        std::string error;
        opened = service.Open(db, error);
    }

    ~ScopedService() {
        service.Close();
        std::error_code ec;
        fs::remove_all(root, ec);
        fs::remove(root + ".db", ec);
        fs::remove(root + ".db-wal", ec);
        fs::remove(root + ".db-shm", ec);
    }

    std::string root;
    std::string base;             // 测试用的用户网盘根（<root>/.users/alice）
    CFileService service;
    bool opened = false;
};

} // namespace

TEST_CASE(Fs_Path_Normalize) {
    std::string out;
    std::string error;

    CHECK(CFsPath::NormalizeRel("", out, error));
    CHECK_EQ(out, std::string());
    CHECK(CFsPath::NormalizeRel("/a//b/", out, error));
    CHECK_EQ(out, std::string("a/b"));
    CHECK(CFsPath::NormalizeRel("./a/./b", out, error));
    CHECK_EQ(out, std::string("a/b"));
    CHECK(CFsPath::NormalizeRel("a/../b", out, error));
    CHECK_EQ(out, std::string("b"));

    // 越界 / 非法字符
    CHECK(!CFsPath::NormalizeRel("../a", out, error));
    CHECK(!CFsPath::NormalizeRel("a/../../b", out, error));
    CHECK(!CFsPath::NormalizeRel("a\\b", out, error));
    {
        const std::string withNul("a\0b", 3);
        CHECK(!CFsPath::NormalizeRel(withNul, out, error));
    }
    CHECK(!CFsPath::NormalizeRel(std::string(300, 'x'), out, error));

    // 根键
    std::string rootKey, owner;
    CHECK(CFsPath::ParseRoot("@private", rootKey, owner, error));
    CHECK_EQ(rootKey, std::string("@private"));
    CHECK(!CFsPath::ParseRoot("@public", rootKey, owner, error));
    CHECK(CFsPath::ParseRoot(" share:media ", rootKey, owner, error));
    CHECK_EQ(rootKey, std::string("share:media"));
    CHECK(!CFsPath::ParseRoot("share:../x", rootKey, owner, error));
    CHECK(!CFsPath::ParseRoot("unknown", rootKey, owner, error));

    // 内部目录判定（按分量，不做子串匹配）
    CHECK(CFsPath::IsInternal(".linas-trash/batch1"));
    CHECK(CFsPath::IsInternal("a/.users/b"));
    CHECK(CFsPath::IsInternalName(".linas-part-123"));
    CHECK(!CFsPath::IsInternalName("a.linas-trash"));
    CHECK(!CFsPath::IsInternal("normal/file.txt"));

    // 路径键稳定且区分 root/owner/rel
    const std::string h1 = CFsPath::PathHash("@private", "alice", "a/b");
    CHECK_EQ(h1.size(), static_cast<size_t>(40));
    CHECK_EQ(h1, CFsPath::PathHash("@private", "alice", "a/b"));
    CHECK_NE(h1, CFsPath::PathHash("@private", "alice", "a/c"));
    CHECK_NE(h1, CFsPath::PathHash("@private", "bob", "a/b"));

    // 父目录 / 名字
    CHECK_EQ(CFsPath::ParentOf("a/b/c.txt"), std::string("a/b"));
    CHECK_EQ(CFsPath::ParentOf("c.txt"), std::string());
    CHECK_EQ(CFsPath::NameOf("a/b/c.txt"), std::string("c.txt"));
}

TEST_CASE(Fs_Resolve_Path_Safety) {
    ScopedService env;
    CHECK(env.opened);

    fs::path abs;
    std::string error;

    // 正常路径
    CHECK(env.service.ResolvePath("@private", "alice", "dir/file.txt", abs, error));
    CHECK_EQ(abs, fs::path(env.base) / "dir" / "file.txt");

    // 路径穿越与内部目录
    CHECK(!env.service.ResolvePath("@private", "alice", "../outside.txt", abs, error));
    CHECK(!env.service.ResolvePath("@private", "alice", ".linas-tmp/x", abs, error));
    CHECK(!env.service.ResolvePath("@private", "alice", "a/.linas-versions/1", abs, error));

    // 私人空间需要合法用户名
    CHECK(!env.service.ResolvePath("@private", "", "a.txt", abs, error));
    CHECK(env.service.ResolvePath("@private", "alice", "a.txt", abs, error));
    CHECK_EQ(abs, fs::path(env.base) / "a.txt");

    // 未注入共享策略时 share: 无法解析
    CHECK(!env.service.ResolvePath("share:media", "", "a.txt", abs, error));

    // 符号链接逃逸必须拒绝
    std::error_code ec;
    fs::create_directory_symlink("/etc", fs::path(env.base) / "etclink", ec);
    if(!ec)
        CHECK(!env.service.ResolvePath("@private", "alice", "etclink/passwd", abs, error));
}

TEST_CASE(Fs_List_Index_Journal) {
    ScopedService env;
    CHECK(env.opened);

    WriteFile(env.base + "/a.txt", "hello");
    WriteFile(env.base + "/sub/b.txt", "world");

    std::vector<FsEntry> entries;
    std::string error;
    CHECK(env.service.List("@private", "alice", "", entries, error));

    // 目录排在文件前
    CHECK(entries.size() >= 2);
    CHECK(ContainsName(entries, "a.txt"));
    CHECK(ContainsName(entries, "sub"));
    const FsEntry* sub = FindName(entries, "sub");
    const FsEntry* a = FindName(entries, "a.txt");
    CHECK(sub != nullptr && a != nullptr);
    CHECK_EQ(sub->kind, static_cast<int>(FsKind::Dir));
    CHECK_EQ(a->kind, static_cast<int>(FsKind::File));
    CHECK_EQ(a->size, static_cast<int64_t>(5));

    // 第二次列举内容未变 → 不追加日志
    std::vector<FsChange> changes;
    const int64_t seqBefore = env.service.Journal().LastSeq("@private", "alice");
    CHECK(seqBefore > 0);
    CHECK(env.service.List("@private", "alice", "", entries, error));
    CHECK_EQ(env.service.Journal().LastSeq("@private", "alice"), seqBefore);

    // 修改文件（mtime/size 变化）→ update 日志
    WriteFile(env.base + "/a.txt", "hello world");
    std::error_code ec;
    fs::last_write_time(env.base + "/a.txt",
                        fs::file_time_type::clock::now() + std::chrono::hours(1), ec);
    CHECK(env.service.List("@private", "alice", "", entries, error));
    const int64_t seqAfterUpdate = env.service.Journal().LastSeq("@private", "alice");
    CHECK(seqAfterUpdate > seqBefore);
    CHECK(env.service.Journal().Since("@private", "alice", seqBefore, 100, changes));
    CHECK(!changes.empty());
    CHECK_EQ(changes.back().op, std::string("update"));
    CHECK_EQ(changes.back().relPath, std::string("a.txt"));

    // 游标之后的增量只包含新变更
    const int64_t cursor = env.service.Journal().LastSeq("@private", "alice");
    CHECK(env.service.Journal().Since("@private", "alice", cursor, 100, changes));
    CHECK(changes.empty());

    // 删除 → 墓碑 + delete 日志
    fs::remove(env.base + "/a.txt", ec);
    CHECK(env.service.List("@private", "alice", "", entries, error));
    CHECK(!ContainsName(entries, "a.txt"));
    CHECK(env.service.Journal().Since("@private", "alice", cursor, 100, changes));
    CHECK(!changes.empty());
    CHECK_EQ(changes.back().op, std::string("delete"));
    CHECK_EQ(changes.back().relPath, std::string("a.txt"));

    FsEntry tombstone;
    CHECK(env.service.Index().Find("@private", "alice", "a.txt", tombstone, true));
    CHECK(tombstone.deleted);
    CHECK(!env.service.Index().Find("@private", "alice", "a.txt", tombstone, false));
}

TEST_CASE(Fs_Stat_Ancestors_Private) {
    ScopedService env;
    CHECK(env.opened);

    WriteFile(env.base + "/dir/sub/deep.txt", "deep");

    FsEntry entry;
    std::string error;
    CHECK(env.service.Stat("@private", "alice", "dir/sub/deep.txt", entry, error));
    CHECK_EQ(entry.relPath, std::string("dir/sub/deep.txt"));
    CHECK_EQ(entry.parentPath, std::string("dir/sub"));
    CHECK_EQ(entry.name, std::string("deep.txt"));
    CHECK_EQ(entry.version, static_cast<int64_t>(1));

    // 父目录逐级补录
    FsEntry parent;
    CHECK(env.service.Index().Find("@private", "alice", "dir", parent, false));
    CHECK(env.service.Index().Find("@private", "alice", "dir/sub", parent, false));

    // 私人空间：只解析本人目录
    WriteFile(env.base + "/hi.txt", "hi");
    CHECK(env.service.Stat("@private", "alice", "hi.txt", entry, error));
    CHECK_EQ(entry.owner, std::string("alice"));
    CHECK(!env.service.Stat("@private", "", "hi.txt", entry, error));

    // 内部目录不可见
    CHECK(!env.service.Stat("@private", "alice", ".users/alice/hi.txt", entry, error));
}

TEST_CASE(Fs_Change_Sink_Delete_And_Move) {
    ScopedService env;
    CHECK(env.opened);

    WriteFile(env.base + "/from.txt", "move me");
    FsEntry entry;
    std::string error;
    CHECK(env.service.Stat("@private", "alice", "from.txt", entry, error));
    const int64_t id = entry.id;

    // 协议侧改名：显式上报 oldRelPath
    const std::string newPath = env.base + "/to.txt";
    CHECK_EQ(std::rename((env.base + "/from.txt").c_str(), newPath.c_str()), 0);
    env.service.OnFileChanged("@private", "alice", "to.txt", "rename", "share:webdav", "from.txt");

    FsEntry moved;
    CHECK(env.service.Index().Find("@private", "alice", "to.txt", moved, false));
    CHECK_EQ(moved.id, id);              // 改名后 id 稳定
    CHECK(!env.service.Index().Find("@private", "alice", "from.txt", moved, false));

    std::vector<FsChange> changes;
    CHECK(env.service.Journal().LastSeq("@private", "alice") > 0);
    CHECK(env.service.Journal().Since("@private", "alice", 0, 100, changes));
    CHECK(!changes.empty());
    CHECK_EQ(changes.back().op, std::string("rename"));
    CHECK_EQ(changes.back().oldRelPath, std::string("from.txt"));

    // 协议侧删除直接上报：标记墓碑
    env.service.OnFileChanged("@private", "alice", "to.txt", "delete", "share:webdav", "");
    CHECK(!env.service.Index().Find("@private", "alice", "to.txt", moved, false));
    CHECK(env.service.Index().Find("@private", "alice", "to.txt", moved, true));
    CHECK(moved.deleted);
}

TEST_CASE(Fs_Write_Atomic_And_Versions) {
    ScopedService env;
    CHECK(env.opened);

    FsEntry dir;
    FsEntry file;
    std::string error;

    CHECK(env.service.Mkdir("@private", "alice", "docs", &dir, error));
    CHECK_EQ(dir.kind, static_cast<int>(FsKind::Dir));
    CHECK(fs::is_directory(env.base + "/docs"));

    // 父目录不存在时拒绝
    CHECK(!env.service.Mkdir("@private", "alice", "no/deep", nullptr, error));
    CHECK(!env.service.WriteFile("@private", "alice", "no/deep.txt", "x", "", nullptr, error));

    const int64_t seqBefore = env.service.Journal().LastSeq("@private", "alice");
    CHECK(env.service.WriteFile("@private", "alice", "docs/a.txt", "v1", "", &file, error));
    CHECK_EQ(file.relPath, std::string("docs/a.txt"));
    CHECK_EQ(file.size, static_cast<int64_t>(2));
    CHECK_EQ(file.version, static_cast<int64_t>(1));
    CHECK_EQ(file.contentHash.size(), static_cast<size_t>(64));
    CHECK_EQ(ReadAll(env.base + "/docs/a.txt"), std::string("v1"));

    const int64_t id = file.id;

    // 覆盖写：旧内容进版本目录，条目 id 稳定、version 递增
    CHECK(env.service.WriteFile("@private", "alice", "docs/a.txt", "v2!", "", &file, error));
    CHECK_EQ(file.id, id);
    CHECK_EQ(file.version, static_cast<int64_t>(2));
    CHECK_EQ(ReadAll(env.base + "/docs/a.txt"), std::string("v2!"));

    std::vector<FsVersion> versions;
    CHECK(env.service.ListVersions("@private", "alice", "docs/a.txt", versions, error));
    CHECK_EQ(versions.size(), static_cast<size_t>(1));
    CHECK_EQ(versions[0].version, static_cast<int64_t>(1));
    CHECK_EQ(versions[0].reason, std::string("overwrite"));
    CHECK_EQ(ReadAll(env.base + "/" + versions[0].storagePath), std::string("v1"));

    // 变更日志：create → update
    std::vector<FsChange> changes;
    CHECK(env.service.Journal().Since("@private", "alice", seqBefore, 100, changes));
    CHECK_EQ(changes.size(), static_cast<size_t>(2));
    CHECK_EQ(changes[0].op, std::string("create"));
    CHECK_EQ(changes[1].op, std::string("update"));

    // 版本数量上限：maxVersions=1 时只保留最新一份
    FsConfig config = env.service.Config();
    config.maxVersions = 1;
    env.service.SetConfig(config);
    CHECK(env.service.WriteFile("@private", "alice", "docs/a.txt", "v3!!", "", &file, error));
    CHECK(env.service.ListVersions("@private", "alice", "docs/a.txt", versions, error));
    CHECK_EQ(versions.size(), static_cast<size_t>(1));
    CHECK_EQ(versions[0].version, static_cast<int64_t>(2));
    CHECK_EQ(ReadAll(env.base + "/" + versions[0].storagePath), std::string("v2!"));
}

TEST_CASE(Fs_Commit_File_From_Temp) {
    ScopedService env;
    CHECK(env.opened);

    std::string error;
    CHECK(env.service.Mkdir("@private", "alice", "up", nullptr, error));

    const std::string temp = env.base + "/.linas-tmp/upload-1";
    WriteFile(temp, "chunked-content");
    FsEntry entry;
    CHECK(env.service.CommitFile("@private", "alice", "up/big.bin", temp, "", &entry, error));
    CHECK_EQ(entry.size, static_cast<int64_t>(15));
    CHECK_EQ(ReadAll(env.base + "/up/big.bin"), std::string("chunked-content"));
    CHECK(!fs::exists(temp));                       // 临时文件已原子搬走

    // 已知内容哈希时直接采用
    const std::string temp2 = env.base + "/.linas-tmp/upload-2";
    WriteFile(temp2, "second");
    CHECK(env.service.CommitFile("@private", "alice", "up/big.bin", temp2,
                                 std::string(64, 'a'), &entry, error));
    CHECK_EQ(entry.contentHash, std::string(64, 'a'));

    // 临时文件缺失 → 拒绝
    CHECK(!env.service.CommitFile("@private", "alice", "up/other.bin",
                                  env.base + "/.linas-tmp/missing", "", nullptr, error));
}

TEST_CASE(Fs_Rename_Keeps_Id_And_Subtree) {
    ScopedService env;
    CHECK(env.opened);

    std::string error;
    CHECK(env.service.Mkdir("@private", "alice", "dir", nullptr, error));
    CHECK(env.service.Mkdir("@private", "alice", "dir/sub", nullptr, error));
    FsEntry file;
    CHECK(env.service.WriteFile("@private", "alice", "dir/sub/x.txt", "x", "", &file, error));
    const int64_t fileId = file.id;

    FsEntry dirEntry;
    CHECK(env.service.Stat("@private", "alice", "dir", dirEntry, error));
    const int64_t dirId = dirEntry.id;

    FsEntry renamed;
    CHECK(env.service.Rename("@private", "alice", "dir", "moved", false, &renamed, error));
    CHECK_EQ(renamed.id, dirId);
    CHECK_EQ(renamed.kind, static_cast<int>(FsKind::Dir));
    CHECK(!fs::exists(env.base + "/dir"));
    CHECK_EQ(ReadAll(env.base + "/moved/sub/x.txt"), std::string("x"));

    // 子文件 id 保持不变、路径整体平移
    FsEntry movedFile;
    CHECK(env.service.Index().Find("@private", "alice", "moved/sub/x.txt", movedFile, false));
    CHECK_EQ(movedFile.id, fileId);
    CHECK_EQ(movedFile.name, std::string("x.txt"));
    CHECK(!env.service.Index().Find("@private", "alice", "dir/sub/x.txt", movedFile, false));
    // 不能移动到自身子目录
    CHECK(!env.service.Rename("@private", "alice", "moved", "moved/sub2", false, nullptr, error));

    // 目标是已存在文件：不覆盖则拒绝，覆盖则先快照目标再替换
    CHECK(env.service.WriteFile("@private", "alice", "a.txt", "aaa", "", nullptr, error));
    CHECK(env.service.WriteFile("@private", "alice", "b.txt", "bbb", "", nullptr, error));
    CHECK(!env.service.Rename("@private", "alice", "a.txt", "b.txt", false, nullptr, error));
    CHECK(env.service.Rename("@private", "alice", "a.txt", "b.txt", true, &renamed, error));
    CHECK_EQ(ReadAll(env.base + "/b.txt"), std::string("aaa"));
    CHECK(!fs::exists(env.base + "/a.txt"));

    std::vector<FsVersion> versions;
    CHECK(env.service.ListVersions("@private", "alice", "b.txt", versions, error));
    CHECK(!versions.empty());
    CHECK_EQ(versions[0].reason, std::string("overwrite"));
}

TEST_CASE(Fs_Delete_Trash_And_Purge) {
    ScopedService env;
    CHECK(env.opened);

    std::string error;
    FsEntry file;
    CHECK(env.service.WriteFile("@private", "alice", "t.txt", "content", "", &file, error));

    // 非永久删除：进入回收站，保留 batch/meta/item 布局
    CHECK(env.service.Delete("@private", "alice", "t.txt", false, error));
    CHECK(!fs::exists(env.base + "/t.txt"));

    const fs::path trashRoot = fs::path(env.base) / CFsTrash::DefaultDirName();
    CHECK(fs::is_directory(trashRoot));
    std::string batchName;
    for(const auto& entry : fs::directory_iterator(trashRoot)) {
        if(entry.is_directory() && CFsTrash::IsBatchName(entry.path().filename().string()))
            batchName = entry.path().filename().string();
    }
    CHECK(!batchName.empty());
    CHECK_EQ(ReadAll((trashRoot / batchName / "item").string()), std::string("content"));
    CHECK_EQ(ReadAll((trashRoot / batchName / "meta").string()), std::string("t.txt\n"));

    FsEntry tombstone;
    CHECK(env.service.Index().Find("@private", "alice", "t.txt", tombstone, true));
    CHECK(tombstone.deleted);

    // 重新创建后走 restore 日志，再永久删除（先快照内容）
    CHECK(env.service.WriteFile("@private", "alice", "t.txt", "again", "", &file, error));
    CHECK_EQ(file.id, tombstone.id);
    CHECK_EQ(file.version, tombstone.version + 1);
    CHECK(env.service.Delete("@private", "alice", "t.txt", true, error));
    CHECK(!fs::exists(env.base + "/t.txt"));

    std::vector<FsVersion> versions;
    CHECK(env.service.ListVersions("@private", "alice", "t.txt", versions, error));
    CHECK_EQ(versions.size(), static_cast<size_t>(1));
    CHECK_EQ(versions[0].reason, std::string("purge"));
    CHECK_EQ(ReadAll(env.base + "/" + versions[0].storagePath), std::string("again"));

    // 目录删除：子项全部墓碑，且目录内容进回收站
    CHECK(env.service.Mkdir("@private", "alice", "d", nullptr, error));
    CHECK(env.service.WriteFile("@private", "alice", "d/f.txt", "f", "", nullptr, error));
    CHECK(env.service.Delete("@private", "alice", "d", false, error));
    CHECK(!fs::exists(env.base + "/d"));
    FsEntry child;
    CHECK(env.service.Index().Find("@private", "alice", "d/f.txt", child, true));
    CHECK(child.deleted);
    CHECK(!env.service.Index().Find("@private", "alice", "d/f.txt", child, false));

    // 根目录与内部目录不可删除
    CHECK(!env.service.Delete("@private", "alice", "", false, error));
    CHECK(!env.service.Delete("@private", "alice", ".linas-tmp/x", false, error));
}

TEST_CASE(Fs_TrashBatchName_And_Normalize) {
    CHECK(CFsTrash::IsBatchName("20260101-120000"));
    CHECK(CFsTrash::IsBatchName("20260101-120000-3"));
    CHECK(!CFsTrash::IsBatchName("2026-01-01"));
    CHECK(!CFsTrash::IsBatchName("20260101-120000-x"));
    CHECK(!CFsTrash::IsBatchName(""));

    std::string out;
    std::string error;
    CHECK(CFsPath::NormalizeRel("/a/b/", out, error));
    CHECK_EQ(out, std::string("a/b"));
}

TEST_CASE(Fs_Version_Find_And_Restore) {
    ScopedService env;
    CHECK(env.opened);

    std::string error;
    FsEntry entry;
    CHECK(env.service.WriteFile("@private", "alice", "v.txt", "one", "", &entry, error));
    CHECK(env.service.WriteFile("@private", "alice", "v.txt", "two!", "", &entry, error));
    CHECK(env.service.WriteFile("@private", "alice", "v.txt", "three!!", "", &entry, error));
    CHECK_EQ(ReadAll(env.base + "/v.txt"), std::string("three!!"));

    std::vector<FsVersion> versions;
    CHECK(env.service.ListVersions("@private", "alice", "v.txt", versions, error));
    CHECK_EQ(versions.size(), static_cast<size_t>(2));

    // 按版本号定位物理文件（版本 1 = 第一次覆盖前的内容 "one"）
    fs::path path;
    FsVersion info;
    CHECK(env.service.FindVersionFile("@private", "alice", "v.txt", 1, path, info, error));
    CHECK_EQ(info.version, static_cast<int64_t>(1));
    CHECK(fs::is_regular_file(path));
    CHECK_EQ(ReadAll(path.string()), std::string("one"));
    CHECK_EQ(info.size, static_cast<int64_t>(3));

    // 不存在的版本 / 文件
    CHECK(!env.service.FindVersionFile("@private", "alice", "v.txt", 99, path, info, error));
    CHECK(!env.service.FindVersionFile("@private", "alice", "none.txt", 1, path, info, error));

    // 恢复：当前内容（three!!）先快照，再把版本 1 写回目标；日志动作 restore
    const int64_t seqBefore = env.service.Journal().LastSeq("@private", "alice");
    FsEntry restored;
    CHECK(env.service.RestoreVersion("@private", "alice", "v.txt", 1, &restored, error));
    CHECK_EQ(restored.id, entry.id);
    CHECK_EQ(ReadAll(env.base + "/v.txt"), std::string("one"));
    CHECK_EQ(restored.version, entry.version + 1);
    CHECK_EQ(restored.contentHash.size(), static_cast<size_t>(64));

    std::vector<FsChange> changes;
    CHECK(env.service.Journal().Since("@private", "alice", seqBefore, 100, changes));
    CHECK_EQ(changes.size(), static_cast<size_t>(1));
    CHECK_EQ(changes[0].op, std::string("restore"));

    CHECK(env.service.ListVersions("@private", "alice", "v.txt", versions, error));
    CHECK_EQ(versions.size(), static_cast<size_t>(3));   // 新增一份当前内容快照
    bool foundThree = false;
    for(const auto& item : versions) {
        if(ReadAll((fs::path(env.base) / item.storagePath).string()) == "three!!")
            foundThree = true;
    }
    CHECK(foundThree);

    // 版本文件恢复后仍在（复制而非搬走），可重复恢复
    CHECK(env.service.FindVersionFile("@private", "alice", "v.txt", 1, path, info, error));
    CHECK(fs::is_regular_file(path));

    // 临时目录不残留
    CHECK(!fs::exists(env.base + "/.linas-tmp/r-missing"));
    std::error_code ec;
    if(fs::is_directory(env.base + "/.linas-tmp", ec)) {
        size_t left = 0;
        for(const auto& item : fs::directory_iterator(env.base + "/.linas-tmp", ec)) {
            if(item.path().filename().string().rfind("r-", 0) == 0)
                ++left;
        }
        CHECK_EQ(left, static_cast<size_t>(0));
    }
}

TEST_CASE(Fs_Import_Tree_And_Index) {
    ScopedService env;
    CHECK(env.opened);

    const std::string stagingRoot = TempRoot() + "_staging";
    ResetDir(stagingRoot);

    std::string error;
    FsEntry entry;
    const std::string file = stagingRoot + "/a.txt";
    WriteFile(file, "imported");
    CHECK(env.service.ImportTree("@private", "alice", "imp/a.txt", file, &entry, error));
    CHECK_EQ(entry.relPath, std::string("imp/a.txt"));
    CHECK_EQ(entry.size, static_cast<int64_t>(8));
    CHECK_EQ(ReadAll(env.base + "/imp/a.txt"), std::string("imported"));
    CHECK(!fs::exists(file));                       // 搬走而非复制

    FsEntry dirEntry;
    CHECK(env.service.Index().Find("@private", "alice", "imp", dirEntry, false));
    CHECK_EQ(dirEntry.kind, static_cast<int>(FsKind::Dir));

    // 目录整体导入（含子目录）
    WriteFile(stagingRoot + "/tree/x.txt", "x");
    WriteFile(stagingRoot + "/tree/sub/y.txt", "y");
    CHECK(env.service.ImportTree("@private", "alice", "tree", stagingRoot + "/tree", nullptr,
                                 error));
    FsEntry x;
    FsEntry y;
    CHECK(env.service.Index().Find("@private", "alice", "tree/x.txt", x, false));
    CHECK(env.service.Index().Find("@private", "alice", "tree/sub/y.txt", y, false));
    CHECK_EQ(ReadAll(env.base + "/tree/sub/y.txt"), std::string("y"));

    // 重复索引未变化的内容：不写日志
    const int64_t seq = env.service.Journal().LastSeq("@private", "alice");
    int64_t indexed = -1;
    CHECK(env.service.IndexTree("@private", "alice", "tree", &indexed, error));
    CHECK_EQ(indexed, static_cast<int64_t>(0));
    CHECK_EQ(env.service.Journal().LastSeq("@private", "alice"), seq);

    // 目标已存在 → 拒绝（暂存文件保留）
    const std::string second = stagingRoot + "/b.txt";
    WriteFile(second, "b");
    CHECK(!env.service.ImportTree("@private", "alice", "tree", second, nullptr, error));
    CHECK(fs::exists(second));

    // 内容被外部改动 → 重新索引记 update、版本递增
    CHECK(env.service.WriteFile("@private", "alice", "tree/x.txt", "xx", "", nullptr, error));
    const int64_t beforeVersion = env.service.Index().Find("@private", "alice", "tree/x.txt", x, false)
                                      ? x.version
                                      : 0;
    WriteFile(env.base + "/tree/x.txt", "xxx");
    CHECK(env.service.IndexTree("@private", "alice", "tree/x.txt", &indexed, error));
    CHECK_EQ(indexed, static_cast<int64_t>(1));
    FsEntry updated;
    CHECK(env.service.Index().Find("@private", "alice", "tree/x.txt", updated, false));
    CHECK(updated.version > beforeVersion);

    std::error_code ec;
    fs::remove_all(stagingRoot, ec);
}

TEST_CASE(Fs_Search_Index) {
    ScopedService env;
    CHECK(env.opened);

    std::string error;
    CHECK(env.service.Mkdir("@private", "alice", "docs", nullptr, error));
    CHECK(env.service.Mkdir("@private", "alice", "中文目录", nullptr, error));
    CHECK(env.service.WriteFile("@private", "alice", "docs/报告 Alpha.txt", "a", "", nullptr, error));
    CHECK(env.service.WriteFile("@private", "alice", "docs/notes.txt", "n", "", nullptr, error));
    CHECK(env.service.WriteFile("@private", "alice", "中文目录/说明.md", "m", "", nullptr, error));
    CHECK(env.service.WriteFile("@private", "alice", "beta.txt", "b", "", nullptr, error));

    std::vector<FsEntry> hits;
    int64_t total = 0;

    CHECK(env.service.Search("@private", "alice", "报告", "", 0, 50, 0, hits, total, error));
    CHECK_EQ(total, static_cast<int64_t>(1));
    CHECK_EQ(hits.size(), static_cast<size_t>(1));
    CHECK_EQ(hits[0].relPath, std::string("docs/报告 Alpha.txt"));

    // ASCII 大小写不敏感
    CHECK(env.service.Search("@private", "alice", "ALPHA", "", 0, 50, 0, hits, total, error));
    CHECK_EQ(total, static_cast<int64_t>(1));

    // 子串匹配 + 分页 + 总数
    CHECK(env.service.Search("@private", "alice", "txt", "", 0, 1, 0, hits, total, error));
    CHECK_EQ(total, static_cast<int64_t>(3));
    CHECK_EQ(hits.size(), static_cast<size_t>(1));
    CHECK(env.service.Search("@private", "alice", "txt", "", 0, 1, 1, hits, total, error));
    CHECK_EQ(hits.size(), static_cast<size_t>(1));
    CHECK(hits[0].relPath != std::string("beta.txt")
          || total == 3);                    // 第二页仍返回剩余条目

    // 仅目录
    CHECK(env.service.Search("@private", "alice", "目录", "", static_cast<int>(FsKind::Dir), 50, 0,
                             hits, total, error));
    CHECK_EQ(total, static_cast<int64_t>(1));
    CHECK_EQ(hits[0].kind, static_cast<int>(FsKind::Dir));

    // 限定目录前缀
    CHECK(env.service.Search("@private", "alice", "txt", "docs", 0, 50, 0, hits, total, error));
    CHECK_EQ(total, static_cast<int64_t>(2));

    // 删除后不再出现在结果里（墓碑过滤）
    CHECK(env.service.Delete("@private", "alice", "beta.txt", false, error));
    CHECK(env.service.Search("@private", "alice", "beta", "", 0, 50, 0, hits, total, error));
    CHECK_EQ(total, static_cast<int64_t>(0));

    // 空关键字与通配符转义（不应把 % 当通配符）
    CHECK(!env.service.Search("@private", "alice", "  ", "", 0, 50, 0, hits, total, error));
    CHECK(env.service.Search("@private", "alice", "%", "", 0, 50, 0, hits, total, error));
    CHECK_EQ(total, static_cast<int64_t>(0));
    CHECK(env.service.Search("@private", "alice", "!", "", 0, 50, 0, hits, total, error));
    CHECK_EQ(total, static_cast<int64_t>(0));

    // 内部目录不可检索
    CHECK(!env.service.Search("@private", "alice", "x", ".linas-tmp", 0, 50, 0, hits, total,
                              error));
}

TEST_CASE(Fs_Favorites_Recent_Activity) {
    ScopedService env;
    CHECK(env.opened);

    std::string error;
    CHECK(env.service.Mkdir("@private", "alice", "docs", nullptr, error));
    CHECK(env.service.WriteFile("@private", "alice", "docs/a.txt", "aaa", "", nullptr, error));
    CHECK(env.service.WriteFile("@private", "alice", "docs/b.txt", "bbb", "", nullptr, error));

    // 收藏 / 取消
    CHECK(env.service.SetFavorite("alice", "@private", "alice", "docs/a.txt", true, error));
    CHECK(env.service.IsFavorite("alice", "@private", "alice", "docs/a.txt"));
    CHECK(!env.service.IsFavorite("bob", "@private", "alice", "docs/a.txt"));

    std::vector<FsUserEntry> favorites;
    CHECK(env.service.ListFavorites("alice", favorites, error));
    CHECK_EQ(favorites.size(), static_cast<size_t>(1));
    CHECK_EQ(favorites[0].relPath, std::string("docs/a.txt"));
    CHECK_EQ(favorites[0].kind, static_cast<int>(FsKind::File));
    CHECK_EQ(favorites[0].size, static_cast<int64_t>(3));

    CHECK(env.service.SetFavorite("alice", "@private", "alice", "docs/a.txt", false, error));
    CHECK(env.service.ListFavorites("alice", favorites, error));
    CHECK(favorites.empty());

    // 不存在的路径不可收藏
    CHECK(!env.service.SetFavorite("alice", "@private", "alice", "docs/none.txt", true, error));
    CHECK(!env.service.SetFavorite("alice", "@private", "alice", "", true, error));

    // 最近访问
    CHECK(env.service.TouchRecent("alice", "@private", "alice", "docs/a.txt", error));
    CHECK(env.service.TouchRecent("alice", "@private", "alice", "docs/b.txt", error));
    CHECK(env.service.TouchRecent("alice", "@private", "alice", "docs/a.txt", error));
    std::vector<FsUserEntry> recent;
    CHECK(env.service.ListRecent("alice", 10, recent, error));
    CHECK_EQ(recent.size(), static_cast<size_t>(2));   // 同路径去重
    CHECK_EQ(recent[0].relPath, std::string("docs/a.txt"));
    CHECK(recent[0].markedAt > 0);

    // 活动：目录前缀、倒序
    std::vector<FsChange> activity;
    CHECK(env.service.Activity("@private", "alice", "docs", 20, activity, error));
    CHECK(!activity.empty());
    bool sawA = false;
    for(size_t i = 0; i < activity.size(); ++i) {
        if(activity[i].relPath == "docs/a.txt")
            sawA = true;
        if(i > 0)
            CHECK(activity[i - 1].seq > activity[i].seq);
    }
    CHECK(sawA);
    CHECK(!env.service.Activity("@private", "alice", ".linas-tmp", 10, activity, error));
}

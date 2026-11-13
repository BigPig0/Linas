/**
 * 文件服务（src/fs）单元测试：路径安全、索引增量、变更日志游标。
 */
#include "test_framework.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "database.h"
#include "fs_index.h"
#include "fs_journal.h"
#include "fs_path.h"
#include "fs_service.h"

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
    CHECK(CFsPath::ParseRoot("@public", rootKey, owner, error));
    CHECK_EQ(rootKey, std::string("@public"));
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
    const std::string h1 = CFsPath::PathHash("@public", "", "a/b");
    CHECK_EQ(h1.size(), static_cast<size_t>(40));
    CHECK_EQ(h1, CFsPath::PathHash("@public", "", "a/b"));
    CHECK_NE(h1, CFsPath::PathHash("@public", "", "a/c"));
    CHECK_NE(h1, CFsPath::PathHash("@private", "alice", "a/b"));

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
    CHECK(env.service.ResolvePath("@public", "", "dir/file.txt", abs, error));
    CHECK_EQ(abs, fs::path(env.root) / "dir" / "file.txt");

    // 路径穿越与内部目录
    CHECK(!env.service.ResolvePath("@public", "", "../outside.txt", abs, error));
    CHECK(!env.service.ResolvePath("@public", "", ".linas-tmp/x", abs, error));
    CHECK(!env.service.ResolvePath("@public", "", "a/.linas-versions/1", abs, error));

    // 私人空间需要合法用户名
    CHECK(!env.service.ResolvePath("@private", "", "a.txt", abs, error));
    CHECK(env.service.ResolvePath("@private", "alice", "a.txt", abs, error));
    CHECK_EQ(abs, fs::path(env.root) / ".users" / "alice" / "a.txt");

    // 未注入共享策略时 share: 无法解析
    CHECK(!env.service.ResolvePath("share:media", "", "a.txt", abs, error));

    // 符号链接逃逸必须拒绝
    std::error_code ec;
    fs::create_directory_symlink("/etc", fs::path(env.root) / "etclink", ec);
    if(!ec)
        CHECK(!env.service.ResolvePath("@public", "", "etclink/passwd", abs, error));
}

TEST_CASE(Fs_List_Index_Journal) {
    ScopedService env;
    CHECK(env.opened);

    WriteFile(env.root + "/a.txt", "hello");
    WriteFile(env.root + "/sub/b.txt", "world");

    std::vector<FsEntry> entries;
    std::string error;
    CHECK(env.service.List("@public", "", "", entries, error));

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
    const int64_t seqBefore = env.service.Journal().LastSeq("@public", "");
    CHECK(seqBefore > 0);
    CHECK(env.service.List("@public", "", "", entries, error));
    CHECK_EQ(env.service.Journal().LastSeq("@public", ""), seqBefore);

    // 修改文件（mtime/size 变化）→ update 日志
    WriteFile(env.root + "/a.txt", "hello world");
    std::error_code ec;
    fs::last_write_time(env.root + "/a.txt",
                        fs::file_time_type::clock::now() + std::chrono::hours(1), ec);
    CHECK(env.service.List("@public", "", "", entries, error));
    const int64_t seqAfterUpdate = env.service.Journal().LastSeq("@public", "");
    CHECK(seqAfterUpdate > seqBefore);
    CHECK(env.service.Journal().Since("@public", "", seqBefore, 100, changes));
    CHECK(!changes.empty());
    CHECK_EQ(changes.back().op, std::string("update"));
    CHECK_EQ(changes.back().relPath, std::string("a.txt"));

    // 游标之后的增量只包含新变更
    const int64_t cursor = env.service.Journal().LastSeq("@public", "");
    CHECK(env.service.Journal().Since("@public", "", cursor, 100, changes));
    CHECK(changes.empty());

    // 删除 → 墓碑 + delete 日志
    fs::remove(env.root + "/a.txt", ec);
    CHECK(env.service.List("@public", "", "", entries, error));
    CHECK(!ContainsName(entries, "a.txt"));
    CHECK(env.service.Journal().Since("@public", "", cursor, 100, changes));
    CHECK(!changes.empty());
    CHECK_EQ(changes.back().op, std::string("delete"));
    CHECK_EQ(changes.back().relPath, std::string("a.txt"));

    FsEntry tombstone;
    CHECK(env.service.Index().Find("@public", "", "a.txt", tombstone, true));
    CHECK(tombstone.deleted);
    CHECK(!env.service.Index().Find("@public", "", "a.txt", tombstone, false));
}

TEST_CASE(Fs_Stat_Ancestors_Private) {
    ScopedService env;
    CHECK(env.opened);

    WriteFile(env.root + "/dir/sub/deep.txt", "deep");

    FsEntry entry;
    std::string error;
    CHECK(env.service.Stat("@public", "", "dir/sub/deep.txt", entry, error));
    CHECK_EQ(entry.relPath, std::string("dir/sub/deep.txt"));
    CHECK_EQ(entry.parentPath, std::string("dir/sub"));
    CHECK_EQ(entry.name, std::string("deep.txt"));
    CHECK_EQ(entry.version, static_cast<int64_t>(1));

    // 父目录逐级补录
    FsEntry parent;
    CHECK(env.service.Index().Find("@public", "", "dir", parent, false));
    CHECK(env.service.Index().Find("@public", "", "dir/sub", parent, false));

    // 私人空间：只解析本人目录
    WriteFile(env.root + "/.users/alice/hi.txt", "hi");
    CHECK(env.service.Stat("@private", "alice", "hi.txt", entry, error));
    CHECK_EQ(entry.owner, std::string("alice"));
    CHECK(!env.service.Stat("@private", "", "hi.txt", entry, error));

    // 内部目录不可见
    CHECK(!env.service.Stat("@public", "", ".users/alice/hi.txt", entry, error));
}

TEST_CASE(Fs_Change_Sink_Delete_And_Move) {
    ScopedService env;
    CHECK(env.opened);

    WriteFile(env.root + "/from.txt", "move me");
    FsEntry entry;
    std::string error;
    CHECK(env.service.Stat("@public", "", "from.txt", entry, error));
    const int64_t id = entry.id;

    // 协议侧改名：显式上报 oldRelPath
    const std::string newPath = env.root + "/to.txt";
    CHECK_EQ(std::rename((env.root + "/from.txt").c_str(), newPath.c_str()), 0);
    env.service.OnFileChanged("@public", "", "to.txt", "rename", "share:webdav", "from.txt");

    FsEntry moved;
    CHECK(env.service.Index().Find("@public", "", "to.txt", moved, false));
    CHECK_EQ(moved.id, id);              // 改名后 id 稳定
    CHECK(!env.service.Index().Find("@public", "", "from.txt", moved, false));

    std::vector<FsChange> changes;
    CHECK(env.service.Journal().LastSeq("@public", "") > 0);
    CHECK(env.service.Journal().Since("@public", "", 0, 100, changes));
    CHECK(!changes.empty());
    CHECK_EQ(changes.back().op, std::string("rename"));
    CHECK_EQ(changes.back().oldRelPath, std::string("from.txt"));

    // 协议侧删除直接上报：标记墓碑
    env.service.OnFileChanged("@public", "", "to.txt", "delete", "share:webdav", "");
    CHECK(!env.service.Index().Find("@public", "", "to.txt", moved, false));
    CHECK(env.service.Index().Find("@public", "", "to.txt", moved, true));
    CHECK(moved.deleted);
}

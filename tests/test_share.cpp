/**
 * 共享相关单元测试：权限矩阵、回收站、分享链接、共享段写回、路径归一化。
 */
#include "test_framework.h"

#include <chrono>
#include <ctime>
#include <filesystem>
#include <thread>
#include <fstream>
#include <sstream>

#include "auth_manager.h"
#include "share.h"
#include "config.h"
#include "share_path.h"
#include "share_access.h"
#include "share_config.h"
#include "share_links.h"
#include "trash.h"

namespace fs = std::filesystem;
using namespace linas;

namespace {

/** 建一个临时共享目录（带唯一后缀），返回路径 */
std::string MakeShareDir(const std::string& name) {
    const std::string path = "/tmp/linas_test_share_" + name;
    std::error_code ec;
    fs::remove_all(path, ec);
    fs::create_directories(path, ec);
    return path;
}

void WriteFile(const std::string& path, const std::string& content) {
    std::ofstream out(path);
    out << content;
}

std::string ReadFile(const std::string& path) {
    std::ifstream in(path);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

ShareDef MakeShare(const std::string& name, const std::string& path,
                   const std::string& protocol = "webdav",
                   std::vector<std::string> readUsers = {},
                   std::vector<std::string> writeUsers = {},
                   std::vector<std::string> readGroups = {},
                   std::vector<std::string> writeGroups = {}) {
    ShareDef share;
    share.name = name;
    share.path = path;
    share.protocol = protocol;
    share.readUsers = std::move(readUsers);
    share.writeUsers = std::move(writeUsers);
    share.readGroups = std::move(readGroups);
    share.writeGroups = std::move(writeGroups);
    return share;
}

User MakeUser(const std::string& name, const std::string& role) {
    User user;
    user.name = name;
    user.role = role;
    return user;
}

} // namespace

/*==================== 共享权限矩阵 ====================*/

TEST_CASE(Share_Access_DefaultDeny) {
    // 空 ACL = 任何人都没有访问权（管理员也不例外）
    const ShareDef share = MakeShare("s", "/tmp", "smb");
    CHECK(!ShareAllows(MakeUser("bob", "admin"), share, "smb"));
    CHECK(!ShareAllows(MakeUser("alice", "user"), share, "smb"));
    CHECK(!ShareAllowsWrite(MakeUser("bob", "admin"), share, "smb"));
}

TEST_CASE(Share_Access_ProtocolMatch) {
    const ShareDef share = MakeShare("s", "/tmp", "ftp", {"alice"});
    const User user = MakeUser("alice", "user");
    CHECK(ShareAllows(user, share, "ftp"));
    CHECK(!ShareAllows(user, share, "smb"));
    CHECK(!ShareAllows(user, share, "webdav"));
    CHECK(!ShareAllows(user, share, "sftp"));
    CHECK(ShareAllows(user, share, ""));              // 空服务名 = 不校验协议
}

TEST_CASE(Share_Access_UserWhitelist) {
    const ShareDef share = MakeShare("s", "/tmp", "webdav", {"alice"});
    CHECK(ShareAllows(MakeUser("alice", "user"), share));
    CHECK(!ShareAllows(MakeUser("bob", "user"), share));
}

TEST_CASE(Share_Access_GroupWhitelist) {
    const ShareDef share = MakeShare("s", "/tmp", "webdav", {}, {}, {"vip"});
    CHECK(ShareAllows(MakeUser("u", "vip"), share));
    CHECK(!ShareAllows(MakeUser("u", "user"), share));
}

TEST_CASE(Share_Access_ReadAndWriteAreIndependent) {
    // 读用户只能读；写用户同时获得读权限；没有写授权则只读
    const ShareDef share = MakeShare("s", "/tmp", "smb",
                                     {"reader"}, {"writer"}, {"guests"}, {"vip"});
    CHECK(ShareAllows(MakeUser("reader", "user"), share, "smb"));
    CHECK(!ShareAllowsWrite(MakeUser("reader", "user"), share, "smb"));
    CHECK(ShareAllows(MakeUser("writer", "user"), share, "smb"));
    CHECK(ShareAllowsWrite(MakeUser("writer", "user"), share, "smb"));
    CHECK(ShareAllows(MakeUser("g", "guests"), share, "smb"));
    CHECK(!ShareAllowsWrite(MakeUser("g", "guests"), share, "smb"));
    CHECK(ShareAllows(MakeUser("v", "vip"), share, "smb"));
    CHECK(ShareAllowsWrite(MakeUser("v", "vip"), share, "smb"));
    CHECK(!ShareAllows(MakeUser("x", "user"), share, "smb"));
}

TEST_CASE(Share_Access_WriteRequiresExplicitGrant) {
    const ShareDef ro = MakeShare("s", "/tmp", "webdav", {"u"});
    const ShareDef rw = MakeShare("s", "/tmp", "webdav", {}, {"u"});
    const User user = MakeUser("u", "user");
    CHECK(!ShareAllowsWrite(user, ro));
    CHECK(ShareAllowsWrite(user, rw));
    CHECK(!ShareAllowsWrite(MakeUser("x", "admin"), rw));
}

/*==================== 回收站 ====================*/

TEST_CASE(Trash_MoveListRestore) {
    const std::string root = MakeShareDir("trash1");
    WriteFile(root + "/a.txt", "hello");
    const ShareDef share = MakeShare("s", root);
    std::string error;
    CHECK(CShareTrash::MoveToTrash(share, "a.txt", error));
    CHECK(!fs::exists(root + "/a.txt"));               // 源已移走
    CHECK(fs::exists(CShareTrash::TrashRoot(share)));  // 回收站已建

    const auto entries = CShareTrash::List(share);
    CHECK_EQ(entries.size(), static_cast<size_t>(1));
    CHECK_EQ(entries[0].relPath, std::string("a.txt"));
    CHECK(!entries[0].isDir);
    CHECK_EQ(entries[0].size, static_cast<uint64_t>(5));

    CHECK(CShareTrash::Restore(share, entries[0].id, error));
    CHECK_EQ(ReadFile(root + "/a.txt"), std::string("hello"));
    CHECK(CShareTrash::List(share).empty());
    fs::remove_all(root);
}

TEST_CASE(Trash_MoveDirectory) {
    const std::string root = MakeShareDir("trash2");
    fs::create_directories(root + "/dir/sub");
    WriteFile(root + "/dir/sub/x.txt", "x");
    const ShareDef share = MakeShare("s", root);
    std::string error;
    CHECK(CShareTrash::MoveToTrash(share, "dir", error));
    CHECK(!fs::exists(root + "/dir"));
    const auto entries = CShareTrash::List(share);
    CHECK_EQ(entries.size(), static_cast<size_t>(1));
    CHECK(entries[0].isDir);
    CHECK(CShareTrash::Restore(share, entries[0].id, error));
    CHECK_EQ(ReadFile(root + "/dir/sub/x.txt"), std::string("x"));
    fs::remove_all(root);
}

TEST_CASE(Trash_RestoreConflictFails) {
    const std::string root = MakeShareDir("trash3");
    WriteFile(root + "/a.txt", "one");
    const ShareDef share = MakeShare("s", root);
    std::string error;
    CHECK(CShareTrash::MoveToTrash(share, "a.txt", error));
    WriteFile(root + "/a.txt", "occupied");            // 占用原路径
    const auto entries = CShareTrash::List(share);
    CHECK(!CShareTrash::Restore(share, entries[0].id, error));
    CHECK_CONTAINS(error, "已存在");
    CHECK_EQ(ReadFile(root + "/a.txt"), std::string("occupied"));  // 不覆盖
    fs::remove_all(root);
}

TEST_CASE(Trash_PurgeOneAndAll) {
    const std::string root = MakeShareDir("trash4");
    WriteFile(root + "/a.txt", "a");
    WriteFile(root + "/b.txt", "b");
    const ShareDef share = MakeShare("s", root);
    std::string error;
    CHECK(CShareTrash::MoveToTrash(share, "a.txt", error));
    CHECK(CShareTrash::MoveToTrash(share, "b.txt", error));
    auto entries = CShareTrash::List(share);
    CHECK_EQ(entries.size(), static_cast<size_t>(2));
    CHECK(CShareTrash::Purge(share, entries[0].id, error));
    CHECK_EQ(CShareTrash::List(share).size(), static_cast<size_t>(1));
    CHECK(CShareTrash::Purge(share, "", error));       // 清空
    CHECK(CShareTrash::List(share).empty());
    fs::remove_all(root);
}

TEST_CASE(Trash_RestoreRejectsForgedBatchAndEscape) {
    const std::string root = MakeShareDir("trash6");
    const ShareDef share = MakeShare("s", root);
    std::string error;

    // 伪造批次：meta 指向共享之外 → 还原必须被拒，且不落地
    const fs::path batch = fs::path(root) / ".linas-trash" / "20990101-000000-1";
    fs::create_directories(batch);
    WriteFile((batch / "meta").string(), "../../escaped.txt\n");
    WriteFile((batch / "item").string(), "pwn\n");
    CHECK(!CShareTrash::Restore(share, "20990101-000000-1", error));
    CHECK(!fs::exists((fs::path(root).parent_path() / "escaped.txt")));

    // 非法批次名（../ 与普通目录名）一律拒绝
    CHECK(!CShareTrash::Restore(share, "..", error));
    CHECK(!CShareTrash::Restore(share, "notabatch", error));
    CHECK(!CShareTrash::Purge(share, "..", error));

    // 合法批次名仍可还原（先清掉伪造批次）
    fs::remove_all(batch);
    WriteFile(root + "/b.txt", "b");
    CHECK(CShareTrash::MoveToTrash(share, "b.txt", error));
    const auto entries = CShareTrash::List(share);
    CHECK_EQ(entries.size(), static_cast<size_t>(1));
    CHECK(CShareTrash::IsBatchName(entries[0].id));
    CHECK(CShareTrash::Restore(share, entries[0].id, error));
    CHECK(fs::exists(root + "/b.txt"));
    fs::remove_all(root);
}

TEST_CASE(Trash_RelPathDetection) {
    CHECK(CShareTrash::IsTrashRelPath(".linas-trash"));
    CHECK(CShareTrash::IsTrashRelPath(".linas-trash/x.txt"));
    CHECK(CShareTrash::IsTrashRelPath("sub/.linas-trash/x"));
    CHECK(!CShareTrash::IsTrashRelPath("a.linas-trash/x"));   // 前缀不同，不算命中
    CHECK(!CShareTrash::IsTrashRelPath("normal/file.txt"));
    CHECK(IsTrashVPath("/public/.linas-trash/20260101-000000"));
    CHECK(!IsTrashVPath("/public/photos/20260101-000000"));
}

TEST_CASE(Share_InternalPathDetection) {
    // 所有 .linas-* 内部目录与 .users 私人空间容器都必须隐藏/拒绝
    CHECK(IsInternalVPath("/.linas-tmp/a"));
    CHECK(IsInternalVPath("/.linas-versions/12/1_a"));
    CHECK(IsInternalVPath("/.linas-uploads/session"));
    CHECK(IsInternalVPath("/.linas-downloads/task"));
    CHECK(IsInternalVPath("/.linas-trash/batch/item"));
    CHECK(IsInternalVPath("/sub/.linas-part-123"));
    CHECK(IsInternalVPath("/.users/alice/a.txt"));
    CHECK(!IsInternalVPath("/photos/a.linas-trash"));     // 不是前缀
    CHECK(!IsInternalVPath("/photos/normal.txt"));
    CHECK(IsPrivateDirVPath("/.users/alice/photo.jpg"));
}

TEST_CASE(Trash_RejectsRootAndEscape) {
    const std::string root = MakeShareDir("trash5");
    const ShareDef share = MakeShare("s", root);
    std::string error;
    CHECK(!CShareTrash::MoveToTrash(share, "", error));       // 不能删共享根
    CHECK(!CShareTrash::MoveToTrash(share, "../etc/passwd", error));  // 越界
    CHECK(!CShareTrash::MoveToTrash(share, "nothere", error));        // 不存在
    fs::remove_all(root);
}

TEST_CASE(Trash_RejectTrashItself) {
    const std::string root = MakeShareDir("trash6");
    const ShareDef share = MakeShare("s", root);
    std::string error;
    fs::create_directories(CShareTrash::TrashRoot(share));
    CHECK(CShareTrash::IsTrashPath(CShareTrash::TrashRoot(share)));
    CHECK(!CShareTrash::MoveToTrash(share, CShareTrash::TrashDirName(), error));
    fs::remove_all(root);
}

/*==================== 分享链接 ====================*/

namespace {

bool OpenLinkDb(CShareLinks& links) {
    DbConfig cfg;
    cfg.backend = DbBackend::Sqlite;
    cfg.file = "/tmp/linas_test_links.db";
    std::error_code ec;
    fs::remove(cfg.file, ec);
    fs::remove(cfg.file + "-wal", ec);
    fs::remove(cfg.file + "-shm", ec);
    return links.Open(cfg);
}

} // namespace

TEST_CASE(ShareLinks_CreateResolvePassword) {
    CShareLinks links;
    CHECK(OpenLinkDb(links));
    CShareLinks::Link link;
    std::string error;
    CHECK(links.Create("public", "dir/file.txt", "secret", 0, "alice", link, error));
    CHECK_EQ(link.token.size(), static_cast<size_t>(32));
    CHECK(link.hasPassword);

    CShareLinks::Link resolved;
    CHECK(links.Resolve(link.token, resolved, error));
    CHECK_EQ(resolved.share, std::string("public"));
    CHECK_EQ(resolved.path, std::string("dir/file.txt"));
    CHECK(links.CheckPassword(resolved, "secret"));
    CHECK(!links.CheckPassword(resolved, "wrong"));
    links.Close();
}

TEST_CASE(ShareLinks_NoPassword) {
    CShareLinks links;
    CHECK(OpenLinkDb(links));
    CShareLinks::Link link;
    std::string error;
    CHECK(links.Create("public", "", "", 0, "alice", link, error));
    CHECK(!link.hasPassword);
    CShareLinks::Link resolved;
    CHECK(links.Resolve(link.token, resolved, error));
    CHECK(links.CheckPassword(resolved, ""));          // 无口令链接任意口令都通过
    CHECK(links.CheckPassword(resolved, "anything"));
    links.Close();
}

TEST_CASE(ShareLinks_ExpiredRejected) {
    CShareLinks links;
    CHECK(OpenLinkDb(links));
    CShareLinks::Link link;
    std::string error;
    // 永久链接可访问
    CHECK(links.Create("public", "x", "", 0, "alice", link, error));
    CShareLinks::Link resolved;
    CHECK(links.Resolve(link.token, resolved, error));
    // 有效期 1 秒 → 等待后应拒绝
    CShareLinks::Link expired;
    CHECK(links.Create("public", "y", "", static_cast<int64_t>(std::time(nullptr)) + 1,
                       "alice", expired, error));
    std::this_thread::sleep_for(std::chrono::milliseconds(1600));
    std::string resolveError;
    CHECK(!links.Resolve(expired.token, resolved, resolveError));
    CHECK_CONTAINS(resolveError, "过期");
    links.Close();
}

TEST_CASE(ShareLinks_ListAndRemovePermissions) {
    CShareLinks links;
    CHECK(OpenLinkDb(links));
    CShareLinks::Link a, b;
    std::string error;
    CHECK(links.Create("public", "a", "", 0, "alice", a, error));
    CHECK(links.Create("public", "b", "", 0, "bob", b, error));
    CHECK_EQ(links.List("").size(), static_cast<size_t>(2));       // 管理员视角
    CHECK_EQ(links.List("alice").size(), static_cast<size_t>(1));  // 只看自己的
    CHECK(!links.Remove(b.id, "alice", false, error));             // 不能删别人的
    CHECK_CONTAINS(error, "无权");
    CHECK(links.Remove(b.id, "bob", false, error));                // 本人可删
    CHECK(links.Remove(a.id, "admin", true, error));               // 管理员可删他人
    CHECK(links.List("").empty());
    links.Close();
}

TEST_CASE(ShareLinks_TokenUnknownRejected) {
    CShareLinks links;
    CHECK(OpenLinkDb(links));
    CShareLinks::Link link;
    std::string error;
    CHECK(!links.Resolve("deadbeef", link, error));
    CHECK_CONTAINS(error, "不存在");
    CHECK(!links.Resolve("", link, error));
    links.Close();
}

/*==================== 共享段写回（WriteSharesToConfig）====================*/

TEST_CASE(ShareConfig_WriteAndRewrite) {
    const std::string cfg = "/tmp/linas_test_shares.conf";
    WriteFile(cfg,
              "[Database]\nfile=./data/linas.db\n\n"
              "[Share]\nenable=true\nshares=old\n\n"
              "[Share.old]\npath=/tmp/old\nwritable=false\n\n"
              "[Media]\nscanDir=./media\n");

    ShareDef a = MakeShare("alpha", "/tmp/alpha", "smb",
                           {"alice"}, {"bob"}, {"vip"}, {"admin"});
    ShareDef b = MakeShare("beta", "/tmp/beta", "ftp", {"carol"});
    std::string error;
    CHECK(WriteSharesToConfig(cfg, {a, b}, error));
    std::string content = ReadFile(cfg);
    CHECK_CONTAINS(content, "shares=alpha,beta");
    CHECK_NOT_CONTAINS(content, "[Share.old]");        // 旧共享段被移除
    CHECK_CONTAINS(content, "[Share.alpha]");
    CHECK_CONTAINS(content, "path=/tmp/alpha");
    CHECK_CONTAINS(content, "protocol=smb");
    CHECK_CONTAINS(content, "readUsers=alice");
    CHECK_CONTAINS(content, "writeUsers=bob");
    CHECK_CONTAINS(content, "readGroups=vip");
    CHECK_CONTAINS(content, "writeGroups=admin");
    CHECK_CONTAINS(content, "smbEncrypt=false");
    CHECK_NOT_CONTAINS(content, "writable=");
    CHECK_NOT_CONTAINS(content, "roles=");
    CHECK_NOT_CONTAINS(content, "users=alice");        // 旧 users= 键不再写回
    CHECK_NOT_CONTAINS(content, "services=");
    CHECK_CONTAINS(content, "[Media]");                // 其它段保留
    CHECK_CONTAINS(content, "[Database]");

    // 再次写回（减少共享）应删除 beta 段
    CHECK(WriteSharesToConfig(cfg, {a}, error));
    content = ReadFile(cfg);
    CHECK_CONTAINS(content, "shares=alpha");
    CHECK_NOT_CONTAINS(content, "[Share.beta]");
    CHECK_CONTAINS(content, "[Share.alpha]");
    fs::remove(cfg);
}

/*==================== FTP/共享路径归一化 ====================*/

TEST_CASE(Share_PathNormalize_NoTraversal) {
    ShareDef share = MakeShare("s", "/tmp/linas_test_root");
    std::error_code ec;
    fs::remove_all(share.path, ec);
    fs::create_directories(share.path + "/sub", ec);
    WriteFile(share.path + "/sub/f.txt", "x");

    // 用 CShareManager 的公共路径逻辑：通过回收站校验间接验证（越界拒绝）
    std::string error;
    CHECK(!CShareTrash::MoveToTrash(share, "../../etc/passwd", error));
    CHECK(CShareTrash::MoveToTrash(share, "sub/f.txt", error));
    const auto entries = CShareTrash::List(share);
    CHECK_EQ(entries.size(), static_cast<size_t>(1));
    CHECK_EQ(entries[0].relPath, std::string("sub/f.txt"));
    fs::remove_all(share.path);
}

/*==================== 虚拟路径归一化 / 越界防护（share_path.h）====================*/

TEST_CASE(Share_Path_NormalizeBasics) {
    CHECK_EQ(NormalizeVPath("/", ""), std::string("/"));
    CHECK_EQ(NormalizeVPath("/", "a"), std::string("/a"));
    CHECK_EQ(NormalizeVPath("/", "a/b"), std::string("/a/b"));
    CHECK_EQ(NormalizeVPath("/a", "b"), std::string("/a/b"));
    CHECK_EQ(NormalizeVPath("/a/b", "c/d"), std::string("/a/b/c/d"));
    // 绝对路径覆盖 base
    CHECK_EQ(NormalizeVPath("/a/b", "/x/y"), std::string("/x/y"));
    // 多余分隔符 / 当前目录
    CHECK_EQ(NormalizeVPath("/", "//a///b/./c//"), std::string("/a/b/c"));
    CHECK_EQ(NormalizeVPath("/a/b", ".."), std::string("/a"));
    CHECK_EQ(NormalizeVPath("/a/b", "../.."), std::string("/"));
}

TEST_CASE(Share_Path_NormalizeCannotEscapeRoot) {
    // ".." 在根处被钳制：越界路径被压回根内，而不是抛错或上跳
    CHECK_EQ(NormalizeVPath("/", ".."), std::string("/"));
    CHECK_EQ(NormalizeVPath("/", "../../.."), std::string("/"));
    CHECK_EQ(NormalizeVPath("/a", "../../../../etc/passwd"), std::string("/etc/passwd"));
    CHECK_EQ(NormalizeVPath("/a/b", "../../../x"), std::string("/x"));
}

TEST_CASE(Share_Path_ToFsPathStaysInsideRoot) {
    const fs::path root = "/srv/share";
    // 用 fs::path 比较（Windows 的 path::string() 是 '\\'，不能与 POSIX 字面量比）
    CHECK(ToFsPath(root.string(), "a/b.txt") == fs::path(root) / "a" / "b.txt");
    CHECK(ToFsPath(root.string(), "/a/b.txt") == fs::path(root) / "a" / "b.txt");
    // 穿越尝试：结果仍在共享根内（落到 <root>/etc/passwd）
    CHECK(ToFsPath(root.string(), "../../etc/passwd") == fs::path(root) / "etc" / "passwd");
    // ".." 回到共享根本身（可能带尾分隔符；统一去掉后按字符串比较）
    {
        auto stripTrail = [](std::string s) {
            while(s.size() > 1 && (s.back() == '/' || s.back() == '\\'))
                s.pop_back();
            return s;
        };
        CHECK_EQ(stripTrail(ToFsPath(root.string(), "..").lexically_normal().string()),
                 stripTrail(root.lexically_normal().string()));
    }
    // 归一化后的路径必须以 root 为前缀（不越界）
    for(const char* evil : {"../x", "../../../../etc/shadow", "a/../../b", "/../.."}) {
        const fs::path out = ToFsPath(root.string(), evil).lexically_normal();
        CHECK(IsSameOrChildPath(root.lexically_normal(), out));
    }
}

/*==================== 共享变更校验（ValidateShareChange）====================*/

namespace {

std::string MakeDirForValidation(const std::string& name) {
    const std::string path = "/tmp/linas_test_val_" + name;
    std::error_code ec;
    fs::remove_all(path, ec);
    fs::create_directories(path, ec);
    return path;
}

ShareDef CandidateShare(const std::string& name, const std::string& path) {
    ShareDef share;
    share.name = name;
    share.path = path;
    share.protocol = "webdav";
    return share;
}

} // namespace

TEST_CASE(Share_Validate_AcceptsValidNewShare) {
    const std::string dir = MakeDirForValidation("ok");
    std::string error;
    CHECK(ValidateShareChange({}, CandidateShare("media", dir), true, error));
    CHECK(error.empty());
    fs::remove_all(dir);
}

TEST_CASE(Share_Validate_RejectsBadNames) {
    const std::string dir = MakeDirForValidation("name");
    std::string error;
    CHECK(!ValidateShareChange({}, CandidateShare("", dir), true, error));
    CHECK_CONTAINS(error, "共享名");
    CHECK(!ValidateShareChange({}, CandidateShare(std::string(33, 'a'), dir), true, error));
    CHECK(!ValidateShareChange({}, CandidateShare("bad name", dir), true, error));
    CHECK(!ValidateShareChange({}, CandidateShare("bad/name", dir), true, error));
    CHECK(!ValidateShareChange({}, CandidateShare("bad:name", dir), true, error));
    // 允许的字符
    CHECK(ValidateShareChange({}, CandidateShare("Photo_2026-a.b", dir), true, error));
    fs::remove_all(dir);
}

TEST_CASE(Share_Validate_RejectsReservedAndRoot) {
    const std::string dir = MakeDirForValidation("reserved");
    std::string error;
    CHECK(!ValidateShareChange({}, CandidateShare("IPC$", dir), true, error));
    CHECK_CONTAINS(error, "保留");
    // 普通隐藏共享（后缀 $）是允许的
    CHECK(ValidateShareChange({}, CandidateShare("backup$", dir), true, error));
    CHECK(!ValidateShareChange({}, CandidateShare("root", "/"), true, error));
    CHECK_CONTAINS(error, "根目录");
    CHECK(!ValidateShareChange({}, CandidateShare("empty", ""), true, error));
    CHECK_CONTAINS(error, "不能为空");
    fs::remove_all(dir);
}

TEST_CASE(Share_Validate_RejectsFileAsSharePath) {
    const std::string dir = MakeDirForValidation("file");
    const std::string file = dir + "/notadir.txt";
    { std::ofstream out(file); out << "x"; }
    std::string error;
    CHECK(!ValidateShareChange({}, CandidateShare("f", file), true, error));
    CHECK_CONTAINS(error, "不是目录");
    fs::remove_all(dir);
}

TEST_CASE(Share_Validate_DuplicateNameAndDirectory) {
    const std::string dirA = MakeDirForValidation("dupA");
    const std::string dirB = MakeDirForValidation("dupB");
    const std::vector<ShareDef> current = {CandidateShare("existing", dirA)};
    std::string error;

    // 新建同名 → 拒绝
    CHECK(!ValidateShareChange(current, CandidateShare("existing", dirB), true, error));
    CHECK_CONTAINS(error, "同一协议下已有同名共享");
    // 大小写不敏感
    CHECK(!ValidateShareChange(current, CandidateShare("EXISTING", dirB), true, error));
    // 不同名但同一目录（同协议）→ 拒绝
    CHECK(!ValidateShareChange(current, CandidateShare("another", dirA), true, error));
    CHECK_CONTAINS(error, "同一协议下已有共享使用该目录");
    // 不同名不同目录 → 通过
    CHECK(ValidateShareChange(current, CandidateShare("another", dirB), true, error));

    // 修改：名字不存在 → 拒绝
    CHECK(!ValidateShareChange(current, CandidateShare("missing", dirB), false, error));
    CHECK_CONTAINS(error, "不存在");
    // 修改自身（同目录）→ 允许
    CHECK(ValidateShareChange(current, CandidateShare("existing", dirA), false, error));

    fs::remove_all(dirA);
    fs::remove_all(dirB);
}

TEST_CASE(Share_Validate_ProtocolAndEncryptRules) {
    const std::string dir = MakeDirForValidation("proto");
    std::string error;

    // 协议必填且仅限四种
    ShareDef share = CandidateShare("media", dir);
    share.protocol.clear();
    CHECK(!ValidateShareChange({}, share, true, error));
    CHECK_CONTAINS(error, "协议");
    share.protocol = "webdavv";
    CHECK(!ValidateShareChange({}, share, true, error));
    for(const char* proto : {"ftp", "smb", "sftp", "webdav"}) {
        share.protocol = proto;
        CHECK(ValidateShareChange({}, share, true, error));
    }

    // smbEncrypt 仅对 SMB 共享有效
    share.protocol = "webdav";
    share.smbEncrypt = true;
    CHECK(!ValidateShareChange({}, share, true, error));
    CHECK_CONTAINS(error, "加密");
    share.protocol = "smb";
    CHECK(ValidateShareChange({}, share, true, error));

    // 同一目录可用不同协议分别共享；同协议内不允许
    const std::vector<ShareDef> current = {CandidateShare("web", dir)};   // webdav
    ShareDef ftp = CandidateShare("files", dir);
    ftp.protocol = "ftp";
    CHECK(ValidateShareChange(current, ftp, true, error));
    CHECK(!ValidateShareChange(current, CandidateShare("same", dir), true, error));
    CHECK_CONTAINS(error, "同一协议下已有共享使用该目录");

    fs::remove_all(dir);
}

/*==================== 共享配置解析（ParseSharesFromConfig）====================*/

namespace {

/** 用临时 conf 覆盖全局配置；析构时恢复为「空配置」（全部回落到默认值） */
class ScopedConfig {
public:
    explicit ScopedConfig(const std::string& content) {
        const std::string path = "/tmp/linas_test_parse_shares.conf";
        { std::ofstream out(path, std::ios::trunc); out << content; }
        m_ok = CConfig::Load(path);
    }
    ~ScopedConfig() {
        const std::string empty = "/tmp/linas_test_empty.conf";
        { std::ofstream out(empty, std::ios::trunc); }
        CConfig::Load(empty);
    }
    bool ok() const { return m_ok; }

private:
    bool m_ok = false;
};

} // namespace

TEST_CASE(Share_Parse_FullFields) {
    ScopedConfig config(
        "[Share]\n"
        "shares=media, backup$\n"
        "[Share.media]\n"
        "path=/srv/media\n"
        "protocol=SMB\n"                     // 解析时统一小写化
        "readUsers=alice, bob\n"
        "writeUsers=carol\n"
        "readGroups=admin,vip\n"
        "writeGroups=staff\n"
        "smbEncrypt=true\n"
        "[Share.backup$]\n"
        "path=/srv/backup\n"
        "protocol=ftp\n"
        "readUsers=dave\n"
        "smbEncrypt=true\n");                // 非 SMB 共享：解析后忽略该开关
    CHECK(config.ok());
    const auto shares = ParseSharesFromConfig();
    CHECK_EQ(shares.size(), static_cast<size_t>(2));
    CHECK_EQ(shares[0].name, std::string("media"));
    CHECK_EQ(shares[0].path, std::string("/srv/media"));
    CHECK_EQ(shares[0].protocol, std::string("smb"));   // 已小写化
    CHECK_EQ(shares[0].readUsers.size(), static_cast<size_t>(2));
    CHECK_EQ(shares[0].readUsers[1], std::string("bob"));    // 已去空白
    CHECK_EQ(shares[0].writeUsers.size(), static_cast<size_t>(1));
    CHECK_EQ(shares[0].readGroups.size(), static_cast<size_t>(2));
    CHECK_EQ(shares[0].writeGroups.size(), static_cast<size_t>(1));
    CHECK(shares[0].smbEncrypt);
    CHECK_EQ(shares[1].name, std::string("backup$"));
    CHECK_EQ(shares[1].protocol, std::string("ftp"));
    CHECK(!shares[1].smbEncrypt);          // 仅 SMB 共享生效
}

TEST_CASE(Share_Parse_SkipsEntryWithoutPathOrProtocol) {
    ScopedConfig config(
        "[Share]\n"
        "shares=good,nopath,oldstyle\n"
        "[Share.good]\n"
        "path=/srv/good\n"
        "protocol=webdav\n"
        "readUsers=alice\n"
        "[Share.nopath]\n"
        "protocol=smb\n"
        "[Share.oldstyle]\n"
        "path=/srv/old\n"
        "writable=true\n"
        "users=alice\n");                   // 旧式多协议段：不再加载
    CHECK(config.ok());
    const auto shares = ParseSharesFromConfig();
    CHECK_EQ(shares.size(), static_cast<size_t>(1));
    CHECK_EQ(shares[0].name, std::string("good"));
}

TEST_CASE(Share_Parse_EmptyListAndDefaults) {
    {
        ScopedConfig config("[Share]\nshares=\n");
        CHECK(config.ok());
        CHECK(ParseSharesFromConfig().empty());
    }
    {
        ScopedConfig defaults(
            "[Share]\n"
            "shares=solo\n"
            "[Share.solo]\n"
            "path=/srv/solo\n"
            "protocol=webdav\n"
            "readUsers=alice\n");           // 空白名单项 = 未授权
        CHECK(defaults.ok());
        const auto shares = ParseSharesFromConfig();
        CHECK_EQ(shares.size(), static_cast<size_t>(1));
        CHECK_EQ(shares[0].protocol, std::string("webdav"));
        CHECK(shares[0].writeUsers.empty());
        CHECK(shares[0].readGroups.empty());
        CHECK(shares[0].writeGroups.empty());
        CHECK(!shares[0].smbEncrypt);
    }
}

/*==================== 回收站保留期清理 ====================*/

TEST_CASE(Trash_PruneOlderThan) {
    const std::string root = MakeShareDir("prune");
    const ShareDef share = MakeShare("s", root);
    const std::string trash = root + "/" + CShareTrash::TrashDirName();
    std::error_code ec;
    // 很旧的一条（应被清）
    fs::create_directories(trash + "/20200101-000000", ec);
    { std::ofstream out(trash + "/20200101-000000/item"); out << "old"; }
    { std::ofstream out(trash + "/20200101-000000/meta"); out << "{}"; }
    // 未来的（不应被清）
    fs::create_directories(trash + "/20990101-000000", ec);
    { std::ofstream out(trash + "/20990101-000000/item"); out << "future"; }
    // 非本模块命名（不应被清）
    fs::create_directories(trash + "/keepme", ec);
    { std::ofstream out(trash + "/keepme/file"); out << "x"; }

    CHECK_EQ(CShareTrash::PruneOlderThan(share, 0), 0);        // 0 = 不清理
    CHECK(fs::exists(trash + "/20200101-000000"));

    CHECK_EQ(CShareTrash::PruneOlderThan(share, 30), 1);       // 只清 2020 那条
    CHECK(!fs::exists(trash + "/20200101-000000"));
    CHECK(fs::exists(trash + "/20990101-000000"));
    CHECK(fs::exists(trash + "/keepme"));

    // 没有回收站目录时安全返回 0
    fs::remove_all(root, ec);
    CHECK_EQ(CShareTrash::PruneOlderThan(share, 30), 0);
}

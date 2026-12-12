/**
 * 离线下载：目标解析、任务状态机、持久化与创建校验。
 */
#include "test_framework.h"

#include <filesystem>
#include <fstream>
#include <string>

#include "auth_manager.h"
#include "config.h"
#include "database.h"
#include "destination.h"
#include "download_manager.h"
#include "download_store.h"
#include "download_task.h"

namespace fs = std::filesystem;
using namespace linas;

namespace {

/** 用临时 conf 覆盖全局配置；析构时恢复为「空配置」。 */
class ScopedConfig {
public:
    explicit ScopedConfig(const std::string& content) {
        const std::string path = "/tmp/linas_test_download.conf";
        { std::ofstream out(path, std::ios::trunc); out << content; }
        m_ok = CConfig::Load(path);
    }
    ~ScopedConfig() {
        const std::string empty = "/tmp/linas_test_download_empty.conf";
        { std::ofstream out(empty, std::ios::trunc); }
        CConfig::Load(empty);
    }
    bool ok() const { return m_ok; }

private:
    bool m_ok = false;
};

std::string MakeDir(const std::string& name) {
    const std::string path = "/tmp/linas_test_download_" + name;
    std::error_code ec;
    fs::remove_all(path, ec);
    fs::create_directories(path, ec);
    return path;
}

void RemoveDb(const std::string& file) {
    std::error_code ec;
    fs::remove(file, ec);
    fs::remove(file + "-wal", ec);
    fs::remove(file + "-shm", ec);
}

bool OpenTestDb(CDatabase& db, const std::string& file) {
    RemoveDb(file);
    DbConfig cfg;
    cfg.backend = DbBackend::Sqlite;
    cfg.file = file;
    return db.Open(cfg);
}

} // namespace

/*==================== 状态机 ====================*/

TEST_CASE(Download_StatusRoundTrip) {
    const DownloadStatus all[] = {
        DownloadStatus::Queued, DownloadStatus::FetchingMetadata,
        DownloadStatus::Downloading, DownloadStatus::Paused,
        DownloadStatus::Moving, DownloadStatus::Done,
        DownloadStatus::Failed, DownloadStatus::Cancelled};
    for(DownloadStatus status : all) {
        DownloadStatus parsed = DownloadStatus::Failed;
        CHECK(ParseDownloadStatus(DownloadStatusName(status), parsed));
        CHECK(parsed == status);
    }
    DownloadStatus dummy = DownloadStatus::Queued;
    CHECK(!ParseDownloadStatus("bogus", dummy));
}

TEST_CASE(Download_StateMachine) {
    using S = DownloadStatus;
    CHECK(IsValidDownloadTransition(S::Queued, S::FetchingMetadata));
    CHECK(IsValidDownloadTransition(S::Queued, S::Downloading));
    CHECK(IsValidDownloadTransition(S::Downloading, S::Moving));
    CHECK(IsValidDownloadTransition(S::Downloading, S::Queued));   // 重启恢复
    CHECK(IsValidDownloadTransition(S::FetchingMetadata, S::Queued));
    CHECK(IsValidDownloadTransition(S::Moving, S::Done));
    CHECK(IsValidDownloadTransition(S::Paused, S::Downloading));
    CHECK(IsValidDownloadTransition(S::Failed, S::Queued));
    CHECK(IsValidDownloadTransition(S::Downloading, S::Downloading));

    CHECK(!IsValidDownloadTransition(S::Queued, S::Moving));
    CHECK(IsValidDownloadTransition(S::Downloading, S::Done));   // 外部数据目录原地完成，不移动
    CHECK(!IsValidDownloadTransition(S::Done, S::Downloading));
    CHECK(!IsValidDownloadTransition(S::Cancelled, S::Queued));
    CHECK(!IsValidDownloadTransition(S::Moving, S::Paused));
}

TEST_CASE(Download_ActiveAndTerminal) {
    CHECK(IsActiveDownloadStatus(DownloadStatus::Queued));
    CHECK(IsActiveDownloadStatus(DownloadStatus::Moving));
    CHECK(!IsActiveDownloadStatus(DownloadStatus::Paused));
    CHECK(IsTerminalDownloadStatus(DownloadStatus::Done));
    CHECK(IsTerminalDownloadStatus(DownloadStatus::Failed));
    CHECK(IsTerminalDownloadStatus(DownloadStatus::Cancelled));
    CHECK(!IsTerminalDownloadStatus(DownloadStatus::Downloading));
}

/*==================== 白名单与目标根 ====================*/

TEST_CASE(Download_RootWhitelist_Parse) {
    const auto list = ParseRootWhitelist(
        " @private , mount:*, mount:2, share:media,,  @Private , share:downloads ");
    CHECK_EQ(list.size(), static_cast<size_t>(5));
    CHECK_EQ(list[0], std::string("@private"));
    CHECK_EQ(list[1], std::string("mount:*"));
    CHECK_EQ(list[2], std::string("mount:2"));
    CHECK_EQ(list[3], std::string("share:media"));
    CHECK_EQ(list[4], std::string("share:downloads"));
    CHECK(ParseRootWhitelist("").empty());
}

TEST_CASE(Download_Roots_Build) {
    const std::vector<std::string> whitelist = {
        "@private", "mount:*", "mount:2", "mount:99",
        "share:media", "share:missing", "bogus"};
    const std::vector<ShareRoot> shares = {
        {"media", "/srv/media", true},
        {"other", "/srv/other", false}};
    const std::vector<MountRoot> mounts = {
        {1, "docs", "/srv/docs", true},
        {2, "stash", "/srv/stash", false},
        {3, "media2", "/srv/media2", true}};

    auto roots = BuildRoots("/srv/files", "wll", whitelist, shares, mounts);
    CHECK_EQ(roots.size(), static_cast<size_t>(5));       // mount:* 含只读项，mount:2 去重
    CHECK_EQ(roots[0].key, std::string("@private"));
    // 路径用 fs::path 比较（Windows 的 path::string() 是 '\\'）
    CHECK_EQ(fs::path(roots[0].path), fs::path("/srv/files/.users/wll"));
    CHECK(roots[0].writable);
    // mount:* 含只读项（id=2），且显式 mount:2 不再重复
    CHECK_EQ(roots[1].key, std::string("mount:1"));
    CHECK_EQ(fs::path(roots[1].path), fs::path("/srv/docs"));
    CHECK_EQ(roots[2].key, std::string("mount:2"));
    CHECK(!roots[2].writable);
    CHECK_EQ(roots[3].key, std::string("mount:3"));
    CHECK_EQ(fs::path(roots[3].path), fs::path("/srv/media2"));
    CHECK_EQ(roots[4].key, std::string("share:media"));
    CHECK_EQ(fs::path(roots[4].path), fs::path("/srv/media"));
    CHECK(roots[4].writable);

    // 非法用户名：@private 不出现
    roots = BuildRoots("/srv/files", "../etc", whitelist, shares, mounts);
    CHECK_EQ(roots.size(), static_cast<size_t>(4));
    CHECK_EQ(roots[0].key, std::string("mount:1"));

    // 共享只读仍列出（前端展示但不可选），由 CreateTask 拒绝
    roots = BuildRoots("/srv/files", "wll", whitelist,
                       {{"media", "/srv/media", false}}, mounts);
    CHECK_EQ(roots.size(), static_cast<size_t>(5));
    CHECK(!roots[4].writable);

    // 未配置 mount:* 时，显式 mount:<id> 依然可用
    roots = BuildRoots("/srv/files", "wll", {"mount:1"}, {}, mounts);
    CHECK_EQ(roots.size(), static_cast<size_t>(1));
    CHECK_EQ(roots[0].key, std::string("mount:1"));
}

/*==================== 相对路径解析 ====================*/

TEST_CASE(Download_ResolveRelative) {
    const std::string rootPath = MakeDir("root");
    const std::string outsidePath = MakeDir("outside");
    DownloadRoot root;
    root.key = "@private";
    root.path = rootPath;
    root.writable = true;

    fs::path target;
    std::string error;
    CHECK(ResolveRelative(root, "", target, error));
    CHECK_EQ(target.string(), rootPath);
    CHECK(ResolveRelative(root, "a/b", target, error));
    CHECK_EQ(target.string(), (fs::path(rootPath) / "a" / "b").string());
    CHECK(ResolveRelative(root, "/a//b/./c", target, error));
    CHECK_EQ(target.string(), (fs::path(rootPath) / "a" / "b" / "c").string());
    CHECK(ResolveRelative(root, "a/../b", target, error));
    CHECK_EQ(target.string(), (fs::path(rootPath) / "b").string());
    // 绝对路径按根内相对路径处理，不逃出根
    CHECK(ResolveRelative(root, "/etc/passwd", target, error));
    CHECK_EQ(target.string(), (fs::path(rootPath) / "etc" / "passwd").string());

    CHECK(!ResolveRelative(root, "../x", target, error));
    CHECK(!ResolveRelative(root, "a/../../x", target, error));
    CHECK(!ResolveRelative(root, "a\\b", target, error));
    CHECK(!ResolveRelative(root, ".users/wll", target, error));
    CHECK(!ResolveRelative(root, ".linas-downloads/1", target, error));

    // 软链逃逸：root/link -> outside
    std::error_code ec;
    fs::create_directory_symlink(outsidePath, fs::path(rootPath) / "link", ec);
    if(!ec)
        CHECK(!ResolveRelative(root, "link/file.bin", target, error));

    // 只读根
    DownloadRoot readonly = root;
    readonly.writable = false;
    CHECK(!ResolveRelative(readonly, "a", target, error));

    fs::remove_all(rootPath, ec);
    fs::remove_all(outsidePath, ec);
}

/*==================== 名称与暂存 ====================*/

TEST_CASE(Download_SanitizeName) {
    CHECK_EQ(SanitizeName("a/b:c*d?e\"f<g>h|i", 1), std::string("a_b_c_d_e_f_g_h_i"));
    CHECK_EQ(SanitizeName("  .hidden.  ", 1), std::string("hidden"));
    CHECK_EQ(SanitizeName("", 7), std::string("download-7"));
    CHECK_EQ(SanitizeName("..", 7), std::string("download-7"));
    CHECK_EQ(SanitizeName("CON", 1), std::string("_CON"));
    CHECK_EQ(SanitizeName("tab\there", 1), std::string("tabhere"));

    const std::string longName(300, 'a');
    CHECK_EQ(SanitizeName(longName, 1).size(), static_cast<size_t>(200));

    std::string utf8;
    for(int i = 0; i < 100; ++i)
        utf8 += "中";                       // 300 字节
    const std::string cut = SanitizeName(utf8, 1);
    CHECK(cut.size() <= 200);
    CHECK_EQ(cut.size() % 3, static_cast<size_t>(0));
}

TEST_CASE(Download_StagingAndUniqueTarget) {
    const std::string rootPath = MakeDir("unique");
    const fs::path staging = StagingDir(rootPath, 42);
    CHECK_EQ(staging.string(), (fs::path(rootPath) / ".linas-downloads" / "42").string());

    const fs::path first = fs::path(rootPath) / "a.txt";
    CHECK_EQ(UniqueTarget(first).string(), first.string());
    { std::ofstream out(first); out << "x"; }
    CHECK_EQ(UniqueTarget(first).string(), (fs::path(rootPath) / "a (2).txt").string());
    { std::ofstream out(fs::path(rootPath) / "a (2).txt"); out << "x"; }
    CHECK_EQ(UniqueTarget(first).string(), (fs::path(rootPath) / "a (3).txt").string());

    const fs::path dir = fs::path(rootPath) / "movies";
    std::error_code ec;
    fs::create_directories(dir, ec);
    CHECK_EQ(UniqueTarget(dir).string(), (fs::path(rootPath) / "movies (2)").string());

    fs::remove_all(rootPath, ec);
}

/*==================== 持久化 ====================*/

TEST_CASE(Download_Store_Crud) {
    const std::string file = "/tmp/linas_test_download.db";
    CDatabase db;
    CHECK(OpenTestDb(db, file));
    CDownloadStore store(db);
    std::string error;
    CHECK(store.EnsureSchema(error));

    DownloadTask task;
    task.owner = "wll";
    task.kind = "http";
    task.source = "http://127.0.0.1:9/file.bin";
    task.destRoot = "@private";
    task.destPath = "Movies";
    task.name = "file.bin";
    task.status = DownloadStatus::Queued;

    const int64_t id = store.Insert(task, error);
    CHECK(id > 0);

    DownloadTask loaded;
    CHECK(store.Get(id, loaded));
    CHECK_EQ(loaded.owner, std::string("wll"));
    CHECK_EQ(loaded.destRoot, std::string("@private"));
    CHECK_EQ(loaded.destPath, std::string("Movies"));
    CHECK(loaded.status == DownloadStatus::Queued);
    CHECK(loaded.createdAt > 0);

    CHECK(store.UpdateStatus(id, DownloadStatus::Downloading, error));
    CHECK(store.Get(id, loaded));
    CHECK(loaded.status == DownloadStatus::Downloading);
    CHECK(loaded.startedAt > 0);
    // 非法迁移：downloading → fetching_metadata
    CHECK(!store.UpdateStatus(id, DownloadStatus::FetchingMetadata, error));
    CHECK_CONTAINS(error, "非法状态迁移");

    loaded.downloadedBytes = 1234;
    loaded.progress = 500;
    loaded.downloadRate = 100;
    loaded.etaSeconds = 60;
    CHECK(store.UpdateRuntime(loaded));
    CHECK(store.Get(id, loaded));
    CHECK_EQ(loaded.downloadedBytes, static_cast<int64_t>(1234));
    CHECK_EQ(loaded.progress, 500);

    CHECK(store.UpdateMetadata(id, "abc123", "renamed.bin", 4096));
    CHECK(store.Get(id, loaded));
    CHECK_EQ(loaded.infoHash, std::string("abc123"));
    CHECK_EQ(loaded.name, std::string("renamed.bin"));
    CHECK_EQ(loaded.totalBytes, static_cast<int64_t>(4096));

    const std::vector<DownloadFileEntry> files = {
        {0, "ep1.mkv", 1024, 512, true},
        {1, "ep2.mkv", 2048, 0, false}};
    CHECK(store.ReplaceFiles(id, files));
    std::vector<DownloadFileEntry> loadedFiles;
    CHECK(store.ListFiles(id, loadedFiles));
    CHECK_EQ(loadedFiles.size(), static_cast<size_t>(2));
    CHECK_EQ(loadedFiles[0].path, std::string("ep1.mkv"));
    CHECK(loadedFiles[0].selected);
    CHECK(!loadedFiles[1].selected);

    // owner 过滤
    DownloadTask other = task;
    other.owner = "bob";
    CHECK(store.Insert(other, error) > 0);
    std::vector<DownloadTask> list;
    CHECK(store.List("wll", "", list));
    CHECK_EQ(list.size(), static_cast<size_t>(1));
    CHECK(store.List("", "", list));
    CHECK_EQ(list.size(), static_cast<size_t>(2));
    CHECK(store.List("wll", "done", list));
    CHECK(list.empty());

    // 活动计数（wll 的仍在 downloading）
    int active = 0;
    CHECK(store.CountActive("wll", active));
    CHECK_EQ(active, 1);

    // moving → done
    CHECK(store.UpdateStatus(id, DownloadStatus::Moving, error));
    CHECK(store.UpdateStatus(id, DownloadStatus::Done, error));
    CHECK(store.Get(id, loaded));
    CHECK(loaded.finishedAt > 0);

    CHECK(store.Remove(id));
    CHECK(!store.Get(id, loaded));
    std::vector<DownloadFileEntry> gone;
    CHECK(store.ListFiles(id, gone));
    CHECK(gone.empty());

    db.Close();
    RemoveDb(file);
}

TEST_CASE(Download_Store_ListFiltered) {
    const std::string file = "/tmp/linas_test_download_list.db";
    CDatabase db;
    CHECK(OpenTestDb(db, file));
    CDownloadStore store(db);
    std::string error;
    CHECK(store.EnsureSchema(error));

    // 三个任务：名称/大小/状态各不相同，便于校验排序与筛选
    // 注意：CHECK 内部有 return;，不能放在有返回值的 lambda 里
    auto insert = [&](const std::string& name, int64_t total,
                      DownloadStatus status) -> int64_t {
        DownloadTask task;
        task.owner = "wll";
        task.kind = "http";
        task.source = "http://127.0.0.1:9/" + name;
        task.destRoot = "@private";
        task.name = name;
        task.totalBytes = total;
        task.status = DownloadStatus::Queued;
        const int64_t id = store.Insert(task, error);
        if(id <= 0)
            return 0;
        if(status == DownloadStatus::Done) {
            store.UpdateStatus(id, DownloadStatus::Downloading, error);
            store.UpdateStatus(id, DownloadStatus::Moving, error);
            store.UpdateStatus(id, DownloadStatus::Done, error);
        } else if(status != DownloadStatus::Queued) {
            store.UpdateStatus(id, status, error);
        }
        return id;
    };
    const int64_t a = insert("a.bin", 300, DownloadStatus::Queued);
    const int64_t b = insert("b.bin", 100, DownloadStatus::Done);
    const int64_t c = insert("c.bin", 200, DownloadStatus::Failed);
    CHECK(a > 0 && b > 0 && c > 0);

    std::vector<DownloadTask> list;
    int total = -1;
    // 默认：id desc
    CHECK(store.ListFiltered("wll", "", "id", "desc", 10, 0, list, &total));
    CHECK_EQ(total, 3);
    CHECK_EQ(list.size(), static_cast<size_t>(3));
    CHECK_EQ(list[0].id, c);
    CHECK_EQ(list[2].id, a);

    // name asc
    CHECK(store.ListFiltered("wll", "", "name", "asc", 10, 0, list, &total));
    CHECK_EQ(list[0].name, std::string("a.bin"));
    CHECK_EQ(list[2].name, std::string("c.bin"));

    // size desc
    CHECK(store.ListFiltered("wll", "", "size", "desc", 10, 0, list, &total));
    CHECK_EQ(list[0].id, a);
    CHECK_EQ(list[2].id, b);

    // 分页：limit=2 offset=0/2，total 忽略分页
    CHECK(store.ListFiltered("wll", "", "id", "asc", 2, 0, list, &total));
    CHECK_EQ(total, 3);
    CHECK_EQ(list.size(), static_cast<size_t>(2));
    CHECK_EQ(list[0].id, a);
    CHECK_EQ(list[1].id, b);
    CHECK(store.ListFiltered("wll", "", "id", "asc", 2, 2, list, &total));
    CHECK_EQ(total, 3);
    CHECK_EQ(list.size(), static_cast<size_t>(1));
    CHECK_EQ(list[0].id, c);

    // 状态筛选
    CHECK(store.ListFiltered("wll", "done", "id", "desc", 10, 0, list, &total));
    CHECK_EQ(total, 1);
    CHECK_EQ(list[0].id, b);

    // 非法排序字段回退 id；非法 order 回退 desc
    CHECK(store.ListFiltered("wll", "", "name; DROP TABLE", "sideways", 10, 0, list,
                             &total));
    CHECK_EQ(total, 3);
    CHECK_EQ(list[0].id, c);

    // limit 上限 500
    CHECK(store.ListFiltered("wll", "", "id", "desc", 100000, 0, list, &total));
    CHECK_EQ(list.size(), static_cast<size_t>(3));

    db.Close();
    RemoveDb(file);
}

/*==================== 创建任务校验 ====================*/

TEST_CASE(Download_CreateTask_Validation) {
    const std::string filesRoot = MakeDir("files");
    ScopedConfig config(
        "[Files]\n"
        "root=" + filesRoot + "\n"
        "writable=true\n"
        "[Download]\n"
        "enable=true\n"
        "roots=@private\n"
        "maxActive=3\n"
        "maxActivePerUser=1\n"
        "listenPort=6881\n"
        "listenPortMax=6891\n"
        "downloadLimit=0\n"
        "uploadLimit=0\n"
        "altDownloadLimit=0\n"
        "altUploadLimit=0\n"
        "seedTimeLimit=3600\n"
        "maxTorrentBytes=10485760\n");
    CHECK(config.ok());

    const std::string dbFile = "/tmp/linas_test_download_create.db";
    CDownloadManager manager;
    CHECK(manager.Open(DbConfig{DbBackend::Sqlite, dbFile, "", 0, "", "", ""}));
    manager.ReloadConfig();
    CHECK(manager.Enabled());

    User user;
    user.name = "wll";
    user.role = "user";

    CDownloadManager::CreateRequest request;
    request.kind = "http";
    request.source = "http://127.0.0.1:9/a.bin";
    request.destRoot = "@private";
    request.destPath = "Movies";
    int64_t id = 0;
    std::string error;
    CHECK(manager.CreateTask(user, request, id, error) == CDownloadManager::CreateResult::Ok);
    CHECK(id > 0);

    DownloadTask task;
    CHECK(manager.GetTask(user, id, task, error) == CDownloadManager::TaskAccess::Ok);
    CHECK_EQ(task.destRoot, std::string("@private"));
    CHECK_EQ(task.destPath, std::string("Movies"));
    CHECK(task.stagingPath.find(".linas-downloads") != std::string::npos);
    CHECK_EQ(task.name, std::string("a.bin"));

    // 其它用户不可见
    User bob;
    bob.name = "bob";
    bob.role = "user";
    CHECK(manager.GetTask(bob, id, task, error) == CDownloadManager::TaskAccess::Denied);
    std::vector<DownloadTask> tasks;
    CHECK(manager.ListTasks(bob, false, "", tasks, error));
    CHECK(tasks.empty());

    // 管理员可见全部
    User admin;
    admin.name = "root";
    admin.role = "admin";
    CHECK(manager.GetTask(admin, id, task, error) == CDownloadManager::TaskAccess::Ok);
    CHECK(manager.ListTasks(admin, true, "", tasks, error));
    CHECK_EQ(tasks.size(), static_cast<size_t>(1));

    request.kind = "ftp";
    CHECK(manager.CreateTask(user, request, id, error)
          == CDownloadManager::CreateResult::Invalid);

    request.kind = "bt";
    request.source = "magnet:?xt=urn:btih:0123456789abcdef";
    CHECK(manager.CreateTask(user, request, id, error)
          == CDownloadManager::CreateResult::Unavailable);

    request.kind = "http";
    request.source = "http://127.0.0.1:9/a.bin";
    request.destRoot = "share:media";
    CHECK(manager.CreateTask(user, request, id, error)
          == CDownloadManager::CreateResult::Forbidden);

    request.destRoot = "@private";
    request.destPath = "../escape";
    CHECK(manager.CreateTask(user, request, id, error)
          == CDownloadManager::CreateResult::Invalid);

    request.destPath = ".linas-downloads/1";
    CHECK(manager.CreateTask(user, request, id, error)
          == CDownloadManager::CreateResult::Invalid);

    request.kind = "http";
    request.source = "file:///etc/passwd";
    request.destPath = "";
    CHECK(manager.CreateTask(user, request, id, error)
          == CDownloadManager::CreateResult::Invalid);

    manager.Stop();
    RemoveDb(dbFile);
    std::error_code ec;
    fs::remove_all(filesRoot, ec);
}

/*==================== 失败重试 ====================*/

TEST_CASE(Download_RetryTask) {
    const std::string filesRoot = MakeDir("files_retry");
    ScopedConfig config(
        "[Files]\n"
        "root=" + filesRoot + "\n"
        "writable=true\n"
        "[Download]\n"
        "enable=true\n"
        "roots=@private\n"
        "maxActive=3\n"
        "maxActivePerUser=1\n"
        "listenPort=6881\n"
        "listenPortMax=6891\n"
        "downloadLimit=0\n"
        "uploadLimit=0\n"
        "altDownloadLimit=0\n"
        "altUploadLimit=0\n"
        "seedTimeLimit=3600\n"
        "maxTorrentBytes=10485760\n");
    CHECK(config.ok());

    const std::string dbFile = "/tmp/linas_test_download_retry.db";
    CDownloadManager manager;
    CHECK(manager.Open(DbConfig{DbBackend::Sqlite, dbFile, "", 0, "", "", ""}));
    manager.ReloadConfig();

    User user;
    user.name = "wll";
    user.role = "user";

    CDownloadManager::CreateRequest request;
    request.kind = "http";
    request.source = "http://127.0.0.1:9/a.bin";
    request.destRoot = "@private";
    int64_t id = 0;
    std::string error;
    CHECK(manager.CreateTask(user, request, id, error) == CDownloadManager::CreateResult::Ok);

    // 非 failed 状态不能重试
    CHECK(manager.RetryTask(user, id, error) == CDownloadManager::TaskAction::Conflict);
    CHECK_CONTAINS(error, "只有失败的任务");

    // 直接把库里状态改成 failed（模拟引擎失败）
    CDatabase raw;
    CHECK(raw.Open(DbConfig{DbBackend::Sqlite, dbFile, "", 0, "", "", ""}));
    CHECK(raw.Execute("UPDATE download_tasks SET status='failed', error='boom' WHERE id="
                      + std::to_string(id)));

    CHECK(manager.RetryTask(user, id, error) == CDownloadManager::TaskAction::Ok);
    DownloadTask task;
    CHECK(manager.GetTask(user, id, task, error) == CDownloadManager::TaskAccess::Ok);
    CHECK(task.status == DownloadStatus::Queued);
    CHECK(task.error.empty());
    CHECK(task.downloadRate == 0 && task.uploadRate == 0);

    // failed 走 resume 也等价于重试
    CHECK(raw.Execute("UPDATE download_tasks SET status='failed', error='again' WHERE id="
                      + std::to_string(id)));
    CHECK(manager.ResumeTask(user, id, error) == CDownloadManager::TaskAction::Ok);
    CHECK(manager.GetTask(user, id, task, error) == CDownloadManager::TaskAccess::Ok);
    CHECK(task.status == DownloadStatus::Queued);
    CHECK(task.error.empty());

    // 非 owner 不可重试
    User bob;
    bob.name = "bob";
    bob.role = "user";
    CHECK(raw.Execute("UPDATE download_tasks SET status='failed', error='x' WHERE id="
                      + std::to_string(id)));
    CHECK(manager.RetryTask(bob, id, error) == CDownloadManager::TaskAction::Denied);

    raw.Close();
    manager.Stop();
    RemoveDb(dbFile);
    std::error_code ec;
    fs::remove_all(filesRoot, ec);
}

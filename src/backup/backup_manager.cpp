#include "backup_manager.h"
#include "module_registry.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <filesystem>

#include <cJSON.h>

#include "application.h"
#include "config.h"
#include "event_bus.h"
#include "log.h"
#include "sql.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

/** 发布一条备份事件（供 WebSocket 推送） */
void PublishTask(const char* state, const BackupTask& task, int64_t durationMs)
{
    cJSON* json = cJSON_CreateObject();
    cJSON_AddStringToObject(json, "state", state);
    cJSON_AddStringToObject(json, "task", task.name.c_str());
    cJSON_AddStringToObject(json, "source", task.source.c_str());
    cJSON_AddStringToObject(json, "target", task.target.c_str());
    cJSON_AddNumberToObject(json, "copied", static_cast<double>(task.lastCopied));
    cJSON_AddNumberToObject(json, "deleted", static_cast<double>(task.lastDeleted));
    cJSON_AddNumberToObject(json, "durationMs", static_cast<double>(durationMs));
    if(!task.lastError.empty())
        cJSON_AddStringToObject(json, "error", task.lastError.c_str());
    char* text = cJSON_PrintUnformatted(json);
    CEventBus::Instance().Publish("backup.task", text != nullptr ? text : "{}");
    if(text != nullptr)
        cJSON_free(text);
}

/** 后台执行作业：work 做目录复制，after 回事件循环写库/发布事件 */
struct BackupJob {
    uv_work_t      req{};
    CBackupManager* self = nullptr;
    BackupTask     task;
    uint64_t       copied = 0;
    uint64_t       deleted = 0;
    std::string    error;
    int64_t        startedMs = 0;
};

/** 简单的 SQL 字符串转义（防注入/语法错误） */
std::string Escape(const std::string& value)
{
    std::string out;
    out.reserve(value.size());
    for(char c : value) {
        if(c == '\'')
            out.push_back('\'');
        out.push_back(c);
    }
    return out;
}

int64_t NowMs()
{
    return static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

} // namespace

bool CBackupManager::Init(CApplication& app) {
    m_app = &app;
    m_confEnable = CConfig::GetBool("Backup", "enable", false);
    m_confSource = CConfig::Get("Backup", "source", "./media");
    m_confTarget = CConfig::Get("Backup", "target", "./backup");
    m_confInterval = static_cast<unsigned>(CConfig::GetInt("Backup", "interval", 3600));

    const DbConfig dbConfig = CApplication::DatabaseConfig();
    std::error_code ec;
    if(dbConfig.backend == DbBackend::Sqlite)
        fs::create_directories(fs::path(dbConfig.file).parent_path(), ec);
    if(!m_db.Open(dbConfig) || !InitSchema()) {
        LINAS_ERROR("备份任务数据库初始化失败: %s", dbConfig.Describe().c_str());
        return false;
    }
    MigrateFromConfig();
    return true;
}

bool CBackupManager::InitSchema() {
    const SqlDialect sql = DialectOf(m_db);
    return m_db.Execute(
        "CREATE TABLE IF NOT EXISTS backup_tasks ("
        "  id         " + std::string(sql.AutoIncrementPk()) + ","
        "  name       VARCHAR(128) UNIQUE,"
        "  source     VARCHAR(1024),"
        "  target     VARCHAR(1024),"
        "  interval_s BIGINT,"
        "  mirror     INTEGER,"
        "  snapshot   INTEGER,"
        "  keep_count BIGINT,"
        "  enabled    INTEGER,"
        "  last_run   BIGINT,"
        "  last_ms    BIGINT,"
        "  last_copied BIGINT,"
        "  last_deleted BIGINT,"
        "  last_error VARCHAR(1024)"
        ");");
    // 兼容旧库（列已存在时会失败，忽略）
    m_db.Execute("ALTER TABLE backup_tasks ADD COLUMN snapshot INTEGER;");
    m_db.Execute("ALTER TABLE backup_tasks ADD COLUMN keep_count BIGINT;");
}

void CBackupManager::MigrateFromConfig() {
    auto r = m_db.Query("SELECT COUNT(*) FROM backup_tasks;");
    const long long count = (r != nullptr && r->Next()) ? r->GetInt64(1) : 0;
    if(count > 0 || !m_confEnable || m_confSource.empty() || m_confTarget.empty())
        return;
    BackupTask task;
    task.name = "default";
    task.source = m_confSource;
    task.target = m_confTarget;
    task.interval = m_confInterval;
    task.enabled = true;
    std::string error;
    if(AddTask(task, error))
        LINAS_INFO("已按 [Backup] 配置迁移默认备份任务: %s -> %s（周期 %us）",
                   task.source.c_str(), task.target.c_str(), task.interval);
    else
        LINAS_WARN("迁移默认备份任务失败: %s", error.c_str());
}

void CBackupManager::Start() {
    Reschedule();
}

void CBackupManager::Stop() {
    for(auto& kv : m_timers)
        m_app->Scheduler().Cancel(kv.second);
    m_timers.clear();
    m_db.Close();
}

/*====================== 任务 CRUD ======================*/

std::vector<BackupTask> CBackupManager::ListTasks() {
    std::vector<BackupTask> tasks;
    auto r = m_db.Query("SELECT id,name,source,target,interval_s,mirror,snapshot,keep_count,enabled,"
                        "last_run,last_ms,last_copied,last_deleted,last_error"
                        " FROM backup_tasks ORDER BY name;");
    if(r == nullptr)
        return tasks;
    while(r->Next()) {
        BackupTask t;
        t.id = r->GetInt(1);
        t.name = r->GetString(2);
        t.source = r->GetString(3);
        t.target = r->GetString(4);
        t.interval = static_cast<unsigned>(r->GetInt64(5));
        t.mirror = r->GetInt(6) != 0;
        t.snapshot = r->GetInt(7) != 0;
        t.keepCount = r->GetInt(8);
        t.enabled = r->GetInt(9) != 0;
        t.lastRun = r->GetInt64(10);
        t.lastDurationMs = r->GetInt64(11);
        t.lastCopied = static_cast<uint64_t>(r->GetInt64(12));
        t.lastDeleted = static_cast<uint64_t>(r->GetInt64(13));
        t.lastError = r->GetString(14);
        t.running = std::find(m_running.begin(), m_running.end(), t.name) != m_running.end();
        tasks.push_back(std::move(t));
    }
    return tasks;
}

bool CBackupManager::AddTask(const BackupTask& task, std::string& error) {
    if(task.name.empty() || task.name.size() > 64) {
        error = "任务名非法（1-64 字符）";
        return false;
    }
    for(char c : task.name) {
        if(c == '/' || c == '\\' || c == ':' || c < 0x20) {
            error = "任务名不得含路径分隔符";
            return false;
        }
    }
    if(task.source.empty() || task.target.empty()) {
        error = "源/目标目录不能为空";
        return false;
    }
    if(task.snapshot && task.mirror) {
        error = "版本化模式与镜像模式不能同时启用";
        return false;
    }
    if(task.keepCount < 0 || task.keepCount > 1000) {
        error = "保留份数需为 0-1000（0 = 不限）";
        return false;
    }
    if(fs::path(task.source).lexically_normal() == fs::path(task.target).lexically_normal()) {
        error = "源与目标不能相同";
        return false;
    }
    // 先查重：避免用 REPLACE 语义把同名任务静默覆盖（历史缺陷）
    {
        auto dup = m_db.Query("SELECT name FROM backup_tasks WHERE name='" + Escape(task.name)
                              + "';");
        if(dup != nullptr && dup->Next()) {
            error = "任务名已存在";
            return false;
        }
    }
    const bool ok = m_db.Execute(
        "INSERT INTO backup_tasks(name,source,target,interval_s,mirror,snapshot,keep_count,enabled)"
        " VALUES('" + Escape(task.name) + "','" + Escape(task.source) + "','"
        + Escape(task.target) + "'," + std::to_string(task.interval) + ","
        + (task.mirror ? "1" : "0") + "," + (task.snapshot ? "1" : "0") + ","
        + std::to_string(task.keepCount) + "," + (task.enabled ? "1" : "0") + ");");
    if(!ok)
        error = "写入失败";
    else {
        LINAS_INFO("新增备份任务: %s（%s → %s，周期 %us，镜像=%s）", task.name.c_str(),
                   task.source.c_str(), task.target.c_str(), task.interval,
                   task.mirror ? "是" : "否");
        Reschedule();
    }
    return ok;
}

bool CBackupManager::UpdateTask(const BackupTask& task, std::string& error) {
    if(task.name.empty()) {
        error = "缺少任务名";
        return false;
    }
    {
        auto exists = m_db.Query("SELECT name FROM backup_tasks WHERE name='"
                                 + Escape(task.name) + "';");
        if(exists == nullptr || !exists->Next()) {
            error = "任务不存在";
            return false;
        }
    }
    if(task.source.empty() || task.target.empty()) {
        error = "源/目标目录不能为空";
        return false;
    }
    if(task.snapshot && task.mirror) {
        error = "版本化模式与镜像模式不能同时启用";
        return false;
    }
    if(task.keepCount < 0 || task.keepCount > 1000) {
        error = "保留份数需为 0-1000（0 = 不限）";
        return false;
    }
    if(fs::path(task.source).lexically_normal() == fs::path(task.target).lexically_normal()) {
        error = "源与目标不能相同";
        return false;
    }
    const bool ok = m_db.Execute(
        "UPDATE backup_tasks SET source='" + Escape(task.source) + "', target='"
        + Escape(task.target) + "', interval_s=" + std::to_string(task.interval)
        + ", mirror=" + (task.mirror ? "1" : "0")
        + ", snapshot=" + (task.snapshot ? "1" : "0")
        + ", keep_count=" + std::to_string(task.keepCount)
        + ", enabled=" + (task.enabled ? "1" : "0")
        + " WHERE name='" + Escape(task.name) + "';");
    if(!ok)
        error = "更新失败";
    else
        Reschedule();
    return ok;
}

bool CBackupManager::RemoveTask(const std::string& name, std::string& error) {
    if(name.empty()) {
        error = "缺少任务名";
        return false;
    }
    if(std::find(m_running.begin(), m_running.end(), name) != m_running.end()) {
        error = "任务正在运行";
        return false;
    }
    const bool ok = m_db.Execute("DELETE FROM backup_tasks WHERE name='" + Escape(name) + "';");
    if(!ok)
        error = "删除失败";
    else
        Reschedule();
    return ok;
}

bool CBackupManager::TaskState(const std::string& name, bool& running, int64_t& lastRun,
                               uint64_t& copied, uint64_t& deleted,
                               std::string& lastError) const {
    running = std::find(m_running.begin(), m_running.end(), name) != m_running.end();
    for(const auto& t : const_cast<CBackupManager*>(this)->ListTasks()) {
        if(t.name != name)
            continue;
        lastRun = t.lastRun;
        copied = t.lastCopied;
        deleted = t.lastDeleted;
        lastError = t.lastError;
        return true;
    }
    return false;
}

bool CBackupManager::AnyRunning() const {
    return !m_running.empty();
}

/*====================== 调度与执行 ======================*/

void CBackupManager::Reschedule() {
    for(auto& kv : m_timers)
        m_app->Scheduler().Cancel(kv.second);
    m_timers.clear();

    for(const auto& task : ListTasks()) {
        if(!task.enabled || task.interval == 0)
            continue;
        const std::string name = task.name;
        m_timers[name] = m_app->Scheduler().Every(
            static_cast<uint64_t>(task.interval) * 1000, [this, name]() {
                std::string error;
                RunTask(name, error);
            });
    }
}

bool CBackupManager::RunTask(const std::string& name, std::string& error) {
    if(std::find(m_running.begin(), m_running.end(), name) != m_running.end()) {
        error = "任务正在运行";
        return false;
    }
    BackupTask task;
    bool found = false;
    for(const auto& t : ListTasks()) {
        if(t.name == name) {
            task = t;
            found = true;
            break;
        }
    }
    if(!found) {
        error = "任务不存在";
        return false;
    }
    Execute(task);
    return true;
}

void CBackupManager::Execute(const BackupTask& task) {
    BackupJob* job = new BackupJob();
    job->self = this;
    job->task = task;
    job->startedMs = NowMs();
    job->req.data = job;
    m_running.push_back(task.name);

    const std::string name = task.name;
    PublishTask("start", task, 0);

    uv_queue_work(m_app->Loop(), &job->req,
        [](uv_work_t* req) {                       // 工作线程：目录复制/镜像删除
            BackupJob* job = static_cast<BackupJob*>(req->data);
            CopyTree(job->task, job->copied, job->deleted, job->error);
        },
        [](uv_work_t* req, int) {                  // 事件循环线程：写库 + 事件
            BackupJob* job = static_cast<BackupJob*>(req->data);
            CBackupManager* self = job->self;
            BackupTask t = job->task;
            t.lastRun = static_cast<int64_t>(std::time(nullptr));
            t.lastDurationMs = NowMs() - job->startedMs;
            t.lastCopied = job->copied;
            t.lastDeleted = job->deleted;
            t.lastError = job->error;

            self->m_db.Execute(
                "UPDATE backup_tasks SET last_run=" + std::to_string(t.lastRun)
                + ", last_ms=" + std::to_string(t.lastDurationMs)
                + ", last_copied=" + std::to_string(t.lastCopied)
                + ", last_deleted=" + std::to_string(t.lastDeleted)
                + ", last_error='" + Escape(t.lastError)
                + "' WHERE name='" + Escape(t.name) + "';");

            auto it = std::find(self->m_running.begin(), self->m_running.end(), t.name);
            if(it != self->m_running.end())
                self->m_running.erase(it);

            if(t.lastError.empty())
                LINAS_INFO("备份任务 %s 完成: 复制 %llu，删除 %llu，耗时 %lldms", t.name.c_str(),
                           static_cast<unsigned long long>(t.lastCopied),
                           static_cast<unsigned long long>(t.lastDeleted),
                           static_cast<long long>(t.lastDurationMs));
            else
                LINAS_WARN("备份任务 %s 失败: %s", t.name.c_str(), t.lastError.c_str());
            PublishTask(t.lastError.empty() ? "done" : "error", t, t.lastDurationMs);
            delete job;
        });
}

/** 版本化模式：复制到 target/<时间戳>/，并按 keep_count 轮转旧版本 */
bool CBackupManager::SnapshotTree(const BackupTask& task, uint64_t& copied, uint64_t& deleted,
                                  std::string& error) {
    copied = 0;
    deleted = 0;
    error.clear();

    std::error_code ec;
    if(!fs::exists(task.source, ec) || !fs::is_directory(task.source, ec)) {
        error = "源目录不存在或不是目录";
        return false;
    }
    fs::create_directories(task.target, ec);
    if(ec) {
        error = "创建目标目录失败: " + ec.message();
        return false;
    }

    // 版本目录名：YYYYmmdd-HHMMSS（同一秒内重复执行会冲突 → 加序号后缀）
    char stamp[32] = {0};
    {
        std::time_t now = std::time(nullptr);
        std::tm tm{};
        localtime_r(&now, &tm);
        std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
    }
    fs::path version = fs::path(task.target) / stamp;
    for(int i = 1; fs::exists(version, ec) && i < 100; ++i)
        version = fs::path(task.target) / (std::string(stamp) + "-" + std::to_string(i));

    for(const auto& entry : fs::recursive_directory_iterator(
            task.source, fs::directory_options::skip_permission_denied, ec)) {
        if(ec)
            break;
        if(!entry.is_regular_file(ec))
            continue;
        const fs::path relative = fs::relative(entry.path(), task.source, ec);
        if(ec)
            break;
        const fs::path destination = version / relative;
        std::error_code mkEc;
        fs::create_directories(destination.parent_path(), mkEc);
        std::error_code copyEc;
        fs::copy_file(entry.path(), destination, fs::copy_options::overwrite_existing, copyEc);
        if(copyEc) {
            error = "复制失败 " + entry.path().string() + ": " + copyEc.message();
            return false;
        }
        copied++;
    }

    // 轮转：按版本目录名倒序，保留最近 keep_count 份（0 = 不限）
    if(task.keepCount > 0) {
        std::vector<fs::path> versions;
        for(const auto& entry : fs::directory_iterator(
                task.target, fs::directory_options::skip_permission_denied, ec)) {
            if(ec)
                break;
            if(!entry.is_directory(ec))
                continue;
            const std::string name = entry.path().filename().string();
            // 仅轮转形如 YYYYmmdd-HHMMSS[-n] 的目录，避免误删用户数据
            if(name.size() >= 15 && std::isdigit(static_cast<unsigned char>(name[0]))
               && name[8] == '-')
                versions.push_back(entry.path());
        }
        std::sort(versions.begin(), versions.end(),
                  [](const fs::path& a, const fs::path& b) {
                      return a.filename().string() > b.filename().string();
                  });
        for(size_t i = static_cast<size_t>(task.keepCount); i < versions.size(); ++i) {
            std::error_code rmEc;
            fs::remove_all(versions[i], rmEc);
            if(!rmEc)
                deleted++;
        }
    }
    return true;
}

bool CBackupManager::CopyTree(const BackupTask& task, uint64_t& copied, uint64_t& deleted,
                             std::string& error) {
    if(task.snapshot)
        return SnapshotTree(task, copied, deleted, error);
    copied = 0;
    deleted = 0;
    error.clear();

    std::error_code ec;
    if(!fs::exists(task.source, ec) || !fs::is_directory(task.source, ec)) {
        error = "源目录不存在或不是目录";
        return false;
    }
    fs::create_directories(task.target, ec);
    if(ec) {
        error = "创建目标目录失败: " + ec.message();
        return false;
    }

    // 复制/覆盖：源 -> 目标
    for(const auto& entry : fs::recursive_directory_iterator(
            task.source, fs::directory_options::skip_permission_denied, ec)) {
        if(ec)
            break;
        if(!entry.is_regular_file(ec))
            continue;
        const fs::path relative = fs::relative(entry.path(), task.source, ec);
        if(ec)
            break;
        const fs::path destination = fs::path(task.target) / relative;
        std::error_code mkEc;
        fs::create_directories(destination.parent_path(), mkEc);
        std::error_code copyEc;
        fs::copy_file(entry.path(), destination, fs::copy_options::overwrite_existing, copyEc);
        if(copyEc) {
            error = "复制失败 " + entry.path().string() + ": " + copyEc.message();
            return false;
        }
        copied++;
    }

    // 镜像模式：删除目标中源已不存在的文件（自底向上，便于清空目录）
    if(task.mirror) {   // 同步模式的镜像：删除目标中源已不存在的条目
        std::vector<fs::path> stale;
        for(const auto& entry : fs::recursive_directory_iterator(
                task.target, fs::directory_options::skip_permission_denied, ec)) {
            if(ec)
                break;
            const fs::path relative = fs::relative(entry.path(), task.target, ec);
            if(ec)
                break;
            const fs::path sourcePath = fs::path(task.source) / relative;
            std::error_code existsEc;
            if(!fs::exists(sourcePath, existsEc)) {
                stale.push_back(entry.path());
                if(entry.is_regular_file(existsEc))
                    deleted++;
            }
        }
        std::sort(stale.begin(), stale.end(),
                  [](const fs::path& a, const fs::path& b) { return a.string() > b.string(); });
        for(const auto& p : stale) {
            std::error_code rmEc;
            fs::remove_all(p, rmEc);
        }
    }
    return true;
}

LINAS_REGISTER_MODULE("backup", CBackupManager);

} // namespace linas

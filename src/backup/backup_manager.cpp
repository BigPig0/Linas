#include "backup_manager.h"

#include "backup_index.h"
#include "notify.h"
#include "path_check.h"
#include "schema.h"
#include "module_registry.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <ctime>
#include <functional>
#include <mutex>
#include <thread>

#include "sha1.h"
#include <filesystem>
#include <fstream>
#include <set>

#include <cJSON.h>

#include "application.h"
#include "config.h"
#include "event_bus.h"
#include "log.h"
#include "sql.h"

namespace fs = std::filesystem;

namespace linas {

/** 运行中任务的原子状态：工作线程更新，事件循环线程读快照 */
struct RunFlags {
    std::atomic<bool>     cancelled{false};
    std::atomic<uint64_t> files{0};
    std::atomic<int64_t>  bytes{0};
    std::atomic<int64_t>  started{0};
    mutable std::mutex    mutex;
    std::string           current;
};

namespace {

constexpr const char* kBackupCancelled = "已取消（用户请求）";

/** 内部临时文件/暂存目录名（复制中的半成品），不属于备份内容 */
inline bool IsBackupTempName(const std::string& name) {
    return name.find(".linas-tmp") != std::string::npos;
}

/** 目标侧的备份元数据（差异清单/块级清单），不属于用户备份内容 */
inline bool IsBackupMetaName(const std::string& name) {
    return name.rfind(".linas-backup-", 0) == 0;
}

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
    int            attempt = 0;          // 0 = 首次，>0 = 第 N 次重试
    uint64_t       copied = 0;
    uint64_t       deleted = 0;
    uint64_t       skipped = 0;
    uint64_t       verified = 0;
    int64_t        bytes = 0;
    std::string    error;
    int64_t        startedMs = 0;
    std::shared_ptr<RunFlags> state;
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

/** Finalize 后的 SHA-1 转 40 位小写十六进制 */
std::string Sha1Hex(crypto::SHA1& sha) {
    sha.Finalize();
    const uint8_t* digest = sha.Result();
    if(digest == nullptr)
        return std::string();
    static const char* kHex = "0123456789abcdef";
    std::string hex;
    hex.reserve(40);
    for(int i = 0; i < 20; ++i) {
        hex.push_back(kHex[digest[i] >> 4]);
        hex.push_back(kHex[digest[i] & 0x0F]);
    }
    return hex;
}
/** 写入节流：按 maxBytesPerSec 控制复制节奏（0 = 不限） */
class RateLimiter {
public:
    explicit RateLimiter(int64_t bytesPerSec) : m_limit(bytesPerSec), m_startMs(NowMs()) {}
    /** 返回 false 表示等待期间被取消（cancelled 为空时恒为 true） */
    bool Account(uint64_t bytes, const std::function<bool()>* cancelled = nullptr) {
        if(m_limit <= 0)
            return cancelled == nullptr || !(*cancelled)();
        m_bytes += bytes;
        const int64_t expectedMs = static_cast<int64_t>(m_bytes * 1000 / static_cast<uint64_t>(m_limit));
        const int64_t elapsedMs = NowMs() - m_startMs;
        int64_t waitMs = expectedMs - elapsedMs;
        // 分片睡眠：限速等待时也能及时响应取消
        while(waitMs > 0) {
            if(cancelled != nullptr && (*cancelled)())
                return false;
            const int64_t slice = std::min<int64_t>(waitMs, 100);
            std::this_thread::sleep_for(std::chrono::milliseconds(slice));
            waitMs -= slice;
        }
        return cancelled == nullptr || !(*cancelled)();
    }
private:
    int64_t m_limit = 0;
    uint64_t m_bytes = 0;
    int64_t m_startMs = 0;
};



} // namespace

/** 计算文件 SHA-1（hex）；失败返回 false */
bool Sha1OfFile(const fs::path& path, std::string& hex) {
    crypto::SHA1 sha;
    uint8_t digest[20] = {0};
    if(sha.File(path.string().c_str(), digest) == nullptr)
        return false;
    static const char* kHex = "0123456789abcdef";
    hex.clear();
    for(uint8_t b : digest) {
        hex.push_back(kHex[b >> 4]);
        hex.push_back(kHex[b & 0x0F]);
    }
    return true;
}

bool SameContent(const fs::path& a, const fs::path& b) {
    std::string ha, hb;
    return Sha1OfFile(a, ha) && Sha1OfFile(b, hb) && ha == hb;
}

/**
 * 流式复制并同时算**源文件**的 SHA-1。
 *
 * 原先 copy_file 之后校验要再把源和目标各读一遍（每个文件 3 次读盘）。
 * 这里边复制边算摘要：校验只需回读目标，源文件只读一次。
 *
 * 先写同目录 `<名字>.linas-tmp`，成功后再 rename 成目标：复制失败/取消不会
 * 破坏已存在的目标文件；同时按块回调进度与取消检查。
 */
bool CopyAndHash(const fs::path& src, const fs::path& dst, std::string& hex,
                 RateLimiter& limiter, CBandwidthLimiter* globalLimit,
                 const BackupHooks* hooks = nullptr,
                 std::vector<std::string>* blockHashes = nullptr) {
    std::ifstream in(src, std::ios::binary);
    if(!in.is_open())
        return false;
    const fs::path tmp = dst.parent_path() / (dst.filename().string() + ".linas-tmp");
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    if(!out.is_open())
        return false;
    auto abort = [&out, &tmp]() {
        out.close();
        std::error_code rmEc;
        fs::remove(tmp, rmEc);
        return false;
    };

    const std::function<bool()>* cancelled =
        (hooks != nullptr && hooks->cancelled) ? &hooks->cancelled : nullptr;
    crypto::SHA1 sha;
    sha.Init();
    crypto::SHA1 blockSha;
    uint64_t blockBytes = 0;
    if(blockHashes != nullptr) {
        blockHashes->clear();
        blockSha.Init();
    }
    std::vector<char> buf(1 << 20);
    while(in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::streamsize n = in.gcount();
        if(n <= 0)
            break;
        if(cancelled != nullptr && (*cancelled)())
            return abort();
        out.write(buf.data(), n);
        if(!out.good())
            return abort();
        sha.Update(reinterpret_cast<const uint8_t*>(buf.data()), static_cast<size_t>(n));
        if(blockHashes != nullptr) {
            size_t offset = 0;
            const size_t total = static_cast<size_t>(n);
            while(offset < total) {
                const size_t room = static_cast<size_t>(CBackupBlockIndex::kBlockSize)
                                    - static_cast<size_t>(blockBytes);
                const size_t take = std::min(total - offset, room);
                blockSha.Update(reinterpret_cast<const uint8_t*>(buf.data() + offset), take);
                blockBytes += take;
                offset += take;
                if(blockBytes == CBackupBlockIndex::kBlockSize) {
                    blockHashes->push_back(Sha1Hex(blockSha));
                    blockSha.Init();
                    blockBytes = 0;
                }
            }
        }
        if(hooks != nullptr && hooks->addBytes)
            hooks->addBytes(n);
        // 分块记账：限速在复制过程中生效，而不是复制完才睡
        if(!limiter.Account(static_cast<uint64_t>(n), cancelled))
            return abort();
        if(globalLimit != nullptr
           && !globalLimit->Account(static_cast<uint64_t>(n), cancelled))
            return abort();
    }
    if(in.bad())                       // 源读取错误：不能把截断内容当成完整备份
        return abort();
    out.flush();
    if(!out.good())
        return abort();
    out.close();
    if(!out.good())
        return abort();

    // 保留权限与修改时间（失败忽略，不影响内容正确性）
    std::error_code metaEc;
    fs::permissions(tmp, fs::status(src, metaEc).permissions(),
                    fs::perm_options::replace, metaEc);
    std::error_code timeEc;
    const fs::file_time_type srcTime = fs::last_write_time(src, timeEc);
    if(!timeEc)
        fs::last_write_time(tmp, srcTime, timeEc);

    // 原子替换：POSIX 上 rename 直接覆盖；不支持覆盖的平台退化为先删后改名
    std::error_code renEc;
    fs::rename(tmp, dst, renEc);
    if(renEc) {
        std::error_code rmEc;
        fs::remove(dst, rmEc);
        renEc.clear();
        fs::rename(tmp, dst, renEc);
    }
    if(renEc) {
        std::error_code rmEc;
        fs::remove(tmp, rmEc);
        return false;
    }
    if(blockHashes != nullptr && blockBytes > 0)
        blockHashes->push_back(Sha1Hex(blockSha));
    hex = Sha1Hex(sha);
    return !hex.empty();
}

namespace {

/** 源与目标是否互相包含（源在目标内：mirror 清理会删掉源数据；目标在源内：会无限递归） */
bool PathsNested(const std::string& a, const std::string& b) {
    std::error_code ec;
    const fs::path pa = fs::weakly_canonical(fs::path(a), ec);
    const fs::path pb = fs::weakly_canonical(fs::path(b), ec);
    const fs::path na = ec ? fs::path(a).lexically_normal() : pa;
    const fs::path nb = ec ? fs::path(b).lexically_normal() : pb;
    const std::string sa = na.string();
    const std::string sb = nb.string();
    const auto inside = [](const std::string& outer, const std::string& inner) {
        if(inner.size() <= outer.size())
            return false;
        if(inner.compare(0, outer.size(), outer) != 0)
            return false;
        // Windows 的 path::string() 用 '\\'，必须两种分隔符都认
        return IsPathSeparator(inner[outer.size()]) || (outer == "/" && inner[0] == '/');
    };
    return inside(sa, sb) || inside(sb, sa);
}

/** 备份清单键：统一用 '/'（manifest 是跨平台的纯文本；Windows path::string() 是 '\\'）。 */
std::string RelKey(const fs::path& relative) {
    return relative.generic_string();
}

/**
 * 校验任务的源/目标目录组合（支持多源、多目标）：
 * - 源与目标不能相同，也不能互相包含（双向都危险）；
 * - 多个目标之间不能重复/互相包含（否则镜像清理会删掉另一个目标的备份数据）。
 */
bool ValidateBackupRoots(const std::string& source, const std::string& target,
                         std::string& error) {
    const auto sources = CBackupIndex::SourceRoots(source);
    const auto targets = CBackupIndex::SourceRoots(target);
    if(sources.empty()) {
        error = "源目录不能为空";
        return false;
    }
    if(targets.empty()) {
        error = "目标目录不能为空";
        return false;
    }
    for(const auto& s : sources) {
        const fs::path sp = fs::path(s).lexically_normal();
        for(const auto& t : targets) {
            if(sp == fs::path(t).lexically_normal()) {
                error = "源与目标不能相同: " + t;
                return false;
            }
            if(PathsNested(s, t)) {
                error = "源与目标不能互相包含（否则镜像清理会删掉源数据 / 同步会无限递归）: "
                        + s + " ↔ " + t;
                return false;
            }
        }
    }
    for(size_t i = 0; i < targets.size(); ++i) {
        for(size_t j = i + 1; j < targets.size(); ++j) {
            if(fs::path(targets[i]).lexically_normal()
                   == fs::path(targets[j]).lexically_normal()
               || PathsNested(targets[i], targets[j])) {
                error = "多个目标目录不能重复或互相包含: " + targets[i] + " ↔ "
                        + targets[j];
                return false;
            }
        }
    }
    return true;
}

} // namespace

/*====================== 系统状态导出 / 恢复 ======================*/

namespace {

/** 待恢复标记文件（放在配置同目录） */
std::string PendingMarkerPath() {
    fs::path conf(CConfig::File());
    fs::path dir = conf.has_parent_path() ? conf.parent_path() : fs::path(".");
    return (dir / ".linas-restore-pending").string();
}

} // namespace

bool CBackupManager::ExportSystem(const std::string& target, std::string& outDir,
                                  std::string& error) {
    error.clear();
    if(target.empty()) {
        error = "缺少导出目录";
        return false;
    }
    std::error_code ec;
    fs::create_directories(target, ec);
    if(ec) {
        error = "无法创建导出目录: " + ec.message();
        return false;
    }
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    std::time_t t = static_cast<std::time_t>(now);
    std::tm tm{};
    localtime_r(&t, &tm);
    char stamp[32] = {0};
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
    const fs::path dir = fs::path(target) / (std::string("linas-system-") + stamp);
    fs::create_directories(dir, ec);
    if(ec) {
        error = "无法创建导出目录: " + ec.message();
        return false;
    }

    // 1) 数据库快照
    const DbConfig cfg = CApplication::DatabaseConfig();
    bool dbOk = false;
    if(cfg.backend == DbBackend::Sqlite) {
        // VACUUM INTO：一致性快照（不会带上 wal 里的半截数据）
        if(m_db.IsOpen()) {
            std::string snapError;
            dbOk = m_db.SnapshotTo((dir / "linas.db").string(), snapError);
            if(!dbOk)
                LINAS_WARN("数据库快照失败：%s", snapError.c_str());
        }
    } else {
        // MySQL：用 mysqldump 导出逻辑备份（若工具可用）
        const std::string dump = "mysqldump";
        if(m_db.IsOpen()) {
            const fs::path out = dir / "linas.sql";
            const std::string cmd = dump + " --host=" + cfg.host + " --port="
                + std::to_string(cfg.port) + " --user=" + cfg.user + " --password="
                + cfg.password + " --single-transaction --result-file=" + out.string()
                + " " + cfg.dbname + " 2>/dev/null";
            if(std::system(cmd.c_str()) == 0 && fs::exists(out, ec))
                dbOk = true;
        }
    }

    // 2) 配置文件
    bool confOk = false;
    {
        const fs::path conf = CConfig::File();
        std::ifstream in(conf, std::ios::binary);
        if(in.is_open()) {
            std::ofstream out(dir / "linas.conf", std::ios::binary | std::ios::trunc);
            if(out.is_open()) {
                out << in.rdbuf();
                confOk = true;
            }
        }
    }

    // 3) 清单
    {
        std::ofstream out(dir / "manifest.json", std::ios::trunc);
        if(out.is_open()) {
            out << "{\n  \"app\": \"linas\",\n  \"version\": \"" << Version()
                << "\",\n  \"createdAt\": " << now
                << ",\n  \"dbBackend\": \"" << (cfg.backend == DbBackend::Sqlite
                                                       ? "sqlite" : "mysql")
                << "\",\n  \"hasDatabase\": " << (dbOk ? "true" : "false")
                << ",\n  \"hasConfig\": " << (confOk ? "true" : "false") << "\n}\n";
        }
    }

    if(!dbOk && !confOk) {
        error = "导出失败：数据库与配置都不可读";
        return false;
    }
    outDir = dir.string();
    LINAS_INFO("系统状态已导出：%s（数据库 %s，配置 %s）", outDir.c_str(),
               dbOk ? "有" : "无", confOk ? "有" : "无");
    return true;
}

bool CBackupManager::PrepareImportSystem(const std::string& dir, std::string& error) {
    error.clear();
    if(dir.empty()) {
        error = "缺少导出目录";
        return false;
    }
    std::error_code ec;
    const fs::path src(dir);
    if(!fs::is_directory(src, ec)) {
        error = "导出目录不存在: " + dir;
        return false;
    }
    const bool hasDb = fs::exists(src / "linas.db", ec);
    const bool hasSql = fs::exists(src / "linas.sql", ec);
    const bool hasConf = fs::exists(src / "linas.conf", ec);
    if(!hasDb && !hasSql && !hasConf) {
        error = "导出目录里没有可恢复的内容（需要 linas.db / linas.sql / linas.conf）";
        return false;
    }
    // 写入标记：下次启动时应用（此时数据库尚未打开，替换是安全的）
    std::ofstream out(PendingMarkerPath(), std::ios::trunc);
    if(!out.is_open()) {
        error = "无法写入待恢复标记";
        return false;
    }
    out << src.string() << "\n";
    LINAS_WARN("系统状态恢复已就绪：将在下次启动时应用（来源 %s）", src.c_str());
    return true;
}

bool CBackupManager::HasPendingImport() {
    std::error_code ec;
    return fs::exists(PendingMarkerPath(), ec);
}

std::string CBackupManager::ApplyPendingImport() {
    const std::string marker = PendingMarkerPath();
    std::error_code ec;
    if(!fs::exists(marker, ec))
        return std::string();
    std::ifstream in(marker);
    std::string src;
    if(in.is_open())
        std::getline(in, src);
    if(src.empty()) {
        fs::remove(marker, ec);
        return std::string();
    }
    const fs::path from(src);
    const DbConfig cfg = CApplication::DatabaseConfig();
    std::string applied;
    if(cfg.backend == DbBackend::Sqlite && fs::exists(from / "linas.db", ec)) {
        // 替换数据库文件（当前处于启动阶段，数据库尚未打开）
        const fs::path target(cfg.file);
        fs::create_directories(target.parent_path(), ec);
        fs::copy_file(from / "linas.db", target, fs::copy_options::overwrite_existing, ec);
        if(!ec)
            applied = "数据库";
    }
    if(fs::exists(from / "linas.conf", ec)) {
        const fs::path target = CConfig::File();
        fs::create_directories(target.parent_path(), ec);
        fs::copy_file(from / "linas.conf", target, fs::copy_options::overwrite_existing, ec);
        if(!ec)
            applied += applied.empty() ? "配置" : " + 配置";
    }
    fs::remove(marker, ec);
    LINAS_WARN("系统状态已恢复（%s），来源 %s", applied.c_str(), src.c_str());
    return applied;
}

bool CBackupManager::Init(CApplication& app) {
    m_app = &app;
    m_historyRetentionDays = CConfig::GetInt("Backup", "historyRetentionDays", 90);
    m_compareContent = CConfig::GetBool("Backup", "compareContent", false);
    m_globalLimit.Configure(CConfig::GetInt("Backup", "globalMaxBytesPerSec", 0));
    m_verifyIntervalDays = CConfig::GetInt("Backup", "verifyIntervalDays", 0);
    if(m_verifyIntervalDays < 0)
        m_verifyIntervalDays = 0;
    m_verifyMaxBps = CConfig::GetInt("Backup", "verifyMaxBytesPerSec", 0);
    if(m_verifyMaxBps < 0)
        m_verifyMaxBps = 0;
    m_confEnable = CConfig::GetBool("Backup", "enable", false);
    m_confSource = CConfig::Get("Backup", "source", "./media");
    m_confTarget = CConfig::Get("Backup", "target", "./backup");
    m_confInterval = static_cast<unsigned>(CConfig::GetInt("Backup", "interval", 3600));

    // 待恢复的系统状态（必须在打开数据库之前应用）
    ApplyPendingImport();

    if(!Open(CApplication::DatabaseConfig())) {
        LINAS_ERROR("备份任务数据库初始化失败");
        return false;
    }
    MigrateFromConfig();
    return true;
}

bool CBackupManager::Open(const DbConfig& config) {
    std::error_code ec;
    if(config.backend == DbBackend::Sqlite)
        fs::create_directories(fs::path(config.file).parent_path(), ec);
    return m_db.Open(config) && InitSchema();
}

void CBackupManager::Close() {
    m_db.Close();
}

bool CBackupManager::InitSchema() {
    const SqlDialect sql = DialectOf(m_db);
    if(!m_db.Execute(
        "CREATE TABLE IF NOT EXISTS backup_tasks ("
        "  id         " + std::string(sql.AutoIncrementPk()) + ","
        "  name       VARCHAR(128) UNIQUE,"
        "  source     VARCHAR(1024),"
        "  target     VARCHAR(1024),"
        "  interval_s BIGINT,"
        "  mirror     INTEGER,"
        "  snapshot   INTEGER,"
        "  keep_count BIGINT,"
        "  retry_count INTEGER,"
        "  retry_delay BIGINT,"
        "  max_bps    BIGINT,"
        "  verify     INTEGER,"
        "  last_bytes BIGINT,"
        "  last_verified BIGINT,"
        "  enabled    INTEGER,"
        "  last_run   BIGINT,"
        "  last_ms    BIGINT,"
        "  last_copied BIGINT,"
        "  last_deleted BIGINT,"
        "  last_skipped BIGINT,"
        "  last_error VARCHAR(1024)"
        ");"))
        return false;
    // 兼容旧库（列已存在时会失败，忽略）
    if(!ColumnExists(m_db, "backup_tasks", "snapshot"))
            m_db.Execute("ALTER TABLE backup_tasks ADD COLUMN snapshot INTEGER;");
    if(!ColumnExists(m_db, "backup_tasks", "keep_count"))
            m_db.Execute("ALTER TABLE backup_tasks ADD COLUMN keep_count BIGINT;");
    if(!ColumnExists(m_db, "backup_tasks", "retry_count"))
            m_db.Execute("ALTER TABLE backup_tasks ADD COLUMN retry_count INTEGER;");
    if(!ColumnExists(m_db, "backup_tasks", "retry_delay"))
            m_db.Execute("ALTER TABLE backup_tasks ADD COLUMN retry_delay BIGINT;");
    if(!ColumnExists(m_db, "backup_tasks", "max_bps"))
            m_db.Execute("ALTER TABLE backup_tasks ADD COLUMN max_bps BIGINT;");
    if(!ColumnExists(m_db, "backup_tasks", "last_skipped"))
            m_db.Execute("ALTER TABLE backup_tasks ADD COLUMN last_skipped BIGINT;");
    if(!ColumnExists(m_db, "backup_tasks", "verify"))
            m_db.Execute("ALTER TABLE backup_tasks ADD COLUMN verify INTEGER;");
    if(!ColumnExists(m_db, "backup_tasks", "last_bytes"))
            m_db.Execute("ALTER TABLE backup_tasks ADD COLUMN last_bytes BIGINT;");
    if(!ColumnExists(m_db, "backup_tasks", "last_verified"))
            m_db.Execute("ALTER TABLE backup_tasks ADD COLUMN last_verified BIGINT;");
    // 执行历史（每次运行一条；成功与失败都记录）
    const SqlDialect histSql = SqlDialect(m_db.Backend());
    m_db.Execute(std::string("CREATE TABLE IF NOT EXISTS backup_history (")
                 + "  id       " + histSql.AutoIncrementPk() + ","
                 "  task     VARCHAR(255),"
                 "  started  BIGINT,"
                 "  finished BIGINT,"
                 "  ok       INTEGER,"
                 "  copied   BIGINT,"
                 "  skipped  BIGINT,"
                 "  deleted  BIGINT,"
                 "  verified BIGINT,"
                 "  bytes    BIGINT,"
                 "  error    VARCHAR(1024)"
                 ");");
    EnsureIndex(m_db, "idx_backup_history", "backup_history", "task, started");
    // 完整校验历史（只读目标 + 清单 SHA-1；problems 为最多 200 行 "kind\tpath"）
    m_db.Execute(std::string("CREATE TABLE IF NOT EXISTS backup_verify (")
                 + "  id       " + histSql.AutoIncrementPk() + ","
                 "  task     VARCHAR(255),"
                 "  started  BIGINT,"
                 "  finished BIGINT,"
                 "  duration_ms BIGINT,"
                 "  total    BIGINT,"
                 "  checked  BIGINT,"
                 "  ok       BIGINT,"
                 "  mismatch BIGINT,"
                 "  missing  BIGINT,"
                 "  size_mismatch BIGINT,"
                 "  no_digest BIGINT,"
                 "  unreadable BIGINT,"
                 "  extra    BIGINT,"
                 "  bad_blocks BIGINT,"
                 "  block_checked BIGINT,"
                 "  block_no_digest BIGINT,"
                 "  block_size BIGINT,"
                 "  bytes    BIGINT,"
                 "  problems MEDIUMTEXT,"
                 "  problems_truncated BIGINT,"
                 "  error    VARCHAR(1024)"
                 ");");
    if(!ColumnExists(m_db, "backup_verify", "bad_blocks"))
        m_db.Execute("ALTER TABLE backup_verify ADD COLUMN bad_blocks BIGINT;");
    if(!ColumnExists(m_db, "backup_verify", "block_checked"))
        m_db.Execute("ALTER TABLE backup_verify ADD COLUMN block_checked BIGINT;");
    if(!ColumnExists(m_db, "backup_verify", "block_no_digest"))
        m_db.Execute("ALTER TABLE backup_verify ADD COLUMN block_no_digest BIGINT;");
    if(!ColumnExists(m_db, "backup_verify", "block_size"))
        m_db.Execute("ALTER TABLE backup_verify ADD COLUMN block_size BIGINT;");
    EnsureIndex(m_db, "idx_backup_verify", "backup_verify", "task, started");
    CSchema::Set(m_db, "backup", 4);            // 结构版本（tasks/history/verify）
    return true;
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
    // 定时完整校验：每 6 小时检查一次是否有到期任务（周期由配置决定；0 = 关闭）。
    // 首次延迟 60s，避免进程刚启动就与扫描/备份抢磁盘。
    if(m_verifyIntervalDays > 0) {
        m_verifyTimer = m_app->Scheduler().Every(
            6ULL * 3600 * 1000, [this]() { CheckScheduledVerify(); }, 60ULL * 1000);
    }
}

void CBackupManager::Stop() {
    for(auto& kv : m_timers)
        m_app->Scheduler().Cancel(kv.second);
    m_timers.clear();
    if(m_verifyTimer != 0) {
        m_app->Scheduler().Cancel(m_verifyTimer);
        m_verifyTimer = 0;
    }
    m_db.Close();
}

/*====================== 任务 CRUD ======================*/

std::vector<BackupTask> CBackupManager::ListTasks() {
    std::vector<BackupTask> tasks;
    auto r = m_db.Query("SELECT id,name,source,target,interval_s,mirror,snapshot,keep_count,"
                        "retry_count,retry_delay,max_bps,verify,enabled,"
                        "last_run,last_ms,last_copied,last_deleted,last_skipped,"
                        "last_bytes,last_verified,last_error"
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
        t.retryCount = r->GetInt(9);
        t.retryDelaySec = static_cast<int>(r->GetInt64(10));
        t.maxBytesPerSec = r->GetInt64(11);
        t.verify = r->GetInt(12) != 0;
        t.enabled = r->GetInt(13) != 0;
        t.lastRun = r->GetInt64(14);
        t.lastDurationMs = r->GetInt64(15);
        t.lastCopied = static_cast<uint64_t>(r->GetInt64(16));
        t.lastDeleted = static_cast<uint64_t>(r->GetInt64(17));
        t.lastSkipped = static_cast<uint64_t>(r->GetInt64(18));
        t.lastBytes = r->GetInt64(19);
        t.lastVerified = static_cast<uint64_t>(r->GetInt64(20));
        t.lastError = r->GetString(21);
        {
            auto it = m_retriesDone.find(t.name);
            t.lastRetries = (it == m_retriesDone.end()) ? 0 : it->second;
        }
        t.running = std::find(m_running.begin(), m_running.end(), t.name) != m_running.end();
        tasks.push_back(std::move(t));
    }
    return tasks;
}

std::vector<std::string> CBackupManager::ListVersions(const std::string& taskName,
                                                      int targetIndex) {
    std::vector<std::string> out;
    BackupTask task;
    bool found = false;
    for(const auto& item : ListTasks()) {
        if(item.name == taskName) {
            task = item;
            found = true;
            break;
        }
    }
    if(!found || !task.snapshot)
        return out;
    const auto targets = CBackupIndex::SourceRoots(task.target);
    if(targetIndex < 0 || targetIndex >= static_cast<int>(targets.size()))
        return out;
    const std::string& target = targets[static_cast<size_t>(targetIndex)];
    std::error_code ec;
    for(const auto& entry : fs::directory_iterator(
            target, fs::directory_options::skip_permission_denied, ec)) {
        if(ec)
            break;
        if(!entry.is_directory(ec))
            continue;
        const std::string name = entry.path().filename().string();
        // 仅时间戳形态目录（与轮转规则一致）
        if(name.size() >= 15 && std::isdigit(static_cast<unsigned char>(name[0]))
           && name[8] == '-')
            out.push_back(name);
    }
    std::sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) {
        return a > b;                                 // 新→旧
    });
    return out;
}

bool CBackupManager::ContentRoot(const std::string& taskName, const std::string& version,
                                 std::string& root, std::string& error, int targetIndex) {
    error.clear();
    BackupTask task;
    bool found = false;
    for(const auto& item : ListTasks()) {
        if(item.name == taskName) {
            task = item;
            found = true;
            break;
        }
    }
    if(!found) {
        error = "任务不存在";
        return false;
    }
    const auto targets = CBackupIndex::SourceRoots(task.target);
    if(targets.empty()) {
        error = "任务没有目标目录";
        return false;
    }
    if(targetIndex < 0 || targetIndex >= static_cast<int>(targets.size())) {
        error = "目标序号越界";
        return false;
    }
    std::error_code ec;
    const fs::path target = fs::weakly_canonical(
        fs::path(targets[static_cast<size_t>(targetIndex)]), ec);
    if(ec || !fs::is_directory(target, ec)) {
        error = "备份目标不存在";
        return false;
    }
    if(!version.empty()) {
        if(version.find('/') != std::string::npos || version.find("..") != std::string::npos) {
            error = "无效版本";
            return false;
        }
        const fs::path versionDir = target / version;
        if(!fs::is_directory(versionDir, ec)) {
            error = "版本不存在";
            return false;
        }
        root = versionDir.string();
        return true;
    }
    if(task.snapshot) {
        error = "版本化任务需指定 version";
        return false;
    }
    root = target.string();
    return true;
}

bool CBackupManager::Browse(const std::string& taskName, const std::string& version,
                            const std::string& path, std::vector<BrowseEntry>& out,
                            std::string& contentRoot, std::string& error, int targetIndex) {
    out.clear();
    if(!ContentRoot(taskName, version, contentRoot, error, targetIndex))
        return false;
    std::error_code ec;
    const fs::path root = fs::weakly_canonical(fs::path(contentRoot), ec);
    std::string rel = path;
    while(!rel.empty() && rel.front() == '/')
        rel.erase(0, 1);
    const fs::path dir = rel.empty() ? root : fs::weakly_canonical(root / rel, ec);
    const std::string dirStr = dir.string();
    const std::string rootStr = root.string();
    if(ec || !PathIsUnder(rootStr, dirStr)) {
        error = "路径越界";
        return false;
    }
    if(!fs::is_directory(dir, ec)) {
        error = "不是目录";
        return false;
    }
    std::vector<fs::directory_entry> items;
    for(const auto& entry : fs::directory_iterator(
            dir, fs::directory_options::skip_permission_denied, ec)) {
        if(ec)
            break;
        items.push_back(entry);
    }
    std::sort(items.begin(), items.end(), [](const fs::directory_entry& a,
                                             const fs::directory_entry& b) {
        std::error_code e1, e2;
        const bool da = a.is_directory(e1);
        const bool db = b.is_directory(e2);
        if(da != db)
            return da;
        return a.path().filename().string() < b.path().filename().string();
    });
    for(const auto& entry : items) {
        std::error_code itemEc;
        BrowseEntry item;
        item.name = entry.path().filename().string();
        if(IsBackupMetaName(item.name))
            continue;                                  // 内部清单不属于备份内容
        if(IsBackupTempName(item.name))
            continue;                                  // 复制中的半成品/暂存目录
        item.isDir = entry.is_directory(itemEc);
        if(!item.isDir && !entry.is_regular_file(itemEc))
            continue;
        if(!item.isDir)
            item.size = static_cast<uint64_t>(entry.file_size(itemEc));
        const auto ft = fs::last_write_time(entry.path(), itemEc);
        if(!itemEc) {
            const auto sys = std::chrono::system_clock::now()
                             + (ft - fs::file_time_type::clock::now());
            item.mtime = std::chrono::system_clock::to_time_t(sys);
        }
        out.push_back(std::move(item));
    }
    return true;
}

std::vector<CBackupManager::HistoryEntry> CBackupManager::ListHistory(const std::string& task,
                                                                      int limit, int offset) {
    std::vector<HistoryEntry> out;
    if(limit <= 0 || limit > 1000)
        limit = 100;
    if(offset < 0)
        offset = 0;
    std::string sql = "SELECT id,task,started,finished,ok,copied,skipped,deleted,verified,bytes,"
                      "error FROM backup_history";
    if(!task.empty())
        sql += " WHERE task='" + Escape(task) + "'";
    sql += " ORDER BY finished DESC, id DESC LIMIT " + std::to_string(limit)
         + " OFFSET " + std::to_string(offset) + ";";
    auto r = m_db.Query(sql);
    if(r == nullptr)
        return out;
    while(r->Next()) {
        HistoryEntry e;
        e.id = r->GetInt64(1);
        e.task = r->GetString(2);
        e.started = r->GetInt64(3);
        e.finished = r->GetInt64(4);
        e.ok = r->GetInt(5) != 0;
        e.copied = static_cast<uint64_t>(r->GetInt64(6));
        e.skipped = static_cast<uint64_t>(r->GetInt64(7));
        e.deleted = static_cast<uint64_t>(r->GetInt64(8));
        e.verified = static_cast<uint64_t>(r->GetInt64(9));
        e.bytes = r->GetInt64(10);
        e.error = r->GetString(11);
        out.push_back(std::move(e));
    }
    return out;
}

int CBackupManager::PruneHistory(int retentionDays) {
    if(retentionDays <= 0)
        return 0;
    const int64_t cutoff = static_cast<int64_t>(std::time(nullptr))
                           - static_cast<int64_t>(retentionDays) * 86400;
    auto before = m_db.Query("SELECT COUNT(*) FROM backup_history WHERE finished < "
                             + std::to_string(cutoff) + ";");
    int64_t count = 0;
    if(before != nullptr && before->Next())
        count = before->GetInt64(1);
    if(count <= 0)
        return 0;
    if(!m_db.Execute("DELETE FROM backup_history WHERE finished < " + std::to_string(cutoff) + ";"))
        return 0;
    return static_cast<int>(count);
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
    if(task.retryCount < 0 || task.retryCount > 10) {
        error = "重试次数需为 0-10";
        return false;
    }
    if(task.retryDelaySec < 1 || task.retryDelaySec > 3600) {
        error = "重试间隔需为 1-3600 秒";
        return false;
    }
    if(task.maxBytesPerSec < 0 || task.maxBytesPerSec > (1LL << 40)) {
        error = "限速需为 0（不限）或合理字节/秒";
        return false;
    }
    if(!ValidateBackupRoots(task.source, task.target, error))
        return false;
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
        "INSERT INTO backup_tasks(name,source,target,interval_s,mirror,snapshot,keep_count,"
        "retry_count,retry_delay,max_bps,verify,enabled)"
        " VALUES('" + Escape(task.name) + "','" + Escape(task.source) + "','"
        + Escape(task.target) + "'," + std::to_string(task.interval) + ","
        + (task.mirror ? "1" : "0") + "," + (task.snapshot ? "1" : "0") + ","
        + std::to_string(task.keepCount) + "," + std::to_string(task.retryCount) + ","
        + std::to_string(task.retryDelaySec) + "," + std::to_string(task.maxBytesPerSec) + ","
        + (task.verify ? "1" : "0") + "," + (task.enabled ? "1" : "0") + ");");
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
    if(task.retryCount < 0 || task.retryCount > 10) {
        error = "重试次数需为 0-10";
        return false;
    }
    if(task.retryDelaySec < 1 || task.retryDelaySec > 3600) {
        error = "重试间隔需为 1-3600 秒";
        return false;
    }
    if(task.maxBytesPerSec < 0 || task.maxBytesPerSec > (1LL << 40)) {
        error = "限速需为 0（不限）或合理字节/秒";
        return false;
    }
    if(!ValidateBackupRoots(task.source, task.target, error))
        return false;
    const bool ok = m_db.Execute(
        "UPDATE backup_tasks SET source='" + Escape(task.source) + "', target='"
        + Escape(task.target) + "', interval_s=" + std::to_string(task.interval)
        + ", mirror=" + (task.mirror ? "1" : "0")
        + ", snapshot=" + (task.snapshot ? "1" : "0")
        + ", keep_count=" + std::to_string(task.keepCount)
        + ", retry_count=" + std::to_string(task.retryCount)
        + ", retry_delay=" + std::to_string(task.retryDelaySec)
        + ", max_bps=" + std::to_string(task.maxBytesPerSec)
        + ", verify=" + (task.verify ? "1" : "0")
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

bool CBackupManager::CancelTask(const std::string& name, std::string& error) {
    if(name.empty()) {
        error = "缺少任务名";
        return false;
    }
    if(std::find(m_running.begin(), m_running.end(), name) == m_running.end()) {
        error = "任务未在运行";
        return false;
    }
    auto it = m_runStates.find(name);
    if(it == m_runStates.end() || !it->second) {
        error = "任务未在运行";
        return false;
    }
    it->second->cancelled.store(true);
    return true;
}

bool CBackupManager::RunState(const std::string& name, BackupProgress& out) const {
    out = BackupProgress();
    auto it = m_runStates.find(name);
    if(it == m_runStates.end() || !it->second)
        return false;
    const RunFlags& state = *it->second;
    out.running = std::find(m_running.begin(), m_running.end(), name) != m_running.end();
    out.cancelling = state.cancelled.load();
    out.started = state.started.load();
    out.files = state.files.load();
    out.bytes = state.bytes.load();
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        out.current = state.current;
    }
    return true;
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
    if(IsVerifying(name)) {
        error = "任务正在校验，请稍后再试";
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
    StartRun(task, 0);
}

void CBackupManager::StartRun(const BackupTask& task, int attempt) {
    BackupJob* job = new BackupJob();
    job->self = this;
    job->task = task;
    job->attempt = attempt;
    job->startedMs = NowMs();
    job->req.data = job;
    job->state = std::make_shared<RunFlags>();
    job->state->started.store(static_cast<int64_t>(std::time(nullptr)));
    m_runStates[task.name] = job->state;
    m_running.push_back(task.name);

    const std::string name = task.name;
    PublishTask(attempt == 0 ? "start" : "retry", task, 0);

    uv_queue_work(m_app->Loop(), &job->req,
        [](uv_work_t* req) {                       // 工作线程：目录复制/镜像删除
            BackupJob* job = static_cast<BackupJob*>(req->data);
            BackupHooks hooks;
            auto state = job->state;
            if(state) {
                hooks.cancelled = [state]() { return state->cancelled.load(); };
                hooks.file = [state](const std::string& rel) {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    state->current = rel;
                };
                hooks.fileDone = [state]() { state->files.fetch_add(1); };
                hooks.addBytes = [state](int64_t n) { state->bytes.fetch_add(n); };
            }
            CopyTree(job->task, job->copied, job->deleted, job->skipped, job->error,
                     job->verified, job->bytes, &job->self->m_globalLimit,
                     job->self->m_compareContent, &hooks);
        },
        [](uv_work_t* req, int) {                  // 事件循环线程：写库 + 事件
            BackupJob* job = static_cast<BackupJob*>(req->data);
            CBackupManager* self = job->self;
            BackupTask t = job->task;
            t.lastRun = static_cast<int64_t>(std::time(nullptr));
            t.lastDurationMs = NowMs() - job->startedMs;
            t.lastCopied = job->copied;
            t.lastDeleted = job->deleted;
            t.lastSkipped = job->skipped;
            t.lastVerified = job->verified;
            t.lastBytes = job->bytes;
            t.lastError = job->error;

            self->m_db.Execute(
                "UPDATE backup_tasks SET last_run=" + std::to_string(t.lastRun)
                + ", last_ms=" + std::to_string(t.lastDurationMs)
                + ", last_copied=" + std::to_string(t.lastCopied)
                + ", last_deleted=" + std::to_string(t.lastDeleted)
                + ", last_skipped=" + std::to_string(t.lastSkipped)
                + ", last_bytes=" + std::to_string(t.lastBytes)
                + ", last_verified=" + std::to_string(t.lastVerified)
                + ", last_error='" + Escape(t.lastError)
                + "' WHERE name='" + Escape(t.name) + "';");

            auto it = std::find(self->m_running.begin(), self->m_running.end(), t.name);
            if(it != self->m_running.end())
                self->m_running.erase(it);
            self->m_runStates.erase(t.name);
            const bool cancelled = IsBackupCancelled(t.lastError);

            if(t.lastError.empty()) {
                LINAS_INFO("备份任务 %s 完成: 复制 %llu，跳过 %llu，清理 %llu，耗时 %lldms"
                           "（重试 %d 次）", t.name.c_str(),
                           static_cast<unsigned long long>(t.lastCopied),
                           static_cast<unsigned long long>(t.lastSkipped),
                           static_cast<unsigned long long>(t.lastDeleted),
                           static_cast<long long>(t.lastDurationMs), job->attempt);
                self->m_retriesDone.erase(t.name);
            } else if(cancelled) {
                LINAS_INFO("备份任务 %s 已取消: 复制 %llu，跳过 %llu，耗时 %lldms",
                           t.name.c_str(),
                           static_cast<unsigned long long>(t.lastCopied),
                           static_cast<unsigned long long>(t.lastSkipped),
                           static_cast<long long>(t.lastDurationMs));
                // 取消不是故障：不重试、不触发失败告警/通知
                self->m_retriesDone.erase(t.name);
            } else {
                LINAS_WARN("备份任务 %s 失败（第 %d 次尝试）: %s", t.name.c_str(),
                           job->attempt + 1, t.lastError.c_str());
            }
            PublishTask(t.lastError.empty() ? "done" : (cancelled ? "cancelled" : "error"),
                        t, t.lastDurationMs);

            // 执行历史（成功与失败都记），并按 [Backup] historyRetentionDays 清理
            self->m_db.Execute(
                SqlDialect(self->m_db.Backend()).ReplacePrefix("backup_history",
                    "task,started,finished,ok,copied,skipped,deleted,verified,bytes,error")
                + " VALUES('" + Escape(t.name) + "',"
                + std::to_string(t.lastRun - t.lastDurationMs / 1000) + ","
                + std::to_string(t.lastRun) + "," + (t.lastError.empty() ? "1" : "0") + ","
                + std::to_string(t.lastCopied) + "," + std::to_string(t.lastSkipped) + ","
                + std::to_string(t.lastDeleted) + "," + std::to_string(t.lastVerified) + ","
                + std::to_string(t.lastBytes) + ",'" + Escape(t.lastError) + "');");
            const int retention = self->m_historyRetentionDays;
            if(retention > 0)
                self->PruneHistory(retention);

            // 失败重试：按 retryCount/retryDelaySec 调度一次性重试（成功或次数用尽即停止）
            if(!t.lastError.empty() && !cancelled && job->attempt < t.retryCount) {
                const std::string taskName = t.name;
                const int nextAttempt = job->attempt + 1;
                self->m_retriesDone[taskName] = nextAttempt;
                // 取消同任务上已有的重试定时器（避免叠加成"周期任务"）
                {
                    auto old = self->m_retryTimers.find(taskName);
                    if(old != self->m_retryTimers.end()) {
                        self->m_app->Scheduler().Cancel(static_cast<uint64_t>(old->second));
                        self->m_retryTimers.erase(old);
                    }
                }
                const uint64_t delayMs = static_cast<uint64_t>(t.retryDelaySec) * 1000;
                // 注意：Scheduler 只有 Every；这里用「回调内取消自身」实现一次性，
                // 通过 m_retryTimers 取 id（不能在 lambda 里捕获尚未赋值的 timerId）
                self->m_retryTimers[taskName] = static_cast<int>(self->m_app->Scheduler().Every(
                    delayMs, [self, taskName, nextAttempt]() {
                        auto it = self->m_retryTimers.find(taskName);
                        if(it != self->m_retryTimers.end()) {
                            self->m_app->Scheduler().Cancel(static_cast<uint64_t>(it->second));
                            self->m_retryTimers.erase(it);
                        }
                        BackupTask fresh;
                        bool found = false;
                        for(const auto& item : self->ListTasks())
                            if(item.name == taskName) { fresh = item; found = true; }
                        if(!found)
                            return;
                        if(std::find(self->m_running.begin(), self->m_running.end(), taskName)
                           != self->m_running.end())
                            return;                                    // 仍在执行中：本次跳过
                        if(fresh.retryCount <= 0)
                            return;                                    // 已被改为不重试
                        LINAS_INFO("备份任务 %s 第 %d 次重试（间隔 %ds）", taskName.c_str(),
                                   nextAttempt + 1, fresh.retryDelaySec);
                        self->StartRun(fresh, nextAttempt);
                    }));
            } else if(!t.lastError.empty() && !cancelled) {
                self->m_retriesDone.erase(t.name);
                // 重试用尽后仍失败 → 通知（若已配置）
                CNotifier::Instance().Notify("备份失败: " + t.name, t.lastError, "error");
            }
            delete job;
        });
}

/** 版本化模式：复制到 target/<时间戳>/，并按 keep_count 轮转旧版本 */
bool CBackupManager::SnapshotTree(const BackupTask& task, uint64_t& copied, uint64_t& deleted,
                                  std::string& error, uint64_t& verified, int64_t& bytes,
                                  CBandwidthLimiter* globalLimit, const BackupHooks* hooks) {
    copied = 0;
    deleted = 0;
    verified = 0;
    bytes = 0;
    error.clear();

    std::error_code ec;
    const auto roots = CBackupIndex::SourceRoots(task.source);
    if(roots.empty()) {
        error = "未配置源目录";
        return false;
    }
    for(const auto& rootStr : roots) {
        const fs::path root(rootStr);
        if(!fs::exists(root, ec) || !fs::is_directory(root, ec)) {
            error = "源目录不存在或不是目录: " + rootStr;
            return false;
        }
    }
    // 多目标：同一版本名写进所有目标（便于按同一版本浏览/恢复）
    const auto targets = CBackupIndex::SourceRoots(task.target);
    if(targets.empty()) {
        error = "未配置目标目录";
        return false;
    }
    for(const auto& target : targets) {
        fs::create_directories(target, ec);
        if(ec) {
            error = "创建目标目录失败: " + ec.message();
            return false;
        }
    }

    // 版本目录名：YYYYmmdd-HHMMSS（同一秒内重复执行会冲突 → 加序号后缀；
    // 多目标需在所有目标里都空闲，保证版本名一致）
    char stamp[32] = {0};
    {
        std::time_t now = std::time(nullptr);
        std::tm tm{};
        localtime_r(&now, &tm);
        std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
    }
    std::string versionName;
    for(int i = 0; i < 100; ++i) {
        const std::string candidate = i == 0
            ? std::string(stamp)
            : std::string(stamp) + "-" + std::to_string(i);
        bool free = true;
        for(const auto& target : targets) {
            std::error_code e2;
            // 正式版本目录与暂存目录都要空闲，避免复用崩溃残留
            if(fs::exists(fs::path(target) / candidate, e2)
               || fs::exists(fs::path(target) / (".linas-tmp-" + candidate), e2)) {
                free = false;
                break;
            }
        }
        if(free) {
            versionName = candidate;
            break;
        }
    }
    if(versionName.empty()) {
        error = "无法分配版本目录名（同一秒内重复执行过多）";
        return false;
    }

    for(const auto& target : targets) {
        if(hooks != nullptr && hooks->cancelled && hooks->cancelled()) {
            error = kBackupCancelled;
            return false;
        }
        uint64_t c = 0, d = 0, v = 0;
        int64_t b = 0;
        std::string e;
        if(!SnapshotTreeTo(task, roots, target, versionName, c, d, e, v, b, globalLimit, hooks)) {
            if((hooks != nullptr && hooks->cancelled && hooks->cancelled())
               || IsBackupCancelled(e))
                error = kBackupCancelled;
            else
                error = targets.size() > 1 ? ("目标 " + target + ": " + e) : e;
            return false;
        }
        copied += c;
        deleted += d;
        verified += v;
        bytes += b;
    }
    return true;
}

bool CBackupManager::SnapshotTreeTo(const BackupTask& task,
                                    const std::vector<std::string>& roots,
                                    const std::string& target, const std::string& versionName,
                                    uint64_t& copied, uint64_t& deleted, std::string& error,
                                    uint64_t& verified, int64_t& bytes,
                                    CBandwidthLimiter* globalLimit,
                                    const BackupHooks* hooks) {
    copied = 0;
    deleted = 0;
    verified = 0;
    bytes = 0;
    error.clear();
    RateLimiter limiter(task.maxBytesPerSec);

    std::error_code ec;
    // 先写暂存目录，全部成功后再改名为正式版本：
    // 取消/失败不会留下“看起来有效”的半份版本备份。
    const fs::path version = fs::path(target) / versionName;
    const fs::path staging = fs::path(target) / (".linas-tmp-" + versionName);
    std::error_code rmEc;
    fs::remove_all(staging, rmEc);
    if(rmEc) {
        error = "清理暂存目录失败: " + rmEc.message();
        return false;
    }
    fs::create_directories(staging, ec);
    if(ec) {
        error = "创建版本目录失败: " + ec.message();
        return false;
    }
    auto fail = [&staging](std::string& err, const std::string& message) {
        err = message;
        std::error_code cleanupEc;
        fs::remove_all(staging, cleanupEc);
        return false;
    };

    std::set<std::string> seen;
    for(const auto& rootStr : roots) {
        const fs::path root(rootStr);
        for(const auto& entry : fs::recursive_directory_iterator(
                root, fs::directory_options::skip_permission_denied, ec)) {
            if(ec)
                break;
            if(!entry.is_regular_file(ec))
                continue;
            const fs::path relative = fs::relative(entry.path(), root, ec);
            if(ec)
                break;
            const std::string key = RelKey(relative);
            if(hooks != nullptr && hooks->cancelled && hooks->cancelled())
                return fail(error, kBackupCancelled);
            if(hooks != nullptr && hooks->file)
                hooks->file(key);
            if(!seen.insert(key).second) {
                LINAS_WARN("备份：相对路径重复，跳过 %s（来自 %s）", key.c_str(),
                           rootStr.c_str());
                continue;
            }
            const uint64_t size = entry.file_size(ec);
            const fs::path destination = staging / relative;
            std::error_code mkEc;
            fs::create_directories(destination.parent_path(), mkEc);
            std::string srcHex;
            if(!CopyAndHash(entry.path(), destination, srcHex, limiter, globalLimit, hooks)) {
                if(hooks != nullptr && hooks->cancelled && hooks->cancelled())
                    return fail(error, kBackupCancelled);
                return fail(error, "复制失败 " + entry.path().string());
            }
            copied++;
            bytes += static_cast<int64_t>(size);
            if(hooks != nullptr && hooks->fileDone)
                hooks->fileDone();
            if(task.verify) {
                // 源摘要随复制算出：只需回读目标比对
                std::string dstHex;
                if(!Sha1OfFile(destination, dstHex) || dstHex != srcHex)
                    return fail(error, "校验失败（SHA-1 不一致）: " + key);
                verified++;
            }
        }
    }

    if(hooks != nullptr && hooks->cancelled && hooks->cancelled())
        return fail(error, kBackupCancelled);
    fs::rename(staging, version, ec);
    if(ec)
        return fail(error, "提交版本目录失败: " + ec.message());

    // 轮转：按版本目录名倒序，保留最近 keep_count 份（0 = 不限）
    if(task.keepCount > 0) {
        std::vector<fs::path> versions;
        for(const auto& entry : fs::directory_iterator(
                target, fs::directory_options::skip_permission_denied, ec)) {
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
            std::error_code removeEc;
            fs::remove_all(versions[i], removeEc);
            if(!removeEc)
                deleted++;
        }
    }
    return true;
}

bool CBackupManager::CopyTree(const BackupTask& task, uint64_t& copied, uint64_t& deleted,
                             uint64_t& skipped, std::string& error, uint64_t& verified,
                             int64_t& bytes, CBandwidthLimiter* globalLimit,
                             bool compareContent, const BackupHooks* hooks) {
    if(task.snapshot) {
        skipped = 0;                      // 版本化模式每次都完整复制
        return SnapshotTree(task, copied, deleted, error, verified, bytes, globalLimit, hooks);
    }
    copied = 0;
    deleted = 0;
    skipped = 0;
    verified = 0;
    bytes = 0;
    error.clear();
    // 多目标：逐个目标执行同一套增量复制；计数为各目标操作数之和
    const auto targets = CBackupIndex::SourceRoots(task.target);
    if(targets.empty()) {
        error = "未配置目标目录";
        return false;
    }
    for(const auto& target : targets) {
        if(hooks != nullptr && hooks->cancelled && hooks->cancelled()) {
            error = kBackupCancelled;
            return false;
        }
        uint64_t c = 0, d = 0, s = 0, v = 0;
        int64_t b = 0;
        std::string e;
        if(!CopyTreeTo(task, target, c, d, s, e, v, b, globalLimit, compareContent, hooks)) {
            // 取消是全局语义：不带「目标 N」前缀，便于上层识别
            if((hooks != nullptr && hooks->cancelled && hooks->cancelled())
               || IsBackupCancelled(e))
                error = kBackupCancelled;
            else
                error = targets.size() > 1 ? ("目标 " + target + ": " + e) : e;
            return false;
        }
        copied += c;
        deleted += d;
        skipped += s;
        verified += v;
        bytes += b;
    }
    return true;
}

bool CBackupManager::CopyTreeTo(const BackupTask& task, const std::string& target,
                                uint64_t& copied, uint64_t& deleted, uint64_t& skipped,
                                std::string& error, uint64_t& verified, int64_t& bytes,
                                CBandwidthLimiter* globalLimit, bool compareContent,
                                const BackupHooks* hooks) {
    copied = 0;
    deleted = 0;
    skipped = 0;
    verified = 0;
    bytes = 0;
    error.clear();
    RateLimiter limiter(task.maxBytesPerSec);

    std::error_code ec;
    const auto roots = CBackupIndex::SourceRoots(task.source);
    if(roots.empty()) {
        error = "未配置源目录";
        return false;
    }
    for(const auto& rootStr : roots) {
        const fs::path root(rootStr);
        if(!fs::exists(root, ec) || !fs::is_directory(root, ec)) {
            error = "源目录不存在或不是目录: " + rootStr;
            return false;
        }
    }
    fs::create_directories(target, ec);
    if(ec) {
        error = "创建目标目录失败: " + ec.message();
        return false;
    }

    // 差异清单：上次已复制的 (mtime,size)，避免重复拷贝大文件
    const std::string indexFile = CBackupIndex::IndexPath(target);
    CBackupIndex::Map index;
    CBackupIndex::Load(indexFile, index);
    CBackupIndex::Map newIndex;

    const std::string blockFile = CBackupBlockIndex::IndexPath(target);
    uint32_t blockSize = CBackupBlockIndex::kBlockSize;
    CBackupBlockIndex::Map blockIndex;
    // 只复用与当前实现一致的块大小；格式/块大小变化时重新生成，避免摘要错位。
    if(!CBackupBlockIndex::Load(blockFile, blockSize, blockIndex)
       || blockSize != CBackupBlockIndex::kBlockSize) {
        blockIndex.clear();
        blockSize = CBackupBlockIndex::kBlockSize;
    }
    CBackupBlockIndex::Map newBlockIndex;

    // 取消时保存已完成部分的清单（与旧清单合并）：下次执行不必重拷已完成文件。
    // 未访问的文件保留旧条目；已成功复制/跳过的文件用本次结果覆盖。
    auto saveProgress = [&index, &newIndex, &indexFile, &blockIndex, &newBlockIndex,
                         &blockFile, blockSize]() {
        if(!newIndex.empty()) {
            CBackupIndex::Map merged = index;
            for(const auto& kv : newIndex)
                merged[kv.first] = kv.second;
            CBackupIndex::Save(indexFile, merged);
        }
        if(!newBlockIndex.empty()) {
            CBackupBlockIndex::Map merged = blockIndex;
            for(const auto& kv : newBlockIndex)
                merged[kv.first] = kv.second;
            CBackupBlockIndex::Save(blockFile, blockSize, merged);
        }
    };

    // 复制/覆盖：多个源目录合并到目标根（相对路径重复时保留第一个）
    std::set<std::string> seen;
    for(const auto& rootStr : roots) {
        const fs::path root(rootStr);
        for(const auto& entry : fs::recursive_directory_iterator(
                root, fs::directory_options::skip_permission_denied, ec)) {
            if(ec)
                break;
            if(!entry.is_regular_file(ec))
                continue;
            const fs::path relative = fs::relative(entry.path(), root, ec);
            if(ec)
                break;
            const std::string relKey = RelKey(relative);
            if(hooks != nullptr && hooks->cancelled && hooks->cancelled()) {
                saveProgress();
                error = kBackupCancelled;
                return false;
            }
            if(hooks != nullptr && hooks->file)
                hooks->file(relKey);
            if(!seen.insert(relKey).second) {
                LINAS_WARN("备份：相对路径重复，跳过 %s（来自 %s）", relKey.c_str(),
                           rootStr.c_str());
                continue;
            }
            const int64_t mtime = static_cast<int64_t>(
                fs::last_write_time(entry.path(), ec).time_since_epoch().count());
            if(ec)
                break;
            const uint64_t size = entry.file_size(ec);

            const fs::path destination = fs::path(target) / relative;
            std::error_code dexEc;
            const bool destExists = fs::exists(destination, dexEc);
            const auto it = index.find(relKey);
            if(destExists && it != index.end() && it->second.mtime == mtime
               && it->second.size == size) {
                skipped++;                // 未变化：跳过（保留清单里的摘要）
                if(hooks != nullptr && hooks->fileDone)
                    hooks->fileDone();
                newIndex[relKey] = it->second;
                const auto blockIt = blockIndex.find(relKey);
                if(blockIt != blockIndex.end())
                    newBlockIndex[relKey] = blockIt->second;
                continue;
            }
            // compareContent：尺寸与清单一致、仅 mtime 变化时，按内容判断是否真的变了。
            // 清单里有 SHA-1 → 只读源文件比对（不必再读目标）；旧清单没有摘要 → 两边都读。
            if(compareContent && destExists && it != index.end() && it->second.size == size) {
                bool same = false;
                if(!it->second.sha1.empty()) {
                    std::string srcHex;
                    same = Sha1OfFile(entry.path(), srcHex) && srcHex == it->second.sha1;
                } else {
                    same = SameContent(entry.path(), destination);
                }
                if(same) {
                    skipped++;            // 内容未变：跳过（避免无谓重传），只更新 mtime
                    if(hooks != nullptr && hooks->fileDone)
                        hooks->fileDone();
                    newIndex[relKey] = {mtime, size, it->second.sha1};
                    const auto blockIt = blockIndex.find(relKey);
                    if(blockIt != blockIndex.end())
                        newBlockIndex[relKey] = blockIt->second;
                    continue;
                }
            }
            std::error_code mkEc;
            fs::create_directories(destination.parent_path(), mkEc);
            std::string srcHex;
            std::vector<std::string> blockHashes;
            if(!CopyAndHash(entry.path(), destination, srcHex, limiter, globalLimit, hooks,
                            &blockHashes)) {
                if(hooks != nullptr && hooks->cancelled && hooks->cancelled()) {
                    saveProgress();
                    error = kBackupCancelled;
                } else {
                    error = "复制失败 " + entry.path().string();
                }
                return false;
            }
            copied++;
            bytes += static_cast<int64_t>(size);
            if(hooks != nullptr && hooks->fileDone)
                hooks->fileDone();
            if(task.verify) {
                // 源摘要随复制算出，这里只需回读目标校验（不再读第二遍源文件）
                std::string destHex;
                if(!Sha1OfFile(destination, destHex) || destHex != srcHex) {
                    error = "校验失败（SHA-1 不一致）: " + relKey;
                    return false;
                }
                verified++;
            }
            newIndex[relKey] = {mtime, size, srcHex};
            newBlockIndex[relKey] = std::move(blockHashes);
        }
    }

    // 镜像模式：删除目标中「所有源目录都不存在」的条目（自底向上，便于清空目录）
    if(task.mirror) {
        std::vector<fs::path> stale;
        for(const auto& entry : fs::recursive_directory_iterator(
                target, fs::directory_options::skip_permission_denied, ec)) {
            if(ec)
                break;
            const fs::path relative = fs::relative(entry.path(), target, ec);
            if(ec)
                break;
            if(hooks != nullptr && hooks->cancelled && hooks->cancelled()) {
                saveProgress();
                error = kBackupCancelled;
                return false;
            }
            const std::string baseName = relative.filename().string();
            if(IsBackupTempName(baseName))
                continue;                  // 崩溃残留的复制半成品，不属于备份内容
            // 差异清单文件属于目标侧元数据，不参与镜像比对（否则每次都会被清理再重建）
            if(IsBackupMetaName(baseName))
                continue;
            bool present = false;
            for(const auto& rootStr : roots) {
                std::error_code existsEc;
                if(fs::exists(fs::path(rootStr) / relative, existsEc)) {
                    present = true;
                    break;
                }
            }
            if(!present) {
                stale.push_back(entry.path());
                if(entry.is_regular_file(ec))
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

    CBackupIndex::Save(indexFile, newIndex);
    // 块级清单是完整校验的增强元数据；写入失败不破坏已完成的备份内容。
    if(!CBackupBlockIndex::Save(blockFile, blockSize, newBlockIndex))
        LINAS_WARN("写入块级校验清单失败: %s", blockFile.c_str());
    return true;
}

/*====================== 完整校验（只读目标，比对清单 SHA-1） ======================*/

namespace {

/** 校验问题最多保留 200 条，避免损坏的大库把结果撑爆 */
constexpr size_t kVerifyMaxProblems = 200;

void AddVerifyProblem(VerifyResult& result, const char* kind,
                      const std::string& relPath, const std::string& detail = {}) {
    if(result.problems.size() >= kVerifyMaxProblems) {
        result.problemsTruncated++;
        return;
    }
    // 问题行以 tab 分隔、以换行拼接，路径里的控制字符先清理掉
    std::string clean = relPath;
    for(char& c : clean) {
        if(c == '\n' || c == '\r' || c == '\t')
            c = ' ';
    }
    std::string line = std::string(kind) + "\t" + clean;
    if(!detail.empty())
        line += "\t" + detail;
    result.problems.push_back(std::move(line));
}

/** 合并一个目标的校验结果（多目标时 problems 带上目标序号前缀） */
void MergeVerifyResult(VerifyResult& total, const VerifyResult& part,
                       size_t index, size_t count) {
    total.total += part.total;
    total.checked += part.checked;
    total.ok += part.ok;
    total.mismatch += part.mismatch;
    total.missing += part.missing;
    total.sizeMismatch += part.sizeMismatch;
    total.noDigest += part.noDigest;
    total.unreadable += part.unreadable;
    total.extra += part.extra;
    total.badBlocks += part.badBlocks;
    total.blockChecked += part.blockChecked;
    total.blockNoDigest += part.blockNoDigest;
    if(part.blockSize != 0)
        total.blockSize = part.blockSize;
    total.bytes += part.bytes;
    total.problemsTruncated += part.problemsTruncated;
    for(const auto& p : part.problems) {
        if(total.problems.size() >= kVerifyMaxProblems) {
            total.problemsTruncated++;
            continue;
        }
        if(count <= 1) {
            total.problems.push_back(p);
            continue;
        }
        const size_t tab = p.find('\t');
        std::string labeled = tab == std::string::npos
            ? ("[目标 " + std::to_string(index + 1) + "] " + p)
            : (p.substr(0, tab) + "\t[目标 " + std::to_string(index + 1) + "] "
               + p.substr(tab + 1));
        total.problems.push_back(std::move(labeled));
    }
    if(total.error.empty() && !part.error.empty()) {
        total.error = count > 1
            ? ("目标 " + std::to_string(index + 1) + ": " + part.error)
            : part.error;
    }
}

/**
 * 分块回读目标文件并算 SHA-1（可限速，避免校验打满磁盘 IO）。
 * expectedBlocks 非空时同时计算固定大小块摘要，并把不一致的块序号写入 badBlocks。
 */
bool Sha1OfFileLimited(const fs::path& path, std::string& hex, RateLimiter& limiter,
                       const std::vector<std::string>* expectedBlocks = nullptr,
                       uint32_t blockSize = 0, uint64_t* blocksChecked = nullptr,
                       std::vector<uint64_t>* badBlocks = nullptr) {
    std::ifstream in(path, std::ios::binary);
    if(!in.is_open())
        return false;
    crypto::SHA1 sha;
    sha.Init();
    crypto::SHA1 blockSha;
    uint64_t blockBytes = 0;
    uint64_t blockIndex = 0;
    if(expectedBlocks != nullptr) {
        if(blockSize == 0)
            return false;
        blockSha.Init();
    }
    std::vector<char> buf(1 << 20);
    while(in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::streamsize n = in.gcount();
        if(n <= 0)
            break;
        sha.Update(reinterpret_cast<const uint8_t*>(buf.data()), static_cast<size_t>(n));
        if(expectedBlocks != nullptr) {
            size_t offset = 0;
            const size_t total = static_cast<size_t>(n);
            while(offset < total) {
                const size_t room = static_cast<size_t>(blockSize)
                                    - static_cast<size_t>(blockBytes);
                const size_t take = std::min(total - offset, room);
                blockSha.Update(reinterpret_cast<const uint8_t*>(buf.data() + offset), take);
                blockBytes += take;
                offset += take;
                if(blockBytes == blockSize) {
                    const std::string actual = Sha1Hex(blockSha);
                    if(blockIndex >= expectedBlocks->size()
                       || actual != (*expectedBlocks)[blockIndex]) {
                        if(badBlocks != nullptr)
                            badBlocks->push_back(blockIndex);
                    }
                    if(blocksChecked != nullptr)
                        ++(*blocksChecked);
                    ++blockIndex;
                    blockSha.Init();
                    blockBytes = 0;
                }
            }
        }
        limiter.Account(static_cast<uint64_t>(n));
    }
    if(in.bad())
        return false;
    if(expectedBlocks != nullptr && blockBytes > 0) {
        const std::string actual = Sha1Hex(blockSha);
        if(blockIndex >= expectedBlocks->size()
           || actual != (*expectedBlocks)[blockIndex]) {
            if(badBlocks != nullptr)
                badBlocks->push_back(blockIndex);
        }
        if(blocksChecked != nullptr)
            ++(*blocksChecked);
    }
    hex = Sha1Hex(sha);
    return !hex.empty();
}

/** 发布校验事件（WebSocket 推送；只在事件循环线程调用） */
void PublishVerify(const char* state, const VerifyResult& r,
                   int64_t durationMs) {
    cJSON* json = cJSON_CreateObject();
    cJSON_AddStringToObject(json, "state", state);
    cJSON_AddStringToObject(json, "task", r.task.c_str());
    cJSON_AddBoolToObject(json, "running", r.running);
    cJSON_AddNumberToObject(json, "total", static_cast<double>(r.total));
    cJSON_AddNumberToObject(json, "checked", static_cast<double>(r.checked));
    cJSON_AddNumberToObject(json, "ok", static_cast<double>(r.ok));
    cJSON_AddNumberToObject(json, "mismatch", static_cast<double>(r.mismatch));
    cJSON_AddNumberToObject(json, "missing", static_cast<double>(r.missing));
    cJSON_AddNumberToObject(json, "sizeMismatch", static_cast<double>(r.sizeMismatch));
    cJSON_AddNumberToObject(json, "noDigest", static_cast<double>(r.noDigest));
    cJSON_AddNumberToObject(json, "unreadable", static_cast<double>(r.unreadable));
    cJSON_AddNumberToObject(json, "extra", static_cast<double>(r.extra));
    cJSON_AddNumberToObject(json, "badBlocks", static_cast<double>(r.badBlocks));
    cJSON_AddNumberToObject(json, "blockChecked", static_cast<double>(r.blockChecked));
    cJSON_AddNumberToObject(json, "blockNoDigest", static_cast<double>(r.blockNoDigest));
    cJSON_AddNumberToObject(json, "blockSize", static_cast<double>(r.blockSize));
    cJSON_AddNumberToObject(json, "bytes", static_cast<double>(r.bytes));
    cJSON_AddNumberToObject(json, "durationMs", static_cast<double>(durationMs));
    if(!r.error.empty())
        cJSON_AddStringToObject(json, "error", r.error.c_str());
    char* text = cJSON_PrintUnformatted(json);
    CEventBus::Instance().Publish("backup.verify", text != nullptr ? text : "{}");
    if(text != nullptr)
        cJSON_free(text);
    cJSON_Delete(json);
}

/** 校验作业：work 线程做哈希，async 把进度送回事件循环线程 */
struct VerifyJob {
    uv_work_t       req{};
    uv_async_t      async{};
    CBackupManager* self = nullptr;
    std::string     name;
    std::vector<std::string> targets;
    VerifyResult result;
    VerifyResult snapshot;   // 受 mutex 保护
    std::mutex      mutex;
    int64_t         startedMs = 0;
};

} // namespace

bool CBackupManager::VerifyTarget(const std::string& target, VerifyResult& result,
                                  int64_t maxBytesPerSec,
                                  const std::function<void(const VerifyResult&)>& progress) {
    // 只重置计数，保留调用方设置的 task/started
    result.total = 0;
    result.checked = 0;
    result.ok = 0;
    result.mismatch = 0;
    result.missing = 0;
    result.sizeMismatch = 0;
    result.noDigest = 0;
    result.unreadable = 0;
    result.extra = 0;
    result.badBlocks = 0;
    result.blockChecked = 0;
    result.blockNoDigest = 0;
    result.blockSize = 0;
    result.bytes = 0;
    result.problemsTruncated = 0;
    result.okAll = false;
    result.error.clear();
    result.problems.clear();

    if(target.empty()) {
        result.error = "任务没有目标目录";
        return false;
    }
    std::error_code ec;
    if(!fs::is_directory(target, ec)) {
        result.error = "目标目录不存在或不可访问: " + target;
        return false;
    }
    CBackupIndex::Map index;
    if(!CBackupIndex::Load(CBackupIndex::IndexPath(target), index)) {
        result.error = "读取差异清单失败（权限或格式错误）";
        return false;
    }
    if(index.empty()) {
        result.error = "差异清单为空（先执行一次备份；版本化任务没有清单）";
        return false;
    }
    CBackupBlockIndex::Map blocks;
    uint32_t blockSize = CBackupBlockIndex::kBlockSize;
    const bool hasBlocks = CBackupBlockIndex::Load(
        CBackupBlockIndex::IndexPath(target), blockSize, blocks);
    if(hasBlocks)
        result.blockSize = blockSize;
    result.total = index.size();
    RateLimiter limiter(maxBytesPerSec);
    int64_t lastPublish = NowMs();

    for(const auto& kv : index) {
        const std::string& rel = kv.first;
        const CBackupIndex::Entry& ent = kv.second;
        // 清单可能被篡改：拒绝绝对路径与 .. 组件，避免把校验变成任意文件探测
        const fs::path relPath(rel);
        // Windows 上 "/etc/x" 不是 is_absolute()（没有盘符）但有根目录分量，
        // 会解析到当前盘根 —— 两种情况都必须拒绝。
        bool unsafe = rel.empty() || relPath.is_absolute() || relPath.has_root_directory();
        if(!unsafe) {
            for(const auto& part : relPath) {
                if(part == "..") {
                    unsafe = true;
                    break;
                }
            }
        }
        if(unsafe) {
            result.unreadable++;
            AddVerifyProblem(result, "unreadable", rel);
            result.checked++;
            continue;
        }
        const fs::path dest = fs::path(target) / rel;
        std::error_code fec;
        const bool exists = fs::exists(dest, fec);
        if(fec) {
            result.unreadable++;
            AddVerifyProblem(result, "unreadable", rel);
        } else if(!exists) {
            result.missing++;
            AddVerifyProblem(result, "missing", rel);
        } else if(!fs::is_regular_file(dest, fec) || fec) {
            result.unreadable++;
            AddVerifyProblem(result, "unreadable", rel);
        } else {
            const uint64_t size = fs::file_size(dest, fec);
            if(fec) {
                result.unreadable++;
                AddVerifyProblem(result, "unreadable", rel);
            } else if(size != ent.size) {
                result.sizeMismatch++;
                AddVerifyProblem(result, "size", rel);
            } else if(ent.sha1.empty()) {
                result.noDigest++;         // 旧清单没有摘要：无法确认，只提示
            } else {
                const auto blockIt = blocks.find(rel);
                const uint64_t expectedBlocks = blockSize == 0 ? 0
                    : (size + blockSize - 1) / static_cast<uint64_t>(blockSize);
                const bool blockInfo = hasBlocks && blockIt != blocks.end()
                    && blockIt->second.size() == expectedBlocks;
                std::string hex;
                std::vector<uint64_t> bad;
                uint64_t blocksChecked = 0;
                if(!Sha1OfFileLimited(dest, hex, limiter,
                                      blockInfo ? &blockIt->second : nullptr,
                                      blockSize, &blocksChecked, &bad)) {
                    result.unreadable++;
                    AddVerifyProblem(result, "unreadable", rel);
                } else {
                    result.bytes += static_cast<int64_t>(size);
                    auto addBadBlocks = [&]() {
                        result.blockChecked += blocksChecked;
                        for(uint64_t block : bad) {
                            result.badBlocks++;
                            const uint64_t offset = block * blockSize;
                            const uint64_t length = std::min<uint64_t>(
                                blockSize, size > offset ? size - offset : 0);
                            AddVerifyProblem(result, "block", rel,
                                             std::to_string(offset) + "\t"
                                             + std::to_string(length));
                        }
                    };
                    if(hex == ent.sha1) {
                        result.ok++;
                        if(blockInfo)
                            addBadBlocks();
                    } else {
                        result.mismatch++;
                        AddVerifyProblem(result, "mismatch", rel);
                        if(blockInfo)
                            addBadBlocks();
                        else
                            result.blockNoDigest++;
                    }
                }
            }
        }
        result.checked++;
        const int64_t now = NowMs();
        if(progress && (result.checked % 64 == 0 || now - lastPublish >= 500)) {
            lastPublish = now;
            progress(result);
        }
    }

    // 目标侧多出的文件（备份后手工放入/上次镜像残留）：只报告，不算失败
    ec.clear();
    for(const auto& entry : fs::recursive_directory_iterator(
            target, fs::directory_options::skip_permission_denied, ec)) {
        if(ec)
            break;
        if(!entry.is_regular_file(ec))
            continue;
        const fs::path relative = fs::relative(entry.path(), target, ec);
        if(ec)
            break;
        const std::string name = relative.filename().string();
        if(IsBackupMetaName(name))
            continue;                      // 清单文件本身是元数据，不算“多出”
        if(IsBackupTempName(name))
            continue;                      // 复制中的半成品/暂存目录，不算“多出”
        if(index.find(RelKey(relative)) == index.end()) {
            result.extra++;
            AddVerifyProblem(result, "extra", RelKey(relative));
        }
    }
    if(progress)
        progress(result);
    result.okAll = result.mismatch == 0 && result.missing == 0
                   && result.sizeMismatch == 0 && result.unreadable == 0
                   && result.badBlocks == 0;
    return true;
}

bool CBackupManager::StartVerify(const std::string& name, std::string& error) {
    if(name.empty()) {
        error = "缺少任务名";
        return false;
    }
    if(IsVerifying(name)) {
        error = "该任务正在校验";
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
    if(task.snapshot) {
        error = "版本化任务每次都是完整副本，没有差异清单，暂不支持完整校验";
        return false;
    }
    if(std::find(m_running.begin(), m_running.end(), name) != m_running.end()) {
        error = "任务正在执行备份，请稍后再试";
        return false;
    }
    const auto targets = CBackupIndex::SourceRoots(task.target);
    if(targets.empty()) {
        error = "任务没有目标目录";
        return false;
    }
    std::error_code ec;
    for(const auto& t : targets) {
        if(!fs::exists(CBackupIndex::IndexPath(t), ec)) {
            error = targets.size() > 1
                ? ("目标 " + t + " 还没有差异清单（先执行一次备份）")
                : std::string("目标目录还没有差异清单（先执行一次备份）");
            return false;
        }
    }

    VerifyJob* job = new VerifyJob();
    job->self = this;
    job->name = name;
    job->targets = targets;
    job->startedMs = NowMs();
    job->result.task = name;
    job->result.started = static_cast<int64_t>(std::time(nullptr));
    job->result.running = true;
    {
        std::lock_guard<std::mutex> lock(job->mutex);
        job->snapshot = job->result;
    }
    job->req.data = job;
    job->async.data = job;
    if(uv_async_init(m_app->Loop(), &job->async, [](uv_async_t* handle) {
            auto* j = static_cast<VerifyJob*>(handle->data);
            if(j->self->m_verifyRunning.find(j->name) == j->self->m_verifyRunning.end())
                return;                    // 已结束：丢弃 close 前残留的进度回调
            VerifyResult snap;
            {
                std::lock_guard<std::mutex> lock(j->mutex);
                snap = j->snapshot;
            }
            snap.running = true;
            j->self->m_verifyProgress[j->name] = snap;
            PublishVerify("progress", snap, 0);
        }) != 0) {
        delete job;
        error = "无法创建校验进度通道";
        return false;
    }
    m_verifyRunning.insert(name);
    m_verifyProgress[name] = job->result;
    PublishVerify("start", job->result, 0);

    uv_queue_work(m_app->Loop(), &job->req,
        [](uv_work_t* req) {                       // 工作线程：只读目标 + 清单比对
            auto* j = static_cast<VerifyJob*>(req->data);
            const int64_t limit = j->self->m_verifyMaxBps;
            const size_t count = j->targets.size();
            VerifyResult agg;
            agg.task = j->name;
            agg.started = j->result.started;
            auto progress = [j, &agg, count](const VerifyResult& snap, size_t ti) {
                VerifyResult merged = agg;         // 已完成目标 + 当前目标进度
                MergeVerifyResult(merged, snap, ti, count);
                merged.running = true;
                {
                    std::lock_guard<std::mutex> lock(j->mutex);
                    j->snapshot = merged;
                }
                uv_async_send(&j->async);
            };
            for(size_t ti = 0; ti < count; ++ti) {
                VerifyResult part;
                part.task = j->name;
                CBackupManager::VerifyTarget(j->targets[ti], part, limit,
                    [&progress, ti](const VerifyResult& snap) { progress(snap, ti); });
                MergeVerifyResult(agg, part, ti, count);
            }
            agg.running = true;
            j->result = agg;
            {
                std::lock_guard<std::mutex> lock(j->mutex);
                j->snapshot = agg;
            }
            uv_async_send(&j->async);
        },
        [](uv_work_t* req, int status) {           // 事件循环：入库 + 通知 + 事件
            auto* j = static_cast<VerifyJob*>(req->data);
            CBackupManager* self = j->self;
            VerifyResult& r = j->result;
            r.finished = static_cast<int64_t>(std::time(nullptr));
            r.durationMs = NowMs() - j->startedMs;
            r.running = false;
            if(status != 0 && r.error.empty())
                r.error = "校验线程异常退出";
            if(!r.error.empty()) {
                r.okAll = false;
            } else {
                r.okAll = r.mismatch == 0 && r.missing == 0
                          && r.sizeMismatch == 0 && r.unreadable == 0
                          && r.badBlocks == 0;
            }
            self->m_verifyRunning.erase(j->name);
            self->m_verifyProgress.erase(j->name);
            self->m_verifyLast[j->name] = r;
            self->PersistVerify(r);
            self->PruneVerifyHistory(self->m_historyRetentionDays);
            PublishVerify(r.okAll ? "done" : "error", r, r.durationMs);

            if(r.okAll) {
                LINAS_INFO("备份校验完成 %s：%llu 项一致，%llu 项无摘要，%llu 项多出，"
                           "读取 %lld 字节，耗时 %lldms",
                           j->name.c_str(),
                           static_cast<unsigned long long>(r.ok),
                           static_cast<unsigned long long>(r.noDigest),
                           static_cast<unsigned long long>(r.extra),
                           static_cast<long long>(r.bytes),
                           static_cast<long long>(r.durationMs));
            } else {
                std::string detail = r.error;
                if(detail.empty()) {
                    detail = "共 " + std::to_string(r.total) + " 项：摘要不一致 "
                             + std::to_string(r.mismatch) + "，缺失 "
                             + std::to_string(r.missing) + "，尺寸异常 "
                             + std::to_string(r.sizeMismatch) + "，无法读取 "
                             + std::to_string(r.unreadable);
                }
                LINAS_WARN("备份校验失败 %s：%s", j->name.c_str(), detail.c_str());
                CNotifier::Instance().Notify("备份校验失败: " + j->name, detail, "error");
            }

            // 释放顺序：先关 async（回调里 delete job），此时 work 已完成
            uv_close(reinterpret_cast<uv_handle_t*>(&j->async), [](uv_handle_t* handle) {
                delete static_cast<VerifyJob*>(handle->data);
            });
        });
    return true;
}

bool CBackupManager::VerifyState(const std::string& name, VerifyResult& out) {
    out = VerifyResult();
    out.task = name;
    auto pit = m_verifyProgress.find(name);
    if(pit != m_verifyProgress.end()) {
        out = pit->second;
        out.running = true;
        return true;
    }
    auto it = m_verifyLast.find(name);
    if(it != m_verifyLast.end()) {
        out = it->second;
        out.running = false;
        out.okAll = out.error.empty() && out.mismatch == 0 && out.missing == 0
                    && out.sizeMismatch == 0 && out.unreadable == 0
                    && out.badBlocks == 0;
        return true;
    }
    auto history = ListVerifyHistory(name, 1, 0);
    if(!history.empty()) {
        out = history.front();
        out.running = false;
        m_verifyLast[name] = out;
        return true;
    }
    return false;
}

std::vector<VerifyResult> CBackupManager::ListVerifyHistory(
        const std::string& task, int limit, int offset) {
    std::vector<VerifyResult> out;
    if(limit <= 0 || limit > 1000)
        limit = 100;
    if(offset < 0)
        offset = 0;
    std::string sql =
        "SELECT task,started,finished,duration_ms,total,checked,ok,mismatch,missing,"
        "size_mismatch,no_digest,unreadable,extra,bad_blocks,block_checked,"
        "block_no_digest,block_size,bytes,problems_truncated,error,problems"
        " FROM backup_verify";
    if(!task.empty())
        sql += " WHERE task='" + Escape(task) + "'";
    sql += " ORDER BY finished DESC, id DESC LIMIT " + std::to_string(limit)
         + " OFFSET " + std::to_string(offset) + ";";
    auto r = m_db.Query(sql);
    if(r == nullptr)
        return out;
    while(r->Next()) {
        VerifyResult v;
        v.task = r->GetString(1);
        v.started = r->GetInt64(2);
        v.finished = r->GetInt64(3);
        v.durationMs = r->GetInt64(4);
        v.total = static_cast<uint64_t>(r->GetInt64(5));
        v.checked = static_cast<uint64_t>(r->GetInt64(6));
        v.ok = static_cast<uint64_t>(r->GetInt64(7));
        v.mismatch = static_cast<uint64_t>(r->GetInt64(8));
        v.missing = static_cast<uint64_t>(r->GetInt64(9));
        v.sizeMismatch = static_cast<uint64_t>(r->GetInt64(10));
        v.noDigest = static_cast<uint64_t>(r->GetInt64(11));
        v.unreadable = static_cast<uint64_t>(r->GetInt64(12));
        v.extra = static_cast<uint64_t>(r->GetInt64(13));
        v.badBlocks = static_cast<uint64_t>(r->GetInt64(14));
        v.blockChecked = static_cast<uint64_t>(r->GetInt64(15));
        v.blockNoDigest = static_cast<uint64_t>(r->GetInt64(16));
        v.blockSize = static_cast<uint32_t>(r->GetInt64(17));
        v.bytes = r->GetInt64(18);
        v.problemsTruncated = static_cast<uint64_t>(r->GetInt64(19));
        v.error = r->GetString(20);
        const std::string lines = r->GetString(21);
        size_t start = 0;
        while(start < lines.size()) {
            const size_t end = lines.find('\n', start);
            const std::string line = lines.substr(start, end == std::string::npos
                                                    ? std::string::npos : end - start);
            if(!line.empty())
                v.problems.push_back(line);
            if(end == std::string::npos)
                break;
            start = end + 1;
        }
        v.okAll = v.error.empty() && v.mismatch == 0 && v.missing == 0
                  && v.sizeMismatch == 0 && v.unreadable == 0
                  && v.badBlocks == 0;
        out.push_back(std::move(v));
    }
    return out;
}

bool CBackupManager::IsVerifying(const std::string& name) const {
    return m_verifyRunning.find(name) != m_verifyRunning.end();
}

void CBackupManager::PersistVerify(const VerifyResult& r) {
    std::string problems;
    for(size_t i = 0; i < r.problems.size(); ++i) {
        if(i != 0)
            problems.push_back('\n');
        problems += r.problems[i];
    }
    const SqlDialect sql = DialectOf(m_db);
    const std::string statement = sql.ReplacePrefix("backup_verify",
        "task,started,finished,duration_ms,total,checked,ok,mismatch,missing,"
        "size_mismatch,no_digest,unreadable,extra,bad_blocks,block_checked,"
        "block_no_digest,block_size,bytes,problems,problems_truncated,error")
        + " VALUES('" + Escape(r.task) + "',"
        + std::to_string(r.started) + ","
        + std::to_string(r.finished) + ","
        + std::to_string(r.durationMs) + ","
        + std::to_string(r.total) + ","
        + std::to_string(r.checked) + ","
        + std::to_string(r.ok) + ","
        + std::to_string(r.mismatch) + ","
        + std::to_string(r.missing) + ","
        + std::to_string(r.sizeMismatch) + ","
        + std::to_string(r.noDigest) + ","
        + std::to_string(r.unreadable) + ","
        + std::to_string(r.extra) + ","
        + std::to_string(r.badBlocks) + ","
        + std::to_string(r.blockChecked) + ","
        + std::to_string(r.blockNoDigest) + ","
        + std::to_string(r.blockSize) + ","
        + std::to_string(r.bytes) + ",'"
        + Escape(problems) + "',"
        + std::to_string(r.problemsTruncated) + ",'"
        + Escape(r.error) + "');";
    if(!m_db.Execute(statement))
        LINAS_WARN("写入备份校验历史失败（任务 %s）", r.task.c_str());
}

int CBackupManager::PruneVerifyHistory(int retentionDays) {
    if(retentionDays <= 0)
        return 0;
    const int64_t cutoff = static_cast<int64_t>(std::time(nullptr))
                           - static_cast<int64_t>(retentionDays) * 86400;
    auto before = m_db.Query("SELECT COUNT(*) FROM backup_verify WHERE finished < "
                             + std::to_string(cutoff) + ";");
    int64_t count = 0;
    if(before != nullptr && before->Next())
        count = before->GetInt64(1);
    if(count <= 0)
        return 0;
    if(!m_db.Execute("DELETE FROM backup_verify WHERE finished < "
                     + std::to_string(cutoff) + ";"))
        return 0;
    return static_cast<int>(count);
}

void CBackupManager::CheckScheduledVerify() {
    if(m_verifyIntervalDays <= 0)
        return;
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    const int64_t period = static_cast<int64_t>(m_verifyIntervalDays) * 86400;
    for(const auto& task : ListTasks()) {
        if(!task.enabled || task.snapshot)
            continue;
        if(task.running || IsVerifying(task.name))
            continue;
        int64_t last = 0;
        auto it = m_verifyLast.find(task.name);
        if(it != m_verifyLast.end()) {
            last = it->second.started;
        } else {
            auto history = ListVerifyHistory(task.name, 1, 0);
            if(!history.empty())
                last = history.front().started;
        }
        if(last > 0 && now - last < period)
            continue;
        std::string error;
        if(StartVerify(task.name, error)) {
            LINAS_INFO("定时备份校验已启动: %s（上次校验 %lld 秒前）", task.name.c_str(),
                       static_cast<long long>(last > 0 ? now - last : -1));
            break;                        // 一次只启动一个，避免同时读多块盘
        }
        LINAS_WARN("定时备份校验未能启动 %s: %s", task.name.c_str(), error.c_str());
    }
}

LINAS_REGISTER_MODULE("backup", CBackupManager);

} // namespace linas

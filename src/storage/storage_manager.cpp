#include "storage_manager.h"

#include "priv_client.h"

#include "schema.h"

#include "sql.h"
#include "module_registry.h"

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>

#include "application.h"
#include "config.h"

#include "cJSON.h"
#include "log.h"

#ifdef WINDOWS_IMPL
#include <windows.h>
#else
#include <fstream>
#include <chrono>
#include <mutex>
#include <sstream>
#include <sys/mount.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#endif

namespace fs = std::filesystem;

namespace linas {

namespace {

std::string Escape(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for(char c : value) {
        if(c == '\'')
            out.push_back('\'');
        out.push_back(c);
    }
    return out;
}

#ifndef WINDOWS_IMPL
bool IsPseudoFs(const std::string& fs) {
    static const char* kSkip[] = {
        "proc", "sysfs", "devpts", "cgroup", "cgroup2", "securityfs", "debugfs",
        "tracefs", "mqueue", "hugetlbfs", "fusectl", "configfs", "binfmt_misc",
        "pstore", "bpf", "autofs", "rpc_pipefs", "nsfs", "overlay", "squashfs"
    };
    for(const char* s : kSkip) {
        if(fs == s)
            return true;
    }
    return false;
}

bool IsRemovable(const std::string& mountPoint) {
    return mountPoint.rfind("/media/", 0) == 0 || mountPoint.rfind("/run/media/", 0) == 0;
}
#endif

} // namespace

bool CStorageManager::Capacity(const std::string& path, uint64_t& total, uint64_t& free) {
    total = 0;
    free = 0;
#ifdef WINDOWS_IMPL
    ULARGE_INTEGER freeBytes{}, totalBytes{};
    if(GetDiskFreeSpaceExA(path.c_str(), &freeBytes, &totalBytes, nullptr)) {
        total = totalBytes.QuadPart;
        free = freeBytes.QuadPart;
        return true;
    }
#else
    struct statvfs vfs{};
    if(statvfs(path.c_str(), &vfs) == 0) {
        total = static_cast<uint64_t>(vfs.f_blocks) * vfs.f_frsize;
        free = static_cast<uint64_t>(vfs.f_bavail) * vfs.f_frsize;
        return true;
    }
#endif
    return false;
}

bool CStorageManager::Init(CApplication& app) {
    m_app = &app;
    m_interval = static_cast<unsigned>(CConfig::GetInt("Storage", "pollInterval", 30));
    m_defaultPool = CConfig::Get("Storage", "defaultPool", "");
    m_smartInterval = static_cast<unsigned>(
        CConfig::GetInt("Storage", "smartInterval", 0));   // 秒；0 = 不周期采样
    m_smartTempWarnC = CConfig::GetInt("Storage", "smartTempWarnC", 50);
    m_smartTempCritC = CConfig::GetInt("Storage", "smartTempCritC", 60);
    m_smartMaxRealloc = CConfig::GetInt("Storage", "smartMaxReallocated", 0);

    if(!Open(CApplication::DatabaseConfig())) {                 // L2：后端可切换
        LINAS_ERROR("存储元数据初始化失败");
        return false;
    }

    // 周期 SMART 自检（小时；0 = 关闭）
    m_selfTestHours = CConfig::GetInt("Storage", "smartSelfTestHours", 0);
    if(m_selfTestHours > 0) {
        app.Scheduler().Every(static_cast<uint64_t>(m_selfTestHours) * 3600ul * 1000ul,
                              [this]() {
            for(const auto& disk : Disks()) {
                std::string error;
                if(!StartSelfTest(disk.name, "short", error))
                    LINAS_WARN("周期自检失败 %s: %s", disk.name.c_str(), error.c_str());
            }
        });
        LINAS_INFO("已启用周期 SMART 自检：每 %d 小时（短自检）", m_selfTestHours);
    }

    Refresh();

    if(!m_defaultPool.empty()) {
        auto pools = ListPools();
        bool hasDefault = false;
        for(const auto& pool : pools) {
            if(pool.name == "default")
                hasDefault = true;
        }
        if(!hasDefault)
            CreatePool("default", m_defaultPool);
    }
    return true;
}

bool CStorageManager::Open(const DbConfig& config) {
    std::error_code ec;
    if(config.backend == DbBackend::Sqlite)
        fs::create_directories(fs::path(config.file).parent_path(), ec);
    return m_db.Open(config) && InitSchema();
}

void CStorageManager::Close() {
    m_db.Close();
}

bool CStorageManager::InitSchema() {
    const SqlDialect sql = DialectOf(m_db);
    bool ok = m_db.Execute(
        "CREATE TABLE IF NOT EXISTS pools ("
        "  id      " + std::string(sql.AutoIncrementPk()) + ","
        "  name    VARCHAR(255) UNIQUE,"
        "  path    VARCHAR(512)"
        ");");
    ok = ok && m_db.Execute(
        "CREATE TABLE IF NOT EXISTS volumes ("
        "  id      " + std::string(sql.AutoIncrementPk()) + ","
        "  name    VARCHAR(255) UNIQUE,"
        "  pool    VARCHAR(255),"
        "  path    VARCHAR(512),"
        "  quota   BIGINT,"
        "  enforce INTEGER"
        ");");
    // 兼容旧库：补充 quota 列（已存在时失败，忽略即可）
    if(!ColumnExists(m_db, "volumes", "quota"))
            m_db.Execute("ALTER TABLE volumes ADD COLUMN quota BIGINT;");
    if(!ColumnExists(m_db, "volumes", "enforce"))
            m_db.Execute("ALTER TABLE volumes ADD COLUMN enforce INTEGER;");
    // 版本化迁移（v3：卷用量采样表）
    {
        std::vector<CSchema::Step> steps = {
            [this](CDatabase& db) { return true; },   // v1：pools/volumes（上方已建）
            [this](CDatabase& db) { return true; },   // v2：quota/enforce（上方 ALTER）
            [this](CDatabase& db) {                   // v3：卷用量采样
                if(!db.Execute("CREATE TABLE IF NOT EXISTS volume_samples ("
                               "  ts     BIGINT,"
                               "  volume VARCHAR(128),"
                               "  used   BIGINT,"
                               "  total  BIGINT"
                               ");"))
                    return false;
                EnsureIndex(db, "idx_volume_samples", "volume_samples", "volume, ts");
                return true;
            },
        };
        if(CSchema::Current(m_db, "storage") == 0)
            CSchema::Set(m_db, "storage", 2);
        std::string migrationError;
        if(!CSchema::Migrate(m_db, "storage", steps, migrationError)) {
            LINAS_ERROR("存储结构迁移失败: %s", migrationError.c_str());
            return false;
        }
    }
    EnsureIndex(m_db, "idx_volumes_pool", "volumes", "pool");
    return ok;
}

uint64_t CStorageManager::DirectoryUsage(const std::string& path) {
    std::error_code ec;
    uint64_t total = 0;
    for(const auto& entry : fs::recursive_directory_iterator(path, ec)) {
        if(entry.is_regular_file(ec))
            total += entry.file_size(ec);
    }
    return total;
}

namespace {

/** 解析 linas-privd 的 smart 应答（data 里含 exitCode/output）为 SmartInfo。 */
SmartInfo ParsePrivSmartData(const std::string& device, const std::string& dataJson,
                             int warnC, int critC, int64_t maxRealloc) {
    int exitCode = -1;
    std::string output;
    cJSON* root = cJSON_Parse(dataJson.c_str());
    if(root != nullptr) {
        cJSON* ec = cJSON_GetObjectItemCaseSensitive(root, "exitCode");
        if(cJSON_IsNumber(ec))
            exitCode = ec->valueint;
        cJSON* out = cJSON_GetObjectItemCaseSensitive(root, "output");
        if(cJSON_IsString(out))
            output = out->valuestring;
        cJSON_Delete(root);
    }
    return CStorageManager::ParseSmartOutput(device, output, exitCode, warnC, critC,
                                             maxRealloc);
}

/** SMART 采样任务：work 逐设备执行 smartctl（阻塞在工作线程），after 回事件循环落缓存 */
struct SmartJob {
    uv_work_t                          req{};
    CStorageManager*                   self = nullptr;
    std::vector<std::string>           devices;
    std::map<std::string, SmartInfo>   results;
};

} // namespace

void CStorageManager::SampleSmartNow() {
    if(m_smartSampling || m_disks.empty() || m_app == nullptr)
        return;

    std::vector<std::string> devices;
    for(const auto& disk : m_disks) {
        if(disk.name.rfind("/dev/", 0) == 0)
            devices.push_back(disk.name);
    }
    if(devices.empty())
        return;

    // 普通用户读不到 SMART（SATA 需要 root）：优先经 linas-privd 采样。
    auto* priv = Priv();
    if(priv != nullptr && priv->Enabled() && priv->Available()) {
        m_smartSampling = true;
        auto pending = std::make_shared<size_t>(devices.size());
        auto results = std::make_shared<std::map<std::string, SmartInfo>>();
        const int warnC = m_smartTempWarnC;
        const int critC = m_smartTempCritC;
        const int64_t maxRealloc = m_smartMaxRealloc;
        for(const auto& dev : devices) {
            priv->Smart(dev, [this, dev, pending, results, warnC, critC, maxRealloc](
                                 bool ok, const std::string& error,
                                 const std::string& dataJson) {
                SmartInfo info;
                if(!ok) {
                    info.device = dev;
                    info.detail = error;
                } else {
                    info = ParsePrivSmartData(dev, dataJson, warnC, critC, maxRealloc);
                }
                // 休眠（-n standby 跳过）：保留上一次的健康信息，避免被“休眠”覆盖
                if(info.health == "STANDBY") {
                    auto prev = m_smartCache.find(dev);
                    if(prev != m_smartCache.end())
                        info = prev->second;
                }
                (*results)[dev] = info;
                if(--(*pending) > 0)
                    return;
                m_smartCache = *results;
                m_smartSampling = false;
                size_t failed = 0;
                for(const auto& kv : m_smartCache) {
                    if(kv.second.health == "FAILED")
                        ++failed;
                }
                LINAS_INFO("磁盘健康采样完成（经 linas-privd）: %zu 个设备%s",
                           m_smartCache.size(), failed ? "（有 FAILED！）" : "");
            });
        }
        return;
    }

    SmartJob* job = new SmartJob();
    job->self = this;
    for(const auto& disk : m_disks) {
        if(disk.name.rfind("/dev/", 0) == 0)
            job->devices.push_back(disk.name);
    }
    if(job->devices.empty()) {
        delete job;
        return;
    }
    job->req.data = job;
    m_smartSampling = true;
    uv_queue_work(m_app->Loop(), &job->req,
        [](uv_work_t* req) {
            SmartJob* job = static_cast<SmartJob*>(req->data);
            for(const auto& dev : job->devices)
                job->results[dev] = job->self->Smart(dev);   // 阻塞在工作线程
        },
        [](uv_work_t* req, int) {
            SmartJob* job = static_cast<SmartJob*>(req->data);
            for(auto& kv : job->results) {   // 休眠设备保留上次结果
                if(kv.second.health != "STANDBY")
                    continue;
                auto prev = job->self->m_smartCache.find(kv.first);
                if(prev != job->self->m_smartCache.end())
                    kv.second = prev->second;
            }
            job->self->m_smartCache = std::move(job->results);
            job->self->m_smartSampling = false;
            size_t failed = 0;
            for(const auto& kv : job->self->m_smartCache)
                if(kv.second.health == "FAILED")
                    ++failed;
            LINAS_INFO("磁盘健康采样完成: %zu 个设备%s", job->self->m_smartCache.size(),
                       failed ? "（有 FAILED！）" : "");
            delete job;
        });
}

bool CStorageManager::ReloadSettings(std::string& error) {
    error.clear();
    if(!CConfig::Reload()) {
        error = "重新读取配置文件失败";
        return false;
    }
    m_interval = static_cast<unsigned>(CConfig::GetInt("Storage", "pollInterval", 30));
    m_smartInterval = static_cast<unsigned>(CConfig::GetInt("Storage", "smartInterval", 0));

    if(m_timer != 0) {
        m_app->Scheduler().Cancel(m_timer);
        m_timer = 0;
    }
    if(m_smartTimer != 0) {
        m_app->Scheduler().Cancel(m_smartTimer);
        m_smartTimer = 0;
    }
    Start();                                   // 重建定时器（并立即采样一次）
    LINAS_INFO("存储设置已重载: 容量采集=%us SMART 采样=%us", m_interval, m_smartInterval);
    return true;
}

void CStorageManager::Start() {
    if(m_interval > 0) {
        m_timer = m_app->Scheduler().Every(
            static_cast<uint64_t>(m_interval) * 1000,
            [this]() { Refresh(); });
    }
    if(m_smartInterval > 0) {                        // 磁盘健康周期采样（工作线程）
        m_smartTimer = m_app->Scheduler().Every(
            static_cast<uint64_t>(m_smartInterval) * 1000,
            [this]() { SampleSmartNow(); });
        SampleSmartNow();
    }
}

void CStorageManager::Stop() {
    if(m_timer != 0) {
        m_app->Scheduler().Cancel(m_timer);
        m_timer = 0;
    }
    if(m_smartTimer != 0) {
        m_app->Scheduler().Cancel(m_smartTimer);
        m_smartTimer = 0;
    }
    m_db.Close();
}

void CStorageManager::Refresh() {
    m_disks.clear();

#ifdef WINDOWS_IMPL
    DWORD mask = GetLogicalDrives();
    for(int i = 0; i < 26; ++i) {
        if(!(mask & (1u << i)))
            continue;
        char root[4] = { static_cast<char>('A' + i), ':', '\\', '\0' };
        DiskInfo disk;
        disk.name = root;
        disk.mountPoint = root;
        disk.fsType = "windows";
        Capacity(root, disk.totalBytes, disk.freeBytes);
        disk.removable = GetDriveTypeA(root) == DRIVE_REMOVABLE;
        m_disks.push_back(std::move(disk));
    }
#else
    std::ifstream mounts("/proc/mounts");
    std::string line;
    while(std::getline(mounts, line)) {
        std::istringstream iss(line);
        std::string device, mountPoint, fsType;
        iss >> device >> mountPoint >> fsType;
        if(mountPoint.empty() || device.rfind("/dev/", 0) != 0 || IsPseudoFs(fsType))
            continue;

        DiskInfo disk;
        disk.name = device;
        disk.mountPoint = mountPoint;
        disk.fsType = fsType;
        Capacity(mountPoint, disk.totalBytes, disk.freeBytes);
        disk.removable = IsRemovable(mountPoint);
        m_disks.push_back(std::move(disk));
    }
#endif

    LINAS_INFO("存储模块采集到 %zu 个挂载点", m_disks.size());
}

bool CStorageManager::CreatePool(const std::string& name, const std::string& path) {
    if(name.empty() || path.empty())
        return false;

    std::error_code ec;
    fs::create_directories(path, ec);
    if(ec) {
        LINAS_ERROR("创建存储池目录失败: %s", path.c_str());
        return false;
    }

    bool ok = m_db.Execute(SqlDialect(m_db.Backend()).ReplacePrefix("pools", "name,path")
                           + " VALUES('" + Escape(name) + "','" + Escape(path) + "');");
    if(ok)
        LINAS_INFO("已创建存储池: %s -> %s", name.c_str(), path.c_str());
    return ok;
}

bool CStorageManager::RemovePool(const std::string& name) {
    m_db.Execute("DELETE FROM volumes WHERE pool='" + Escape(name) + "';");
    return m_db.Execute("DELETE FROM pools WHERE name='" + Escape(name) + "';");
}

std::vector<StoragePool> CStorageManager::ListPools() {
    std::vector<StoragePool> pools;
    auto result = m_db.Query("SELECT id,name,path FROM pools ORDER BY name;");
    if(result == nullptr)
        return pools;

    while(result->Next()) {
        StoragePool pool;
        pool.id = result->GetInt(1);
        pool.name = result->GetString(2);
        pool.path = result->GetString(3);
        Capacity(pool.path, pool.totalBytes, pool.freeBytes);
        pools.push_back(std::move(pool));
    }
    return pools;
}

bool CStorageManager::CreateVolume(const std::string& poolName, const std::string& name, uint64_t quota) {
    if(poolName.empty() || name.empty())
        return false;

    std::string poolPath;
    auto result = m_db.Query("SELECT path FROM pools WHERE name='" + Escape(poolName) + "';");
    if(result == nullptr || !result->Next()) {
        LINAS_ERROR("存储池不存在: %s", poolName.c_str());
        return false;
    }
    poolPath = result->GetString(1);

    fs::path volumePath = fs::path(poolPath) / name;
    std::error_code ec;
    fs::create_directories(volumePath, ec);
    if(ec) {
        LINAS_ERROR("创建存储卷目录失败: %s", volumePath.string().c_str());
        return false;
    }

    bool ok = m_db.Execute(SqlDialect(m_db.Backend()).ReplacePrefix("volumes",
                           "name,pool,path,quota,enforce")
                           + " VALUES('" + Escape(name) + "','" + Escape(poolName) + "','"
                           + Escape(volumePath.string()) + "'," + std::to_string(quota) + ",0);");
    if(ok)
        LINAS_INFO("已创建存储卷: %s (池 %s)", name.c_str(), poolName.c_str());
    return ok;
}

bool CStorageManager::SetQuota(const std::string& name, uint64_t quota, bool enforce) {
    m_quotaRulesMs = 0;                           // 配额变更后立即失效缓存
    return m_db.Execute("UPDATE volumes SET quota=" + std::to_string(quota)
                        + ", enforce=" + (enforce ? "1" : "0")
                        + " WHERE name='" + Escape(name) + "';");
}

bool CStorageManager::RemoveVolume(const std::string& name) {
    auto result = m_db.Query("SELECT path FROM volumes WHERE name='" + Escape(name) + "';");
    std::string path = (result != nullptr && result->Next()) ? result->GetString(1) : "";
    if(path.empty())
        return false;

    std::error_code ec;
    if(!fs::remove(path, ec)) {
        LINAS_ERROR("删除存储卷目录失败（可能非空）: %s", path.c_str());
        return false;
    }
    return m_db.Execute("DELETE FROM volumes WHERE name='" + Escape(name) + "';");
}

/*====================== 卷改名 / 换池 ======================*/

namespace {

/** 校验卷名：非空、不含路径分隔符与保留字符 */
bool ValidVolumeName(const std::string& name) {
    if(name.empty() || name.size() > 128)
        return false;
    for(char c : name) {
        if(c == '/' || c == '\\' || c == ':' || c < 0x20)
            return false;
    }
    return name != "." && name != "..";
}

} // namespace

bool CStorageManager::RenameVolume(const std::string& name, const std::string& newName,
                                   std::string& error) {
    if(!ValidVolumeName(newName)) {
        error = "非法卷名";
        return false;
    }
    auto r = m_db.Query("SELECT path FROM volumes WHERE name='" + Escape(name) + "';");
    const std::string path = (r != nullptr && r->Next()) ? r->GetString(1) : "";
    if(path.empty()) {
        error = "卷不存在";
        return false;
    }
    auto dup = m_db.Query("SELECT name FROM volumes WHERE name='" + Escape(newName) + "';");
    if(dup != nullptr && dup->Next()) {
        error = "同名卷已存在";
        return false;
    }

    fs::path oldPath(path);
    fs::path newPath = oldPath.parent_path() / newName;
    std::error_code ec;
    if(fs::exists(newPath, ec)) {
        error = "目标目录已存在";
        return false;
    }
    fs::rename(oldPath, newPath, ec);
    if(ec) {
        error = "目录改名失败: " + ec.message();
        return false;
    }
    if(!m_db.Execute("UPDATE volumes SET name='" + Escape(newName) + "', path='"
                     + Escape(newPath.string()) + "' WHERE name='" + Escape(name) + "';")) {
        fs::rename(newPath, oldPath, ec);            // 回滚目录
        error = "更新数据库失败（已回滚目录改名）";
        return false;
    }
    LINAS_INFO("存储卷改名: %s → %s", name.c_str(), newName.c_str());
    return true;
}

bool CStorageManager::MoveVolume(const std::string& name, const std::string& newPool,
                                 std::string& error) {
    auto r = m_db.Query("SELECT path,pool FROM volumes WHERE name='" + Escape(name) + "';");
    std::string path, pool;
    if(r != nullptr && r->Next()) {
        path = r->GetString(1);
        pool = r->GetString(2);
    }
    if(path.empty()) {
        error = "卷不存在";
        return false;
    }
    if(newPool == pool) {
        error = "已在目标存储池";
        return false;
    }
    auto p = m_db.Query("SELECT path FROM pools WHERE name='" + Escape(newPool) + "';");
    const std::string poolPath = (p != nullptr && p->Next()) ? p->GetString(1) : "";
    if(poolPath.empty()) {
        error = "目标存储池不存在";
        return false;
    }
    fs::path src(path);
    fs::path dst = fs::path(poolPath) / name;
    std::error_code ec;
    if(fs::exists(dst, ec)) {
        error = "目标池内已有同名目录";
        return false;
    }
    fs::rename(src, dst, ec);                        // 同文件系统直接改名
    if(ec) {
        // 跨文件系统：递归复制后删除源目录
        ec.clear();
        fs::copy(src, dst, fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
        if(ec) {
            error = "跨文件系统移动失败: " + ec.message();
            return false;
        }
        std::error_code rmEc;
        fs::remove_all(src, rmEc);
        if(rmEc)
            LINAS_WARN("卷源目录清理失败（可手工删除）: %s", src.string().c_str());
    }
    if(!m_db.Execute("UPDATE volumes SET pool='" + Escape(newPool) + "', path='"
                     + Escape(dst.string()) + "' WHERE name='" + Escape(name) + "';")) {
        error = "更新数据库失败（目录已移动，请手工核对）";
        return false;
    }
    LINAS_INFO("存储卷换池: %s（%s → %s）", name.c_str(), pool.c_str(), newPool.c_str());
    return true;
}

/*====================== 磁盘健康缓存 ======================*/

void CStorageManager::SetSmartInterval(unsigned intervalSec) {
    m_smartInterval = intervalSec;
}

void CStorageManager::SetSmartThresholds(int tempWarnC, int tempCritC, int64_t maxReallocated) {
    m_smartTempWarnC = tempWarnC;
    m_smartTempCritC = tempCritC;
    m_smartMaxRealloc = maxReallocated < 0 ? 0 : maxReallocated;
}

SmartInfo CStorageManager::CachedSmart(const std::string& device) const {
    auto it = m_smartCache.find(device);
    if(it != m_smartCache.end())
        return it->second;
    SmartInfo info;
    info.device = device;
    info.detail = m_smartInterval > 0 ? "尚未采样" : "未启用周期采样（[Storage] smartInterval）";
    return info;
}

SmartInfo CStorageManager::Smart(const std::string& device) {
    SmartInfo info;
    info.device = device;

    // 仅接受 /dev/ 下的设备路径，避免命令注入
    if(device.rfind("/dev/", 0) != 0) {
        info.detail = "非法设备路径";
        return info;
    }
    for(char c : device) {
        if(!(std::isalnum(static_cast<unsigned char>(c)) || c == '/' || c == '.' || c == '_' || c == '-')) {
            info.detail = "非法设备路径";
            return info;
        }
    }

    const std::string smartctl = CConfig::Get("Storage", "smartctlBin", "smartctl");
    std::string command = smartctl + " -n standby -H -A " + device + " 2>&1";
    FILE* pipe = popen(command.c_str(), "r");
    if(pipe == nullptr) {
        info.detail = "无法执行 smartctl";
        return info;
    }

    std::string output;
    char buffer[512];
    while(fgets(buffer, sizeof(buffer), pipe) != nullptr)
        output += buffer;
    int status = pclose(pipe);
    int exitCode = (status != -1 && WIFEXITED(status)) ? WEXITSTATUS(status) : -1;

    return ParseSmartOutput(device, output, exitCode, m_smartTempWarnC, m_smartTempCritC,
                            m_smartMaxRealloc);
}

SmartInfo CStorageManager::ParseSmartOutput(const std::string& device, const std::string& output,
                                            int exitCode, int tempWarnC, int tempCritC,
                                            int64_t maxRealloc) {
    SmartInfo info;
    info.device = device;
    if(output.find("Permission denied") != std::string::npos
       || output.find("Operation not permitted") != std::string::npos) {
        info.detail = "需要 root 权限读取 SMART（请确认 linas-privd 已运行）";
        return info;
    }
    if(output.empty() || exitCode == 127
       || output.find("not found") != std::string::npos
       || output.find("No such file") != std::string::npos) {
        info.detail = "smartctl 不可用（未安装？）";
        return info;
    }

    // -n standby：磁盘休眠时 smartctl 直接退出（码 2）并提示 STANDBY，不唤醒磁盘
    if(output.find("STANDBY") != std::string::npos
       || output.find("standby") != std::string::npos) {
        info.health = "STANDBY";
        info.detail = "磁盘休眠中（已跳过采样，不唤醒）";
        return info;
    }

    info.available = true;
    std::string overall;
    if(output.find("PASSED") != std::string::npos || output.find("OK") != std::string::npos)
        overall = "PASSED";
    else if(output.find("FAILED") != std::string::npos)
        overall = "FAILED";
    else
        overall = "UNKNOWN";

    // ---- 解析明细（ATA 属性表 / NVMe 文本）----
    auto parseRaw = [](const std::string& line, const std::string& key, int64_t& out) {
        const size_t p = line.find(key);
        if(p == std::string::npos)
            return false;
        const char* s = line.c_str() + p + key.size();
        while(*s == ' ' || *s == '\t')
            ++s;
        char* end = nullptr;
        const long long v = std::strtoll(s, &end, 10);
        if(end == s)
            return false;
        out = v;
        return true;
    };
    std::istringstream lines(output);
    std::string line;
    while(std::getline(lines, line)) {
        // ATA：ID# ATTRIBUTE_NAME ... RAW_VALUE（末列，可能带 "(Min/Max …)"）
        const size_t name = line.find("_");
        if(name != std::string::npos && line.size() > 8
           && std::isdigit(static_cast<unsigned char>(line[2]))) {
            auto rawValue = [&line]() -> int64_t {
                // 取 " - " 之后的第一个数字（raw 值列）
                const size_t dash = line.rfind(" - ");
                if(dash == std::string::npos)
                    return -1;
                const char* s = line.c_str() + dash + 3;
                while(*s == ' ' || *s == '\t')
                    ++s;
                char* end = nullptr;
                const long long v = std::strtoll(s, &end, 10);
                return end == s ? -1 : v;
            };
            if(line.find("Reallocated_Sector_Ct") != std::string::npos
               || line.find("Reallocated_Event_Count") != std::string::npos)
                info.reallocatedSectors = rawValue();
            else if(line.find("Power_On_Hours") != std::string::npos)
                info.powerOnHours = rawValue();
            else if(line.find("Temperature_Celsius") != std::string::npos
                    || line.find("Airflow_Temperature_Cel") != std::string::npos) {
                const int64_t v = rawValue();
                if(v >= 0)
                    info.temperatureC = static_cast<int>(v);
            } else if(line.find("Current_Pending_Sector") != std::string::npos)
                info.pendingSectors = rawValue();
            else if(line.find("UDMA_CRC_Error_Count") != std::string::npos)
                info.crcErrors = rawValue();
        } else {
            // NVMe：Temperature: / Power On Hours: / Media and Data Integrity Errors:
            int64_t v = -1;
            if(line.find("Temperature:") != std::string::npos && parseRaw(line, "Temperature:", v)
               && v >= -273 && v < 200)
                info.temperatureC = static_cast<int>(v);
            else if(line.find("Power On Hours:") != std::string::npos
                    && parseRaw(line, "Power On Hours:", v))
                info.powerOnHours = v;
            else if(line.find("Media and Data Integrity Errors:") != std::string::npos
                    && parseRaw(line, "Media and Data Integrity Errors:", v))
                info.mediaErrors = v;
            else if(line.find("Available Spare:") != std::string::npos
                    && parseRaw(line, "Available Spare:", v) && v < 10) {
                info.detail = "可用备用空间不足（" + std::to_string(v) + "%）";
            }
        }
    }

    // ---- 阈值判定：FAILED > WARN（温度/重映射）> PASSED ----
    bool warn = false;
    if(info.temperatureC >= 0 && tempCritC > 0 && info.temperatureC >= tempCritC)
        warn = true;
    else if(info.temperatureC >= 0 && tempWarnC > 0
            && info.temperatureC >= tempWarnC)
        warn = true;
    if(info.reallocatedSectors > maxRealloc || info.pendingSectors > 0)
        warn = true;
    if(info.mediaErrors > 0)
        warn = true;

    info.health = (overall == "FAILED") ? "FAILED" : (warn ? "WARN" : overall);

    std::ostringstream summary;
    summary << (overall.empty() ? "UNKNOWN" : overall);
    if(info.temperatureC >= 0)
        summary << " 温度=" << info.temperatureC << "C";
    if(info.powerOnHours >= 0)
        summary << " 通电=" << info.powerOnHours << "h";
    if(info.reallocatedSectors >= 0)
        summary << " 重映射=" << info.reallocatedSectors;
    if(info.pendingSectors >= 0)
        summary << " 待映射=" << info.pendingSectors;
    if(warn && info.health == "WARN")
        summary << "（超过阈值 [" << tempWarnC << "C/" << tempCritC << "C/重映射≤"
                << maxRealloc << "]）";
    info.detail = summary.str();
    if(info.model.empty()) {
        const size_t dm = output.find("Device Model:");
        if(dm != std::string::npos) {
            const size_t e = output.find('\n', dm);
            std::string m = output.substr(dm + 13, e == std::string::npos ? std::string::npos
                                                                          : e - dm - 13);
            size_t b = m.find_first_not_of(" \t\r");
            size_t en = m.find_last_not_of(" \t\r");
            info.model = (b == std::string::npos) ? std::string() : m.substr(b, en - b + 1);
        }
    }
    return info;
}

CPrivClient* CStorageManager::Priv() const {
    if(m_app == nullptr)
        return nullptr;
    return dynamic_cast<CPrivClient*>(m_app->FindModule("priv"));
}

bool CStorageManager::HasPrivilegedOps() const {
    auto* priv = Priv();
    return priv != nullptr && priv->Enabled() && priv->Available();
}

void CStorageManager::MountAsync(const std::string& device, const std::string& mountPoint,
                                 const std::string& fsType, PrivilegedCallback cb) {
    auto* priv = Priv();
    if(priv != nullptr && priv->Enabled()) {
        if(!priv->Available()) {
            cb(false, "权限服务离线（linas-privd 未运行）");
            return;
        }
        priv->Mount(device, mountPoint, fsType, "",
                    [this, device, mountPoint, cb](bool ok, const std::string& error,
                                                   const std::string&) {
            if(ok) {
                LINAS_INFO("已挂载 %s -> %s（经 linas-privd）", device.c_str(),
                           mountPoint.c_str());
                Refresh();
            }
            cb(ok, error);
        });
        return;
    }
    std::string error;
    const bool ok = Mount(device, mountPoint, fsType, error);
    cb(ok, error);
}

void CStorageManager::UnmountAsync(const std::string& mountPoint, PrivilegedCallback cb) {
    auto* priv = Priv();
    if(priv != nullptr && priv->Enabled()) {
        if(!priv->Available()) {
            cb(false, "权限服务离线（linas-privd 未运行）");
            return;
        }
        priv->Umount(mountPoint, [this, mountPoint, cb](bool ok, const std::string& error,
                                                        const std::string&) {
            if(ok) {
                LINAS_INFO("已卸载 %s（经 linas-privd）", mountPoint.c_str());
                Refresh();
            }
            cb(ok, error);
        });
        return;
    }
    std::string error;
    const bool ok = Unmount(mountPoint, error);
    cb(ok, error);
}

void CStorageManager::SleepDiskAsync(const std::string& device, PrivilegedCallback cb) {
    auto* priv = Priv();
    if(priv != nullptr && priv->Enabled()) {
        if(!priv->Available()) {
            cb(false, "权限服务离线（linas-privd 未运行）");
            return;
        }
        priv->Sleep(device, [device, cb](bool ok, const std::string& error, const std::string&) {
            if(ok)
                LINAS_INFO("磁盘已休眠: %s（经 linas-privd）", device.c_str());
            cb(ok, error);
        });
        return;
    }
    std::string error;
    const bool ok = SleepDisk(device, error);
    cb(ok, error);
}

void CStorageManager::SmartAsync(const std::string& device,
                                 std::function<void(const SmartInfo&)> cb) {
    auto* priv = Priv();
    if(priv != nullptr && priv->Enabled() && priv->Available()) {
        priv->Smart(device, [this, device, cb](bool ok, const std::string& error,
                                               const std::string& dataJson) {
            if(!ok) {
                SmartInfo info;
                info.device = device;
                info.detail = error;
                cb(info);
                return;
            }
            SmartInfo info = ParsePrivSmartData(device, dataJson, m_smartTempWarnC,
                                                m_smartTempCritC, m_smartMaxRealloc);
            m_smartCache[device] = info;
            cb(info);
        });
        return;
    }
    cb(Smart(device));
}

void CStorageManager::RefreshQuotaRules() const {
    const int64_t now = static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    std::lock_guard<std::mutex> lock(m_quotaMutex);
    if(m_quotaRulesMs != 0 && now - m_quotaRulesMs < 2000)
        return;                                   // TTL 内复用
    m_quotaRules.clear();
    for(const auto& v : const_cast<CStorageManager*>(this)->ListVolumes()) {
        if(v.quota == 0 || !v.enforce)
            continue;
        QuotaRule rule;
        std::error_code ec;
        rule.path = fs::weakly_canonical(fs::path(v.path), ec).string();
        rule.name = v.name;
        rule.quota = v.quota;
        m_quotaRules.push_back(std::move(rule));
    }
    m_quotaRulesMs = now;
}

bool CStorageManager::FindQuotaRule(const std::string& path, QuotaRule& out) const {
    std::lock_guard<std::mutex> lock(m_quotaMutex);
    std::error_code ec;
    const std::string target = fs::weakly_canonical(fs::path(path), ec).string();
    if(target.empty())
        return false;
    bool found = false;
    size_t bestLen = 0;
    for(const auto& rule : m_quotaRules) {
        if(rule.path.size() > target.size())
            continue;
        if(target.compare(0, rule.path.size(), rule.path) != 0)
            continue;
        if(target.size() != rule.path.size() && target[rule.path.size()] != '/')
            continue;
        if(rule.path.size() > bestLen) {
            out = rule;
            bestLen = rule.path.size();
            found = true;
        }
    }
    return found;
}

bool CStorageManager::AddVolumeSample(const std::string& volume, uint64_t used,
                                      uint64_t total) {
    return m_db.Execute(
        SqlDialect(m_db.Backend()).ReplacePrefix("volume_samples", "ts,volume,used,total")
        + " VALUES(" + std::to_string(static_cast<int64_t>(std::time(nullptr))) + ",'"
        + Escape(volume) + "'," + std::to_string(used) + "," + std::to_string(total) + ");");
}

std::vector<CStorageManager::VolumeSample> CStorageManager::ListVolumeSamples(
    const std::string& volume, int64_t fromTs, int limit) {
    std::vector<VolumeSample> out;
    if(limit <= 0 || limit > 200000)
        limit = 20000;
    std::string sql = "SELECT ts,volume,used,total FROM volume_samples WHERE volume='"
                      + Escape(volume) + "'";
    if(fromTs > 0)
        sql += " AND ts>=" + std::to_string(fromTs);
    sql += " ORDER BY ts ASC LIMIT " + std::to_string(limit) + ";";
    auto r = m_db.Query(sql);
    if(r == nullptr)
        return out;
    while(r->Next()) {
        VolumeSample sample;
        sample.ts = r->GetInt64(1);
        sample.volume = r->GetString(2);
        sample.used = static_cast<uint64_t>(r->GetInt64(3));
        sample.total = static_cast<uint64_t>(r->GetInt64(4));
        out.push_back(std::move(sample));
    }
    return out;
}

int CStorageManager::PruneVolumeSamples(int64_t beforeTs) {
    if(beforeTs <= 0)
        return 0;
    auto before = m_db.Query("SELECT COUNT(*) FROM volume_samples WHERE ts<"
                             + std::to_string(beforeTs) + ";");
    int64_t count = 0;
    if(before != nullptr && before->Next())
        count = before->GetInt64(1);
    if(count <= 0)
        return 0;
    if(!m_db.Execute("DELETE FROM volume_samples WHERE ts<" + std::to_string(beforeTs) + ";"))
        return 0;
    return static_cast<int>(count);
}


/*====================== 运维：SMART 自检 / 休眠 / RAID ======================*/

namespace {

/** 设备路径白名单（防命令注入） */
bool SafeDevice(const std::string& device) {
    if(device.rfind("/dev/", 0) != 0)
        return false;
    for(char c : device) {
        if(!(std::isalnum(static_cast<unsigned char>(c)) || c == '/' || c == '.' || c == '_'
             || c == '-'))
            return false;
    }
    return true;
}

/** 执行命令并收集 stdout（2>&1）；返回退出码 */
int RunCapture(const std::string& command, std::string& output) {
    output.clear();
    FILE* pipe = popen(command.c_str(), "r");
    if(pipe == nullptr)
        return -1;
    char buffer[4096];
    while(fgets(buffer, sizeof(buffer), pipe) != nullptr)
        output.append(buffer);
    const int status = pclose(pipe);
    return status;
}

std::string Trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while(b < e && std::isspace(static_cast<unsigned char>(s[b])))
        ++b;
    while(e > b && std::isspace(static_cast<unsigned char>(s[e - 1])))
        --e;
    return s.substr(b, e - b);
}

} // namespace

bool CStorageManager::StartSelfTest(const std::string& device, const std::string& type,
                                    std::string& error) {
    error.clear();
    if(!SafeDevice(device)) {
        error = "非法设备路径";
        return false;
    }
    if(type != "short" && type != "long" && type != "conveyance") {
        error = "自检类型需为 short/long/conveyance";
        return false;
    }
    const std::string bin = CConfig::Get("Storage", "smartctlBin", "smartctl");
    std::string output;
    const int rc = RunCapture(bin + " -t " + type + " " + device + " 2>&1", output);
    if(rc != 0) {
        error = "smartctl 执行失败（" + std::to_string(rc) + "）：" + Trim(output).substr(0, 160);
        LINAS_WARN("SMART 自检失败 %s: %s", device.c_str(), error.c_str());
        return false;
    }
    LINAS_INFO("已触发 SMART %s 自检: %s", type.c_str(), device.c_str());
    return true;
}

std::vector<CStorageManager::SelfTestEntry> CStorageManager::SelfTestHistory(
    const std::string& device, std::string& error) {
    error.clear();
    std::vector<SelfTestEntry> out;
    if(!SafeDevice(device)) {
        error = "非法设备路径";
        return out;
    }
    const std::string bin = CConfig::Get("Storage", "smartctlBin", "smartctl");
    std::string output;
    if(RunCapture(bin + " -l selftest " + device + " 2>&1", output) != 0) {
        error = "smartctl 执行失败";
        return out;
    }
    return ParseSelfTestHistory(output);
}

std::vector<CStorageManager::SelfTestEntry> CStorageManager::ParseSelfTestHistory(
    const std::string& text) {
    std::vector<SelfTestEntry> out;
    // 行形如：
    // # 1  Short offline  Completed without error  00%  1234  -
    std::istringstream lines(text);
    std::string line;
    while(std::getline(lines, line)) {
        const std::string trimmed = Trim(line);
        if(trimmed.size() < 4 || trimmed[0] != '#')
            continue;
        std::istringstream fields(trimmed.substr(1));
        SelfTestEntry entry;
        std::string type1, type2;
        if(!(fields >> entry.index >> type1 >> type2))
            continue;
        entry.type = type1 + (type2.empty() ? "" : " " + type2);
        const size_t percent = trimmed.find('%');
        if(percent != std::string::npos) {
            size_t begin = percent;
            while(begin > 0 && std::isdigit(static_cast<unsigned char>(trimmed[begin - 1])))
                --begin;
            entry.remainingPercent = std::atoi(trimmed.substr(begin, percent - begin).c_str());
            std::string before = Trim(trimmed.substr(0, begin));
            const size_t typePos = before.find(type2);
            entry.status = typePos != std::string::npos
                               ? Trim(before.substr(typePos + type2.size()))
                               : before;
            std::istringstream rest(trimmed.substr(percent + 1));
            std::string token;
            while(rest >> token) {
                bool digits = !token.empty();
                for(char c : token)
                    if(!std::isdigit(static_cast<unsigned char>(c)))
                        digits = false;
                if(digits) {
                    entry.lifeHours = std::strtoll(token.c_str(), nullptr, 10);
                    break;
                }
            }
        }
        out.push_back(std::move(entry));
    }
    return out;
}

bool CStorageManager::SleepDisk(const std::string& device, std::string& error) {
    error.clear();
    if(!SafeDevice(device)) {
        error = "非法设备路径";
        return false;
    }
    const std::string bin = CConfig::Get("Storage", "hdparmBin", "hdparm");
    std::string output;
    const int rc = RunCapture(bin + " -y " + device + " 2>&1", output);
    if(rc != 0) {
        error = "hdparm 执行失败（需安装 hdparm 且通常需要 root）："
                + Trim(output).substr(0, 160);
        LINAS_WARN("磁盘休眠失败 %s: %s", device.c_str(), error.c_str());
        return false;
    }
    LINAS_INFO("磁盘已休眠: %s", device.c_str());
    return true;
}

bool CStorageManager::WakeDisk(const std::string& device, std::string& error) {
    error.clear();
    if(!SafeDevice(device)) {
        error = "非法设备路径";
        return false;
    }
    // 读取一个块即可触发 spin-up（不依赖 hdparm）
    FILE* fp = fopen(device.c_str(), "rb");
    if(fp == nullptr) {
        error = "无法打开设备（权限不足？）";
        return false;
    }
    char block[512];
    const size_t got = fread(block, 1, sizeof(block), fp);
    fclose(fp);
    if(got == 0) {
        error = "读取设备失败";
        return false;
    }
    LINAS_INFO("磁盘已唤醒: %s", device.c_str());
    return true;
}

std::vector<CStorageManager::RaidArray> CStorageManager::ListRaid(std::string& error) {
    return ListRaidFrom(CConfig::Get("Storage", "mdstatPath", "/proc/mdstat"), error);
}

std::vector<CStorageManager::RaidArray> CStorageManager::ListRaidFrom(
    const std::string& mdstatPath, std::string& error) {
    error.clear();
    std::vector<RaidArray> out;
    std::ifstream in(mdstatPath);
    if(!in.is_open()) {
        error = "无法读取 " + mdstatPath + "（内核未启用 RAID 或权限不足）";
        return out;
    }
    std::string line;
    RaidArray current;
    bool inArray = false;
    auto flush = [&out, &current, &inArray]() {
        if(inArray && !current.name.empty()) {
            if(current.activeDevices == 0)
                current.status = "inactive";
            else if(current.totalDevices > 0 && current.activeDevices < current.totalDevices)
                current.status = "degraded";
            else if(current.status.empty())
                current.status = "active";
            out.push_back(current);
        }
        current = RaidArray();
        inArray = false;
    };
    // 从一行里找 "[n/m]"（成员数/活动数）与 "[U_...]"（成员状态位）
    auto scanProgress = [](const std::string& text, RaidArray& array) {
        size_t pos = 0;
        while((pos = text.find('[', pos)) != std::string::npos) {
            const size_t close = text.find(']', pos);
            if(close == std::string::npos)
                break;
            const std::string inner = text.substr(pos + 1, close - pos - 1);
            const size_t slash = inner.find('/');
            bool digits = slash != std::string::npos && slash > 0 && slash + 1 < inner.size();
            if(digits) {
                for(char c : inner) {
                    if(c != '/' && !std::isdigit(static_cast<unsigned char>(c))) {
                        digits = false;
                        break;
                    }
                }
            }
            if(digits) {
                array.totalDevices = std::atoi(inner.substr(0, slash).c_str());
                array.activeDevices = std::atoi(inner.c_str() + slash + 1);
            } else if(inner.find('U') != std::string::npos
                      || inner.find('_') != std::string::npos) {
                if(inner.find('_') != std::string::npos)
                    array.status = "degraded";
            }
            pos = close + 1;
        }
    };

    while(std::getline(in, line)) {
        const std::string trimmed = Trim(line);
        if(trimmed.empty()) {
            flush();
            continue;
        }
        if(trimmed.rfind("Personalities", 0) == 0 || trimmed.rfind("unused devices", 0) == 0)
            continue;
        // 阵列头：md0 : active raid1 sda1[0] sdb1[1]
        if(trimmed[0] != ' ' && trimmed.find(" : ") != std::string::npos) {
            flush();
            const size_t colon = trimmed.find(" : ");
            current.name = Trim(trimmed.substr(0, colon));
            std::istringstream rest(trimmed.substr(colon + 3));
            std::string token;
            if(rest >> token)
                current.status = token;               // active / inactive
            if(rest >> token)
                current.level = token;                // raid1 / raid5 / linear
            while(rest >> token) {
                if(token.find('[') != std::string::npos)
                    current.totalDevices++;
            }
            current.activeDevices = current.totalDevices;
            inArray = true;
            continue;
        }
        if(inArray)
            scanProgress(trimmed, current);           // [2/2] [UU] 之类的进度/状态行
    }
    flush();

    // mdadm --detail --scan 作为补充（可选，不存在则跳过）
    const std::string mdadmBin = CConfig::Get("Storage", "mdadmBin", "mdadm");
    std::string scan;
    if(RunCapture(mdadmBin + " --detail --scan 2>&1", scan) == 0) {
        for(auto& array : out) {
            std::istringstream lines(scan);
            std::string detail;
            while(std::getline(lines, detail)) {
                if(detail.find(array.name) != std::string::npos)
                    array.detail = Trim(detail);
            }
        }
    }
    return out;
}

uint64_t CStorageManager::VolumeQuotaRemaining(const std::string& path) {
    RefreshQuotaRules();
    QuotaRule rule;
    if(!FindQuotaRule(path, rule))
        return UINT64_MAX;                        // 未启用硬配额
    std::error_code spaceEc;
    const auto space = fs::space(rule.path, spaceEc);
    if(spaceEc)
        return UINT64_MAX;                        // 取不到用量：不拦截（保守）
    const uint64_t used = space.capacity > space.available ? space.capacity - space.available : 0;
    return used >= rule.quota ? 0 : rule.quota - used;
}

bool CStorageManager::CheckWriteAllowed(const std::string& path, uint64_t addBytes,
                                        std::string& error) {
    error.clear();
    RefreshQuotaRules();
    QuotaRule rule;
    if(!FindQuotaRule(path, rule))
        return true;
    std::error_code spaceEc;
    const auto space = fs::space(rule.path, spaceEc);
    if(spaceEc)
        return true;                              // 无法统计：放行（避免误伤）
    const uint64_t used = space.capacity > space.available ? space.capacity - space.available : 0;
    const uint64_t remaining = used >= rule.quota ? 0 : rule.quota - used;
    const bool ok = addBytes == 0 ? remaining > 0 : addBytes <= remaining;
    if(!ok) {
        error = "卷「" + rule.name + "」配额不足：配额 " + std::to_string(rule.quota)
                + " 字节，已用 " + std::to_string(used) + "，本次需要 "
                + std::to_string(addBytes) + "，剩余 " + std::to_string(remaining);
        LINAS_WARN("硬配额拦截写入 %s：%s", path.c_str(), error.c_str());
    }
    return ok;
}

bool CStorageManager::Mount(const std::string& device, const std::string& mountPoint,
                            const std::string& fsType, std::string& error) {
    if(device.empty() || mountPoint.empty()) {
        error = "device/mountPoint 不能为空";
        return false;
    }

    std::error_code ec;
    fs::create_directories(mountPoint, ec);

#ifdef WINDOWS_IMPL
    error = "Windows 暂不支持该操作";
    return false;
#else
    std::string type = fsType;
    if(type.empty())
        type = "auto"; // mount(2) 不接受 auto，回车后由内核探测通常需指定类型

    int ret = ::mount(device.c_str(), mountPoint.c_str(), type == "auto" ? nullptr : type.c_str(),
                      0, nullptr);
    if(ret != 0) {
        error = std::strerror(errno);
        return false;
    }
    LINAS_INFO("已挂载 %s -> %s", device.c_str(), mountPoint.c_str());
    Refresh();
    return true;
#endif
}

bool CStorageManager::Unmount(const std::string& mountPoint, std::string& error) {
    if(mountPoint.empty()) {
        error = "mountPoint 不能为空";
        return false;
    }

#ifdef WINDOWS_IMPL
    error = "Windows 暂不支持该操作";
    return false;
#else
    if(::umount2(mountPoint.c_str(), 0) != 0) {
        error = std::strerror(errno);
        return false;
    }
    LINAS_INFO("已卸载 %s", mountPoint.c_str());
    Refresh();
    return true;
#endif
}

std::vector<StorageVolume> CStorageManager::ListVolumes() {
    std::vector<StorageVolume> volumes;
    auto result = m_db.Query("SELECT id,name,pool,path,quota,enforce FROM volumes"
                             " ORDER BY pool,name;");
    if(result == nullptr)
        return volumes;

    while(result->Next()) {
        StorageVolume volume;
        volume.id = result->GetInt(1);
        volume.name = result->GetString(2);
        volume.pool = result->GetString(3);
        volume.path = result->GetString(4);
        volume.quota = static_cast<uint64_t>(result->GetInt64(5));
        volume.enforce = result->GetInt(6) != 0;
        Capacity(volume.path, volume.totalBytes, volume.freeBytes);
        volume.usedBytes = DirectoryUsage(volume.path);
        volumes.push_back(std::move(volume));
    }
    return volumes;
}

LINAS_REGISTER_MODULE("storage", CStorageManager);

} // namespace linas

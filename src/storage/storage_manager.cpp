#include "storage_manager.h"

#include "sql.h"
#include "module_registry.h"

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>

#include "application.h"
#include "config.h"
#include "log.h"

#ifdef WINDOWS_IMPL
#include <windows.h>
#else
#include <fstream>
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

    const DbConfig dbConfig = CApplication::DatabaseConfig();   // L2：后端可切换
    std::error_code ec;
    if(dbConfig.backend == DbBackend::Sqlite)
        fs::create_directories(fs::path(dbConfig.file).parent_path(), ec);

    if(!m_db.Open(dbConfig) || !InitSchema()) {
        LINAS_ERROR("存储元数据初始化失败: %s", dbConfig.Describe().c_str());
        return false;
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
        "  quota   BIGINT"
        ");");
    // 兼容旧库：补充 quota 列（已存在时失败，忽略即可）
    m_db.Execute("ALTER TABLE volumes ADD COLUMN quota BIGINT;");
    m_db.Execute("CREATE INDEX IF NOT EXISTS idx_volumes_pool ON volumes(pool);");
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

void CStorageManager::Start() {
    if(m_interval > 0) {
        m_timer = m_app->Scheduler().Every(
            static_cast<uint64_t>(m_interval) * 1000,
            [this]() { Refresh(); });
    }
}

void CStorageManager::Stop() {
    if(m_timer != 0) {
        m_app->Scheduler().Cancel(m_timer);
        m_timer = 0;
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
                           "name,pool,path,quota")
                           + " VALUES('" + Escape(name) + "','" + Escape(poolName) + "','"
                           + Escape(volumePath.string()) + "'," + std::to_string(quota) + ");");
    if(ok)
        LINAS_INFO("已创建存储卷: %s (池 %s)", name.c_str(), poolName.c_str());
    return ok;
}

bool CStorageManager::SetQuota(const std::string& name, uint64_t quota) {
    return m_db.Execute("UPDATE volumes SET quota=" + std::to_string(quota)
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

    std::string command = "smartctl -H " + device + " 2>&1";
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

    if(output.empty() || exitCode == 127
       || output.find("not found") != std::string::npos
       || output.find("No such file") != std::string::npos) {
        info.detail = "smartctl 不可用（未安装？）";
        return info;
    }

    info.available = true;
    if(output.find("PASSED") != std::string::npos || output.find("OK") != std::string::npos)
        info.health = "PASSED";
    else if(output.find("FAILED") != std::string::npos)
        info.health = "FAILED";
    else
        info.health = "UNKNOWN";

    size_t nl = output.find('\n');
    info.detail = nl == std::string::npos ? output : output.substr(0, nl);
    return info;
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
    auto result = m_db.Query("SELECT id,name,pool,path,quota FROM volumes ORDER BY pool,name;");
    if(result == nullptr)
        return volumes;

    while(result->Next()) {
        StorageVolume volume;
        volume.id = result->GetInt(1);
        volume.name = result->GetString(2);
        volume.pool = result->GetString(3);
        volume.path = result->GetString(4);
        volume.quota = static_cast<uint64_t>(result->GetInt64(5));
        Capacity(volume.path, volume.totalBytes, volume.freeBytes);
        volume.usedBytes = DirectoryUsage(volume.path);
        volumes.push_back(std::move(volume));
    }
    return volumes;
}

LINAS_REGISTER_MODULE("storage", CStorageManager);

} // namespace linas

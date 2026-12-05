#include "storage_manager.h"

#include "priv_client.h"

#include "module_registry.h"

#include <cctype>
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
#include <sstream>
#include <sys/statvfs.h>
#include <sys/wait.h>
#endif

namespace fs = std::filesystem;

namespace linas {

namespace {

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
    m_smartInterval = static_cast<unsigned>(
        CConfig::GetInt("Storage", "smartInterval", 0));   // 秒；0 = 不周期采样
    m_smartTempWarnC = CConfig::GetInt("Storage", "smartTempWarnC", 50);
    m_smartTempCritC = CConfig::GetInt("Storage", "smartTempCritC", 60);
    m_smartMaxRealloc = CConfig::GetInt("Storage", "smartMaxReallocated", 0);

    Refresh();
    return true;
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

/*====================== 运维：RAID 状态（只读） ======================*/

namespace {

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

LINAS_REGISTER_MODULE("storage", CStorageManager);

} // namespace linas

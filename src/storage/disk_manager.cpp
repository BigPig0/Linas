#include "disk_manager.h"

#include "application.h"
#include "config.h"
#include "log.h"

#ifdef WINDOWS_IMPL
#include <windows.h>
#else
#include <fstream>
#include <sstream>
#include <sys/statvfs.h>
#endif

namespace linas {

#ifndef WINDOWS_IMPL
namespace {

// 忽略的伪文件系统类型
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

} // namespace
#endif

bool CDiskManager::Init(CApplication& app) {
    m_app = &app;
    m_interval = static_cast<unsigned>(CConfig::GetInt("Storage", "pollInterval", 30));
    Refresh();
    return true;
}

void CDiskManager::Start() {
    if(m_interval > 0) {
        m_timer = m_app->Scheduler().Every(
            static_cast<uint64_t>(m_interval) * 1000,
            [this]() { Refresh(); });
    }
}

void CDiskManager::Stop() {
    if(m_timer != 0) {
        m_app->Scheduler().Cancel(m_timer);
        m_timer = 0;
    }
}

void CDiskManager::Refresh() {
    m_disks.clear();

#ifdef WINDOWS_IMPL
    DWORD mask = GetLogicalDrives();
    for(int i = 0; i < 26; ++i) {
        if(!(mask & (1u << i)))
            continue;
        char root[4] = { static_cast<char>('A' + i), ':', '\\', '\0' };
        ULARGE_INTEGER freeBytes{}, totalBytes{};
        if(GetDiskFreeSpaceExA(root, &freeBytes, &totalBytes, nullptr)) {
            DiskInfo disk;
            disk.name = root;
            disk.mountPoint = root;
            disk.fsType = "windows";
            disk.totalBytes = totalBytes.QuadPart;
            disk.freeBytes = freeBytes.QuadPart;
            disk.removable = GetDriveTypeA(root) == DRIVE_REMOVABLE;
            m_disks.push_back(std::move(disk));
        }
    }
#else
    std::ifstream mounts("/proc/mounts");
    std::string line;
    while(std::getline(mounts, line)) {
        std::istringstream iss(line);
        std::string device, mountPoint, fsType;
        iss >> device >> mountPoint >> fsType;
        if(mountPoint.empty() || device.rfind("/dev/", 0) != 0)
            continue;
        if(IsPseudoFs(fsType))
            continue;

        struct statvfs vfs{};
        if(statvfs(mountPoint.c_str(), &vfs) != 0)
            continue;

        DiskInfo disk;
        disk.name = device;
        disk.mountPoint = mountPoint;
        disk.fsType = fsType;
        disk.totalBytes = static_cast<uint64_t>(vfs.f_blocks) * vfs.f_frsize;
        disk.freeBytes = static_cast<uint64_t>(vfs.f_bavail) * vfs.f_frsize;
        disk.removable = IsRemovable(mountPoint);
        m_disks.push_back(std::move(disk));
    }
#endif

    LINAS_INFO("存储模块采集到 %zu 个挂载点", m_disks.size());
}

} // namespace linas

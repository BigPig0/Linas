#include "local_driver.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <system_error>

namespace fs = std::filesystem;

namespace linas {

namespace {

int64_t MtimeOf(const fs::path& p) {
    std::error_code ec;
    const auto ft = fs::last_write_time(p, ec);
    if(ec)
        return 0;
    const auto sys = std::chrono::system_clock::now()
                     + (ft - fs::file_time_type::clock::now());
    return static_cast<int64_t>(std::chrono::system_clock::to_time_t(sys));
}

} // namespace

CLocalMountDriver::CLocalMountDriver(const std::string& root) {
    std::error_code ec;
    const fs::path p = fs::weakly_canonical(fs::path(root), ec);
    m_root = ec ? fs::absolute(fs::path(root)).lexically_normal().string() : p.string();
}

std::string CLocalMountDriver::FsPath(const std::string& path) const {
    if(m_root.empty())
        return std::string();
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty())
        return std::string();
    // 内部目录（.users / .linas-*）不通过本地文件夹暴露：即使文件夹根包含网盘根，
    // 也不会泄露私人空间或版本/回收站目录。
    {
        size_t begin = 0;
        while(begin <= norm.size()) {
            const size_t slash = norm.find('/', begin);
            const std::string seg = norm.substr(
                begin, slash == std::string::npos ? std::string::npos : slash - begin);
            if(seg == ".users" || seg.rfind(".linas-", 0) == 0)
                return std::string();
            if(slash == std::string::npos)
                break;
            begin = slash + 1;
        }
    }
    std::error_code ec;
    const fs::path root(m_root);
    fs::path target = norm == "/" ? root : (root / norm.substr(1));
    target = target.lexically_normal();
    const std::string rootStr = root.string();
    const std::string targetStr = target.string();
    if(targetStr.size() < rootStr.size()
       || targetStr.compare(0, rootStr.size(), rootStr) != 0
       || (targetStr.size() > rootStr.size() && targetStr[rootStr.size()] != '/'))
        return std::string();
    return targetStr;
}

void CLocalMountDriver::List(const std::string& path, ListCb cb) {
    const std::string dir = FsPath(path);
    if(dir.empty()) {
        cb(false, {}, "路径非法");
        return;
    }
    std::error_code ec;
    if(!fs::is_directory(dir, ec)) {
        cb(false, {}, "目录不存在");
        return;
    }
    std::vector<MountEntry> out;
    for(const auto& entry : fs::directory_iterator(
            dir, fs::directory_options::skip_permission_denied, ec)) {
        std::error_code itemEc;
        MountEntry e;
        e.name = entry.path().filename().string();
        if(e.name == ".users" || e.name.rfind(".linas-", 0) == 0)
            continue;                        // 内部目录不可见
        e.isDir = entry.is_directory(itemEc);
        if(!e.isDir && !entry.is_regular_file(itemEc))
            continue;
        if(!e.isDir)
            e.size = static_cast<uint64_t>(entry.file_size(itemEc));
        e.mtime = MtimeOf(entry.path());
        out.push_back(std::move(e));
    }
    std::sort(out.begin(), out.end(), [](const MountEntry& a, const MountEntry& b) {
        if(a.isDir != b.isDir)
            return a.isDir;                 // 目录在前
        return a.name < b.name;
    });
    cb(true, out, "");
}

void CLocalMountDriver::Stat(const std::string& path, StatCb cb) {
    const std::string target = FsPath(path);
    if(target.empty()) {
        cb(false, {}, "路径非法");
        return;
    }
    std::error_code ec;
    if(!fs::exists(target, ec)) {
        cb(false, {}, "不存在");
        return;
    }
    MountEntry e;
    e.name = fs::path(target).filename().string();
    e.isDir = fs::is_directory(target, ec);
    if(!e.isDir)
        e.size = static_cast<uint64_t>(fs::file_size(target, ec));
    e.mtime = MtimeOf(target);
    cb(true, e, "");
}

void CLocalMountDriver::ReadRange(const std::string& path, uint64_t offset,
                                 uint64_t length, DataCb cb) {
    const std::string target = FsPath(path);
    if(target.empty()) {
        cb(false, {}, "路径非法");
        return;
    }
    std::error_code ec;
    if(!fs::is_regular_file(target, ec)) {
        cb(false, {}, "不是文件");
        return;
    }
    std::ifstream in(target, std::ios::binary);
    if(!in) {
        cb(false, {}, "无法打开文件");
        return;
    }
    in.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if(!in) {
        cb(false, {}, "偏移超界");
        return;
    }
    std::string data(static_cast<size_t>(length), '\0');
    in.read(&data[0], static_cast<std::streamsize>(length));
    data.resize(static_cast<size_t>(in.gcount()));
    cb(true, data, "");
}

void CLocalMountDriver::Write(const std::string& path, const std::string& data, OpCb cb) {
    const std::string target = FsPath(path);
    if(target.empty()) {
        cb(false, "路径非法");
        return;
    }
    std::error_code ec;
    if(fs::is_directory(target, ec)) {
        cb(false, "目标是目录");
        return;
    }
    if(fs::path(target).has_parent_path())
        fs::create_directories(fs::path(target).parent_path(), ec);
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    if(!out) {
        cb(false, "无法写入文件");
        return;
    }
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    if(!out.good()) {
        cb(false, "写入失败");
        return;
    }
    cb(true, "");
}

void CLocalMountDriver::WriteFile(const std::string& path,
                                  const std::string& filePath, uint64_t size,
                                  OpCb cb) {
    const std::string target = FsPath(path);
    if(target.empty()) {
        cb(false, "路径非法");
        return;
    }
    std::error_code ec;
    if(fs::is_directory(target, ec)) {
        cb(false, "目标是目录");
        return;
    }
    if(fs::path(target).has_parent_path())
        fs::create_directories(fs::path(target).parent_path(), ec);
    ec.clear();
    fs::copy_file(filePath, target, fs::copy_options::overwrite_existing, ec);
    if(ec) {
        cb(false, "复制临时文件失败: " + ec.message());
        return;
    }
    (void)size;
    cb(true, "");
}

bool CLocalMountDriver::ReadToFile(const std::string& path,
                                   const std::string& filePath, ProgressCb progress,
                                   OpCb cb) {
    const std::string src = FsPath(path);
    if(src.empty()) {
        cb(false, "路径非法");
        return true;
    }
    std::error_code ec;
    fs::copy_file(src, filePath, fs::copy_options::overwrite_existing, ec);
    if(ec) {
        cb(false, "复制到临时文件失败");
        return true;
    }
    if(progress) {
        std::error_code sizeEc;
        const uint64_t size = fs::file_size(filePath, sizeEc);
        progress(sizeEc ? 0 : size, sizeEc ? 0 : size);
    }
    cb(true, "");
    return true;
}

void CLocalMountDriver::Mkdir(const std::string& path, OpCb cb) {
    const std::string target = FsPath(path);
    if(target.empty()) {
        cb(false, "路径非法");
        return;
    }
    std::error_code ec;
    if(fs::exists(target, ec)) {
        cb(false, "已存在");
        return;
    }
    if(!fs::create_directories(target, ec) || ec) {
        cb(false, "创建目录失败");
        return;
    }
    cb(true, "");
}

void CLocalMountDriver::Remove(const std::string& path, OpCb cb) {
    const std::string target = FsPath(path);
    if(target.empty() || target == m_root) {
        cb(false, "路径非法");
        return;
    }
    std::error_code ec;
    if(!fs::exists(target, ec)) {
        cb(false, "不存在");
        return;
    }
    fs::remove_all(target, ec);
    if(ec) {
        cb(false, "删除失败");
        return;
    }
    cb(true, "");
}

void CLocalMountDriver::Rename(const std::string& from, const std::string& to, OpCb cb) {
    const std::string src = FsPath(from);
    const std::string dst = FsPath(to);
    if(src.empty() || dst.empty() || src == m_root) {
        cb(false, "路径非法");
        return;
    }
    std::error_code ec;
    if(!fs::exists(src, ec)) {
        cb(false, "源不存在");
        return;
    }
    if(fs::exists(dst, ec)) {
        cb(false, "目标已存在");
        return;
    }
    if(fs::path(dst).has_parent_path())
        fs::create_directories(fs::path(dst).parent_path(), ec);
    fs::rename(src, dst, ec);
    if(ec) {
        cb(false, "重命名失败");
        return;
    }
    cb(true, "");
}

} // namespace linas

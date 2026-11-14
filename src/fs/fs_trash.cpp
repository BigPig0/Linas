#include "fs_trash.h"

#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <system_error>

#include "fs_path.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

std::string BatchTimestamp() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    char buffer[32] = {0};
    std::strftime(buffer, sizeof(buffer), "%Y%m%d-%H%M%S", &tm);
    return buffer;
}

} // namespace

std::string CFsTrash::DefaultDirName() {
    return ".linas-trash";
}

bool CFsTrash::IsBatchName(const std::string& name) {
    // YYYYmmdd-HHMMSS 或 YYYYmmdd-HHMMSS-N
    if(name.size() != 15 && name.size() < 17)
        return false;
    for(size_t i = 0; i < 15; ++i) {
        if(i == 8) {
            if(name[i] != '-')
                return false;
        } else if(name[i] < '0' || name[i] > '9') {
            return false;
        }
    }
    if(name.size() == 15)
        return true;
    if(name[15] != '-')
        return false;
    for(size_t i = 16; i < name.size(); ++i) {
        if(name[i] < '0' || name[i] > '9')
            return false;
    }
    return true;
}

bool CFsTrash::MoveToTrash(const std::string& rootAbs, const std::string& relPath,
                           const std::string& trashDirName, std::string& batchId,
                           std::string& error) {
    error.clear();
    batchId.clear();

    std::string rel;
    if(!CFsPath::NormalizeRel(relPath, rel, error))
        return false;
    if(rel.empty()) {
        error = "不能删除根目录";
        return false;
    }
    if(CFsPath::IsInternal(rel)) {
        error = "内部目录不能删除";
        return false;
    }

    std::error_code ec;
    const fs::path root = fs::path(rootAbs).lexically_normal();
    const fs::path source = (root / fs::path(rel)).lexically_normal();
    if(!CFsPath::IsSameOrChildPath(root, source) || source == root) {
        error = "路径越界";
        return false;
    }
    if(!fs::exists(source, ec)) {
        error = "路径不存在";
        return false;
    }

    const std::string dirName = trashDirName.empty() ? DefaultDirName() : trashDirName;
    if(dirName.empty() || dirName.find('/') != std::string::npos
       || dirName.find('\\') != std::string::npos) {
        error = "回收站目录名非法";
        return false;
    }
    const fs::path trashRoot = root / fs::path(dirName);
    fs::create_directories(trashRoot, ec);
    if(ec) {
        error = "创建回收站目录失败: " + ec.message();
        return false;
    }

    const std::string base = BatchTimestamp();
    fs::path batch = trashRoot / base;
    if(fs::exists(batch, ec)) {
        for(int i = 1; i < 10000; ++i) {
            const fs::path candidate = trashRoot / (base + "-" + std::to_string(i));
            if(!fs::exists(candidate, ec)) {
                batch = candidate;
                break;
            }
        }
    }
    fs::create_directories(batch, ec);
    if(ec) {
        error = "创建回收站批次失败: " + ec.message();
        return false;
    }

    // meta 记录原相对路径（共享侧 CShareTrash 的还原依赖它）
    {
        std::ofstream meta(batch / "meta", std::ios::binary | std::ios::trunc);
        meta << rel << "\n";
        if(!meta) {
            fs::remove_all(batch, ec);
            error = "写入回收站元数据失败";
            return false;
        }
    }

    const fs::path item = batch / "item";
    fs::rename(source, item, ec);
    if(ec) {
        // 跨文件系统：复制后删除
        ec.clear();
        fs::copy(source, item, fs::copy_options::recursive
                                 | fs::copy_options::copy_symlinks, ec);
        if(ec) {
            fs::remove_all(batch, ec);
            error = "移入回收站失败: " + ec.message();
            return false;
        }
        fs::remove_all(source, ec);
    }

    batchId = batch.filename().string();
    return true;
}

} // namespace linas

#include "trash.h"

#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <system_error>

#include "config.h"
#include "log.h"
#include "share.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

constexpr const char* kMetaName = "meta";
constexpr const char* kItemName = "item";

std::string Trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while(b < e && (s[b] == ' ' || s[b] == '\t'))
        ++b;
    while(e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r'
                    || s[e - 1] == '\n'))
        --e;
    return s.substr(b, e - b);
}

std::string NormalizeRel(const std::string& rel) {
    std::string out = rel;
    while(!out.empty() && out.front() == '/')
        out.erase(out.begin());
    return Trim(out);
}

/** 新批次目录名（同一秒重复时加 -N 后缀） */
std::string NewBatchName(const fs::path& root) {
    char stamp[32] = {0};
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_r(&now, &tm);
    std::strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", &tm);
    std::error_code ec;
    fs::path candidate = root / stamp;
    for(int i = 1; fs::exists(candidate, ec) && i < 1000; ++i)
        candidate = root / (std::string(stamp) + "-" + std::to_string(i));
    return candidate.filename().string();
}

/** 批次名 → 便于排序的整数（YYYYmmdd-HHMMSS[-N] → YYYYmmddHHMMSS，后缀忽略） */
int64_t BatchStamp(const std::string& name) {
    std::string digits;
    for(char c : name) {
        if(c >= '0' && c <= '9')
            digits.push_back(c);
        else if(c == '-')
            continue;
        else
            break;
    }
    return digits.empty() ? 0 : std::strtoll(digits.c_str(), nullptr, 10);
}

/** 批次名是否形如 YYYYMMDD-HHMMSS[-N]（用于拒绝伪造的批次目录） */
bool IsBatchNameImpl(const std::string& name) {
    // 8 位日期 + '-' + 6 位时间，可选 '-' + 数字后缀
    if(name.size() < 15)
        return false;
    for(size_t i = 0; i < name.size(); ++i) {
        const char c = name[i];
        if(i == 8) {
            if(c != '-')
                return false;
            continue;
        }
        if(i == 15) {
            if(c != '-')
                return false;
            continue;
        }
        if(c < '0' || c > '9')
            return false;
    }
    return true;
}

/** 读取批次 meta（原相对路径）；缺失返回空 */
std::string ReadMeta(const fs::path& batch) {
    std::ifstream in(batch / kMetaName);
    if(!in.is_open())
        return std::string();
    std::string line;
    std::getline(in, line);
    return NormalizeRel(line);
}

} // namespace

std::string CShareTrash::TrashDirName() {
    std::string name = Trim(CConfig::Get("Share", "trashDir", ".linas-trash"));
    return name.empty() ? std::string(".linas-trash") : name;
}

bool CShareTrash::Enabled() {
    return CConfig::GetBool("Share", "trash", true);
}

std::string CShareTrash::TrashRoot(const ShareDef& share) {
    return (fs::path(share.path) / TrashDirName()).string();
}

int CShareTrash::PruneOlderThan(const ShareDef& share, int days) {
    if(days <= 0 || share.path.empty())
        return 0;
    std::error_code ec;
    const fs::path root = TrashRoot(share);
    if(!fs::is_directory(root, ec))
        return 0;
    const int64_t cutoff = static_cast<int64_t>(std::time(nullptr))
                           - static_cast<int64_t>(days) * 86400;
    int removed = 0;
    std::vector<fs::path> victims;
    for(const auto& entry : fs::directory_iterator(
            root, fs::directory_options::skip_permission_denied, ec)) {
        if(ec)
            break;
        std::error_code itemEc;
        if(!entry.is_directory(itemEc))
            continue;
        const std::string name = entry.path().filename().string();
        int year = 0, mon = 0, day = 0, hour = 0, minute = 0, second = 0;
        if(std::sscanf(name.c_str(), "%4d%2d%2d-%2d%2d%2d", &year, &mon, &day, &hour,
                       &minute, &second) != 6)
            continue;                        // 非本模块命名的目录：不碰
        std::tm tm{};
        tm.tm_year = year - 1900;
        tm.tm_mon = mon - 1;
        tm.tm_mday = day;
        tm.tm_hour = hour;
        tm.tm_min = minute;
        tm.tm_sec = second;
        tm.tm_isdst = -1;
        const int64_t ts = static_cast<int64_t>(std::mktime(&tm));
        if(ts > 0 && ts < cutoff)
            victims.push_back(entry.path());
    }
    for(const auto& path : victims) {
        std::error_code rmEc;
        const auto before = fs::exists(path, rmEc);
        fs::remove_all(path, rmEc);
        if(before && !rmEc)
            removed++;
    }
    if(removed > 0)
        LINAS_INFO("回收站清理：%s 删除 %d 个过期条目（>%d 天）", share.path.c_str(), removed,
                   days);
    return removed;
}

bool CShareTrash::IsTrashRelPath(const std::string& relPath) {
    const std::string name = TrashDirName();
    if(name.empty())
        return false;
    std::string rel = relPath;
    while(!rel.empty() && rel.front() == '/')
        rel.erase(rel.begin());
    size_t pos = 0;
    while(pos <= rel.size()) {
        const size_t slash = rel.find('/', pos);
        const std::string seg = rel.substr(pos, slash == std::string::npos
                                              ? std::string::npos : slash - pos);
        if(seg == name)
            return true;
        if(slash == std::string::npos)
            break;
        pos = slash + 1;
    }
    return false;
}

bool CShareTrash::IsBatchName(const std::string& name) {
    return IsBatchNameImpl(name);
}

bool CShareTrash::IsTrashPath(const std::string& fsPath) {
    const std::string name = TrashDirName();
    const std::string needle = "/" + name + "/";
    if(fsPath.find(needle) != std::string::npos)
        return true;
    if(fsPath.size() >= name.size()
       && fsPath.compare(fsPath.size() - name.size(), name.size(), name) == 0)
        return true;
    return false;
}

bool CShareTrash::MoveToTrash(const ShareDef& share, const std::string& relPath,
                              std::string& error) {
    error.clear();
    const std::string rel = NormalizeRel(relPath);
    if(rel.empty()) {
        error = "不能删除共享根目录";
        return false;
    }
    std::error_code ec;
    const fs::path root = fs::weakly_canonical(fs::path(share.path), ec);
    if(ec) {
        error = "共享路径无效";
        return false;
    }
    const fs::path source = fs::weakly_canonical(root / rel, ec);
    if(ec || !fs::exists(source, ec)) {
        error = "源路径不存在";
        return false;
    }
    const std::string sourceStr = source.string();
    const std::string rootStr = root.string();
    if(sourceStr.size() <= rootStr.size()
       || sourceStr.compare(0, rootStr.size(), rootStr) != 0) {
        error = "路径越界";
        return false;
    }
    if(IsTrashPath(sourceStr)) {
        error = "回收站目录不能再次移入回收站";
        return false;
    }

    const fs::path trashRoot = fs::path(TrashRoot(share));
    fs::create_directories(trashRoot, ec);
    if(ec) {
        error = "无法创建回收站: " + ec.message();
        return false;
    }
    // 回收站根若是符号链接，清空/还原会作用到共享之外 —— 拒绝
    std::error_code linkEc;
    const fs::file_status st = fs::symlink_status(trashRoot, linkEc);
    if(!linkEc && fs::is_symlink(st)) {
        error = "回收站目录无效（不能是符号链接）";
        return false;
    }
    const std::string batch = NewBatchName(trashRoot);
    const fs::path batchDir = trashRoot / batch;
    fs::create_directories(batchDir, ec);
    if(ec) {
        error = "无法创建回收站批次目录: " + ec.message();
        return false;
    }

    const fs::path target = batchDir / kItemName;
    fs::rename(source, target, ec);
    if(ec) {
        std::error_code copyEc;
        fs::copy(source, target,
                 fs::copy_options::recursive | fs::copy_options::copy_symlinks
                     | fs::copy_options::overwrite_existing,
                 copyEc);
        if(copyEc) {
            error = "移入回收站失败: " + copyEc.message();
            std::error_code rmEc;
            fs::remove_all(batchDir, rmEc);
            return false;
        }
        std::error_code rmEc;
        fs::remove_all(source, rmEc);
    }

    // 记录原路径（放在 item 之外，避免与文件同名冲突）
    {
        std::ofstream meta(batchDir / kMetaName, std::ios::trunc);
        if(!meta.is_open()) {
            error = "写入回收站元数据失败";
            return false;
        }
        meta << rel << "\n";
    }
    LINAS_INFO("已移入回收站: %s -> %s", sourceStr.c_str(), batch.c_str());
    return true;
}

std::vector<TrashEntry> CShareTrash::List(const ShareDef& share, int limit) {
    std::vector<TrashEntry> out;
    if(limit <= 0 || limit > 5000)
        limit = 500;
    std::error_code ec;
    const fs::path trashRoot = fs::path(TrashRoot(share));
    if(!fs::is_directory(trashRoot, ec))
        return out;

    std::vector<fs::path> batches;
    for(const auto& entry : fs::directory_iterator(
            trashRoot, fs::directory_options::skip_permission_denied, ec)) {
        if(ec)
            break;
        if(entry.is_directory(ec))
            batches.push_back(entry.path());
    }
    std::sort(batches.begin(), batches.end(), [](const fs::path& a, const fs::path& b) {
        return a.filename().string() > b.filename().string();
    });

    for(const auto& batch : batches) {
        const std::string batchName = batch.filename().string();
        const std::string rel = ReadMeta(batch);
        const fs::path item = batch / kItemName;
        std::error_code itemEc;
        if(rel.empty() || !fs::exists(item, itemEc))
            continue;                          // 不完整批次：忽略
        TrashEntry entry;
        entry.id = batchName;
        entry.ts = BatchStamp(batchName);
        entry.relPath = rel;
        entry.isDir = fs::is_directory(item, itemEc);
        if(!entry.isDir)
            entry.size = static_cast<uint64_t>(fs::file_size(item, itemEc));
        out.push_back(std::move(entry));
        if(static_cast<int>(out.size()) >= limit)
            break;
    }
    return out;
}

bool CShareTrash::Restore(const ShareDef& share, const std::string& id, std::string& error) {
    error.clear();
    // 只接受合法批次名（杜绝 ../ 与任意目录名）
    if(id.empty() || id.find('/') != std::string::npos
       || id.find("..") != std::string::npos || !IsBatchNameImpl(id)) {
        error = "无效的回收站条目";
        return false;
    }
    std::error_code ec;
    const fs::path trashRoot = fs::path(TrashRoot(share));
    const fs::path batchDir = trashRoot / id;
    // 批次目录必须真实位于回收站根内（防止符号链接/伪造目录）
    const fs::path canonicalRoot = fs::weakly_canonical(trashRoot, ec);
    if(ec) {
        error = "回收站不存在";
        return false;
    }
    const fs::path canonicalBatch = fs::weakly_canonical(batchDir, ec);
    if(ec) {
        error = "回收站条目不存在";
        return false;
    }
    if(canonicalBatch.parent_path() != canonicalRoot) {
        error = "回收站条目无效";
        return false;
    }
    const std::string rel = ReadMeta(batchDir);
    if(rel.empty()) {
        error = "回收站条目不存在";
        return false;
    }
    const fs::path source = batchDir / kItemName;
    if(!fs::exists(source, ec)) {
        error = "回收站条目已损坏";
        return false;
    }
    // 还原目标必须在共享根内（meta 被篡改成 ../.. 时拒绝）
    const fs::path shareRoot = fs::weakly_canonical(fs::path(share.path), ec);
    if(ec) {
        error = "共享路径无效";
        return false;
    }
    const fs::path target = fs::weakly_canonical(shareRoot / rel, ec);
    if(ec) {
        error = "回收站条目已损坏";
        return false;
    }
    const std::string targetStr = target.string();
    const std::string rootStr = shareRoot.string();
    if(targetStr.size() <= rootStr.size()
       || targetStr.compare(0, rootStr.size(), rootStr) != 0
       || targetStr[rootStr.size()] != '/') {
        error = "回收站条目已损坏（原路径越界）";
        return false;
    }
    if(fs::exists(target, ec)) {
        error = "原路径已存在同名文件/目录";
        return false;
    }
    fs::create_directories(target.parent_path(), ec);
    fs::rename(source, target, ec);
    if(ec) {
        std::error_code copyEc;
        fs::copy(source, target,
                 fs::copy_options::recursive | fs::copy_options::copy_symlinks
                     | fs::copy_options::overwrite_existing,
                 copyEc);
        if(copyEc) {
            error = "还原失败: " + copyEc.message();
            return false;
        }
        std::error_code rmEc;
        fs::remove_all(source, rmEc);
    }
    std::error_code rmEc;
    fs::remove_all(batchDir, rmEc);            // 批次随还原一并清理
    LINAS_INFO("已从回收站还原: %s", target.string().c_str());
    return true;
}

bool CShareTrash::Purge(const ShareDef& share, const std::string& id, std::string& error) {
    error.clear();
    std::error_code ec;
    const fs::path trashRoot = fs::path(TrashRoot(share));
    if(!fs::exists(trashRoot, ec))
        return true;
    if(id.empty()) {
        // 回收站根是符号链接时，清空会删到共享之外 —— 拒绝
        std::error_code linkEc;
        const fs::file_status st = fs::symlink_status(trashRoot, linkEc);
    if(!linkEc && fs::is_symlink(st)) {
            error = "回收站目录无效（不能是符号链接）";
            return false;
        }
        uint64_t removed = 0;
        for(const auto& entry : fs::directory_iterator(
                trashRoot, fs::directory_options::skip_permission_denied, ec)) {
            if(ec)
                break;
            // 只清理本模块命名的批次目录，避免误删用户放在回收站里的其它内容
            std::error_code itemEc;
            if(!entry.is_directory(itemEc) || !IsBatchNameImpl(entry.path().filename().string()))
                continue;
            std::error_code rmEc;
            removed += fs::remove_all(entry.path(), rmEc);
        }
        LINAS_INFO("已清空回收站: %s（删除 %llu 项）", trashRoot.string().c_str(),
                   static_cast<unsigned long long>(removed));
        return true;
    }
    if(id.find('/') != std::string::npos || id.find("..") != std::string::npos
       || !IsBatchNameImpl(id)) {
        error = "无效的回收站条目";
        return false;
    }
    const fs::path target = trashRoot / id;
    if(!fs::exists(target, ec)) {
        error = "回收站条目不存在";
        return false;
    }
    fs::remove_all(target, ec);
    if(ec) {
        error = "删除失败: " + ec.message();
        return false;
    }
    return true;
}

} // namespace linas

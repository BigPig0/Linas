#include "backup_index.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <system_error>

namespace fs = std::filesystem;

namespace linas {

std::string CBackupIndex::IndexPath(const std::string& target) {
    return (fs::path(target) / ".linas-backup-index").string();
}

bool CBackupIndex::Load(const std::string& path, Map& out) {
    out.clear();
    std::ifstream in(path);
    if(!in.is_open())
        return false;                     // 首次执行：无清单
    std::string line;
    while(std::getline(in, line)) {
        const size_t t1 = line.find('\t');
        const size_t t2 = t1 == std::string::npos ? std::string::npos : line.find('\t', t1 + 1);
        if(t1 == std::string::npos || t2 == std::string::npos)
            continue;
        const int64_t mtime = std::strtoll(line.substr(0, t1).c_str(), nullptr, 10);
        const uint64_t size = static_cast<uint64_t>(
            std::strtoull(line.substr(t1 + 1, t2 - t1 - 1).c_str(), nullptr, 10));
        Entry entry;
        entry.mtime = mtime;
        entry.size = size;
        // 新格式在 size 与路径之间多一列 40 位十六进制摘要；没有则按旧格式解析
        const size_t t3 = line.find('\t', t2 + 1);
        size_t pathStart = t2 + 1;
        if(t3 != std::string::npos) {
            const std::string maybe = line.substr(t2 + 1, t3 - t2 - 1);
            const bool isHex = maybe.size() == 40
                && std::all_of(maybe.begin(), maybe.end(), [](unsigned char c) {
                       return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
                   });
            if(isHex) {
                entry.sha1 = maybe;
                pathStart = t3 + 1;
            }
        }
        // 键统一归一为 '/' 分隔（Windows 旧清单可能是 '\\'；清单是跨平台纯文本）
        std::string key = line.substr(pathStart);
        for(char& c : key) {
            if(c == '\\')
                c = '/';
        }
        out[std::move(key)] = entry;
    }
    return true;
}

bool CBackupIndex::Save(const std::string& path, const Map& index) {
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if(!out.is_open())
            return false;
        for(const auto& kv : index) {
            out << kv.second.mtime << "\t" << kv.second.size << "\t";
            if(!kv.second.sha1.empty())
                out << kv.second.sha1 << "\t";
            out << kv.first << "\n";
        }
        out.flush();
        if(!out.good())
            return false;
    }
    std::error_code ec;
    fs::rename(tmp, path, ec);
    if(ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

namespace {

bool IsSha1Hex(const std::string& text) {
    if(text.size() != 40)
        return false;
    return std::all_of(text.begin(), text.end(), [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

} // namespace

std::string CBackupBlockIndex::IndexPath(const std::string& target) {
    return (fs::path(target) / ".linas-backup-blocks").string();
}

bool CBackupBlockIndex::Load(const std::string& path, uint32_t& blockSize, Map& out) {
    out.clear();
    std::ifstream in(path);
    if(!in.is_open())
        return false;
    std::string line;
    if(!std::getline(in, line))
        return false;
    const size_t h1 = line.find('\t');
    const size_t h2 = h1 == std::string::npos ? std::string::npos : line.find('\t', h1 + 1);
    if(h1 == std::string::npos || h2 == std::string::npos
       || line.substr(0, h1) != "#linas-backup-blocks"
       || line.substr(h1 + 1, h2 - h1 - 1) != "1")
        return false;
    unsigned long parsed = 0;
    try {
        size_t used = 0;
        parsed = std::stoul(line.substr(h2 + 1), &used);
        if(used != line.size() - h2 - 1)
            return false;
    } catch(...) {
        return false;
    }
    if(parsed == 0 || parsed > (1UL << 30))
        return false;
    blockSize = static_cast<uint32_t>(parsed);

    // 防御损坏/恶意清单导致超大内存分配；4MiB 一块时 1000 万块约 40PB。
    constexpr uint64_t kMaxBlocksPerFile = 10ULL * 1000ULL * 1000ULL;
    while(std::getline(in, line)) {
        if(line.empty())
            continue;
        const size_t tab = line.find('\t');
        if(tab == std::string::npos)
            continue;
        uint64_t count = 0;
        try {
            size_t used = 0;
            count = std::stoull(line.substr(0, tab), &used);
            // 每块至少占 40 字节摘要 + 1 个 tab；限制上限避免损坏清单触发大分配
            if(used != tab || count > kMaxBlocksPerFile
               || count > line.size() / 41 + 1)
                continue;
        } catch(...) {
            continue;
        }
        size_t pos = tab + 1;
        Hashes hashes;
        hashes.reserve(static_cast<size_t>(count));
        bool valid = true;
        for(uint64_t i = 0; i < count; ++i) {
            const size_t next = line.find('\t', pos);
            if(next == std::string::npos) {
                valid = false;
                break;
            }
            const std::string digest = line.substr(pos, next - pos);
            if(!IsSha1Hex(digest)) {
                valid = false;
                break;
            }
            hashes.push_back(digest);
            pos = next + 1;
        }
        if(!valid)
            continue;
        const std::string rel = line.substr(pos);
        if(rel.empty())
            continue;
        // 键统一归一为 '/' 分隔（与 .linas-backup-index 一致）
        std::string key = rel;
        for(char& c : key) {
            if(c == '\\')
                c = '/';
        }
        out[std::move(key)] = std::move(hashes);
    }
    return true;
}

bool CBackupBlockIndex::Save(const std::string& path, uint32_t blockSize, const Map& index) {
    if(blockSize == 0)
        return false;
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if(!out.is_open())
            return false;
        out << "#linas-backup-blocks\t1\t" << blockSize << "\n";
        for(const auto& kv : index) {
            out << kv.second.size();
            for(const auto& digest : kv.second)
                out << "\t" << digest;
            out << "\t" << kv.first << "\n";
        }
        out.flush();
        if(!out.good())
            return false;
    }
    std::error_code ec;
    fs::rename(tmp, path, ec);
    if(ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

std::vector<std::string> CBackupIndex::SourceRoots(const std::string& source) {
    std::vector<std::string> out;
    std::string cur;
    auto flush = [&out, &cur]() {
        const size_t b = cur.find_first_not_of(" \t\r\n");
        const size_t e = cur.find_last_not_of(" \t\r\n");
        if(b != std::string::npos)
            out.push_back(cur.substr(b, e - b + 1));
        cur.clear();
    };
    for(char c : source) {
        if(c == ',' || c == ';')
            flush();
        else
            cur += c;
    }
    flush();
    return out;
}

bool CBackupIndex::NeedCopy(bool destExists, const Entry* previous, int64_t mtime,
                           uint64_t size) {
    if(!destExists || previous == nullptr)
        return true;
    return previous->mtime != mtime || previous->size != size;
}

} // namespace linas

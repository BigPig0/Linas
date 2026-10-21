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
        out[line.substr(pathStart)] = entry;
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

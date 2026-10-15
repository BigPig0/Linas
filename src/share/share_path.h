#pragma once

#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

namespace linas {

/**
 * 归一化共享虚拟路径：合并 base 与 param，解析 "." 与 ".."，
 * 结果始终以 '/' 开头且不会越出根目录（".." 最多回退到 "/"）。
 */
inline std::string NormalizeVPath(const std::string& base, const std::string& param) {
    std::string combined;
    if(param.empty())
        combined = base;
    else if(param.front() == '/')
        combined = param;
    else
        combined = (base == "/") ? ("/" + param) : (base + "/" + param);

    std::vector<std::string> parts;
    std::stringstream ss(combined);
    std::string seg;
    while(std::getline(ss, seg, '/')) {
        if(seg.empty() || seg == ".")
            continue;
        if(seg == "..") {
            if(!parts.empty())
                parts.pop_back();
            continue;
        }
        parts.push_back(seg);
    }

    std::string out = "/";
    for(size_t i = 0; i < parts.size(); ++i) {
        out += parts[i];
        if(i + 1 < parts.size())
            out += '/';
    }
    return out;
}

/** 由共享根目录与虚拟路径得到实际文件系统路径（已确保不越出根）。 */
inline std::filesystem::path ToFsPath(const std::string& root, const std::string& vpath) {
    std::string normalized = NormalizeVPath("/", vpath);
    return std::filesystem::path(root) / normalized.substr(1);
}

} // namespace linas

#pragma once

#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

#include "trash.h"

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

/**
 * 虚拟路径是否指向回收站目录（文件协议须隐藏/拒绝：回收站只由回收站 API 管理）。
 * 判定按路径分段精确比较，避免 "a.linas-trash" 之类误伤。
 */
inline bool IsTrashVPath(const std::string& vpath) {
    const std::string name = CShareTrash::TrashDirName();
    if(name.empty())
        return false;
    const std::string normalized = NormalizeVPath("/", vpath);
    std::stringstream ss(normalized);
    std::string seg;
    while(std::getline(ss, seg, '/')) {
        if(seg == name)
            return true;
    }
    return false;
}

/** 由共享根目录与虚拟路径得到实际文件系统路径（已确保不越出根）。 */
inline std::filesystem::path ToFsPath(const std::string& root, const std::string& vpath) {
    std::string normalized = NormalizeVPath("/", vpath);
    return std::filesystem::path(root) / normalized.substr(1);
}

} // namespace linas

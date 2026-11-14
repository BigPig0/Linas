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

/**
 * 虚拟路径是否包含内部目录/内部文件分量。
 *
 * 内部项只供协议内部与系统使用，文件页/搜索/协议列目录都应隐藏并拒绝直接访问：
 *   * `.users`                   私人空间容器（@private 内部使用）
 *   * `.linas-*`                 写入暂存 `.linas-tmp`、版本 `.linas-versions`、
 *                                分块上传 `.linas-uploads`、离线下载 `.linas-downloads`、
 *                                上传/复制暂存 `.linas-part-*`、回收站 `.linas-trash`
 */
inline bool IsInternalVPath(const std::string& vpath) {
    const std::string normalized = NormalizeVPath("/", vpath);
    std::stringstream ss(normalized);
    std::string seg;
    while(std::getline(ss, seg, '/')) {
        if(seg == ".users" || seg.rfind(".linas-", 0) == 0)
            return true;
    }
    return false;
}

/**
 * 私有空间目录（<根>/.users）不得经共享协议（FTP/WebDAV/SFTP/SMB）访问：
 * 私人文件/私有相册只通过网盘/相册 API（@private、图库授权）暴露。
 */
inline bool IsPrivateDirVPath(const std::string& vpath) {
    const std::string normalized = NormalizeVPath("/", vpath);
    std::stringstream ss(normalized);
    std::string seg;
    while(std::getline(ss, seg, '/')) {
        if(seg == ".users")
            return true;
    }
    return false;
}

/** 由共享根目录与虚拟路径得到实际文件系统路径（已确保不越出根）。 */
inline std::filesystem::path ToFsPath(const std::string& root, const std::string& vpath) {
    std::string normalized = NormalizeVPath("/", vpath);
    return std::filesystem::path(root) / normalized.substr(1);
}

/**
 * a 是否等于 b 或位于其下（按路径分量比较，避免 /a 匹配 /ab）。
 */
inline bool IsSameOrChildPath(const std::filesystem::path& parent,
                              const std::filesystem::path& child) {
    auto ip = parent.begin();
    auto ic = child.begin();
    for(; ip != parent.end(); ++ip, ++ic) {
        if(ic == child.end() || *ip != *ic)
            return false;
    }
    return true;
}

/**
 * 解析符号链接后 path 是否仍在 root 内。
 *
 * 多协议（FTP/WebDAV）统一用它阻断共享内软链把读写带到共享外；无法解析
 * （悬空/权限等）一律拒绝，避免因解析失败而放行。
 */
inline bool IsPathWithinRoot(const std::string& root, const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::path r = std::filesystem::weakly_canonical(std::filesystem::path(root), ec);
    if(ec || r.empty())
        return false;
    ec.clear();
    std::filesystem::path p = std::filesystem::weakly_canonical(path, ec);
    if(ec)
        return false;
    return IsSameOrChildPath(r.lexically_normal(), p.lexically_normal());
}

/** 写路径安全检查：父目录真实路径在根内，目标本身不是符号链接（含悬空链接）。 */
inline bool IsSafeWritePath(const std::string& root, const std::filesystem::path& path) {
    std::error_code ec;
    if(std::filesystem::is_symlink(path, ec))
        return false;
    return IsPathWithinRoot(root, path.parent_path());
}

} // namespace linas

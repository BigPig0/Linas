#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace linas {

/**
 * 离线下载的目标位置（doc/download_design.md §6）。
 *
 * key 取值：
 *   "@private"       当前用户网盘 <网盘根>/.users/<用户名>
 *   "share:<名称>"   [Share.<名称>] 定义的共享目录
 *   "mount:<id>"     管理员登记的本地文件夹（storage_mounts, driver=local）
 *
 * 白名单里可写 "mount:*" 表示当前用户可写的全部本地文件夹。
 */
struct DownloadRoot {
    std::string key;
    std::string label;
    std::string path;       // 绝对/可解析的文件系统目录
    bool        writable = false;
};

/** 共享写权限快照：由 CShareManager 或其他来源提供，避免本模块重复 ACL 逻辑。 */
struct ShareRoot {
    std::string name;
    std::string path;
    bool        writable = false;
};

/** 本地文件夹快照（storage_mounts, driver=local），已按当前用户过滤。 */
struct MountRoot {
    int         id = 0;
    std::string name;
    std::string path;
    bool        writable = false;
};

/** 解析 [Download] roots（逗号分隔、去空白、去重，保留管理员写的顺序）。 */
std::vector<std::string> ParseRootWhitelist(const std::string& text);

/** 用户名是否可作为目录名（与文件 API 的私人空间规则一致）。 */
bool IsSafeUserName(const std::string& name);

/** 相对路径是否触碰内部目录（.users 与 .linas-* 均为保留名）。 */
bool IsInternalRelPath(const std::string& relPath);

/**
 * 按白名单构建当前用户可用的目标位置列表。
 * @param filesRoot      [Files] root
 * @param filesWritable  [Files] writable
 * @param username       当前用户（@private 用）
 * @param whitelist      ParseRootWhitelist 的结果
 * @param shares         白名单中 share:<名称> 的解析结果（缺失的共享被忽略）
 * @param mounts         当前用户可见的本地文件夹（mount:* 与 mount:<id> 用）
 */
std::vector<DownloadRoot> BuildRoots(const std::string& filesRoot, bool filesWritable,
                                     const std::string& username,
                                     const std::vector<std::string>& whitelist,
                                     const std::vector<ShareRoot>& shares,
                                     const std::vector<MountRoot>& mounts = {});

/**
 * 把目标根内的相对路径解析为绝对路径。
 * 拒绝：绝对路径、`..` 越界、反斜杠、内部目录（.users / .linas-*）、
 * 以及经符号链接逃逸出根的路径。
 */
bool ResolveRelative(const DownloadRoot& root, const std::string& relPath,
                     std::filesystem::path& target, std::string& error);

/** 暂存目录：<根>/.linas-downloads/<task-id>。 */
std::filesystem::path StagingDir(const std::string& rootPath, int64_t taskId);

/** 清洗任务/文件名：去掉非法字符与控制字符，长度 ≤200 字节，空名回退。 */
std::string SanitizeName(const std::string& name, int64_t taskId);

/** 目标已存在时追加 " (2)"、" (3)"…；不存在则原样返回。 */
std::filesystem::path UniqueTarget(const std::filesystem::path& desired);

} // namespace linas

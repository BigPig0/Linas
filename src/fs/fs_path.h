#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

namespace linas {

/**
 * 文件根与路径工具（CFsPath）。
 *
 * 约定（与 `doc/cloud_drive_design.md` 一致）：
 *   * 根键：`@private`（当前用户私人空间）、`@public`（公共空间）、`share:<名称>`；
 *   * 根内路径一律用**相对路径**：正斜杠分隔、无前导 `/`、无 `.`/`..` 分量；
 *   * 内部目录（`.linas-*`）与 `.users` 不出现在文件页/搜索/协议列表，也不允许经
 *     普通文件接口读写；
 *   * 数据库唯一键不使用长 `rel_path`（MySQL 索引长度限制），改用
 *     `SHA1(root|owner|rel_path)` 的十六进制 `path_hash`，`rel_path` 只做展示。
 */
class CFsPath {
public:
    /** 相对路径最大字节数（含分隔符）。 */
    static constexpr size_t kMaxRelBytes = 4096;
    /** 单个文件/目录名最大字节数（Linux NAME_MAX）。 */
    static constexpr size_t kMaxNameBytes = 255;

    /**
     * 解析根键。
     * @param text    输入（可带前后空白）
     * @param rootKey 输出规范化根键（@private/@public/share:<名称>）
     * @param owner   @private 为输入中的用户名（原值），其它根为空
     */
    static bool ParseRoot(const std::string& text, std::string& rootKey,
                          std::string& owner, std::string& error);

    /** 用户名是否可安全用作目录名（[A-Za-z0-9_.-]，非 . / ..）。 */
    static bool IsValidOwner(const std::string& owner);

    /**
     * 归一化根内相对路径。
     *
     * 空串与 `.` 归一到空串（表示根目录）；`//` 折叠；`..` 只能回退到根，
     * 再往上一律报错。拒绝反斜杠、NUL、控制字符与超长分量。
     */
    static bool NormalizeRel(const std::string& input, std::string& out, std::string& error);

    /**
     * 拼接根绝对路径与相对路径，并做**词法**越界检查（不解析符号链接）。
     * 符号链接逃逸由 IsPathWithinRoot / IsSafeWritePath 在访问前拦截。
     */
    static bool Join(const std::string& rootAbs, const std::string& rel,
                     std::filesystem::path& out, std::string& error);

    /** 相对路径是否命中内部目录/内部文件（任一分量为 `.users` 或 `.linas-*`）。 */
    static bool IsInternal(const std::string& rel);

    /** 单个名字是否为内部目录/内部文件（`.users`、`.linas-*`）。 */
    static bool IsInternalName(const std::string& name);

    /** 数据库路径键：SHA1(root|owner|rel) 的 40 位小写十六进制。 */
    static std::string PathHash(const std::string& root, const std::string& owner,
                                const std::string& rel);

    /** 父目录相对路径（根目录的父为空）。 */
    static std::string ParentOf(const std::string& rel);

    /** 路径最后一段名字（根目录为空）。 */
    static std::string NameOf(const std::string& rel);

    /** 按分量比较：a 是否等于 b 或位于其下（避免 /a 匹配 /ab）。 */
    static bool IsSameOrChildPath(const std::filesystem::path& parent,
                                  const std::filesystem::path& child);

    /** 解析符号链接后，path 是否仍在 rootAbs 内（无法解析一律拒绝）。 */
    static bool IsPathWithinRoot(const std::string& rootAbs,
                                 const std::filesystem::path& path);

    /** 写路径安全检查：父目录真实路径在根内，目标本身不是符号链接（含悬空链接）。 */
    static bool IsSafeWritePath(const std::string& rootAbs,
                                const std::filesystem::path& path);

    /** 文件系统 inode 标识（`dev:ino`，供改名识别；Windows 返回空）。 */
    static std::string InodeOf(const std::filesystem::path& path);

    /** 按 `/` 切分相对路径（忽略空分量）。 */
    static std::vector<std::string> Split(const std::string& rel);

    /** 去除首尾空白。 */
    static std::string Trim(const std::string& text);
};

} // namespace linas

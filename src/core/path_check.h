#pragma once

/**
 * @file path_check.h
 * @brief 本地文件系统路径比较助手（跨平台：兼容 Windows 的 '\\' 分隔符）。
 *
 * 以往多处用 `target[root.size()] == '/'` 判断“是否在目录内”，在 Windows 上
 * `std::filesystem::path::string()` 用反斜杠，导致合法路径被误判为越界。
 */

#include <string>

namespace linas {

/** 是否为路径分隔符（'/' 或 Windows 的 '\\'） */
inline bool IsPathSeparator(char c) {
    return c == '/' || c == '\\';
}

/**
 * target 是否位于 base 之内（等于 base 也算）。
 * base / target 必须是同一平台的本地路径字符串。
 */
inline bool PathIsUnder(const std::string& base, const std::string& target) {
    if(target.size() < base.size()) return false;
    if(target.compare(0, base.size(), base) != 0) return false;
    return target.size() == base.size() || IsPathSeparator(target[base.size()]);
}

} // namespace linas

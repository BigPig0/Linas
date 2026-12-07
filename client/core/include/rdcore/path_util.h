#pragma once

/**
 * @file path_util.h
 * @brief UTF-8 路径工具（Windows 走宽字符，避免 ANSI 代码页丢字符）。
 *
 * 客户端内部统一 UTF-8；Windows 上 std::fopen / std::filesystem 的窄字符接口
 * 按 ANSI 代码页（如 936）解释，遇到中文路径会失败。这里统一转换。
 */

#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace lrd {

#ifdef _WIN32
/** UTF-8 → UTF-16（失败返回空串） */
inline std::wstring PathToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(),
                                        static_cast<int>(utf8.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()),
                          w.data(), n);
    return w;
}
#endif

/** 以 UTF-8 路径打开文件；失败返回 nullptr */
inline std::FILE* OpenFileUtf8(const std::string& path, const char* mode) {
#ifdef _WIN32
    const std::wstring wpath = PathToWide(path);
    const std::wstring wmode = PathToWide(mode);
    if (wpath.empty() || wmode.empty()) return nullptr;
    return ::_wfopen(wpath.c_str(), wmode.c_str());
#else
    return std::fopen(path.c_str(), mode);
#endif
}

/** UTF-8 路径 → std::filesystem::path（Windows 用宽字符构造） */
inline std::filesystem::path FsPath(const std::string& utf8) {
#ifdef _WIN32
    return std::filesystem::path(PathToWide(utf8));
#else
    return std::filesystem::path(utf8);
#endif
}

/** 递归创建目录（已存在视为成功）；返回是否可用 */
inline bool MakeDirsUtf8(const std::string& utf8, std::error_code* ecOut = nullptr) {
    std::error_code ec;
    const bool created = std::filesystem::create_directories(FsPath(utf8), ec);
    if (ecOut) *ecOut = ec;
    return created || !ec;
}

/** 路径是否存在 */
inline bool PathExistsUtf8(const std::string& utf8) {
    std::error_code ec;
    return std::filesystem::exists(FsPath(utf8), ec);
}

/** 取路径最后一段（同时接受 / 与 \） */
inline std::string BaseNameUtf8(const std::string& path) {
    const size_t pos = path.find_last_of("/\\");
    return pos == std::string::npos ? path : path.substr(pos + 1);
}

} // namespace lrd

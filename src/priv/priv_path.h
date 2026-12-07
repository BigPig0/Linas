#pragma once
/**
 * 特权助手 IPC 路径归一化。
 *
 * POSIX 使用 unix domain socket 文件路径（如 /run/linas/priv.sock）；
 * Windows 的 libuv 使用命名管道，路径必须是 \\.\pipe\<name>。
 * 配置里沿用的 /run/... 路径在 Windows 上统一映射到固定管道名。
 */
#include <string>

namespace linas {

inline std::string NormalizePrivSocketPath(const std::string& path) {
#if defined(_WIN32)
    if(path.rfind("\\\\", 0) == 0 || path.rfind("//./pipe/", 0) == 0)
        return path;
    return "\\\\.\\pipe\\linas-priv";
#else
    return path;
#endif
}

} // namespace linas

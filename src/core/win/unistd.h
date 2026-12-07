#pragma once
/**
 * Windows 下的 <unistd.h> 最小替身（Linas 服务端移植用）。
 * 只声明跨平台代码实际用到的少量 POSIX 接口。
 */
#if !defined(_WIN32)
#error "本文件仅用于 Windows"
#endif

#include <io.h>
#include <process.h>
#include <direct.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <fcntl.h>

#include <windows.h>

#include "../win_compat.h"

#ifndef STDIN_FILENO
#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#endif

#ifndef F_OK
#define F_OK 0
#define X_OK 1
#define W_OK 2
#define R_OK 4
#endif

#ifndef access
#define access _access
#endif
#ifndef unlink
#define unlink _unlink
#endif
#ifndef rmdir
#define rmdir _rmdir
#endif
#ifndef getcwd
#define getcwd _getcwd
#endif

inline unsigned int sleep(unsigned int seconds) {
    ::Sleep(seconds * 1000);
    return 0;
}
inline int usleep(unsigned int usec) {
    ::Sleep((usec + 999) / 1000);
    return 0;
}

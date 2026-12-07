#pragma once
/**
 * Linas Windows 兼容层（通过 /FI 强制包含到所有 C++ 编译单元）。
 *
 * 提供 POSIX 常见时间/字符串函数的最小实现，避免在每个源文件里写 #ifdef：
 *   localtime_r / gmtime_r / timegm / strptime / strcasecmp / strncasecmp / getpid
 */
#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>

#if !defined(_SSIZE_T_DEFINED) && !defined(_SSIZE_T_)
typedef intptr_t ssize_t;
#define _SSIZE_T_DEFINED
#endif
#if !defined(_GID_T_DEFINED) && !defined(_UID_T_DEFINED)
typedef int uid_t;
typedef int gid_t;
#define _UID_T_DEFINED
#define _GID_T_DEFINED
#endif

inline struct tm* linas_localtime_r(const std::time_t* t, struct tm* out) {
    return localtime_s(out, t) == 0 ? out : nullptr;
}
inline struct tm* linas_gmtime_r(const std::time_t* t, struct tm* out) {
    return gmtime_s(out, t) == 0 ? out : nullptr;
}

#define localtime_r linas_localtime_r
#define gmtime_r linas_gmtime_r

#ifndef strcasecmp
#define strcasecmp _stricmp
#endif
#ifndef strncasecmp
#define strncasecmp _strnicmp
#endif
#ifndef getpid
#define getpid _getpid
#endif
inline uid_t geteuid() { return 0; }
inline uid_t getuid() { return 0; }
inline gid_t getegid() { return 0; }
inline gid_t getgid() { return 0; }
inline int chown(const char*, uid_t, gid_t) { return 0; }
#ifndef popen
#define popen _popen
#endif
#ifndef pclose
#define pclose _pclose
#endif
#ifndef WIFEXITED
#define WIFEXITED(status) ((status) >= 0)
#define WEXITSTATUS(status) (status)
#define WIFSIGNALED(status) 0
#define WTERMSIG(status) 0
#endif

// utilc 在 Windows 上提供了 timegm 的 C 实现（见 utilc_api.h）
extern "C" std::time_t timegm(struct tm* tm);

inline int linas_setenv(const char* name, const char* value, int overwrite) {
    if (!overwrite && std::getenv(name) != nullptr) return 0;
    return _putenv_s(name, value ? value : "");
}
#define setenv linas_setenv
#ifndef unsetenv
inline int linas_unsetenv(const char* name) { return _putenv_s(name, ""); }
#define unsetenv linas_unsetenv
#endif

namespace linas_win {

inline const char* MonthName(int idx) {
    static const char* kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    return (idx >= 0 && idx < 12) ? kMonths[idx] : nullptr;
}

inline int MonthIndex(const char* s) {
    if (!s) return -1;
    for (int i = 0; i < 12; ++i) {
        if (_strnicmp(s, MonthName(i), 3) == 0) return i;
    }
    return -1;
}

inline bool ParseNumber(const char*& p, int& out) {
    while (*p == ' ' || *p == '\t') ++p;
    if (!std::isdigit(static_cast<unsigned char>(*p))) return false;
    int v = 0;
    while (std::isdigit(static_cast<unsigned char>(*p))) {
        v = v * 10 + (*p - '0');
        ++p;
    }
    out = v;
    return true;
}

/** 支持 %Y %m %d %H %M %S %b %a 与字面量；足够解析 WebDAV/S3/ISO8601 时间。 */
inline char* strptime(const char* input, const char* fmt, struct tm* tm) {
    if (!input || !fmt || !tm) return nullptr;
    const char* p = input;
    const char* f = fmt;
    tm->tm_isdst = -1;
    while (*f) {
        if (*f != '%') {
            if (*p != *f) return nullptr;
            ++p;
            ++f;
            continue;
        }
        ++f;
        int v = 0;
        switch (*f) {
            case 'Y':
                if (!ParseNumber(p, v)) return nullptr;
                tm->tm_year = v - 1900;
                break;
            case 'm':
                if (!ParseNumber(p, v)) return nullptr;
                tm->tm_mon = v - 1;
                break;
            case 'd':
                if (!ParseNumber(p, v)) return nullptr;
                tm->tm_mday = v;
                break;
            case 'H':
                if (!ParseNumber(p, v)) return nullptr;
                tm->tm_hour = v;
                break;
            case 'M':
                if (!ParseNumber(p, v)) return nullptr;
                tm->tm_min = v;
                break;
            case 'S':
                if (!ParseNumber(p, v)) return nullptr;
                tm->tm_sec = v;
                break;
            case 'b': {
                const int m = MonthIndex(p);
                if (m < 0) return nullptr;
                tm->tm_mon = m;
                p += 3;
                break;
            }
            case 'a':
                while (*p && std::isalpha(static_cast<unsigned char>(*p))) ++p;
                break;
            case '%':
                if (*p != '%') return nullptr;
                ++p;
                break;
            default:
                return nullptr;
        }
        ++f;
    }
    return const_cast<char*>(p);
}

} // namespace linas_win

#define strptime linas_win::strptime

/**
 * 控制台输出统一为 UTF-8。
 *
 * Linas 的源码/日志都是 UTF-8；Windows 控制台默认代码页（如 936）会把 UTF-8
 * 字节显示成乱码。这里把控制台输出代码页切到 UTF-8。
 * 日志由 uvlogplus 输出：控制台走 WriteConsoleW、重定向走原始 UTF-8，不受影响。
 */
inline void linas_win_init_console() {
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
}

#else

inline void linas_win_init_console() {}

#endif // _WIN32

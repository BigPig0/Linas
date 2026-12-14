#pragma once

#include <cstdarg>
#include <cstdio>
#include <ctime>

#ifdef __ANDROID__
#include <android/log.h>
#endif

namespace lrd {

/** 线程安全 localtime（Windows: localtime_s，POSIX: localtime_r） */
inline void LocalTime(const std::time_t* t, std::tm* out) {
#ifdef _WIN32
    localtime_s(out, t);
#else
    localtime_r(t, out);
#endif
}

enum class LogLevel { Debug, Info, Warn, Error };

inline void Log(LogLevel lv, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
#ifdef __ANDROID__
    // 桌面端写 stderr；Android 上 stderr 不进 logcat，统一走 liblog（tag=linasrd）
    static const int kPrio[] = {ANDROID_LOG_DEBUG, ANDROID_LOG_INFO,
                                ANDROID_LOG_WARN, ANDROID_LOG_ERROR};
    __android_log_vprint(kPrio[static_cast<int>(lv)], "linasrd", fmt, ap);
#else
    const char* tag = lv == LogLevel::Debug   ? "D"
                      : lv == LogLevel::Info  ? "I"
                      : lv == LogLevel::Warn  ? "W"
                                              : "E";
    std::time_t t = std::time(nullptr);
    std::tm tmBuf{};
    LocalTime(&t, &tmBuf);
    char ts[16];
    std::strftime(ts, sizeof(ts), "%H:%M:%S", &tmBuf);
    std::fprintf(stderr, "%s %s [client] ", ts, tag);
    std::vfprintf(stderr, fmt, ap);
    std::fputc('\n', stderr);
#endif
    va_end(ap);
}

} // namespace lrd

#define LRDI(...) ::lrd::Log(::lrd::LogLevel::Debug, __VA_ARGS__)
#define LRI(...) ::lrd::Log(::lrd::LogLevel::Info, __VA_ARGS__)
#define LRW(...) ::lrd::Log(::lrd::LogLevel::Warn, __VA_ARGS__)
#define LRE(...) ::lrd::Log(::lrd::LogLevel::Error, __VA_ARGS__)

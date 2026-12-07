#pragma once

#include <cstdarg>
#include <cstdio>
#include <ctime>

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
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(stderr, fmt, ap);
    va_end(ap);
    std::fputc('\n', stderr);
}

} // namespace lrd

#define LRDI(...) ::lrd::Log(::lrd::LogLevel::Debug, __VA_ARGS__)
#define LRI(...) ::lrd::Log(::lrd::LogLevel::Info, __VA_ARGS__)
#define LRW(...) ::lrd::Log(::lrd::LogLevel::Warn, __VA_ARGS__)
#define LRE(...) ::lrd::Log(::lrd::LogLevel::Error, __VA_ARGS__)

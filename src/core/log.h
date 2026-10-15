#pragma once

#include <string>

#include "uvlogplus.h"

namespace linas {

/**
 * 全局日志门面：统一管理 uvLogPlus CLog 的生命周期。
 *
 * 使用方式：
 *   CLogger::Init("./conf/uvlogplus.properties");
 *   LINAS_INFO("media", "scan start: %s", path.c_str());
 */
class CLogger {
public:
    /** 依据配置文件初始化日志系统；configFile 为空时使用 uvLogPlus 默认搜索。 */
    static bool Init(const std::string& configFile);

    /** 关闭并释放日志系统。 */
    static void Shutdown();

    /** 获取指定名称的 logger（默认 "root"）。 */
    static uvLogPlus::Logger Get(const std::string& name = "root");

    /** 获取 root logger，供日志宏使用。 */
    static uvLogPlus::Logger Root();
};

} // namespace linas

#define LINAS_TRACE(fmt, ...) linas::CLogger::Root().Trace(__FILE__, __LINE__, __FUNCTION__, fmt __VA_OPT__(,) __VA_ARGS__)
#define LINAS_DEBUG(fmt, ...) linas::CLogger::Root().Debug(__FILE__, __LINE__, __FUNCTION__, fmt __VA_OPT__(,) __VA_ARGS__)
#define LINAS_INFO(fmt, ...)  linas::CLogger::Root().Info(__FILE__, __LINE__, __FUNCTION__, fmt __VA_OPT__(,) __VA_ARGS__)
#define LINAS_WARN(fmt, ...)  linas::CLogger::Root().Warn(__FILE__, __LINE__, __FUNCTION__, fmt __VA_OPT__(,) __VA_ARGS__)
#define LINAS_ERROR(fmt, ...) linas::CLogger::Root().Error(__FILE__, __LINE__, __FUNCTION__, fmt __VA_OPT__(,) __VA_ARGS__)
#define LINAS_FATAL(fmt, ...) linas::CLogger::Root().Fatal(__FILE__, __LINE__, __FUNCTION__, fmt __VA_OPT__(,) __VA_ARGS__)

#pragma once

#include <string>

namespace linas {

/**
 * 配置访问门面：对 util::Settings 的薄封装。
 *
 * 配置文件为 INI 格式（[Section] / key=value / ';' 注释），
 * 各功能模块读取自己的 section。
 */
class CConfig {
public:
    /** 加载配置文件。 */
    static bool Load(const std::string& file);

    static std::string Get(const std::string& section, const std::string& key,
                           const std::string& defaultValue = "");
    static int GetInt(const std::string& section, const std::string& key, int defaultValue = 0);
    static bool GetBool(const std::string& section, const std::string& key, bool defaultValue = false);
};

} // namespace linas

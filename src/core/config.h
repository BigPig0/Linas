#pragma once

#include <map>
#include <string>
#include <vector>

#include "config_writer.h"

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
    /** 当前配置文件路径（未加载时为空） */
    static const std::string& File();
    /** 重新读取当前配置文件（热重载用；替换进程内的配置快照） */
    static bool Reload();

    static std::string Get(const std::string& section, const std::string& key,
                           const std::string& defaultValue = "");
    static int GetInt(const std::string& section, const std::string& key, int defaultValue = 0);
    static bool GetBool(const std::string& section, const std::string& key, bool defaultValue = false);

    /** 启动时把数据库里的运行时设置作为覆盖层（优先于配置文件） */
    static void LoadOverrides(
        const std::map<std::string, std::map<std::string, std::string>>& values);
    /** Web 设置页保存：写入数据库并更新覆盖层（不修改部署配置文件） */
    static bool SetRuntimeValues(const std::vector<CConfigWriter::SectionValues>& values,
                                 std::string& error);
    /** 清空覆盖层（测试/诊断用） */
    static void ClearOverrides();
};

} // namespace linas

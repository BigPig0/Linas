#pragma once

#include "config_writer.h"
#include "database.h"

#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace linas {

/**
 * 运行时设置存储（数据库 app_settings 表）。
 *
 * 部署配置（数据库连接、静态目录等）仍在配置文件里；
 * 管理员在 Web「设置」页修改的项写这里，启动时作为 CConfig 的覆盖层。
 */
class CSettingsStore {
public:
    static CSettingsStore& Instance();

    bool Open(const DbConfig& config);
    bool EnsureTable(std::string& error);
    bool IsEmpty(bool& empty, std::string& error);
    bool LoadAll(std::map<std::string, std::map<std::string, std::string>>& out,
                 std::string& error);
    /** 首次启动：把旧配置文件里可运维的键迁移进数据库（已有数据则跳过） */
    bool MigrateFromFile(const std::string& file, std::string& error);
    bool SetMany(const std::vector<CConfigWriter::SectionValues>& values,
                 std::string& error);
    /**
     * 共享定义以配置文件为准：删除 app_settings 里的 Share.<name> 覆盖段
     * 和 Share.shares 列表，避免旧的数据库覆盖层盖掉共享保存结果。
     */
    bool RemoveShareOverrides(std::string& error);

private:
    CSettingsStore() = default;
    CSettingsStore(const CSettingsStore&) = delete;
    CSettingsStore& operator=(const CSettingsStore&) = delete;

    CDatabase m_db;
    std::mutex m_mutex;
    bool m_ready = false;
};

} // namespace linas

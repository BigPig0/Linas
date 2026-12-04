#include "settings_store.h"

#include <ctime>
#include <fstream>

#include "log.h"

namespace linas {

namespace {

std::string Trim(const std::string& value) {
    size_t begin = 0;
    size_t end = value.size();
    while(begin < end && (value[begin] == ' ' || value[begin] == '\t'
                          || value[begin] == '\r' || value[begin] == '\n'))
        ++begin;
    while(end > begin && (value[end - 1] == ' ' || value[end - 1] == '\t'
                          || value[end - 1] == '\r' || value[end - 1] == '\n'))
        --end;
    return value.substr(begin, end - begin);
}

std::string Escape(const std::string& value) {
    std::string out;
    out.reserve(value.size() + 8);
    for(char c : value) {
        if(c == '\'')
            out.push_back('\'');
        out.push_back(c);
    }
    return out;
}

bool IsDeploymentKey(const std::string& section, const std::string& key) {
    if(section == "Database")
        return true;                       // 连接信息必须来自部署配置
    if(section == "Core" && key == "modules")
        return true;
    if(section == "Web" && key == "staticDir")
        return true;
    return false;
}

} // namespace

CSettingsStore& CSettingsStore::Instance() {
    static CSettingsStore store;
    return store;
}

bool CSettingsStore::Open(const DbConfig& config) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_ready = m_db.Open(config);
    return m_ready;
}

bool CSettingsStore::EnsureTable(std::string& error) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if(!m_ready) {
        error = "数据库未连接";
        return false;
    }
    if(!m_db.Execute(
           "CREATE TABLE IF NOT EXISTS app_settings ("
           "  section VARCHAR(64) NOT NULL,"
           "  skey    VARCHAR(128) NOT NULL,"
           "  value   TEXT,"
           "  updated_at BIGINT DEFAULT 0,"
           "  PRIMARY KEY(section, skey));")) {
        error = "创建 app_settings 表失败";
        return false;
    }
    return true;
}

bool CSettingsStore::IsEmpty(bool& empty, std::string& error) {
    std::lock_guard<std::mutex> lock(m_mutex);
    empty = true;
    auto result = m_db.Query("SELECT COUNT(*) FROM app_settings;");
    if(result == nullptr || !result->Next()) {
        error = "读取 app_settings 失败";
        return false;
    }
    empty = result->GetInt64(1) == 0;
    return true;
}

bool CSettingsStore::LoadAll(
    std::map<std::string, std::map<std::string, std::string>>& out, std::string& error) {
    std::lock_guard<std::mutex> lock(m_mutex);
    out.clear();
    auto result = m_db.Query("SELECT section,skey,value FROM app_settings;");
    if(result == nullptr) {
        error = "读取 app_settings 失败";
        return false;
    }
    while(result->Next())
        out[result->GetString(1)][result->GetString(2)] = result->GetString(3);
    return true;
}

bool CSettingsStore::MigrateFromFile(const std::string& file, std::string& error) {
    std::ifstream in(file);
    if(!in.is_open()) {
        error = "打开配置文件失败: " + file;
        return false;
    }
    struct Item {
        std::string section;
        std::string key;
        std::string value;
    };
    std::vector<Item> items;
    std::string line;
    std::string section;
    while(std::getline(in, line)) {
        const std::string text = Trim(line);
        if(text.empty() || text[0] == ';' || text[0] == '#')
            continue;
        if(text.front() == '[' && text.back() == ']') {
            section = Trim(text.substr(1, text.size() - 2));
            continue;
        }
        const size_t eq = text.find('=');
        if(eq == std::string::npos || section.empty())
            continue;
        const std::string key = Trim(text.substr(0, eq));
        const std::string value = Trim(text.substr(eq + 1));
        if(key.empty() || IsDeploymentKey(section, key))
            continue;
        items.push_back({section, key, value});
    }
    if(items.empty())
        return true;

    std::lock_guard<std::mutex> lock(m_mutex);
    if(!m_ready) {
        error = "数据库未连接";
        return false;
    }
    m_db.Execute("BEGIN;");
    const long long now = static_cast<long long>(std::time(nullptr));
    for(const auto& item : items) {
        const std::string sql =
            "REPLACE INTO app_settings(section,skey,value,updated_at) VALUES('"
            + Escape(item.section) + "','" + Escape(item.key) + "','"
            + Escape(item.value) + "'," + std::to_string(now) + ");";
        if(!m_db.Execute(sql)) {
            m_db.Execute("ROLLBACK;");
            error = "迁移配置到数据库失败: [" + item.section + "] " + item.key;
            return false;
        }
    }
    if(!m_db.Execute("COMMIT;")) {
        error = "提交配置迁移失败";
        return false;
    }
    LINAS_INFO("配置迁移完成：%zu 项写入 app_settings", items.size());
    return true;
}

bool CSettingsStore::SetMany(const std::vector<CConfigWriter::SectionValues>& values,
                             std::string& error) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if(!m_ready) {
        error = "数据库未连接";
        return false;
    }
    m_db.Execute("BEGIN;");
    const long long now = static_cast<long long>(std::time(nullptr));
    for(const auto& section : values) {
        for(const auto& kv : section.second) {
            if(IsDeploymentKey(section.first, kv.first)) {
                error = "部署配置项不能在 Web 中修改: [" + section.first + "] "
                        + kv.first;
                m_db.Execute("ROLLBACK;");
                return false;
            }
            const std::string sql =
                "REPLACE INTO app_settings(section,skey,value,updated_at) VALUES('"
                + Escape(section.first) + "','" + Escape(kv.first) + "','"
                + Escape(kv.second) + "'," + std::to_string(now) + ");";
            if(!m_db.Execute(sql)) {
                m_db.Execute("ROLLBACK;");
                error = "写入设置失败: [" + section.first + "] " + kv.first;
                return false;
            }
        }
    }
    if(!m_db.Execute("COMMIT;")) {
        error = "提交设置失败";
        return false;
    }
    return true;
}


bool CSettingsStore::RemoveShareOverrides(std::string& error) {
    error.clear();
    std::lock_guard<std::mutex> lock(m_mutex);
    if(!m_ready) {
        error = "数据库未连接";
        return false;
    }
    if(!m_db.Execute("DELETE FROM app_settings WHERE section LIKE 'Share.%';")) {
        error = "清理共享覆盖段失败";
        return false;
    }
    if(!m_db.Execute("DELETE FROM app_settings WHERE section='Share' AND skey='shares';")) {
        error = "清理共享列表覆盖失败";
        return false;
    }
    return true;
}

} // namespace linas

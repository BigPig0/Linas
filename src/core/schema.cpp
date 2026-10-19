#include "schema.h"

#include <ctime>

#include "log.h"
#include "sql.h"

namespace linas {

namespace {

std::string Escape(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for(char c : value) {
        if(c == '\'')
            out += "''";
        else
            out.push_back(c);
    }
    return out;
}

} // namespace

bool CSchema::EnsureTable(CDatabase& db) {
    return db.Execute("CREATE TABLE IF NOT EXISTS schema_version ("
                      "  module     VARCHAR(64) PRIMARY KEY,"
                      "  version    INTEGER,"
                      "  applied_at BIGINT"
                      ");");
}

int CSchema::Current(CDatabase& db, const std::string& module) {
    auto r = db.Query("SELECT version FROM schema_version WHERE module='"
                      + Escape(module) + "';");
    if(r == nullptr || !r->Next())
        return 0;
    return r->GetInt(1);
}

bool CSchema::Set(CDatabase& db, const std::string& module, int version) {
    EnsureTable(db);
    const std::string now = std::to_string(static_cast<int64_t>(std::time(nullptr)));
    return db.Execute(
        SqlDialect(db.Backend()).ReplacePrefix("schema_version", "module,version,applied_at")
        + " VALUES('" + Escape(module) + "'," + std::to_string(version) + "," + now + ");");
}

bool CSchema::Migrate(CDatabase& db, const std::string& module,
                      const std::vector<Step>& steps, std::string& error) {
    error.clear();
    if(!EnsureTable(db)) {
        error = "创建 schema_version 表失败";
        return false;
    }
    const int current = Current(db, module);
    if(current >= static_cast<int>(steps.size()))
        return true;                                   // 已是最新
    for(int i = current; i < static_cast<int>(steps.size()); ++i) {
        if(!steps[static_cast<size_t>(i)](db)) {
            error = "迁移步骤失败: " + module + " v" + std::to_string(i + 1);
            LINAS_ERROR("%s（版本保持 %d，可修复后重试）", error.c_str(), i);
            return false;
        }
        if(!Set(db, module, i + 1)) {
            error = "记录 schema 版本失败: " + module;
            return false;
        }
        LINAS_INFO("schema 迁移: %s -> v%d", module.c_str(), i + 1);
    }
    return true;
}

std::vector<std::pair<std::string, int>> CSchema::All(CDatabase& db) {
    std::vector<std::pair<std::string, int>> out;
    EnsureTable(db);
    auto r = db.Query("SELECT module,version FROM schema_version ORDER BY module;");
    if(r == nullptr)
        return out;
    while(r->Next())
        out.emplace_back(r->GetString(1), r->GetInt(2));
    return out;
}

} // namespace linas

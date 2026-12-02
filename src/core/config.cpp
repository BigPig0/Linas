#include "config.h"

#include <cstdlib>
#include <mutex>
#include <shared_mutex>
#include <utility>

#include "settings_store.h"
#include "util_settings.h"

namespace linas {

namespace {
std::string g_file;   // 当前配置文件路径
std::map<std::string, std::map<std::string, std::string>> g_overrides;
std::shared_mutex g_overridesMutex;
} // namespace

bool CConfig::Load(const std::string& file) {
    // 切换到另一个配置文件时必须先清缓存：util::Settings 是惰性读取并带进程内缓存，
    // 否则会读到上一个文件的旧值（测试里换配置、以及将来支持多配置时都会踩到）。
    if(file != g_file)
        util::Settings::clearCache();
    const bool ok = util::Settings::loadFromProfile(file);
    if(ok)
        g_file = file;
    return ok;
}

const std::string& CConfig::File() {
    return g_file;
}

bool CConfig::Reload() {
    if(g_file.empty())
        return false;
    // util::Settings 是「带进程内缓存」的惰性读取：必须先清缓存，
    // 否则文件变更后读到的仍是旧值。
    util::Settings::clearCache();
    return Load(g_file);
}

std::string CConfig::Get(const std::string& section, const std::string& key,
                         const std::string& defaultValue) {
    // 数据库连接本身必须来自部署配置，不能被运行时覆盖层改写
    if(section != "Database") {
        std::shared_lock<std::shared_mutex> lock(g_overridesMutex);
        auto s = g_overrides.find(section);
        if(s != g_overrides.end()) {
            auto k = s->second.find(key);
            if(k != s->second.end())
                return k->second;
        }
    }
    return util::Settings::getValue(section, key, defaultValue);
}

int CConfig::GetInt(const std::string& section, const std::string& key, int defaultValue) {
    const std::string v = Get(section, key, std::to_string(defaultValue));
    if(v.empty())
        return defaultValue;
    char* end = nullptr;
    const long value = std::strtol(v.c_str(), &end, 10);
    if(end == v.c_str())
        return defaultValue;
    return static_cast<int>(value);
}

void CConfig::LoadOverrides(
    const std::map<std::string, std::map<std::string, std::string>>& values) {
    std::unique_lock<std::shared_mutex> lock(g_overridesMutex);
    g_overrides = values;
}

void CConfig::ClearOverrides() {
    std::unique_lock<std::shared_mutex> lock(g_overridesMutex);
    g_overrides.clear();
}

bool CConfig::SetRuntimeValues(const std::vector<CConfigWriter::SectionValues>& values,
                               std::string& error) {
    if(!CSettingsStore::Instance().SetMany(values, error))
        return false;
    std::unique_lock<std::shared_mutex> lock(g_overridesMutex);
    for(const auto& section : values) {
        auto& target = g_overrides[section.first];
        for(const auto& kv : section.second)
            target[kv.first] = kv.second;
    }
    return true;
}

bool CConfig::GetBool(const std::string& section, const std::string& key, bool defaultValue) {
    const std::string v = Get(section, key, defaultValue ? "true" : "false");
    return v == "1" || v == "true" || v == "yes" || v == "on";
}

} // namespace linas

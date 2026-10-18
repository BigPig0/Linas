#include "config.h"

#include "util_settings.h"

namespace linas {

namespace {
std::string g_file;   // 当前配置文件路径
} // namespace

bool CConfig::Load(const std::string& file) {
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
    return util::Settings::getValue(section, key, defaultValue);
}

int CConfig::GetInt(const std::string& section, const std::string& key, int defaultValue) {
    return util::Settings::getValue(section, key, defaultValue);
}

bool CConfig::GetBool(const std::string& section, const std::string& key, bool defaultValue) {
    std::string v = util::Settings::getValue(section, key,
                                             defaultValue ? "true" : "false");
    return v == "1" || v == "true" || v == "yes" || v == "on";
}

} // namespace linas

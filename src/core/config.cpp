#include "config.h"

#include "util_settings.h"

namespace linas {

bool CConfig::Load(const std::string& file) {
    return util::Settings::loadFromProfile(file);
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

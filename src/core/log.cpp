#include "log.h"

namespace linas {

static uvLogPlus::CLog* g_log = nullptr;

bool CLogger::Init(const std::string& configFile) {
    if(g_log != nullptr)
        return true;

    g_log = configFile.empty() ? uvLogPlus::CLog::Create(false)
                               : uvLogPlus::CLog::Create(configFile, false);
    if(g_log == nullptr)
        return false;

    uvLogPlus::LogManager::SetDefault(g_log);
    return true;
}

void CLogger::Shutdown() {
    if(g_log == nullptr)
        return;
    uvLogPlus::LogManager::SetDefault(nullptr);
    delete g_log;
    g_log = nullptr;
}

uvLogPlus::Logger CLogger::Get(const std::string& name) {
    return uvLogPlus::LogManager::GetLogger(name);
}

uvLogPlus::Logger CLogger::Root() {
    return uvLogPlus::LogManager::GetLogger("root");
}

const char* Version() {
    return "0.1.0";
}

} // namespace linas

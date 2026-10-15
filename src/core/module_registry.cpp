#include "module_registry.h"

namespace linas {

CModuleRegistry& CModuleRegistry::Instance() {
    static CModuleRegistry registry;
    return registry;
}

void CModuleRegistry::Register(const std::string& name, Factory factory) {
    for(auto& item : m_factories) {
        if(item.first == name) {
            item.second = std::move(factory);
            return;
        }
    }
    m_factories.emplace_back(name, std::move(factory));
}

std::unique_ptr<IModule> CModuleRegistry::Create(const std::string& name) {
    for(auto& item : m_factories) {
        if(item.first == name)
            return item.second();
    }
    return nullptr;
}

std::vector<std::string> CModuleRegistry::Names() {
    std::vector<std::string> names;
    for(auto& item : m_factories)
        names.push_back(item.first);
    return names;
}

} // namespace linas

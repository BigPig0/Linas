#pragma once

#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "module.h"

namespace linas {

/**
 * 模块注册表：各功能模块在静态初始化时自注册工厂，应用可按名字创建。
 *
 * 使用 LINAS_REGISTER_MODULE("name", CType) 注册；应用通过
 * CApplication::AddModulesFromConfig() 依据配置选择要启用的模块。
 *
 * 注意：因为注册发生在静态库的静态初始化阶段，链接方需要整档链接
 * 模块库（apps/CMakeLists.txt 已用 --whole-archive 处理）。
 */
class CModuleRegistry {
public:
    using Factory = std::function<std::unique_ptr<IModule>()>;

    static CModuleRegistry& Instance();

    void Register(const std::string& name, Factory factory);
    std::unique_ptr<IModule> Create(const std::string& name);
    std::vector<std::string> Names();

private:
    std::vector<std::pair<std::string, Factory>> m_factories;
};

} // namespace linas

#define LINAS_REGISTER_MODULE(Name, Type)                                                   \
    namespace {                                                                             \
        const bool g_linas_module_reg_##Type =                                              \
            (::linas::CModuleRegistry::Instance().Register(                                 \
                 Name, []() { return std::unique_ptr<::linas::IModule>(new Type()); }),     \
             true);                                                                          \
    }

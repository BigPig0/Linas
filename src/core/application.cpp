#include "application.h"
#include "event_bus.h"
#include "memctrl.h"
#include "notify.h"

#include <cctype>
#include <fstream>
#include <sstream>
#include <utility>
#include <vector>

#include "config.h"
#include "log.h"
#include "module_registry.h"
#include "settings_store.h"
#include "version.h"

namespace linas {

CApplication::CApplication(std::string name) : m_name(std::move(name)) {}

DbConfig CApplication::DatabaseConfig() {
    DbConfig config;
    const std::string backend = CConfig::Get("Database", "backend", "sqlite");
    config.file = CConfig::Get("Database", "file", "./data/linas.db");
    config.host = CConfig::Get("Database", "host", "127.0.0.1");
    config.port = CConfig::GetInt("Database", "port", 3306);
    config.dbname = CConfig::Get("Database", "dbname", "linas");
    config.user = CConfig::Get("Database", "user", "");
    config.password = CConfig::Get("Database", "password", "");
    if(backend == "mysql" || backend == "mariadb")
        config.backend = DbBackend::MySql;
    else
        config.backend = DbBackend::Sqlite;
    return config;
}

CApplication::~CApplication() {
    CNotifier::Instance().Shutdown();
    ShutdownLoop();
    CLogger::Shutdown();
}

bool CApplication::Init(const std::string& configFile, const std::string& logConfigFile,
                        bool enableNotifier) {
    if(!CLogger::Init(logConfigFile)) {
        // 日志系统初始化失败不阻止启动，但要在控制台给出提示。
        fprintf(stderr, "Linas: 日志初始化失败\n");
    }
    m_logFile = ParseLogFilePath(logConfigFile);

    if(!configFile.empty()) {
        if(!CConfig::Load(configFile)) {
            LINAS_ERROR("加载配置文件失败: %s", configFile.c_str());
            return false;
        }
        m_configLoaded = true;

        // 运行时设置以数据库为准（部署配置仍在文件里）。
        // 首次启动 app_settings 为空时，把旧配置文件中的可运维项迁移进来。
        std::string settingsError;
        auto& store = CSettingsStore::Instance();
        if(store.Open(DatabaseConfig())) {
            if(!store.EnsureTable(settingsError)) {
                LINAS_WARN("初始化运行时设置失败：%s", settingsError.c_str());
            } else {
                bool empty = false;
                if(!store.IsEmpty(empty, settingsError)) {
                    LINAS_WARN("读取运行时设置失败：%s", settingsError.c_str());
                } else {
                    if(empty && !store.MigrateFromFile(configFile, settingsError))
                        LINAS_WARN("迁移运行时设置失败：%s", settingsError.c_str());
                    std::map<std::string, std::map<std::string, std::string>> values;
                    if(store.LoadAll(values, settingsError))
                        CConfig::LoadOverrides(values);
                    else
                        LINAS_WARN("加载运行时设置失败：%s", settingsError.c_str());
                }
            }
        } else {
            LINAS_WARN("数据库不可用，运行时设置回退到配置文件");
        }
    }

    return InitLoop(enableNotifier);
}

/* 从日志配置（uvlogplus properties）里解析滚动日志文件路径：
 *   appender.<name>.type     = RollingFile | File
 *   appender.<name>.fileName = ./log/linas.log
 * 仅做行扫描（不把日志配置读进业务配置——CConfig 是全局单例）。 */
std::string CApplication::ParseLogFilePath(const std::string& logConfigFile) {
    if(logConfigFile.empty())
        return std::string();
    std::ifstream in(logConfigFile);
    if(!in.is_open())
        return std::string();

    auto trim = [](std::string v) {
        while(!v.empty() && std::isspace(static_cast<unsigned char>(v.front())))
            v.erase(v.begin());
        while(!v.empty() && std::isspace(static_cast<unsigned char>(v.back())))
            v.pop_back();
        return v;
    };

    std::string line, currentAppender, result;
    while(std::getline(in, line)) {
        const size_t hash = line.find_first_of("#;");
        if(hash != std::string::npos)
            line = line.substr(0, hash);
        const size_t eq = line.find('=');
        if(eq == std::string::npos)
            continue;
        const std::string key = trim(line.substr(0, eq));
        const std::string val = trim(line.substr(eq + 1));
        const std::string prefix = "appender.";
        if(key.rfind(prefix, 0) != 0)
            continue;
        const size_t dot = key.find('.', prefix.size());
        if(dot == std::string::npos)
            continue;
        const std::string name = key.substr(prefix.size(), dot - prefix.size());
        const std::string prop = key.substr(dot + 1);
        if(prop == "type" && (val == "RollingFile" || val == "File"))
            currentAppender = name;
        else if(prop == "fileName" && name == currentAppender && !val.empty()) {
            result = val;                 // 取第一个文件类 appender 的日志文件
            break;
        }
    }
    return result;
}

bool CApplication::InitLoop(bool enableNotifier) {
    // libuv 的工作线程池默认只有 4 个线程，而扫描/缩略图/海报/备份/转封装共用它；
    // 可用 [Core] threadPoolSize 调整（不覆盖外部已设的 UV_THREADPOOL_SIZE）。
    const int poolSize = m_configLoaded ? CConfig::GetInt("Core", "threadPoolSize", 8) : 8;
    if(poolSize > 0)
        setenv("UV_THREADPOOL_SIZE", std::to_string(poolSize).c_str(), 0);

    // 内存占用控制（受限设备/路由器）：任务期允许增长（任务事件活跃则跳过
    // 归还），任务结束/空闲时把分配器空闲页交还内核。跨平台语义见 memctrl.h
    //（glibc 每线程 arena 是根因；Windows/musl/macOS 无此问题，调用为空操作）。
    //   [Core] mallocArenaMax   0=自动（默认，glibc 取 min(4,CPU核数)；其它平台=不限制）
    //                           >0=固定上限（仅 glibc 有意义）
    //   [Core] trimIntervalSec  空闲检查周期（默认 15 秒；0 = 关闭归还）
    //   [Core] trimQuietSec     静默阈值（默认 30 秒）：最近 N 秒内无任务事件
    //                           才归还；任务事件 = media./video./backup./download.
    //                           前缀话题（fs.change 等高频话题不计入）
    const unsigned arenaMax =
        memctrl::EffectiveArenaMax(m_configLoaded ? CConfig::GetInt("Core", "mallocArenaMax", 0) : 0);
    memctrl::Configure(arenaMax);

    if(uv_loop_init(&m_loop) != 0) {
        LINAS_FATAL("初始化事件循环失败");
        return false;
    }
    m_loopReady = true;

    m_scheduler = std::make_unique<CScheduler>(&m_loop);
    const int trimSec = m_configLoaded ? CConfig::GetInt("Core", "trimIntervalSec", 15) : 15;
    if(trimSec > 0 && memctrl::TrimSupported()) {
        const int quietSec = m_configLoaded ? CConfig::GetInt("Core", "trimQuietSec", 30) : 30;
        m_scheduler->Every(static_cast<uint64_t>(trimSec) * 1000, [this, quietSec]() {
            const long long last = m_lastTaskEvent.load(std::memory_order_relaxed);
            const long long now = std::time(nullptr);
            // 空闲（无任务事件，或静默已超阈值）→ 归还空闲页；任务期跳过以允许增长
            if(quietSec <= 0 || last == 0 || now - last >= quietSec)
                memctrl::Trim();
        });
    }

    m_net = uvNetPlus::CNet::Create(&m_loop);

    m_sigInt.data = this;
    uv_signal_init(&m_loop, &m_sigInt);
    uv_signal_start(&m_sigInt, OnSignal, SIGINT);

    m_sigTerm.data = this;
    uv_signal_init(&m_loop, &m_sigTerm);
    uv_signal_start(&m_sigTerm, OnSignal, SIGTERM);

    // 通知（备份失败/存储降级）：需在事件循环创建之后配置。
    // 特权助手不读配置、不碰数据库，因此跳过。
    if(enableNotifier)
        CNotifier::Instance().Configure(*this);

    LINAS_INFO("Linas %s v%s 初始化完成", m_name.c_str(), Version());
    return true;
}

void CApplication::AddModule(std::unique_ptr<IModule> module) {
    if(module != nullptr)
        m_modules.push_back(std::move(module));
}

void CApplication::AddModulesFromConfig(const std::string& defaultList) {
    AddModules(CConfig::Get("Core", "modules", defaultList));
}

void CApplication::AddModules(const std::string& list) {
    std::stringstream ss(list);
    std::string name;
    while(std::getline(ss, name, ',')) {
        while(!name.empty() && (name.front() == ' ' || name.front() == '\t'))
            name.erase(name.begin());
        while(!name.empty() && (name.back() == ' ' || name.back() == '\t'))
            name.pop_back();
        if(name.empty())
            continue;

        auto module = CModuleRegistry::Instance().Create(name);
        if(module != nullptr) {
            AddModule(std::move(module));
        } else {
            LINAS_WARN("未注册的模块: %s", name.c_str());
        }
    }
}

std::vector<std::string> CApplication::ModuleNames() const {
    std::vector<std::string> names;
    for(const auto& module : m_modules)
        names.push_back(module->Name());
    return names;
}

IModule* CApplication::FindModule(const std::string& name) {
    for(auto& module : m_modules) {
        if(name == module->Name())
            return module.get();
    }
    return nullptr;
}

CScheduler& CApplication::Scheduler() {
    return *m_scheduler;
}

int CApplication::Run() {
    for(auto& module : m_modules) {
        if(!module->Init(*this)) {
            LINAS_FATAL("模块初始化失败: %s", module->Name());
            return 1;
        }
        LINAS_INFO("模块已初始化: %s", module->Name());
    }

    for(auto& module : m_modules)
        module->Start();

    m_running = true;
    LINAS_INFO("%s 启动完成，进入事件循环", m_name.c_str());
    uv_run(&m_loop, UV_RUN_DEFAULT);
    m_running = false;

    for(auto it = m_modules.rbegin(); it != m_modules.rend(); ++it)
        (*it)->Stop();
    LINAS_INFO("%s 已停止", m_name.c_str());
    return 0;
}

void CApplication::Stop() {
    if(m_running)
        uv_stop(&m_loop);
}

void CApplication::OnSignal(uv_signal_t* handle, int signum) {
    CApplication* app = static_cast<CApplication*>(handle->data);
    LINAS_INFO("收到信号 %d，准备退出", signum);
    if(app != nullptr)
        app->Stop();
}

void CApplication::ShutdownLoop() {
    if(!m_loopReady)
        return;

    m_modules.clear();
    m_scheduler.reset();

    if(m_net) {
        m_net->Close();
        m_net.reset();
    }

    // 关闭信号与残留句柄，并等待 close 回调执行完毕。
    uv_signal_stop(&m_sigInt);
    uv_close(reinterpret_cast<uv_handle_t*>(&m_sigInt), nullptr);
    uv_signal_stop(&m_sigTerm);
    uv_close(reinterpret_cast<uv_handle_t*>(&m_sigTerm), nullptr);
    for(int i = 0; i < 50; ++i) {
        if(uv_run(&m_loop, UV_RUN_NOWAIT) == 0)
            break;
    }

    uv_loop_close(&m_loop);
    m_loopReady = false;
}

} // namespace linas

#pragma once

#include <atomic>
#include <ctime>
#include <memory>
#include <string>
#include <vector>

#include "uv.h"
#include "uvnetplus.h"

#include "database.h"
#include "module.h"
#include "scheduler.h"
#include "version.h"

namespace linas {

/**
 * 应用（守护进程）运行框架。
 *
 * 负责：初始化日志与配置、创建事件循环、创建网络环境（uvNetPlus）、
 * 按顺序驱动各功能模块的生命周期，并处理退出信号。
 *
 * 每个可执行程序（linas-media / linas-storage / ...）只挑选自己需要的
 * 模块注册进来即可。
 */
class CApplication {
public:
    explicit CApplication(std::string name);
    ~CApplication();

    CApplication(const CApplication&) = delete;
    CApplication& operator=(const CApplication&) = delete;

    /**
     * 读取 `[Database]` 配置（L2：后端可切换）：
     *   backend=sqlite|mysql（默认 sqlite）
     *   file=./data/linas.db                 （sqlite）
     *   host/port/user/password/dbname       （mysql，dbname 默认 linas）
     * 各模块用同一份配置各自打开连接。
     */
    static DbConfig DatabaseConfig();

    /** 从日志配置解析滚动日志文件路径（Init 时调用） */
    static std::string ParseLogFilePath(const std::string& logConfigFile);

    /**
     * 初始化：日志、配置文件、事件循环、网络环境。
     * @param configFile     业务配置文件（INI），为空则跳过（linas-privd 不读配置）
     * @param logConfigFile  日志配置文件，为空则使用 uvLogPlus 默认搜索
     * @param enableNotifier 是否配置通知（webhook/SMTP + 历史库）；
     *                       特权助手等无数据库进程传 false
     */
    bool Init(const std::string& configFile, const std::string& logConfigFile,
              bool enableNotifier = true);

    /** 注册功能模块（转移所有权）。 */
    void AddModule(std::unique_ptr<IModule> module);

    /**
     * 依据配置创建并注册模块：读取 [Core] modules（逗号分隔），
     * 缺失时使用 defaultList。模块需已通过 LINAS_REGISTER_MODULE 注册。
     */
    void AddModulesFromConfig(const std::string& defaultList);
    /** 按显式列表创建并注册模块（忽略 [Core] modules）。 */
    void AddModules(const std::string& list);

    /** 运行直至收到退出信号或调用 Stop()。返回进程退出码。 */
    int Run();

    /** 请求退出。可从任意线程调用。 */
    void Stop();

    const std::string& Name() const { return m_name; }
    /** 日志文件路径（从日志配置的 RollingFile fileName 解析；空 = 未配置） */
    const std::string& LogFilePath() const { return m_logFile; }
    uv_loop_t*         Loop() { return &m_loop; }
    uvNetPlus::CNet*   Net() { return m_net.get(); }
    CScheduler&        Scheduler();
    IModule*           FindModule(const std::string& name);
    std::vector<std::string> ModuleNames() const;

private:
    bool InitLoop(bool enableNotifier);
    void ShutdownLoop();
    static void OnSignal(uv_signal_t* handle, int signum);

    std::string                              m_name;
    std::string                              m_logFile;   // 从日志配置解析出的滚动日志文件
    /** 最近一次任务事件的时间戳（UTC 秒）。EventBus 回调可能在发布者线程，
     *  只做原子写；trim 判定在事件循环线程读取。见 InitLoop 内存控制。 */
    std::atomic<long long>                   m_lastTaskEvent{0};
    uv_loop_t                                m_loop{};
    bool                                     m_loopReady = false;
    bool                                     m_configLoaded = false;
    std::unique_ptr<CScheduler>              m_scheduler;
    std::shared_ptr<uvNetPlus::CNet>         m_net;
    std::vector<std::unique_ptr<IModule>>    m_modules;
    uv_signal_t                              m_sigInt{};
    uv_signal_t                              m_sigTerm{};
    bool                                     m_running = false;
};

} // namespace linas

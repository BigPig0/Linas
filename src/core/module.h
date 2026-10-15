#pragma once

namespace linas {

class CApplication;

/**
 * 功能模块生命周期接口。
 *
 * 每个 NAS 功能（媒体库、存储、共享、认证、元数据、Web API、备份……）
 * 都实现为一个模块，由 CApplication 按顺序初始化、启动、停止。
 *
 * 生命周期：Init（读取配置、准备资源）→ Start（启动服务/定时器）→ Stop（释放）。
 */
class IModule {
public:
    virtual ~IModule() = default;

    /** 模块名称，用于日志与展示。 */
    virtual const char* Name() const = 0;

    /** 初始化；返回 false 表示初始化失败，应用将拒绝启动。 */
    virtual bool Init(CApplication& app) = 0;

    /** 启动模块（此时事件循环尚未运行，只做注册/启动动作）。 */
    virtual void Start() {}

    /** 停止模块（事件循环已结束）。 */
    virtual void Stop() {}
};

} // namespace linas

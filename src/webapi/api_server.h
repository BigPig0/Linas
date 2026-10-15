#pragma once

#include <chrono>
#include <memory>
#include <string>

#include "i_http.h"
#include "metadata.h"
#include "module.h"

namespace linas {

class CApplication;

/**
 * Web API 模块：基于 uvNetPlus HTTP 服务端的 REST 接口。
 *
 * 提供的接口（GET）：
 *   /api/health              健康检查
 *   /api/disks               磁盘列表
 *   /api/media?limit=&offset= 媒体列表
 *   /api/users               用户列表
 *
 * 各接口依赖的模块（storage/media/auth）若未注册，则返回空数据。
 *
 * 配置（linas.conf）：
 *   [Web]      host = 0.0.0.0
 *   [Web]      port = 8080
 *   [Database] file = ./data/linas.db
 */
class CApiServer : public IModule {
public:
    const char* Name() const override { return "webapi"; }

    bool Init(CApplication& app) override;
    void Start() override;
    void Stop() override;

private:
    void Handle(uvNetPlus::Http::CHttpServer& server,
                uvNetPlus::Http::CHttpMsg& msg,
                uvNetPlus::Http::CHttpResponse& response);

    CApplication*                                m_app = nullptr;
    std::shared_ptr<uvNetPlus::Http::CHttpServer> m_server;
    CMetadataStore                               m_store;
    std::string                                  m_host = "0.0.0.0";
    int                                          m_port = 8080;
    std::chrono::steady_clock::time_point        m_started;
};

} // namespace linas

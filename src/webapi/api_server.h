#pragma once

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "auth_manager.h"
#include "backup_manager.h"
#include "share_manager.h"
#include "i_http.h"
#include "i_ws.h"
#include "metadata.h"
#include "module.h"

namespace linas {

class CApplication;

/**
 * Web API 模块：基于 uvNetPlus HTTP 服务端的 REST 接口。
 *
 * 公开接口：
 *   GET  /api/health              健康检查
 *   POST /api/login               登录（返回会话令牌）
 *   POST /api/logout              注销
 * 受保护接口（默认需要 Authorization: Bearer <token>）：
 *   GET  /api/disks               磁盘列表
 *   GET  /api/media?limit=&offset= 媒体列表
 *   GET  /api/users               用户列表
 *
 * 鉴权中间件：除公开接口外，未通过令牌校验的请求一律返回 401。
 *
 * 配置（linas.conf）：
 *   [Web]      host         = 0.0.0.0
 *   [Web]      port         = 8080
 *   [Web]      authRequired = true
 *   [Web]      sessionTtl   = 86400
 *   [Database] file         = ./data/linas.db
 */
class CApiServer : public IModule {
public:
    const char* Name() const override { return "webapi"; }

    bool Init(CApplication& app) override;
    void Start() override;
    void Stop() override;

private:
    void Handle(uvNetPlus::Http::CHttpMsg& msg,
                uvNetPlus::Http::CHttpResponse& response);
    void HandleLogin(uvNetPlus::Http::CHttpMsg& msg,
                     uvNetPlus::Http::CHttpResponse& response);
    void HandleLogout(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                      uvNetPlus::Http::CHttpResponse& response);
    void HandleRefresh(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                       uvNetPlus::Http::CHttpResponse& response);

    /** 鉴权中间件：从请求中提取并校验令牌；成功时输出用户。 */
    bool Authorize(uvNetPlus::Http::CHttpMsg& msg, const std::string& query, User& out);

    /** 授权：按角色判断是否有权访问该路径/方法。 */
    static bool HasAccess(const User& user, const std::string& path,
                          uvNetPlus::Http::METHOD method);

    /** 存储池/卷接口。 */
    void HandleStorage(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                       const std::string& query, uvNetPlus::Http::CHttpResponse& response);

    /** 系统状态：版本/运行时长/模块/配置摘要/服务端口（仅管理员）。 */
    void HandleSystem(uvNetPlus::Http::CHttpResponse& response);

    /** 日志尾部（仅管理员；lines ≤ 500，防目录穿越）。 */
    void HandleLogs(const std::string& query, uvNetPlus::Http::CHttpResponse& response);

    /** 共享现状（配置 + 逐服务可见性；不依赖本进程是否加载 share 模块）。 */
    void HandleShares(uvNetPlus::Http::CHttpResponse& response);

    /** 审计日志（仅管理员）：GET /api/audit?limit=&offset=&user= */
    void HandleAudit(const std::string& query, uvNetPlus::Http::CHttpResponse& response);

    /** 记录一条管理操作审计（用户/动作/对象/结果/详情；来源 IP 由请求头或空） */
    void AuditAdmin(const std::string& action, const std::string& target, bool ok,
                    const std::string& detail = "");

    /** 备份任务（列表/新增/修改/删除/立即执行；仅管理员）。 */
    void HandleBackup(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                      const std::string& query, uvNetPlus::Http::CHttpResponse& response);

    /** 用户管理接口（仅管理员）。 */
    void HandleUsers(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                     const std::string& query, uvNetPlus::Http::CHttpResponse& response);

    /** 提供静态前端资源（非 /api 路径）。 */
    void ServeStatic(const std::string& path, uvNetPlus::Http::CHttpResponse& response);
    /** 提供媒体缩略图字节流。 */
    void ServeThumb(const std::string& query, uvNetPlus::Http::CHttpResponse& response);

    /** WebSocket：连接建立回调（用于推送任务进度）。 */
    void OnWebSocket(uvNetPlus::WebSocket::CWebSocket& ws,
                     uvNetPlus::WebSocket::CWebSocketMsg& msg);
    void RemoveWsClient(uvNetPlus::WebSocket::CWebSocket* ws);
    void Broadcast(const std::string& topic, const std::string& payload);

    /** 当前请求的审计上下文（请求在事件循环线程内串行处理） */
    std::string                                  m_currentUser;
    std::string                                  m_clientIp;

    CApplication*                                m_app = nullptr;
    std::shared_ptr<uvNetPlus::Http::CHttpServer> m_server;
    CMetadataStore                               m_store;
    std::string                                  m_host = "0.0.0.0";
    int                                          m_port = 8080;
    bool                                         m_authRequired = true;
    int                                          m_sessionTtl = 86400;
    std::string                                  m_staticDir = "./www";
    std::string                                  m_thumbDir = "./data/thumbs";
    std::chrono::steady_clock::time_point        m_started;
    std::vector<uvNetPlus::WebSocket::CWebSocket*> m_wsClients;
};

} // namespace linas

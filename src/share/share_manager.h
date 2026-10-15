#pragma once

#include <memory>
#include <string>

#include "i_ftp.h"
#include "i_http.h"
#include "module.h"
#include "webdav_share.h"

namespace linas {

class CApplication;

/**
 * 文件共享模块（FTP 服务端）。
 *
 * 在指定根目录上提供 FTP 与 WebDAV 文件访问。
 *
 * 配置（linas.conf）：
 *   [Share] enable     = true   # FTP 开关
 *   [Share] root       = ./share
 *   [Share] ftpPort    = 2121
 *   [Share] user       = nas
 *   [Share] password   = nas
 *   [Share] webdavPort = 8081   # WebDAV 端口，0 表示关闭
 */
class CShareManager : public IModule {
public:
    const char* Name() const override { return "share"; }

    bool Init(CApplication& app) override;
    void Start() override;
    void Stop() override;

private:
    struct Session;
    void OnRequest(uvNetPlus::Ftp::CFtpServer& server,
                   uvNetPlus::Ftp::CFtpMsg& msg,
                   uvNetPlus::Ftp::CFtpResponse& response);

    void StartFtp();
    void StartWebDav();

    CApplication*                                m_app = nullptr;
    std::shared_ptr<uvNetPlus::Ftp::CFtpServer>  m_server;
    std::shared_ptr<uvNetPlus::Http::CHttpServer> m_davServer;
    std::unique_ptr<CWebDavShare>                m_davShare;
    std::string                                  m_root;
    std::string                                  m_user;
    std::string                                  m_password;
    int                                          m_port = 2121;
    int                                          m_davPort = 8081;
    bool                                         m_enable = true;
};

} // namespace linas

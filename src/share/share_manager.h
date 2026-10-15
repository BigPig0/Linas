#pragma once

#include <memory>
#include <string>

#include "i_ftp.h"
#include "module.h"

namespace linas {

class CApplication;

/**
 * 文件共享模块（FTP 服务端）。
 *
 * 在指定根目录上提供 FTP 文件访问，支持浏览、下载与基本的文件管理。
 *
 * 配置（linas.conf）：
 *   [Share] enable   = true
 *   [Share] root     = ./share
 *   [Share] ftpPort  = 2121
 *   [Share] user     = nas
 *   [Share] password = nas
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

    CApplication*                                m_app = nullptr;
    std::shared_ptr<uvNetPlus::Ftp::CFtpServer>  m_server;
    std::string                                  m_root;
    std::string                                  m_user;
    std::string                                  m_password;
    int                                          m_port = 2121;
    bool                                         m_enable = true;
};

} // namespace linas

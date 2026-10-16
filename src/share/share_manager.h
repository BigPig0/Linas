#pragma once

#include <memory>
#include <string>
#include <vector>

#include "auth_manager.h"
#include "i_ftp.h"
#include "i_http.h"
#include "module.h"
#include "share.h"
#include "webdav_share.h"

namespace linas {

class CApplication;

/**
 * 文件共享模块：在一个或多个共享根上提供 FTP 与 WebDAV 访问，并接入统一认证。
 *
 * 认证：优先使用 auth 模块（CAuthManager）校验用户名/口令；未注册时回退到
 * 配置中的 user/password。授权按共享定义的角色控制，写入再受 writable 限制。
 * 管理员（role=admin）总是可访问全部共享。
 *
 * 配置（linas.conf）：
 *   [Share] enable      = true
 *   [Share] ftpPort     = 2121
 *   [Share] webdavPort  = 8081
 *   [Share] requireAuth = true
 *   [Share] user        = nas          # auth 模块不可用时的回退凭据
 *   [Share] password    = nas
 *   [Share] shares      = public,private
 *   [Share.public]  path = ./share/public   ; writable=false ; roles=
 *   [Share.private] path = ./share/private  ; writable=true  ; roles=admin,user
 */
class CShareManager : public IModule {
public:
    const char* Name() const override { return "share"; }

    bool Init(CApplication& app) override;
    void Start() override;
    void Stop() override;

    // ---- 供 WebDAV 处理器使用的查询/授权接口 ----
    std::vector<const ShareDef*> SharesFor(const User& user) const;
    const ShareDef* FindShare(const std::string& name) const;
    bool CanAccess(const User& user, const ShareDef& share) const;
    bool CanWrite(const User& user, const ShareDef& share) const;

    /**
     * 把虚拟路径解析为共享与共享内相对路径。
     * "/" 解析为列表根（share=nullptr）；"/<share>/rest" 解析到具体共享。
     */
    bool Resolve(const User& user, const std::string& vpath,
                 const ShareDef*& share, std::string& rest) const;

    /** 校验凭据；auth 模块优先，否则回退到配置。 */
    bool Authenticate(const std::string& name, const std::string& password, User& out) const;

private:
    void LoadShares();
    void StartFtp();
    void StartWebDav();
    void HandleFtp(uvNetPlus::Ftp::CFtpServer& server,
                   uvNetPlus::Ftp::CFtpMsg& msg,
                   uvNetPlus::Ftp::CFtpResponse& response);

    /** 从请求头解析 Basic 认证并校验；成功时写入 user。 */
    bool BasicAuth(const uvNetPlus::Http::CHttpMsg& msg, User& user) const;

    CApplication* m_app = nullptr;
    CAuthManager* m_auth = nullptr;   // 可能为 nullptr

    std::vector<ShareDef> m_shares;
    std::string m_fallbackUser;
    std::string m_fallbackPassword;
    int         m_ftpPort = 2121;
    int         m_davPort = 8081;
    bool        m_enable = true;
    bool        m_requireAuth = true;

    bool        m_tls = false;          // 是否启用 TLS（FTPS / HTTPS-WebDAV）
    std::string m_tlsCert;
    std::string m_tlsKey;
    std::string m_tlsCa;

    std::shared_ptr<uvNetPlus::Ftp::CFtpServer>   m_server;
    std::shared_ptr<uvNetPlus::Http::CHttpServer> m_davServer;
    std::unique_ptr<CWebDavShare>                 m_davShare;
};

} // namespace linas

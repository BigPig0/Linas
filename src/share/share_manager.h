#pragma once

#include <functional>
#include <map>
#include <mutex>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "auth_manager.h"
#include "database.h"
#include "i_discover.h"
#include "i_ftp.h"
#include "i_http.h"
#include "i_unix.h"
#include "module.h"
#include "share.h"
#include "webdav_share.h"

/* SSH/SFTP 接口来自 uvnetplus（以 mbedtls 后端 + USE_SSH 构建时可用） */
#if defined(USE_SSH) || (defined(USE_TLS) && defined(USE_TLS_MBEDTLS))
#include "i_ssh.h"
#define LINAS_HAS_SFTP 1
#endif

/* SMB 接口来自 uvnetplus（以 mbedtls 后端 + USE_SMB 构建时可用） */
#if defined(USE_SMB) || (defined(USE_TLS) && defined(USE_TLS_MBEDTLS))
#include "i_smb.h"
#define LINAS_HAS_SMB 1
#endif

namespace linas {

class CApplication;

/**
 * 文件共享模块：在一个或多个共享根上提供 FTP / WebDAV / SFTP / SMB2 访问，并接入统一认证。
 *
 * 认证：优先使用 auth 模块（CAuthManager）校验用户名/口令；未注册时回退到
 * 配置中的 user/password。SFTP 另支持公钥认证（<sftpAuthorizedKeys>/<用户名>
 * 为该用户的 authorized_keys）。SMB2 使用 auth 模块存储的 NT 哈希（ntHash 列，
 * 创建/改密时写入、口令验证成功后自动回填），未注册时对回退凭据即时计算。
 * 授权按共享定义的角色控制，写入再受 writable 限制。管理员（role=admin）总是可
 * 访问全部共享。
 *
 * 配置（linas.conf）：
 *   [Share] enable      = true
 *   [Share] ftpPort     = 2121
 *   [Share] webdavPort  = 8081
 *   [Share] sftpPort    = 2022         # 0 = 关闭
 *   [Share] sftpRoot    =              # 留空 = 自动取所有共享的公共父目录
 *   [Share] sftpHostKey = ./conf/ssh_host_rsa_key   # 缺失时用 ssh-keygen 生成
 *   [Share] sftpAuthorizedKeys = ./conf/authorized_keys.d  # 目录：<目录>/<用户名> = 该用户公钥；空 = 关闭
 *   [Share] smbPort     = 1445         # 0 = 关闭（标准端口 445 需 root）
 *   [Share] smbName     =              # SMB 服务端名（留空 = 主机名）
 *   [Share] smbSigningRequired = false # 要求 SMB2 报文签名
 *   [Share] requireAuth = true
 *   [Share] user        = nas          # auth 模块不可用时的回退凭据
 *   [Share] password    = nas
 *   [Share] shares      = public,private
 *   [Share.public]  path = ./share/public   ; writable=false ; roles=
 *   [Share.private] path = ./share/private  ; writable=true  ; roles=admin,user
 */
class CShareManager : public IModule, public IShareProvider {
public:
    const char* Name() const override { return "share"; }

    bool Init(CApplication& app) override;
    void Start() override;
    /** 从 CConfig 读取服务相关配置（Init 与 RestartServices 共用） */
    void LoadServiceConfig();
    void Stop() override;

    /**
     * 嵌入式模式：只加载共享配置/认证，不监听 FTP/WebDAV/SFTP/SMB。
     * linas-web 用它把 WebDAV 挂到自身 HTTP 端口（/dav）。
     */
    void SetEmbedded(bool embedded) { m_embedded = embedded; }
    bool Embedded() const { return m_embedded; }

    /**
     * 只运行部分共享协议：all/ftp/sftp/smb/webdav 的逗号分隔组合。
     * WebDAV 默认保留在 linas-web 内嵌端口；独立进程通常只选 ftp/sftp/smb。
     */
    void SetServiceMask(std::string services);
    bool ServiceEnabled(const std::string& service) const;

    // ---- 供 WebDAV 处理器使用的查询/授权接口 ----
    /*---------- 需重启项：优雅重启监听 ----------*/
    /**
     * 优雅重启文件服务监听（FTP/WebDAV/SFTP/SMB）：重读 [Share] 配置并重建监听，
     * 用于端口/加密/签名等「需重启」项的在线生效；配置轮询定时器保持不动。
     */
    bool RestartServices(std::string& error);
    /** 当前生效的监听端口（service -> port；未启用为 0） */
    std::map<std::string, int> LivePorts() const;
    /** 服务是否应当运行：全局开关 + 端口 + 至少一个对应协议共享。 */
    bool ServiceDesired(const std::string& service) const;
    /** 三个外部协议（ftp/sftp/smb）的期望状态。 */
    std::map<std::string, bool> DesiredServices() const;
    /** 删除（启用回收站时移入回收站，否则永久删除） */
    bool TrashOrDelete(const ShareDef& share, const std::string& relPath,
                       std::string& error) const;

    /*================ 传输控制（并发/限速）================*/
    /** 尝试开始一次传输（并发上限 [Share] maxConcurrentTransfers，0=不限） */
    bool BeginTransfer(std::string& error);
    void EndTransfer();
    /** 当前进行中的传输数 */
    int  ActiveTransfers() const;

    /** 硬配额校验（转发 storage 模块；未加载 storage 时永真） */
    /**
     * 共享控制套接字路径（`<config>.share.sock`，仅本机 0600）：
     * linas-web 通过它通知独立的 linas-share 重建监听，不再使用标记文件轮询。
     */
    static std::string ControlSocketPath(const std::string& configFile,
                                         const std::string& service = std::string());

    /** 控制套接字是否在监听（仅独立的 linas-share 会监听）。 */
    bool ControlListening() const;

    using NotifyCallback = std::function<void(bool ok, const std::string& detail,
                                              const std::map<std::string, int>& ports)>;
    /**
     * 通知独立的 linas-share 重启共享服务（通过控制套接字，异步）。
     * @param cb 为空 = 尽力通知、不等待应答；返回 false 表示无法发起（如未配置）。
     */
    bool NotifyPeerRestart(NotifyCallback cb);
    /** 通知单个外部协议守护进程 reload 配置（ftp/sftp/smb）。 */
    bool NotifyServiceRestart(const std::string& service, NotifyCallback cb);
    /** 生效端口状态文件（`<config>.share-state`）：linas-share 写回，供其它进程读取 */
    static std::string StateFilePath(const std::string& configFile);

    /*---------- 共享定义/ACL（数据库） ----------*/
    /** 当前共享列表（含 ACL；按 id 排序） */
    std::vector<ShareDef> ListShares() const override { return m_shares; }
    const ShareDef* FindShare(int id) const;
    /** 新增共享：校验 → 写数据库 → 热重载。成功时回填 share.id */
    bool AddShare(ShareDef& share, bool createDir, std::string& error);
    /** 修改共享（按 share.id 定位，可改名/改协议） */
    bool UpdateShare(ShareDef& share, bool createDir, std::string& error);
    /** 删除共享（仅移除定义/ACL，不删除目录） */
    bool RemoveShare(int id, std::string& error);
    /** 从数据库重新加载共享定义（FTP/WebDAV/SMB 立即生效，SFTP 挂载表重建） */
    bool Reload();
    /** 监听配置文件变化（秒；0 = 关闭），变更后自动 Reload() */
    void StartConfigWatch(unsigned intervalSec);
    /** 配置最后一次重载时间（unix 秒） */
    int64_t LastReload() const { return m_lastReload; }

    /** 该用户可见的共享（不区分服务；等价 SharesFor(user, "")） */
    std::vector<const ShareDef*> SharesFor(const User& user) const;
    /**
     * 该用户在指定服务（ftp/webdav/smb/sftp）下可见的共享（L3 逐接口授权：
     * `[Share.<name>] services=` 为空表示对所有服务可见）。
     */
    std::vector<const ShareDef*> SharesFor(const User& user, const std::string& service) const;
    /** 按名称查找；service 非空时同时要求协议匹配（跨协议同名时用） */
    const ShareDef* FindShare(const std::string& name,
                              const std::string& service = std::string()) const override;
    bool CanAccess(const User& user, const ShareDef& share) const;
    /** 该共享是否属于指定协议（每个共享只启用一种协议） */
    bool ServiceAllowed(const ShareDef& share, const std::string& service) const;
    /**
     * 访问判定：协议匹配 + 用户/组读白名单（write 隐含 read）。
     * 空白名单 = 无任何访问；管理员也必须显式授权。
     */
    bool CanAccess(const User& user, const ShareDef& share, const std::string& service) const;
    bool CanWrite(const User& user, const ShareDef& share) const;
    /** 用户级配额检查（写入口调用；bytes=0 表示大小未知的流式写入） */
    bool CheckUserQuota(const User& user, uint64_t bytes, std::string& error) const;
    /** 写权限判定（L3：叠加服务白名单） */
    bool CanWrite(const User& user, const ShareDef& share, const std::string& service) const;

    /**
     * 把虚拟路径解析为共享与共享内相对路径。
     * "/" 解析为列表根（share=nullptr）；"/<share>/rest" 解析到具体共享。
     */
    bool Resolve(const User& user, const std::string& vpath,
                 const ShareDef*& share, std::string& rest) const;
    /** 路径解析（L3：叠加服务白名单，service 为空表示不限定服务） */
    bool Resolve(const User& user, const std::string& vpath,
                 const ShareDef*& share, std::string& rest,
                 const std::string& service) const;

    /**
     * 校验凭据；auth 模块优先，否则回退到配置。
     * 结果写入审计日志（action=login，target=service，含来源 IP，若可得）。
     */
    bool Authenticate(const std::string& name, const std::string& password, User& out,
                      const std::string& service = std::string(),
                      const std::string& clientIp = std::string()) const;
    /** 解析 HTTP Basic 头并校验（供嵌入式 WebDAV 使用）。 */
    bool AuthenticateBasic(const uvNetPlus::Http::CHttpMsg& msg, User& user,
                           const std::string& service) const;
    bool RequireAuth() const { return m_requireAuth; }

private:
    void LoadShares();
    /** 打开共享库并建表；失败返回 false */
    bool OpenStore(std::string& error);
    bool InitStoreSchema(std::string& error);
    /** 首次启动：把旧 [Share.*] 配置导入数据库并清理配置段 */
    void MigrateLegacyShares();
    bool SaveShareAcls(int shareId, const ShareDef& share, std::string& error);
    /** 数据库变更轮询（秒；0 = 关闭） */
    void StartDbWatch(unsigned intervalSec);
    void RefreshDbWatchStamp();
    void StartFtp();
    void StartWebDav();
    void StartSftp();
    void StartSmb();
    /** 局域网发现：WSD（WS-Discovery）+ NBNS 应答器 */
    void StartDiscover();
    /** 停止局域网发现应答器（重启共享服务/关闭 discover 时调用） */
    void StopDiscover();
    /** 启动/停止控制套接字（只有独立的 linas-share 启动它） */
    void StartControl();
    void StopControl();
    /** 归一化服务掩码到 m_serviceMask/m_serviceSet */
    void NormalizeServiceMask();
    /** 当前进程控制套接字路径（单个服务/全部服务）。 */
    std::string ControlSocketPathForMask() const;
    void HandleControlLine(const std::shared_ptr<uvNetPlus::CUnixSocket>& client,
                           const std::string& line);
    int PortForService(const std::string& service) const;
    /** 重建 SFTP 挂载表（Reload 时调用） */
    void BuildSftpMounts();
    void HandleFtp(uvNetPlus::Ftp::CFtpServer& server,
                   uvNetPlus::Ftp::CFtpMsg& msg,
                   uvNetPlus::Ftp::CFtpResponse& response);

    /** 从请求头解析 Basic 认证并校验；成功时写入 user。 */
    bool BasicAuth(const uvNetPlus::Http::CHttpMsg& msg, User& user,
                   const std::string& service) const;
    /** 按用户名取用户（系统/Samba 账号优先，其次 auth 模块；回退凭据/免认证模式）。 */
    bool LookupUser(const std::string& name, User& out) const;

#if defined(LINAS_HAS_SFTP)
    /** 一个 SFTP 挂载点：虚拟前缀（如 "/public"）→ 共享 */
    struct SftpMount {
        std::string      vpath;
        const ShareDef*  share = nullptr;
    };

    /** 计算 SFTP 根目录与共享虚拟前缀（sftpRoot 显式配置或共享公共父目录）。 */
    bool BuildSftpExposed();
    bool EnsureHostKey(const std::string& path) const;
    /** 虚拟路径 → 所属共享（挂载点最长前缀匹配）。 */
    const ShareDef* ShareOfVPath(const std::string& vpath) const;
    /** 虚拟路径 -> 文件系统绝对路径（按共享/挂载表解析；失败返回空） */
    std::string FsPathOfVPath(const std::string& vpath) const;
    /** SFTP 授权：读=共享可访问（中间目录放行以便导航）；写=共享可写。 */
    bool SftpAllowed(const std::string& user, const std::string& vpath, bool write) const;

    /**
     * SFTP 公钥认证：用户需存在，且公钥匹配 <authorized_keys 目录>/<用户名>
     * （OpenSSH authorized_keys 格式）。未配置目录时不接受公钥。
     */
    bool AuthenticatePublicKey(const uvNetPlus::Ssh::SshAuthInfo& info) const;
    /** 某用户的 authorized_keys 文件路径；未配置或用户名不可用时返回空串。 */
    std::string AuthorizedKeysFile(const std::string& user) const;

    int         m_sftpPort = 2022;
    std::string m_sftpRoot;        // 配置值；空 = 自动
    std::string m_sftpRootAbs;     // 实际使用的绝对根
    std::string m_sftpHostKey;
    std::string m_sftpAuthorizedKeys;  // 目录：<目录>/<用户名> = 该用户的 authorized_keys；空 = 关闭公钥认证
    std::vector<SftpMount> m_sftpMounts;
    std::shared_ptr<uvNetPlus::Ssh::CSSHServer> m_sshServer;
#endif

#if defined(LINAS_HAS_SMB)
    /** 按共享名查找（SMB 共享名大小写不敏感；可限定协议） */
    const ShareDef* FindShareNoCase(const std::string& name,
                                    const std::string& service = "smb") const;
    /** SMB 认证：查用户存在并输出 16 字节 NT 哈希（auth 模块优先；回退凭据即时计算）。 */
    bool SmbAuth(const std::string& user, std::string& ntHash) const;

    int         m_smbPort = 445;          // 代码默认标准端口；样例配置用 1445
    std::string m_smbName;                // 空 = 主机名
    bool        m_smbSigning = true;       // [Share] smbSigning：是否启用报文签名
    std::string m_smbMaxDialect;           // [Share] smbMaxDialect：auto/2.1/3.0/3.0.2/3.1.1
    bool        m_smbSigningRequired = false;
    bool        m_smbEncryptData = false; // [Share] smbEncrypt：要求 SMB 3.x 会话加密
    bool        m_smbIpc = false;        // [Share] smbIpc：开放 IPC$（srvsvc 枚举）
    bool        m_smbOplocks = false;    // [Share] smbOplocks：授予 oplock
    bool        m_smbLeases = false;     // [Share] smbLeases：授予 SMB2 租约（R/H/W）
    bool        m_smbCompress = false;   // [Share] smbCompress：协商 SMB3.1.1 压缩
    uint16_t    m_smbSignAlgo = 0;       // [Share] smbSignAlgo：0 自动 / 1 CMAC / 2 GMAC
    std::string m_smbDomain = "WORKGROUP"; // [Share] smbDomain：域/工作组名（wkssvc/lsarpc）
    uint16_t    m_smbCiphers = 0;        // [Share] smbCiphers：加密算法白名单位掩码（0 = 全部）
    std::string m_smbComment;            // [Share] smbComment：服务端注释
    std::shared_ptr<uvNetPlus::Smb::CSmbServer> m_smbServer;
#endif

    CApplication* m_app = nullptr;
    CAuthManager*    m_auth = nullptr;      // 可能为 nullptr

    /* 并发传输控制 */
    mutable std::mutex m_transferMutex;
    int                m_activeTransfers = 0;
    int                m_maxConcurrentTransfers = 0;   // 0 = 不限

    // ---- 局域网发现（WSD / NBNS）：让 Windows「网络」列出本机 ----
    bool        m_discover = false;          // [Share] discover
    std::string m_discoverAddress;           // discoverAddress（空 = 自动探测局域网地址）
    std::string m_discoverName;              // discoverName（空 = 主机名）
    std::string m_discoverComment;           // discoverComment（空 = smbComment/工作组）
    std::string m_discoverModel = "Linas NAS";   // discoverModel（WSD ThisModel）
    std::string m_discoverWorkgroup = "WORKGROUP"; // discoverWorkgroup（空 = smbDomain）
    int         m_wsdPort = 3702;            // WS-Discovery UDP
    int         m_nbnsPort = 137;            // NetBIOS 名称服务 UDP（<1024 需 root）
    int         m_llmnrPort = 5355;          // LLMNR UDP（0 = 关闭）
    int         m_discoverMetaPort = 5357;   // WSD 元数据 HTTP（0 = 关闭）
    std::shared_ptr<uvNetPlus::Discover::CDiscoverResponder> m_discoverer;

    // ---- 控制套接字（web → linas-share 的重载/重启通知）----
    std::shared_ptr<uvNetPlus::CUnixServer> m_control;

    // ---- SMB 访客策略（Samba map to guest / public 等价物）----
    bool        m_guestEnabled = false;     // [Smb] guest：允许匿名 SMB 会话

    std::vector<ShareDef> m_shares;
    CDatabase             m_db;              // shares / share_acls
    bool                  m_storeOpen = false;
    uint64_t              m_dbWatchTimer = 0;
    std::string           m_dbWatchStamp;
    std::string           m_configFile;      // 已加载的配置文件路径
    uint64_t              m_watchTimer = 0;  // 配置变更轮询
    std::string           m_lastStat;        // 上次看到的 (mtime,size)
    int64_t               m_lastReload = 0;  // 上次重载时间
    std::string m_fallbackUser;
    std::string m_fallbackPassword;
    int         m_ftpPort = 2121;
    int         m_davPort = 8081;
    bool        m_enable = true;
    bool        m_requireAuth = true;
    bool        m_embedded = false;   // true = 只提供能力，不监听任何共享端口
    std::string m_serviceMask = "all";
    std::set<std::string> m_serviceSet{"all"};

    bool        m_tls = false;          // 是否启用 TLS（FTPS / HTTPS-WebDAV）
    std::string m_tlsCert;
    std::string m_tlsKey;
    std::string m_tlsCa;

    std::shared_ptr<uvNetPlus::Ftp::CFtpServer>   m_server;
    std::shared_ptr<uvNetPlus::Http::CHttpServer> m_davServer;
    std::unique_ptr<CWebDavShare>                 m_davShare;
};

} // namespace linas

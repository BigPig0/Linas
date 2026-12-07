#include "rdesk_server.h"

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <cctype>
#include <cstring>
#include <filesystem>

#include "config.h"
#include "log.h"
#include "notify.h"
#include "schema.h"
#include "sql.h"

namespace linas::rdesk {

namespace {

using CConfig = linas::CConfig;

std::string AbsPath(const std::string& path) {
    namespace fs = std::filesystem;
    if (path.empty()) return path;
    if (path[0] == '/') return path;
    return fs::absolute(path).string();
}

/** 端口占用自检：试探性 bind 后立即关闭（系统调用层面的探测，非业务功能）。 */
bool PortTcpFree(uint16_t port, std::string& err) {
#if defined(_WIN32)
    static bool wsaInited = [] {
        WSADATA wsa{};
        return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    }();
    (void)wsaInited;
    SOCKET fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd == INVALID_SOCKET) {
        err = "socket() failed";
        return false;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    bool ok = ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
    if (!ok) err = "bind() failed";
    ::closesocket(fd);
    return ok;
#else
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        err = std::string("socket(): ") + std::strerror(errno);
        return false;
    }
    int on = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    bool ok = ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
    if (!ok) err = std::string("bind(): ") + std::strerror(errno);
    ::close(fd);
    return ok;
#endif
}

bool PortUdpFree(uint16_t port, std::string& err) {
#if defined(_WIN32)
    SOCKET fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd == INVALID_SOCKET) {
        err = "socket() failed";
        return false;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    bool ok = ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
    if (!ok) err = "bind() failed";
    ::closesocket(fd);
    return ok;
#else
    int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        err = std::string("socket(): ") + std::strerror(errno);
        return false;
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    bool ok = ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0;
    if (!ok) err = std::string("bind(): ") + std::strerror(errno);
    ::close(fd);
    return ok;
#endif
}

/** rdesk_peer 表（列与 rustdesk 官方 db_v2.sqlite3 一致，便于数据导入）。 */
bool CreatePeerTable(CDatabase& db) {
    return db.Execute(
        "CREATE TABLE IF NOT EXISTS rdesk_peer ("
        "guid blob primary key not null,"
        "id varchar(100) not null,"
        "uuid blob not null,"
        "pk blob not null,"
        "created_at datetime not null default(current_timestamp),"
        "user blob,"
        "status tinyint,"
        "note varchar(300),"
        "info text not null) without rowid;");
}

/** v2: 心跳在线时间（linas-web 管理页判断在线；30s 节流写入）。 */
bool AddPeerLastSeen(CDatabase& db) {
    return db.Execute(
        "ALTER TABLE rdesk_peer ADD COLUMN last_seen integer not null default 0;");
}

/** v3: 活动中继会话快照（linas-web 管理页展示「会话中」；rdesk 模块周期全量重写）。 */
bool CreateSessionTable(CDatabase& db) {
    return db.Execute(
        "CREATE TABLE IF NOT EXISTS rdesk_session ("
        "uuid varchar(64) primary key not null,"
        "peer_id varchar(100) not null,"
        "requester varchar(64) not null default '',"
        "started integer not null default 0)");
}

/** v4: 设备归属（Linas 用户名；空 = 未绑定，仅管理员可见可控）。 */
bool AddPeerOwner(CDatabase& db) {
    return db.Execute(
        "ALTER TABLE rdesk_peer ADD COLUMN owner varchar(255) not null default '';");
}

/** v5: 设备别名（管理页显示/搜索；P1 的「地址簿」等价落地）。 */
bool AddPeerAlias(CDatabase& db) {
    return db.Execute(
        "ALTER TABLE rdesk_peer ADD COLUMN alias varchar(300) not null default '';");
}

} // namespace

bool CRdeskServer::Init(CApplication& app) {
    m_app = &app;

    // ---- 配置 ----
    m_port = static_cast<uint16_t>(
        CConfig::GetInt("RDesk", "port", 21116));
    m_relayPort = static_cast<uint16_t>(
        CConfig::GetInt("RDesk", "relayPort", 21117));
    m_keyFile = AbsPath(CConfig::Get("RDesk", "keyFile", "./data/rdesk/id_ed25519"));
    m_relayServer = CConfig::Get("RDesk", "relayServer", "");
    m_notifySession = CConfig::GetInt("RDesk", "notifySession", 1) != 0;
    if (m_relayServer.empty()) {
        m_relayServer = "127.0.0.1:" + std::to_string(m_relayPort);
    }
    LINAS_INFO("[rdesk] port=%u relayPort=%u keyFile=%s relayServer=%s",
               m_port, m_relayPort, m_keyFile.c_str(), m_relayServer.c_str());

    // ---- 端口占用自检（防误绑被其他进程占用的端口）----
    // 端口冲突时降级为禁用（远程桌面是可选能力，不应拖垮整个进程）。
    std::string err;
    if (!PortTcpFree(m_port, err) || !PortUdpFree(m_port, err)) {
        LINAS_WARN("[rdesk] 信令端口 %u 被占用，远程桌面已禁用: %s", m_port, err.c_str());
        m_enabled = false;
        return true;
    }
    if (!PortTcpFree(m_relayPort, err)) {
        LINAS_WARN("[rdesk] 中继端口 %u 被占用，远程桌面已禁用: %s", m_relayPort, err.c_str());
        m_enabled = false;
        return true;
    }
    const uint16_t wsPort = static_cast<uint16_t>(m_port + 2);          // 21118
    const uint16_t wsRelayPort = static_cast<uint16_t>(m_relayPort + 2); // 21119
    if (!PortTcpFree(wsPort, err)) {
        LINAS_WARN("[rdesk] WS 信令端口 %u 被占用，远程桌面已禁用: %s", wsPort, err.c_str());
        m_enabled = false;
        return true;
    }
    if (!PortTcpFree(wsRelayPort, err)) {
        LINAS_WARN("[rdesk] WS 中继端口 %u 被占用，远程桌面已禁用: %s", wsRelayPort, err.c_str());
        m_enabled = false;
        return true;
    }

    // ---- 密钥 ----
    if (!CKeyStore::Load(m_keyFile, m_key, err)) {
        // 远程桌面是可选能力：密钥不可用（如 mbedtls 构建不支持 Ed25519 生成）
        // 时降级为禁用，不再拖垮整个进程。
        LINAS_WARN("[rdesk] 密钥不可用，远程桌面已禁用: %s", err.c_str());
        m_enabled = false;
        return true;
    }
    LINAS_INFO("[rdesk] 服务器公钥(Key): %s", m_key.pubKeyBase64.c_str());

    // ---- 数据库 + schema 迁移 ----
    const DbConfig dbConfig = CApplication::DatabaseConfig();
    namespace fs = std::filesystem;
    if (dbConfig.backend == DbBackend::Sqlite) {
        std::error_code ec;
        fs::create_directories(fs::path(dbConfig.file).parent_path(), ec);
    }
    if (!m_db.Open(dbConfig)) {
        LINAS_ERROR("[rdesk] 数据库打开失败: %s", dbConfig.Describe().c_str());
        return false;
    }
    if (!CSchema::EnsureTable(m_db)) {
        LINAS_ERROR("[rdesk] schema 版本表创建失败");
        return false;
    }
    if (!CSchema::Migrate(m_db, "rdesk",
                          {[](CDatabase& d) { return CreatePeerTable(d); },
                           [](CDatabase& d) { return AddPeerLastSeen(d); },
                           [](CDatabase& d) { return CreateSessionTable(d); },
                           [](CDatabase& d) { return AddPeerOwner(d); },
                           [](CDatabase& d) { return AddPeerAlias(d); }}, err)) {
        LINAS_ERROR("[rdesk] schema 迁移失败: %s", err.c_str());
        return false;
    }
    LINAS_INFO("[rdesk] 数据库就绪: %s", dbConfig.Describe().c_str());

    // ---- 注册表 + 信令处理器 ----
    m_peers = std::make_unique<PeerRegistry>(m_db);
    m_sig = std::make_unique<CRendezvousUdp>(*m_peers);
    m_sig->SetKey(m_key.pubKeyBase64);
    return true;
}

/** 审计字段清洗（与 CAuthManager::AuditField 一致：去空白 + 截断）。 */
std::string AuditField(const std::string& v, size_t maxLen) {
    std::string out = v;
    while (!out.empty() && std::isspace(static_cast<unsigned char>(out.front()))) out.erase(out.begin());
    while (!out.empty() && std::isspace(static_cast<unsigned char>(out.back()))) out.pop_back();
    if (out.size() > maxLen) out.resize(maxLen);
    return out;
}

std::string SqlEscape(const std::string& v) {
    std::string out;
    out.reserve(v.size() + 8);
    for (char c : v) {
        if (c == '\'') out += "''";
        else out += c;
    }
    return out;
}

void CRdeskServer::NotifySession(bool open, const std::string& peerId,
                                 const std::string& requester) {
    if(!m_notifySession) return;
    CNotifier::Instance().Notify(
        "远程桌面",
        open ? "设备 " + peerId + " 开始被远控（主控端 " + requester + "）"
             : "设备 " + peerId + " 的远控会话已结束",
        "info");
}

void CRdeskServer::WriteAudit(const std::string& action, const std::string& target,
                              const std::string& detail) {
    if (!m_db.IsOpen()) return;
    // 与 CAuthManager::Audit 相同的 audit_log 表结构；linas-rdesk 独立进程
    // 没有 auth 模块，直接落库（sqlite 多连接共享同一文件）。
    const std::string aAction = AuditField(action, 64);
    const std::string aTarget = AuditField(target, 256);
    const std::string aDetail = AuditField(detail, 512);
    const std::string sql =
        SqlDialect(m_db.Backend()).ReplacePrefix("audit_log", "ts,user,ip,action,target,ok,detail")
        + " VALUES(" + std::to_string(static_cast<int64_t>(std::time(nullptr)))
        + ",'rdesk','','" + SqlEscape(aAction) + "','" + SqlEscape(aTarget)
        + "',1,'" + SqlEscape(aDetail) + "');";
    m_db.Execute(sql);
}

/**
 * 会话状态落库（每 5s）：
 * 1) 全量重写 rdesk_session —— linas-web 管理页读取展示「会话中」；
 * 2) 差分写审计：新会话 → rdesk.session(open)，结束 → rdesk.session(close)。
 * 模块启动时 hub 必为空，无需基线处理。
 */
void CRdeskServer::SyncSessions() {
    if (!m_relayHub || !m_db.IsOpen()) return;

    std::map<std::string, std::pair<std::string, std::string>> cur;  // uuid → (peerId, requester)
    for (const auto& [uuid, s] : m_relayHub->Sessions())
        cur.emplace(uuid, std::make_pair(s.peerId, s.req.desc));

    for (const auto& [uuid, info] : cur) {
        if (m_knownSessions.count(uuid)) continue;
        LINAS_INFO("[rdesk] 会话开始: %s ← 主控端 %s", info.first.c_str(),
                   info.second.c_str());
        WriteAudit("rdesk.session", info.first, "远控会话开始（主控端 " + info.second + "）");
        NotifySession(true, info.first, info.second);
    }
    for (const auto& [uuid, peerId] : m_knownSessions) {
        if (cur.count(uuid)) continue;
        LINAS_INFO("[rdesk] 会话结束: %s", peerId.c_str());
        WriteAudit("rdesk.session", peerId, "远控会话结束");
        NotifySession(false, peerId, {});
    }
    m_knownSessions.clear();
    for (const auto& [uuid, info] : cur)
        m_knownSessions.emplace(uuid, info.first);

    m_db.Execute("DELETE FROM rdesk_session;");
    for (const auto& [uuid, info] : cur) {
        const std::time_t started =
            m_relayHub->Sessions().count(uuid) ? m_relayHub->Sessions().at(uuid).started : 0;
        m_db.Execute("INSERT OR REPLACE INTO rdesk_session (uuid, peer_id, requester, started)"
                     " VALUES('" + SqlEscape(uuid) + "','" + SqlEscape(info.first) + "','"
                     + SqlEscape(AuditField(info.second, 64)) + "',"
                     + std::to_string(static_cast<int64_t>(started)) + ");");
    }
}

void CRdeskServer::Start() {
    if (!m_enabled)
        return;                          // 密钥不可用：模块保持禁用
    // ---- P1: UDP 信令监听（RegisterPeer / RegisterPk） ----
    m_udp = m_app->Net()->CreateUdpServer();
    if (!m_udp) {
        LINAS_ERROR("[rdesk] 创建 UDP 信令服务失败");
        m_app->Stop();
        return;
    }
    m_udp->OnRecv = [this](uvNetPlus::CUdpServer&, std::string_view data,
                           std::string_view addr, uint16_t port) {
        m_sig->HandlePacket(
            reinterpret_cast<const uint8_t*>(data.data()), data.size(),
            std::string(addr), port,
            [this, udp = m_udp.get()](const uint8_t* d, size_t n, const std::string& ip,
                                      uint16_t p) {
                udp->Send(std::string_view(reinterpret_cast<const char*>(d), n), ip, p);
            });
    };
    if (!m_udp->Listen("0.0.0.0", m_port)) {
        LINAS_ERROR("[rdesk] UDP %u 监听失败", m_port);
        m_app->Stop();
        return;
    }
    LINAS_INFO("[rdesk] UDP 信令监听中: 0.0.0.0:%u", m_port);

    // ---- P2: TCP 信令监听（打洞协调 21116 / NAT测试+在线查询 21115） ----
    CTcpSignaling::Deps deps;
    deps.peers = m_peers.get();
    deps.key = m_key.pubKeyBase64;
    deps.relayServer = m_relayServer;
    deps.localIp = CConfig::Get("RDesk", "localIp", "");
    deps.apiHost = CConfig::Get("RDesk", "apiHost", "127.0.0.1");
    deps.apiPort = static_cast<uint16_t>(CConfig::GetInt("RDesk", "apiPort", 21114));
    deps.sendUdpFrame = [udp = m_udp.get()](const std::string& ip, uint16_t port,
                                            const std::string& frame) {
        udp->Send(frame, ip, port);
    };
    deps.signIdPk = [seed = m_key.seed](const std::string& idPkBytes,
                                        std::vector<uint8_t>& sig, std::string& err) {
        return CKeyStore::SignWithSeed(seed, idPkBytes, sig, err);
    };
    m_tcpSig = std::make_unique<CTcpSignaling>(std::move(deps));
    // UDP 打洞完成包（PunchHoleSent/LocalAddr）交给 TCP 信令回投给主控端。
    m_sig->SetPunchHoleSentHandler(
        [this](const hbb_PunchHoleSent& phs, const std::string& ip, uint16_t port) {
            if (m_tcpSig) m_tcpSig->HandlePunchHoleSentFromUdp(phs, ip, port);
        });
    m_sig->SetLocalAddrHandler(
        [this](const hbb_LocalAddr& la, const std::string& ip, uint16_t port) {
            if (m_tcpSig) m_tcpSig->HandleLocalAddrFromUdp(la, ip, port);
        });
    if (!m_tcpSig->Start(*m_app, m_port, static_cast<uint16_t>(m_port - 1))) {
        LINAS_ERROR("[rdesk] TCP 信令启动失败");
        m_app->Stop();
        return;
    }
    LINAS_INFO("[rdesk] TCP 信令监听中: %u(打洞协调) / %u(NAT测试+在线查询)", m_port,
               static_cast<unsigned>(m_port - 1));

    // ---- P3/P5: 中继（21117 TCP + 21119 WS）与 WS 信令（21118） ----
    m_relayHub = std::make_unique<CRelayHub>();
    m_sweepTask = m_app->Scheduler().Every(5000, [this] {
        if (m_relayHub) m_relayHub->Sweep();
    });

    // 会话状态落库（管理页「会话中」+ 审计事件）
    m_sessionSyncTask = m_app->Scheduler().Every(5000, [this] { SyncSessions(); });

    CRelayTcp::Deps relayDeps;
    relayDeps.hub = m_relayHub.get();
    relayDeps.key = m_key.pubKeyBase64;
    m_relaySrv = std::make_unique<CRelayTcp>(std::move(relayDeps));
    if (!m_relaySrv->Start(*m_app, m_relayPort)) {
        LINAS_ERROR("[rdesk] TCP 中继启动失败");
        m_app->Stop();
        return;
    }

    const uint16_t wsPort = static_cast<uint16_t>(m_port + 2);
    const uint16_t wsRelayPort = static_cast<uint16_t>(m_relayPort + 2);
    CWsSignaling::Deps wsDeps;
    wsDeps.peers = m_peers.get();
    wsDeps.key = m_key.pubKeyBase64;
    wsDeps.relayServer = m_relayServer;
    wsDeps.localIp = CConfig::Get("RDesk", "localIp", "");
    wsDeps.sendUdpFrame = [udp = m_udp.get()](const std::string& ip, uint16_t port,
                                              const std::string& frame) {
        udp->Send(frame, ip, port);
    };
    // 网页主控端的信令也必须能下发到 disable-udp（TCP 长连接注册）的被控端。
    wsDeps.sendPeerFrame = [tcp = m_tcpSig.get()](
        const std::string& id, const std::string& ip, uint16_t port,
        const hbb_RendezvousMessage& msg) {
        if (tcp) tcp->SendToPeer(id, ip, port, msg);
    };
    // relay_response.pk 需要服务端签名（网页引擎用服务器公钥校验 IdPk）。
    wsDeps.signIdPk = [seed = m_key.seed](const std::string& idPkBytes,
                                          std::vector<uint8_t>& sig, std::string& err) {
        return CKeyStore::SignWithSeed(seed, idPkBytes, sig, err);
    };
    m_wsSig = std::make_unique<CWsSignaling>(std::move(wsDeps));
    if (!m_wsSig->Start(*m_app, wsPort)) {
        LINAS_ERROR("[rdesk] WS 信令启动失败");
        m_app->Stop();
        return;
    }
    CWsRelay::Deps wsRelayDeps;
    wsRelayDeps.hub = m_relayHub.get();
    m_wsRelay = std::make_unique<CWsRelay>(wsRelayDeps);
    if (!m_wsRelay->Start(*m_app, wsRelayPort)) {
        LINAS_ERROR("[rdesk] WS 中继启动失败");
        m_app->Stop();
        return;
    }
}

void CRdeskServer::Stop() {
    if (m_tcpSig) m_tcpSig->Stop();
    if (m_wsRelay) m_wsRelay->Stop();
    if (m_wsSig) m_wsSig->Stop();
    if (m_relaySrv) m_relaySrv->Stop();
    if (m_sweepTask && m_app) {
        m_app->Scheduler().Cancel(m_sweepTask);
        m_sweepTask = 0;
    }
    if (m_sessionSyncTask && m_app) {
        m_app->Scheduler().Cancel(m_sessionSyncTask);
        m_sessionSyncTask = 0;
    }
    m_wsRelay.reset();
    m_wsSig.reset();
    m_relaySrv.reset();
    m_relayHub.reset();
    m_db.Close();
}

LINAS_REGISTER_MODULE("rdesk", CRdeskServer)

} // namespace linas::rdesk

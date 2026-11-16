#pragma once

#include <map>
#include <memory>
#include <string>

#include "application.h"
#include "database.h"
#include "module.h"
#include "module_registry.h"

#include "crypto/key_store.h"
#include "relay/relay_hub.h"
#include "relay/relay_server.h"
#include "rendezvous/peer_registry.h"
#include "rendezvous/rendezvous_udp.h"
#include "rendezvous/tcp_signaling.h"
#include "ws/ws_relay.h"
#include "ws/ws_signaling.h"

namespace uvNetPlus { class CUdpServer; class CTcpServer; }

namespace linas::rdesk {

/**
 * 远程桌面服务模块（RustDesk 服务端 C++ 移植）。
 *
 * 设计文档: doc/rustdesk_server_cpp_port.md
 * P0 范围: 配置/密钥/数据库(schema)/端口占用自检；监听装配在 P1+。
 *
 * 配置（linas.conf）：
 *   [RDesk] port        = 21116            （信令主端口；NAT=port-1，WS=port+2）
 *   [RDesk] relayPort   = 21117            （中继；WS=+2）
 *   [RDesk] keyFile     = ./data/rdesk/id_ed25519
 *   [RDesk] relayServer = <对外中继地址，空 = 同机:中继端口>
 *   [RDesk] notifySession = 1           （远控会话开始/结束发 [Notify] 通知）
 */
class CRdeskServer : public IModule {
public:
    const char* Name() const override { return "rdesk"; }

    bool Init(CApplication& app) override;
    void Start() override;
    void Stop() override;

    uint16_t Port() const { return m_port; }
    const RdeskKeyPair& KeyPair() const { return m_key; }
    /** 共享数据库连接（webapi 同进程内嵌时复用，避免双连接写同一 sqlite）。 */
    linas::CDatabase& Db() { return m_db; }
    /** WS 接入点：主 HTTP 端口挂载 /ws/id、/ws/relay 用（独立端口之外的第二形态）。 */
    CWsSignaling* WsSig() { return m_wsSig.get(); }
    CWsRelay*     WsRelay() { return m_wsRelay.get(); }
    /** 设备注册表（webapi 别名编辑等复用）。 */
    PeerRegistry* Peers() { return m_peers.get(); }

private:
    bool m_enabled = true;   // Init 成功且密钥可用；false 时 Start/Stop 空转
    bool CheckPortsFree() const;
    void SyncSessions();
    void WriteAudit(const std::string& action, const std::string& target,
                    const std::string& detail);
    void NotifySession(bool open, const std::string& peerId, const std::string& requester);

    CApplication* m_app = nullptr;
    CDatabase     m_db;
    uint16_t      m_port = 21116;
    uint16_t      m_relayPort = 21117;
    std::string   m_keyFile;
    std::string   m_relayServer;
    RdeskKeyPair  m_key;
    std::unique_ptr<PeerRegistry>      m_peers;
    std::unique_ptr<CRendezvousUdp>    m_sig;
    std::unique_ptr<CTcpSignaling>     m_tcpSig;
    std::unique_ptr<CRelayHub>         m_relayHub;   // 中继配对中心（TCP/WS 中继共用）
    std::unique_ptr<CRelayTcp>         m_relaySrv;   // 21117 TCP 中继（P3）
    std::unique_ptr<CWsSignaling>      m_wsSig;      // 21118 WS 信令（P5）
    std::unique_ptr<CWsRelay>          m_wsRelay;    // 21119 WS 中继（P5）
    uint64_t                           m_sweepTask = 0;  // hub 周期清理任务 id
    uint64_t                           m_sessionSyncTask = 0;  // 会话状态落库任务 id
    std::map<std::string, std::string> m_knownSessions;  // uuid → 被控端 ID（审计差分用）
    bool                               m_notifySession = true;  // 会话通知（[RDesk] notifySession）
    std::shared_ptr<uvNetPlus::CUdpServer>    m_udp;
    std::shared_ptr<uvNetPlus::CTcpServer>    m_sigServer;   // 21116
    std::shared_ptr<uvNetPlus::CTcpServer>    m_natServer;   // 21115
};

} // namespace linas::rdesk

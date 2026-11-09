#pragma once

#include <ctime>
#include <cstdint>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "database.h"

namespace linas::rdesk {

/** 内存中的 peer 记录（语义对齐 rustdesk-server peer.rs 的 Peer）。 */
struct Peer {
    std::string addrIp = "0.0.0.0";   // 最近一次信令来源 IP
    uint16_t    addrPort = 0;         // 0 = 尚无 UDP 记录（影响 update_addr 比较）
    std::time_t lastRegTime = 0;      // 默认=已过期（now-3600，构造时设置）
    std::vector<uint8_t> guid;        // DB 主键（16B uuid）
    std::vector<uint8_t> uuid;        // 客户端 uuid（36B 字符串）
    std::vector<uint8_t> pk;          // 客户端公钥（32B）
    std::string infoIp;               // info JSON 里的 ip（与官方字段对齐）
    uint32_t    regPkCount = 0;       // RegisterPk 频控计数
    std::time_t regPkTime = 0;
    std::time_t lastDbTouch = 0;      // 最近一次心跳写库时间（30s 节流）
};

/**
 * Peer 注册表：内存 Map + sqlite 持久化（经 linas::CDatabase）。
 * 线程约定：所有调用发生在事件循环线程（单线程，无需加锁）。
 */
class PeerRegistry {
public:
    explicit PeerRegistry(linas::CDatabase& db);

    /** 仅查内存（RegisterPeer 心跳走这里，不触发 DB 加载——与官方一致）。 */
    Peer* GetInMemory(const std::string& id);
    /** 内存缺失时从 DB 加载；仍无则返回 nullptr。 */
    Peer* Get(const std::string& id);
    /** Get 失败时创建默认记录（插入内存表）。 */
    Peer& GetOrCreate(const std::string& id);

    /**
     * update_pk：内存更新 + DB insert（无 guid）/update（有 guid）。
     * @param updateUdpAddr UDP 注册时更新 UDP 回包地址；TCP 注册不更新
     *                      （UDP 受限客户端的 UDP 地址不可用，会话走中继）
     * 返回 false = SERVER_ERROR（DB 写失败）。
     */
    bool UpdatePk(const std::string& id, Peer& peer, const std::string& ip, uint16_t port,
                  const std::vector<uint8_t>& uuid, const std::vector<uint8_t>& pk,
                  bool updateUdpAddr = true);

    /** RegisterPk IP 频控（官方 check_ip_blocker 语义）。返回 false = 已被限制。 */
    bool CheckIpBlock(const std::string& ip, const std::string& id);

    /**
     * 心跳落库：把 last_seen（unix 秒）写回 rdesk_peer，供 linas-web 管理页
     * 判断在线状态。每 peer 30s 节流（心跳 12s 一次，避免频繁写 sqlite）。
     */
    void TouchOnline(const std::string& id, Peer& peer);

    /** 设置/清空设备别名（管理页「地址簿」等价能力；写库持久化）。 */
    bool SetAlias(const std::string& id, const std::string& alias);

    /** RegisterPk 注册结果 */
    enum class RegPkResult { Ok, UuidMismatch, TooFrequent, ServerError };

    /**
     * RegisterPk 完整校验+入库（UDP/TCP/WS 三通道共用）：
     * id 长度、IP 频控、uuid/pk 一致性、6s 窗口限频。
     * 返回非 Ok 时不做任何写入。
     */
    RegPkResult ValidateRegisterPk(const std::string& ip, const std::string& id,
                                   const std::vector<uint8_t>& uuid,
                                   const std::vector<uint8_t>& pk);

private:
    struct IpBlockEntry {
        uint32_t regCount = 0;
        std::time_t regTime = 0;
        std::set<std::string> ids;
        std::time_t idsTime = 0;
    };

    std::unordered_map<std::string, Peer> m_map;
    std::unordered_map<std::string, IpBlockEntry> m_block;   // IP_BLOCKER
    linas::CDatabase& m_db;
};

} // namespace linas::rdesk

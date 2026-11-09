#include "peer_registry.h"

#include <cstring>
#include <fstream>
#include <set>

#include "log.h"

namespace linas::rdesk {

namespace {

constexpr std::time_t kExpiredOffset = 3600;   // 官方 get_expired_time: now - 3600s
constexpr std::time_t kIpBlockDur = 60;        // IP_BLOCK_DUR
constexpr std::time_t kDaySeconds = 86400;     // DAY_SECONDS
constexpr uint32_t kIpMaxRegs = 600;           // 60s 内最大注册次数（放宽，多客户端共用出口 IP）
constexpr size_t kIpMaxIds = 300;              // 一天内最大不同 id 数
constexpr size_t kMaxPeerIdLen = 253;          // MAX_PEER_ID_LEN
constexpr std::time_t kRegPkWindow = 6;        // RegisterPk 频控窗口（秒）
constexpr uint32_t kRegPkWindowMax = 2;        // 窗口内允许次数

std::time_t ExpiredTime() { return std::time(nullptr) - kExpiredOffset; }

std::string GenerateGuid() {
    std::vector<uint8_t> bytes(16, 0);
    std::ifstream urandom("/dev/urandom", std::ios::binary);
    if (urandom) urandom.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
    return std::string(bytes.begin(), bytes.end());
}

std::string SqlBlobHex(const std::vector<uint8_t>& b) {
    static const char* hex = "0123456789abcdef";
    std::string s = "x'";
    for (uint8_t c : b) {
        s.push_back(hex[c >> 4]);
        s.push_back(hex[c & 0xF]);
    }
    s.push_back('\'');
    return s;
}

std::string SqlStr(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "''";
        else out.push_back(c);
    }
    out.push_back('\'');
    return out;
}

std::string InfoJson(const std::string& ip) {
    return "{\"ip\":\"" + ip + "\"}";
}

std::string ExtractIpFromInfoJson(const std::string& json) {
    const std::string key = "\"ip\":\"";
    const size_t pos = json.find(key);
    if (pos == std::string::npos) return json;
    const size_t start = pos + key.size();
    const size_t end = json.find('"', start);
    if (end == std::string::npos) return json;
    return json.substr(start, end - start);
}

} // namespace

PeerRegistry::PeerRegistry(linas::CDatabase& db) : m_db(db) {}

Peer* PeerRegistry::GetInMemory(const std::string& id) {
    auto it = m_map.find(id);
    return it == m_map.end() ? nullptr : &it->second;
}

Peer* PeerRegistry::Get(const std::string& id) {
    auto it = m_map.find(id);
    if (it != m_map.end()) return &it->second;

    auto res = std::unique_ptr<linas::CQueryResult>(m_db.Query(
        "SELECT guid, uuid, pk, info FROM rdesk_peer WHERE id = " + SqlStr(id)));
    if (!res || !res->Next()) return nullptr;

    Peer p;
    p.lastRegTime = ExpiredTime();
    p.regPkTime = p.lastRegTime;
    std::string guidStr = res->GetBlob(1);
    std::string uuidStr = res->GetBlob(2);
    std::string pkStr = res->GetBlob(3);
    p.guid.assign(guidStr.begin(), guidStr.end());
    p.uuid.assign(uuidStr.begin(), uuidStr.end());
    p.pk.assign(pkStr.begin(), pkStr.end());
    p.infoIp = ExtractIpFromInfoJson(res->GetString(4));
    p.addrIp = p.infoIp;
    p.addrPort = 0;

    auto inserted = m_map.emplace(id, std::move(p));
    return &inserted.first->second;
}

Peer& PeerRegistry::GetOrCreate(const std::string& id) {
    if (Peer* p = Get(id)) return *p;
    auto inserted = m_map.emplace(id, Peer{});
    inserted.first->second.lastRegTime = ExpiredTime();
    inserted.first->second.regPkTime = ExpiredTime();
    return inserted.first->second;
}

bool PeerRegistry::UpdatePk(const std::string& id, Peer& peer, const std::string& ip,
                            uint16_t port, const std::vector<uint8_t>& uuid,
                            const std::vector<uint8_t>& pk, bool updateUdpAddr) {
    LINAS_INFO("[rdesk] update_pk %s %s:%u %.*s %.*s", id.c_str(), ip.c_str(), port,
               static_cast<int>(uuid.size()), reinterpret_cast<const char*>(uuid.data()),
               static_cast<int>(pk.size()), reinterpret_cast<const char*>(pk.data()));

    if (updateUdpAddr) {
        peer.addrIp = ip;
        peer.addrPort = port;
    }
    peer.uuid = uuid;
    peer.pk = pk;
    peer.lastRegTime = std::time(nullptr);
    peer.infoIp = ip;

    const std::string info = InfoJson(ip);
    const std::string now = std::to_string(static_cast<long long>(std::time(nullptr)));

    bool ok;
    if (peer.guid.empty()) {
        const std::string g = GenerateGuid();
        peer.guid.assign(g.begin(), g.end());
        ok = m_db.Execute("INSERT INTO rdesk_peer (guid, id, uuid, pk, info, last_seen) VALUES (" +
                          SqlBlobHex(peer.guid) + ", " + SqlStr(id) + ", " +
                          SqlBlobHex(peer.uuid) + ", " + SqlBlobHex(peer.pk) + ", " +
                          SqlStr(info) + ", " + now + ")");
    } else {
        ok = m_db.Execute("UPDATE rdesk_peer SET pk = " + SqlBlobHex(peer.pk) +
                          ", info = " + SqlStr(info) + ", last_seen = " + now +
                          " WHERE guid = " + SqlBlobHex(peer.guid) + " AND id = " + SqlStr(id));
    }
    if (!ok) LINAS_ERROR("[rdesk] peer 持久化失败: id=%s", id.c_str());
    else peer.lastDbTouch = std::time(nullptr);
    return ok;
}

void PeerRegistry::TouchOnline(const std::string& id, Peer& peer) {
    const std::time_t now = std::time(nullptr);
    if (peer.lastDbTouch != 0 && now - peer.lastDbTouch < 30) return;
    peer.lastDbTouch = now;
    m_db.Execute("UPDATE rdesk_peer SET last_seen = " +
                 std::to_string(static_cast<long long>(now)) +
                 " WHERE id = " + SqlStr(id));
}

bool PeerRegistry::SetAlias(const std::string& id, const std::string& alias) {
    return m_db.Execute("UPDATE rdesk_peer SET alias = " + SqlStr(alias) +
                        " WHERE id = " + SqlStr(id));
}

bool PeerRegistry::CheckIpBlock(const std::string& ip, const std::string& id) {
    const std::time_t now = std::time(nullptr);
    auto& e = m_block[ip];

    if (now - e.regTime > kIpBlockDur) {
        e.regCount = 0;
    } else if (e.regCount > kIpMaxRegs) {
        return false;
    }
    e.regCount += 1;
    e.regTime = now;

    const bool isNew = e.ids.find(id) == e.ids.end();
    if (now - e.idsTime > kDaySeconds) {
        e.ids.clear();
    } else if (e.ids.size() > kIpMaxIds) {
        return !isNew;
    }
    if (isNew) e.ids.insert(id);
    e.idsTime = now;
    return true;
}

PeerRegistry::RegPkResult PeerRegistry::ValidateRegisterPk(
    const std::string& ip, const std::string& id,
    const std::vector<uint8_t>& uuid, const std::vector<uint8_t>& pk) {
    if (id.size() < 6 || id.size() > kMaxPeerIdLen)
        return RegPkResult::UuidMismatch;
    if (!CheckIpBlock(ip, id))
        return RegPkResult::TooFrequent;

    Peer& peer = GetOrCreate(id);
    if (!peer.uuid.empty()) {
        if (peer.uuid == uuid) {
            if (peer.infoIp != ip && peer.pk != pk) {
                LINAS_WARN("[rdesk] Peer %s ip/pk 不匹配: %s vs %s", id.c_str(), ip.c_str(),
                           peer.infoIp.c_str());
                return RegPkResult::UuidMismatch;
            }
        } else {
            LINAS_WARN("[rdesk] Peer %s uuid 不匹配", id.c_str());
            return RegPkResult::UuidMismatch;
        }
    }

    const std::time_t now = std::time(nullptr);
    if (now - peer.regPkTime > kRegPkWindow) {
        peer.regPkCount = 0;
    } else if (peer.regPkCount > kRegPkWindowMax) {
        return RegPkResult::TooFrequent;
    }
    peer.regPkCount += 1;
    peer.regPkTime = now;
    return RegPkResult::Ok;
}

} // namespace linas::rdesk

#include "share_manager.h"
#include "share_access.h"
#include "trash.h"
#include "module_registry.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <unistd.h>

#include "application.h"
#include "base64.h"
#include "cJSON.h"
#include "config.h"
#include "settings_store.h"
#include "share_config.h"
#include "log.h"
#include "share_path.h"
#include "sql.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

/** 共享名比较：大小写不敏感（SMB/SFTP 语义） */
/** 单引号转义（共享库 SQL 参数都是内部字符串）。 */
std::string SqlQuote(const std::string& value) {
    std::string out = "'";
    for(char c : value) {
        if(c == '\'')
            out += "''";
        else
            out.push_back(c);
    }
    out.push_back('\'');
    return out;
}

bool IsSameName(const std::string& a, const std::string& b) {
    if(a.size() != b.size())
        return false;
    for(size_t i = 0; i < a.size(); ++i) {
        if(std::tolower(static_cast<unsigned char>(a[i]))
           != std::tolower(static_cast<unsigned char>(b[i])))
            return false;
    }
    return true;
}


std::vector<std::string> SplitList(const std::string& value) {
    std::vector<std::string> items;
    std::stringstream ss(value);
    std::string item;
    while(std::getline(ss, item, ',')) {
        while(!item.empty() && (item.front() == ' ' || item.front() == '\t'))
            item.erase(item.begin());
        while(!item.empty() && (item.back() == ' ' || item.back() == '\t'))
            item.pop_back();
        if(!item.empty())
            items.push_back(item);
    }
    return items;
}

std::string FirstSegment(const std::string& vpath, std::string& rest) {
    std::string body = vpath.size() > 1 ? vpath.substr(1) : "";
    size_t slash = body.find('/');
    if(slash == std::string::npos) {
        rest.clear();
        return body;
    }
    rest = body.substr(slash + 1);
    return body.substr(0, slash);
}

/** 解析 FTP REST 偏移量；只接受纯十进制数字，拒绝溢出/负数/空串。 */
bool ParseRestOffset(const std::string& text, uint64_t& offset) {
    if(text.empty())
        return false;
    for(char c : text) {
        if(c < '0' || c > '9')
            return false;
    }
    errno = 0;
    char* end = nullptr;
    const unsigned long long value = std::strtoull(text.c_str(), &end, 10);
    if(errno != 0 || end == text.c_str() || *end != '\0')
        return false;
    offset = static_cast<uint64_t>(value);
    return true;
}

std::string DirLine(const std::string& name) {
    return "drwxr-xr-x 1 owner group 0 Jan 1 00:00 " + name + "\r\n";
}

std::string FileLine(const fs::directory_entry& entry) {
    std::error_code ec;
    bool isDir = entry.is_directory(ec);
    uintmax_t size = isDir ? 0 : entry.file_size(ec);
    std::string line = isDir ? "drwxr-xr-x 1 owner group " : "-rw-r--r-- 1 owner group ";
    line += std::to_string(size) + " Jan 1 00:00 " + entry.path().filename().string() + "\r\n";
    return line;
}

std::string GetHeader(const uvNetPlus::Http::CHttpMsg& msg, const std::string& name) {
    std::string lower;
    for(char c : name)
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    for(const auto& kv : msg.headers) {
        std::string key = kv.first;
        for(char& c : key)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if(key == lower)
            return kv.second;
    }
    return "";
}

} // namespace

struct FtpSession {
    User        user;
    bool        loggedIn = false;
    std::string pendingUser;
    std::string cwd = "/";
    std::string renameFrom;
    uint64_t    restOffset = 0;    // REST 标记：只作用于下一次 RETR/STOR/APPE
};

// ============================ 生命周期 ============================

void CShareManager::LoadShares() {
    m_shares.clear();
    if(!m_storeOpen)
        return;
    auto r = m_db.Query("SELECT id,name,protocol,path,smb_encrypt,guest_ok,guest_write"
                        " FROM shares ORDER BY id;");
    if(r == nullptr)
        return;
    while(r->Next()) {
        ShareDef share;
        share.id = r->GetInt(1);
        share.name = r->GetString(2);
        share.protocol = r->GetString(3);
        share.path = r->GetString(4);
        share.smbEncrypt = r->GetInt(5) != 0;
        share.guestOk = r->GetInt(6) != 0;
        share.guestWrite = r->GetInt(7) != 0;
        auto a = m_db.Query("SELECT principal_type,principal,can_write FROM share_acls"
                            " WHERE share_id=" + std::to_string(share.id) + ";");
        if(a != nullptr) {
            while(a->Next()) {
                const std::string type = a->GetString(1);
                const std::string principal = a->GetString(2);
                const bool canWrite = a->GetInt(3) != 0;
                if(type == "group") {
                    share.readGroups.push_back(principal);
                    if(canWrite)
                        share.writeGroups.push_back(principal);
                } else {
                    share.readUsers.push_back(principal);
                    if(canWrite)
                        share.writeUsers.push_back(principal);
                }
            }
        }
        m_shares.push_back(std::move(share));
    }
}

void CShareManager::LoadServiceConfig() {
    m_enable = CConfig::GetBool("Share", "enable", true);
    m_requireAuth = CConfig::GetBool("Share", "requireAuth", true);
    m_fallbackUser = CConfig::Get("Share", "user", "nas");
    m_fallbackPassword = CConfig::Get("Share", "password", "nas");
    m_maxConcurrentTransfers = CConfig::GetInt("Share", "maxConcurrentTransfers", 0);
    m_ftpPort = CConfig::GetInt("Share", "ftpPort", 2121);
    m_davPort = CConfig::GetInt("Share", "webdavPort", 8081);
#if defined(LINAS_HAS_SFTP)
    m_sftpPort = CConfig::GetInt("Share", "sftpPort", 2022);
    m_sftpRoot = CConfig::Get("Share", "sftpRoot", "");
    m_sftpHostKey = CConfig::Get("Share", "sftpHostKey", "./conf/ssh_host_rsa_key");
    m_sftpAuthorizedKeys = CConfig::Get("Share", "sftpAuthorizedKeys", "./conf/authorized_keys.d");
#endif
#if defined(LINAS_HAS_SMB)
    m_smbPort = CConfig::GetInt("Share", "smbPort", 445);
    m_smbName = CConfig::Get("Share", "smbName", "");
    m_smbSigning = CConfig::GetBool("Share", "smbSigning", true);
    m_smbMaxDialect = CConfig::Get("Share", "smbMaxDialect", "auto");
    m_smbSigningRequired = CConfig::GetBool("Share", "smbSigningRequired", false);
    m_smbEncryptData = CConfig::GetBool("Share", "smbEncrypt", false);
    m_smbIpc = CConfig::GetBool("Share", "smbIpc", false);
    m_smbOplocks = CConfig::GetBool("Share", "smbOplocks", false);
    m_smbLeases = CConfig::GetBool("Share", "smbLeases", false);
    m_smbCompress = CConfig::GetBool("Share", "smbCompress", false);
    // 3.1.1 签名算法：auto / cmac / gmac
    {
        const std::string v = CConfig::Get("Share", "smbSignAlgo", "auto");
        if(v == "cmac")
            m_smbSignAlgo = uvNetPlus::Smb::kSignAlgAesCmac;
        else if(v == "gmac")
            m_smbSignAlgo = uvNetPlus::Smb::kSignAlgAesGmac;
    }
    // 加密算法白名单（逗号分隔：128ccm/128gcm/256ccm/256gcm；空 = 全部，优先 256-GCM）
    {
        const std::string v = CConfig::Get("Share", "smbCiphers", "");
        if(v.find("128ccm") != std::string::npos)
            m_smbCiphers |= 1u << (uvNetPlus::Smb::kCipherAes128Ccm - 1);
        if(v.find("128gcm") != std::string::npos)
            m_smbCiphers |= 1u << (uvNetPlus::Smb::kCipherAes128Gcm - 1);
        if(v.find("256ccm") != std::string::npos)
            m_smbCiphers |= 1u << (uvNetPlus::Smb::kCipherAes256Ccm - 1);
        if(v.find("256gcm") != std::string::npos)
            m_smbCiphers |= 1u << (uvNetPlus::Smb::kCipherAes256Gcm - 1);
    }
    m_smbComment = CConfig::Get("Share", "smbComment", "");
    m_smbDomain = CConfig::Get("Share", "smbDomain", "WORKGROUP");
#endif

    // ---- 局域网发现（WSD / NBNS）：让 Windows「网络」里出现本机 ----
    // SMB 访客策略（Samba map to guest / public 等价物）
    m_guestEnabled = CConfig::GetBool("Smb", "guest", false);

    m_discover = CConfig::GetBool("Share", "discover", false);
    m_discoverAddress = CConfig::Get("Share", "discoverAddress", "");
    m_discoverName = CConfig::Get("Share", "discoverName", "");
    m_discoverComment = CConfig::Get("Share", "discoverComment", "");
    m_discoverModel = CConfig::Get("Share", "discoverModel", "Linas NAS");
    m_discoverWorkgroup = CConfig::Get("Share", "discoverWorkgroup", "");
    m_wsdPort = CConfig::GetInt("Share", "wsdPort", 3702);
    m_nbnsPort = CConfig::GetInt("Share", "nbnsPort", 137);
    m_llmnrPort = CConfig::GetInt("Share", "llmnrPort", 5355);
    m_discoverMetaPort = CConfig::GetInt("Share", "discoverMetaPort", 5357);
#if defined(LINAS_HAS_SMB)
    // 发现信息缺省复用 SMB 的名称/注释/工作组
    if(m_discoverName.empty())
        m_discoverName = m_smbName;
    // 注释（FriendlyName）只复用 SMB 备注；不要拿工作组名当设备名
    if(m_discoverComment.empty())
        m_discoverComment = m_smbComment;
    if(m_discoverWorkgroup.empty())
        m_discoverWorkgroup = m_smbDomain;
#endif
    if(m_discoverWorkgroup.empty())
        m_discoverWorkgroup = "WORKGROUP";
    // FriendlyName 留空时由 uvnetplus 用主机名；不要回落到工作组名

    m_tls = CConfig::GetBool("Share", "tls", false);
    m_tlsCert = CConfig::Get("Share", "tlsCert", "");
    m_tlsKey = CConfig::Get("Share", "tlsKey", "");
    m_tlsCa = CConfig::Get("Share", "tlsCa", "");

}

bool CShareManager::Init(CApplication& app) {
    m_app = &app;
    m_auth = dynamic_cast<CAuthManager*>(app.FindModule("auth"));

    LoadServiceConfig();
    m_configFile = CConfig::File();

    std::string storeError;
    if(!OpenStore(storeError)) {
        LINAS_ERROR("共享数据库初始化失败: %s", storeError.c_str());
        return false;
    }
    MigrateLegacyShares();
    LoadShares();
    RefreshDbWatchStamp();
    StartDbWatch(5);
    SetShareProvider(this);

    std::error_code ec;
    for(const auto& share : m_shares)
        fs::create_directories(share.path, ec);

    LINAS_INFO("共享模块就绪：%zu 个共享（数据库），认证=%s",
               m_shares.size(), m_auth != nullptr ? "auth 模块" : "配置回退");
    return true;
}

bool CShareManager::OpenStore(std::string& error) {
    error.clear();
    const DbConfig config = CApplication::DatabaseConfig();
    if(!m_db.Open(config)) {
        error = "打开共享数据库失败";
        return false;
    }
    if(!InitStoreSchema(error)) {
        m_db.Close();
        return false;
    }
    m_storeOpen = true;
    return true;
}

bool CShareManager::InitStoreSchema(std::string& error) {
    error.clear();
    const SqlDialect sql = DialectOf(m_db);
    bool ok = m_db.Execute(
        "CREATE TABLE IF NOT EXISTS shares ("
        "  id           " + std::string(sql.AutoIncrementPk()) + ","
        "  name         VARCHAR(128),"
        "  protocol     VARCHAR(16),"
        "  path         VARCHAR(1024),"
        "  smb_encrypt  INTEGER DEFAULT 0,"
        "  guest_ok     INTEGER DEFAULT 0,"
        "  guest_write  INTEGER DEFAULT 0,"
        "  created_at   BIGINT,"
        "  updated_at   BIGINT,"
        "  UNIQUE(protocol, name)"
        ");");
    ok = ok && m_db.Execute(
        "CREATE TABLE IF NOT EXISTS share_acls ("
        "  share_id       INTEGER,"
        "  principal_type VARCHAR(8),"
        "  principal      VARCHAR(128),"
        "  can_write      INTEGER DEFAULT 0,"
        "  PRIMARY KEY(share_id, principal_type, principal)"
        ");");
    if(!ok)
        error = "创建共享表失败";
    return ok;
}

bool CShareManager::SaveShareAcls(int shareId, const ShareDef& share, std::string& error) {
    error.clear();
    if(!m_db.Execute("DELETE FROM share_acls WHERE share_id=" + std::to_string(shareId) + ";")) {
        error = "清理共享授权失败";
        return false;
    }
    auto insert = [&](const std::string& type, const std::string& principal, bool canWrite) {
        return m_db.Execute("INSERT INTO share_acls(share_id,principal_type,principal,can_write)"
                            " VALUES(" + std::to_string(shareId) + "," + SqlQuote(type) + ","
                            + SqlQuote(principal) + "," + (canWrite ? "1" : "0") + ");");
    };
    std::set<std::string> readUsers(share.readUsers.begin(), share.readUsers.end());
    std::set<std::string> writeUsers(share.writeUsers.begin(), share.writeUsers.end());
    std::set<std::string> readGroups(share.readGroups.begin(), share.readGroups.end());
    std::set<std::string> writeGroups(share.writeGroups.begin(), share.writeGroups.end());
    for(const auto& name : readUsers) {
        if(!insert("user", name, writeUsers.count(name) > 0)) {
            error = "写入用户授权失败: " + name;
            return false;
        }
    }
    for(const auto& name : writeUsers) {
        if(readUsers.count(name) == 0 && !insert("user", name, true)) {
            error = "写入用户授权失败: " + name;
            return false;
        }
    }
    for(const auto& name : readGroups) {
        if(!insert("group", name, writeGroups.count(name) > 0)) {
            error = "写入组授权失败: " + name;
            return false;
        }
    }
    for(const auto& name : writeGroups) {
        if(readGroups.count(name) == 0 && !insert("group", name, true)) {
            error = "写入组授权失败: " + name;
            return false;
        }
    }
    return true;
}

void CShareManager::MigrateLegacyShares() {
    if(!m_storeOpen)
        return;
    auto count = m_db.Query("SELECT COUNT(*) FROM shares;");
    const bool empty = count == nullptr || !count->Next() || count->GetInt64(1) == 0;
    if(empty) {
        const auto legacy = ParseSharesFromConfig();
        for(const auto& share : legacy) {
            const std::string sql =
                "INSERT INTO shares(name,protocol,path,smb_encrypt,guest_ok,guest_write,"
                "created_at,updated_at) VALUES(" + SqlQuote(share.name) + ","
                + SqlQuote(share.protocol) + "," + SqlQuote(share.path) + ","
                + (share.smbEncrypt ? "1" : "0") + "," + (share.guestOk ? "1" : "0") + ","
                + (share.guestWrite ? "1" : "0") + ","
                + std::to_string(static_cast<int64_t>(std::time(nullptr))) + ","
                + std::to_string(static_cast<int64_t>(std::time(nullptr))) + ");";
            if(!m_db.Execute(sql))
                continue;                    // 重复/非法条目跳过
            auto last = m_db.Query(m_db.IsSqlite() ? "SELECT last_insert_rowid();"
                                                   : "SELECT LAST_INSERT_ID();");
            if(last == nullptr || !last->Next())
                continue;
            std::string aclError;
            SaveShareAcls(last->GetInt(1), share, aclError);
        }
        if(!legacy.empty())
            LINAS_INFO("已迁移 %zu 个共享到数据库", legacy.size());
    }
    // 共享定义已入库：清理配置文件中的 shares= 和 [Share.*] 段（保留 [Share] 全局设置）
    if(!CConfig::Get("Share", "shares", "").empty()) {
        std::string error;
        if(!WriteSharesToConfig(CConfig::File(), {}, error))
            LINAS_WARN("清理配置文件共享段失败: %s", error.c_str());
        else
            LINAS_INFO("已从配置文件移除共享定义（改存数据库）");
    }
    // 旧公开链接只存了共享名：按 WebDAV 共享回填 share_id
    m_db.Execute("UPDATE share_links SET share_id=(SELECT id FROM shares"
                 " WHERE shares.name=share_links.share AND shares.protocol='webdav'"
                 " LIMIT 1) WHERE share_id=0;");
    std::string overrideError;
    if(CSettingsStore::Instance().RemoveShareOverrides(overrideError)) {
        std::map<std::string, std::map<std::string, std::string>> overrides;
        if(CSettingsStore::Instance().LoadAll(overrides, overrideError))
            CConfig::LoadOverrides(overrides);
    }
}

void CShareManager::RefreshDbWatchStamp() {
    if(!m_storeOpen)
        return;
    auto r = m_db.Query("SELECT COUNT(*),COALESCE(MAX(updated_at),0) FROM shares;");
    if(r != nullptr && r->Next())
        m_dbWatchStamp = std::to_string(r->GetInt64(1)) + ":"
                         + std::to_string(r->GetInt64(2));
}

void CShareManager::StartDbWatch(unsigned intervalSec) {
    if(intervalSec == 0 || m_dbWatchTimer != 0 || m_app == nullptr || !m_storeOpen)
        return;
    m_dbWatchTimer = m_app->Scheduler().Every(
        static_cast<uint64_t>(intervalSec) * 1000, [this]() {
            if(!m_storeOpen)
                return;
            auto r = m_db.Query("SELECT COUNT(*),COALESCE(MAX(updated_at),0) FROM shares;");
            if(r == nullptr || !r->Next())
                return;
            const std::string stamp = std::to_string(r->GetInt64(1)) + ":"
                                      + std::to_string(r->GetInt64(2));
            if(stamp == m_dbWatchStamp)
                return;
            m_dbWatchStamp = stamp;
            LINAS_INFO("检测到共享数据库变更，热重载共享定义");
            Reload();
        });
}

namespace {
/** 写「生效端口」状态文件（定义见下；Start/重启后调用） */
void WriteShareState(const std::string& configFile, const std::map<std::string, int>& ports);
} // namespace

void CShareManager::NormalizeServiceMask() {
    std::set<std::string> out;
    std::string item;
    m_serviceSet.clear();
    auto flush = [&]() {
        while(!item.empty() && (item.front() == ' ' || item.front() == '\t'))
            item.erase(item.begin());
        while(!item.empty() && (item.back() == ' ' || item.back() == '\t'))
            item.pop_back();
        for(char& c : item)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if(!item.empty())
            out.insert(item);
        item.clear();
    };
    for(char c : m_serviceMask) {
        if(c == ',')
            flush();
        else
            item.push_back(c);
    }
    flush();
    if(out.empty() || out.count("all")) {
        m_serviceMask = "all";
        m_serviceSet = {"all"};
        return;
    }
    static const char* const kAllowed[] = {"ftp", "sftp", "smb", "webdav"};
    for(const char* allowed : kAllowed) {
        if(out.count(allowed))
            m_serviceSet.insert(allowed);
    }
    if(m_serviceSet.empty()) {
        m_serviceMask = "all";
        m_serviceSet = {"all"};
        return;
    }
    m_serviceMask.clear();
    for(const auto& service : m_serviceSet) {
        if(!m_serviceMask.empty())
            m_serviceMask += ",";
        m_serviceMask += service;
    }
}

void CShareManager::SetServiceMask(std::string services) {
    m_serviceMask = std::move(services);
    NormalizeServiceMask();
    LINAS_INFO("共享服务掩码: %s", m_serviceMask.c_str());
}

bool CShareManager::ServiceEnabled(const std::string& service) const {
    return m_serviceSet.count("all") > 0 || m_serviceSet.count(service) > 0;
}

void CShareManager::Start() {
    if(m_embedded) {
        LINAS_INFO("共享模块嵌入式模式：WebDAV 由 linas-web 提供，不启动独立共享端口");
        return;
    }
    if(ServiceEnabled("ftp"))
        StartFtp();
    if(ServiceEnabled("webdav"))
        StartWebDav();
    if(ServiceEnabled("sftp"))
        StartSftp();
    if(ServiceEnabled("smb")) {
        StartSmb();
        StartDiscover();
    }
    StartControl();               // 控制套接字：web 主动通知重载/重启
    StartConfigWatch(5);          // 配置文件变更轮询（手工编辑后热重载共享定义）
    WriteShareState(m_configFile, LivePorts());
}

std::string CShareManager::ControlSocketPath(const std::string& configFile,
                                             const std::string& service) {
#if defined(_WIN32)
    // Windows 的 libuv 使用命名管道：从配置路径派生稳定的管道名
    uint64_t h = 1469598103934665603ull;
    for(unsigned char c : configFile) {
        h ^= c;
        h *= 1099511628211ull;
    }
    char name[64];
    std::snprintf(name, sizeof(name), "\\\\.\\pipe\\linas-share-%016llx",
                  static_cast<unsigned long long>(h));
    return name;
#else
    if(service.empty() || service == "all")
        return configFile + ".share.sock";
    return configFile + ".share-" + service + ".sock";
#endif
}

std::string CShareManager::ControlSocketPathForMask() const {
    if(m_serviceSet.size() == 1 && !m_serviceSet.count("all"))
        return ControlSocketPath(m_configFile, *m_serviceSet.begin());
    return ControlSocketPath(m_configFile);
}

bool CShareManager::ControlListening() const {
    return m_control != nullptr && m_control->Listening();
}

void CShareManager::StartControl() {
    if(m_configFile.empty() || m_embedded || m_control)
        return;
    const std::string path = ControlSocketPathForMask();
    m_control = m_app->Net()->CreateUnixServer();
    if(m_control == nullptr) {
        LINAS_WARN("共享控制套接字创建失败（web 将无法主动通知重启）");
        return;
    }
    m_control->OnListen = [path](uvNetPlus::CUnixServer&, std::string_view error) {
        if(error.empty())
            LINAS_INFO("共享控制套接字已监听: %s", path.c_str());
        else
            LINAS_WARN("共享控制套接字监听失败 %s: %s", path.c_str(),
                       std::string(error).c_str());
    };
    m_control->OnConnection = [this](uvNetPlus::CUnixServer&,
                                     std::shared_ptr<uvNetPlus::CUnixSocket> client) {
        auto buffer = std::make_shared<std::string>();
        std::weak_ptr<uvNetPlus::CUnixSocket> weakClient = client;
        client->OnRecv = [this, weakClient, buffer](uvNetPlus::CUnixSocket&,
                                                    std::string_view data) {
            auto alive = weakClient.lock();
            if(!alive)
                return;
            buffer->append(data.data(), data.size());
            size_t pos = 0;
            while(true) {
                const size_t nl = buffer->find('\n', pos);
                if(nl == std::string::npos)
                    break;
                std::string line = buffer->substr(pos, nl - pos);
                pos = nl + 1;
                if(!line.empty())
                    HandleControlLine(alive, line);
            }
            if(pos > 0)
                buffer->erase(0, pos);
            if(buffer->size() > 64 * 1024) {
                buffer->clear();
                alive->Close();
            }
        };
    };
    if(!m_control->Listen(path, 0600)) {
        LINAS_WARN("共享控制套接字无法监听: %s", path.c_str());
        m_control.reset();
    }
}

void CShareManager::StopControl() {
    if(!m_control)
        return;
    m_control->OnConnection = nullptr;
    m_control->OnListen = nullptr;
    m_control->Close();
    m_control.reset();
}

void CShareManager::HandleControlLine(const std::shared_ptr<uvNetPlus::CUnixSocket>& client,
                                      const std::string& line) {
    cJSON* request = cJSON_Parse(line.c_str());
    std::string id;
    std::string op;
    if(request != nullptr) {
        cJSON* idJson = cJSON_GetObjectItemCaseSensitive(request, "id");
        if(cJSON_IsString(idJson))
            id = idJson->valuestring;
        cJSON* opJson = cJSON_GetObjectItemCaseSensitive(request, "op");
        if(cJSON_IsString(opJson))
            op = opJson->valuestring;
        cJSON_Delete(request);
    }

    cJSON* reply = cJSON_CreateObject();
    cJSON_AddStringToObject(reply, "id", id.c_str());
    cJSON* data = cJSON_CreateObject();
    cJSON* ports = cJSON_CreateObject();

    bool ok = true;
    std::string detail;
    if(op == "reload" || op == "restart") {
        std::string error;
        if(RestartServices(error)) {
            detail = "共享服务已重启";
        } else {
            ok = false;
            detail = "共享服务重启失败：" + error;
        }
    } else if(op == "status") {
        detail = "running";
    } else {
        ok = false;
        detail = "未知操作: " + op;
    }

    for(const auto& kv : LivePorts())
        cJSON_AddNumberToObject(ports, kv.first.c_str(), kv.second);
    cJSON_AddNumberToObject(data, "pid", static_cast<double>(::getpid()));
    cJSON_AddStringToObject(data, "detail", detail.c_str());
    cJSON_AddItemToObject(data, "ports", ports);
    cJSON_AddBoolToObject(reply, "ok", ok);
    cJSON_AddItemToObject(reply, "data", data);
    if(!ok)
        cJSON_AddStringToObject(reply, "error", detail.c_str());

    char* text = cJSON_PrintUnformatted(reply);
    std::string out = text != nullptr ? text : "{}";
    if(text != nullptr)
        cJSON_free(text);
    cJSON_Delete(reply);
    if(client)
        client->Send(out + "\n");
}

bool CShareManager::NotifyPeerRestart(NotifyCallback cb) {
    if(m_app == nullptr || m_configFile.empty()) {
        if(cb)
            cb(false, "未配置共享控制套接字", {});
        return false;
    }

    struct AggregateState {
        size_t pending = 0;
        bool ok = true;
        std::string detail;
        std::map<std::string, int> ports;
        NotifyCallback cb;

        void finish() {
            if(cb) {
                auto callback = std::move(cb);
                cb = nullptr;
                callback(ok, detail.empty() && ok ? "外部共享服务已通知" : detail, ports);
            }
        }
    };
    auto state = std::make_shared<AggregateState>();
    state->cb = std::move(cb);
    for(const auto& kv : DesiredServices()) {
        if(!kv.second)
            continue;
        state->pending++;
        NotifyServiceRestart(kv.first, [state, service = kv.first](
                                                bool serviceOk, const std::string& detail,
                                                const std::map<std::string, int>& ports) {
            state->ok = state->ok && serviceOk;
            if(!detail.empty()) {
                if(!state->detail.empty())
                    state->detail += "；";
                state->detail += service + ": " + detail;
            }
            state->ports.insert(ports.begin(), ports.end());
            if(--state->pending == 0)
                state->finish();
        });
    }
    if(state->pending == 0) {
        if(state->cb)
            state->cb(true, "没有已配置的外部共享服务", {});
        return false;
    }
    return true;
}

bool CShareManager::NotifyServiceRestart(const std::string& service,
                                         NotifyCallback cb) {
    if(m_app == nullptr || m_configFile.empty()) {
        if(cb)
            cb(false, "未配置共享控制套接字", {});
        return false;
    }

    const std::string path = ControlSocketPath(m_configFile, service);
    auto sock = m_app->Net()->CreateUnixSocket();
    if(sock == nullptr) {
        if(cb)
            cb(false, "无法创建控制连接", {});
        return false;
    }

    struct NotifyState {
        std::shared_ptr<uvNetPlus::CUnixSocket> sock;
        std::string                             buffer;
        uv_timer_t                              timer{};
        bool                                    finished = false;
        NotifyCallback                          cb;

        void finish(bool ok, const std::string& detail,
                    const std::map<std::string, int>& ports) {
            if(finished)
                return;
            finished = true;
            uv_timer_stop(&timer);
            if(!uv_is_closing(reinterpret_cast<uv_handle_t*>(&timer))) {
                // timer.data 持有 shared_ptr，close 回调里释放
                uv_close(reinterpret_cast<uv_handle_t*>(&timer), [](uv_handle_t* handle) {
                    delete static_cast<std::shared_ptr<NotifyState>*>(handle->data);
                });
            }
            if(sock) {
                sock->OnConnect = nullptr;
                sock->OnRecv = nullptr;
                sock->OnClose = nullptr;
                sock->OnError = nullptr;
                sock->Close();
                sock.reset();
            }
            if(cb) {
                auto callback = std::move(cb);
                cb = nullptr;
                callback(ok, detail, ports);
            }
        }
    };

    auto state = std::make_shared<NotifyState>();
    state->sock = sock;
    state->cb = std::move(cb);
    state->timer.data = new std::shared_ptr<NotifyState>(state);
    uv_timer_init(m_app->Loop(), &state->timer);
    uv_timer_start(&state->timer, [](uv_timer_t* timer) {
        auto* holder = static_cast<std::shared_ptr<NotifyState>*>(timer->data);
        if(holder && *holder)
            (*holder)->finish(false, "等待共享服务应答超时（控制套接字未响应）", {});
    }, 3000, 0);

    sock->OnConnect = [state](uvNetPlus::CUnixSocket&, std::string_view error) {
        if(!error.empty()) {
            state->finish(false, "无法连接共享服务（" + std::string(error) + "）", {});
            return;
        }
        state->sock->Send("{\"id\":\"1\",\"op\":\"reload\"}\n");
    };
    sock->OnRecv = [state](uvNetPlus::CUnixSocket&, std::string_view data) {
        state->buffer.append(data.data(), data.size());
        const size_t nl = state->buffer.find('\n');
        if(nl == std::string::npos)
            return;
        const std::string line = state->buffer.substr(0, nl);
        cJSON* root = cJSON_Parse(line.c_str());
        if(root == nullptr) {
            state->finish(false, "共享服务应答不是合法 JSON", {});
            return;
        }
        const bool ok = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "ok"));
        std::string detail;
        cJSON* dataJson = cJSON_GetObjectItemCaseSensitive(root, "data");
        if(cJSON_IsObject(dataJson)) {
            cJSON* detailJson = cJSON_GetObjectItemCaseSensitive(dataJson, "detail");
            if(cJSON_IsString(detailJson))
                detail = detailJson->valuestring;
        }
        std::map<std::string, int> ports;
        cJSON* portsJson = cJSON_IsObject(dataJson)
            ? cJSON_GetObjectItemCaseSensitive(dataJson, "ports") : nullptr;
        if(cJSON_IsObject(portsJson)) {
            cJSON* item = nullptr;
            cJSON_ArrayForEach(item, portsJson) {
                if(cJSON_IsNumber(item))
                    ports[item->string] = item->valueint;
            }
        }
        cJSON_Delete(root);
        state->finish(ok, detail.empty() ? (ok ? "共享服务已重启" : "共享服务重启失败") : detail,
                      ports);
    };
    sock->OnClose = [state](uvNetPlus::CUnixSocket&) {
        state->finish(false, "共享服务控制连接已关闭（服务可能未运行）", {});
    };
    sock->OnError = [state](uvNetPlus::CUnixSocket&, uvNetPlus::ErrorCode,
                            std::string_view error) {
        state->finish(false, "控制连接错误：" + std::string(error), {});
    };

    if(!sock->Connect(path)) {
        state->finish(false, "无法连接控制套接字: " + path, {});
        return false;
    }
    return true;
}

std::string CShareManager::StateFilePath(const std::string& configFile) {
    return configFile + ".share-state";
}


namespace {

/** 写「生效端口」状态文件（其它进程读取用；原子替换） */
void WriteShareState(const std::string& configFile, const std::map<std::string, int>& ports) {
    if(configFile.empty())
        return;
    const std::string path = configFile + ".share-state";
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if(!out.is_open())
            return;
        out << "seen=" << static_cast<long long>(std::time(nullptr)) << "\n";
        for(const auto& kv : ports)
            out << kv.first << "=" << kv.second << "\n";
    }
    std::error_code ec;
    fs::rename(tmp, path, ec);
    if(ec)
        fs::remove(tmp, ec);
}

} // namespace

bool CShareManager::RestartServices(std::string& error) {
    error.clear();
    if(m_embedded) {
        if(!CConfig::Reload()) {
            error = "重新读取配置文件失败";
            return false;
        }
        LoadServiceConfig();
        LoadShares();
        return true;
    }
    // 1) 关闭现有监听（配置轮询定时器不动）
    StopDiscover();
    if(m_server) {
        m_server->Close();
        m_server.reset();
    }
    if(m_davServer) {
        m_davServer->Close();
        m_davServer.reset();
    }
    m_davShare.reset();
#if defined(LINAS_HAS_SFTP)
    if(m_sshServer) {
        m_sshServer->Close();
        m_sshServer.reset();
    }
#endif
#if defined(LINAS_HAS_SMB)
    if(m_smbServer) {
        m_smbServer->Close();
        m_smbServer.reset();
    }
#endif

    // 2) 重读配置（端口/加密/签名等）与共享定义
    if(!CConfig::Reload()) {
        error = "重新读取配置文件失败";
        return false;
    }
    LoadServiceConfig();
    LoadShares();
#if defined(LINAS_HAS_SFTP)
    BuildSftpExposed();
#endif

    // 3) 重新启动监听
    if(ServiceEnabled("ftp"))
        StartFtp();
    if(ServiceEnabled("webdav"))
        StartWebDav();
    if(ServiceEnabled("sftp"))
        StartSftp();
    if(ServiceEnabled("smb")) {
        StartSmb();
        StartDiscover();
    }
#if defined(LINAS_HAS_SFTP)
    const int sftpPortForLog = m_sftpPort;
#else
    const int sftpPortForLog = 0;
#endif
    LINAS_INFO("共享服务已重启：FTP=%d WebDAV=%d SFTP=%d SMB=%d 局域网发现=%s",
               m_ftpPort, m_davPort, sftpPortForLog, m_smbPort,
               (m_discover && m_discoverer) ? "开" : "关");
    WriteShareState(m_configFile, LivePorts());
    return true;
}

bool CShareManager::TrashOrDelete(const ShareDef& share, const std::string& relPath,
                                  std::string& error) const {
    if(CShareTrash::Enabled()) {
        if(CShareTrash::MoveToTrash(share, relPath, error))
            return true;
        LINAS_WARN("移入回收站失败（改为直接删除）: %s（%s）", relPath.c_str(), error.c_str());
        error.clear();
    }
    std::error_code ec;
    const fs::path target = (fs::path(share.path) / relPath).lexically_normal();
    fs::remove_all(target, ec);
    if(ec) {
        error = "删除失败: " + ec.message();
        return false;
    }
    return true;
}

bool CShareManager::BeginTransfer(std::string& error) {
    error.clear();
    std::lock_guard<std::mutex> lock(m_transferMutex);
    if(m_maxConcurrentTransfers > 0 && m_activeTransfers >= m_maxConcurrentTransfers) {
        error = "并发传输数已达上限（" + std::to_string(m_maxConcurrentTransfers) + "）";
        return false;
    }
    m_activeTransfers++;
    return true;
}

void CShareManager::EndTransfer() {
    std::lock_guard<std::mutex> lock(m_transferMutex);
    if(m_activeTransfers > 0)
        m_activeTransfers--;
}

int CShareManager::ActiveTransfers() const {
    std::lock_guard<std::mutex> lock(m_transferMutex);
    return m_activeTransfers;
}

std::map<std::string, int> CShareManager::LivePorts() const {
    std::map<std::string, int> out;
    out["ftp"] = (ServiceEnabled("ftp") && m_server) ? m_ftpPort : 0;
    out["webdav"] = (ServiceEnabled("webdav") && m_davServer) ? m_davPort : 0;
    out["sftp"] = 0;
    out["smb"] = 0;
#if defined(LINAS_HAS_SFTP)
    out["sftp"] = (ServiceEnabled("sftp") && m_sshServer) ? m_sftpPort : 0;
#endif
#if defined(LINAS_HAS_SMB)
    out["smb"] = (ServiceEnabled("smb") && m_smbServer) ? m_smbPort : 0;
#endif
    return out;
}

int CShareManager::PortForService(const std::string& service) const {
    if(service == "ftp") return m_ftpPort;
    if(service == "webdav") return m_davPort;
    if(service == "sftp") return m_sftpPort;
    if(service == "smb") return m_smbPort;
    return 0;
}

bool CShareManager::ServiceDesired(const std::string& service) const {
    if(!m_enable || PortForService(service) <= 0)
        return false;
    return std::any_of(m_shares.begin(), m_shares.end(), [&](const ShareDef& share) {
        return share.protocol == service;
    });
}

std::map<std::string, bool> CShareManager::DesiredServices() const {
    return {{"ftp", ServiceDesired("ftp")},
            {"sftp", ServiceDesired("sftp")},
            {"smb", ServiceDesired("smb")}};
}

/*====================== 在线编辑：校验 / 写回 / 热重载 ======================*/

bool CShareManager::AddShare(ShareDef& share, bool createDir, std::string& error) {
    error.clear();
    if(!m_storeOpen) {
        error = "共享数据库未打开";
        return false;
    }
    if(!ValidateShareChange(m_shares, share, true, error))
        return false;
    if(createDir) {
        std::error_code ec;
        fs::create_directories(share.path, ec);
        if(ec) {
            error = "创建共享目录失败: " + ec.message();
            return false;
        }
    }
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    const std::string sql =
        "INSERT INTO shares(name,protocol,path,smb_encrypt,guest_ok,guest_write,"
        "created_at,updated_at) VALUES(" + SqlQuote(share.name) + ","
        + SqlQuote(share.protocol) + "," + SqlQuote(share.path) + ","
        + (share.smbEncrypt ? "1" : "0") + "," + (share.guestOk ? "1" : "0") + ","
        + (share.guestWrite ? "1" : "0") + "," + std::to_string(now) + ","
        + std::to_string(now) + ");";
    if(!m_db.Execute(sql)) {
        error = "写入共享失败（同协议下名称可能重复）";
        return false;
    }
    auto last = m_db.Query(m_db.IsSqlite() ? "SELECT last_insert_rowid();"
                                           : "SELECT LAST_INSERT_ID();");
    if(last == nullptr || !last->Next()) {
        error = "读取共享 id 失败";
        return false;
    }
    share.id = last->GetInt(1);
    if(!SaveShareAcls(share.id, share, error)) {
        m_db.Execute("DELETE FROM shares WHERE id=" + std::to_string(share.id) + ";");
        share.id = 0;
        return false;
    }
    Reload();
    LINAS_INFO("已新增共享: [%s] %s → %s", share.protocol.c_str(), share.name.c_str(),
               share.path.c_str());
    return true;
}

bool CShareManager::UpdateShare(ShareDef& share, bool createDir, std::string& error) {
    error.clear();
    if(!m_storeOpen) {
        error = "共享数据库未打开";
        return false;
    }
    if(share.id <= 0) {
        error = "缺少共享 id";
        return false;
    }
    if(FindShare(share.id) == nullptr) {
        error = "共享不存在";
        return false;
    }
    std::vector<ShareDef> others;
    for(const auto& other : m_shares) {
        if(other.id != share.id)
            others.push_back(other);
    }
    // 按“新增”校验新名称/协议/路径，但排除自身
    if(!ValidateShareChange(others, share, true, error))
        return false;
    if(createDir) {
        std::error_code ec;
        fs::create_directories(share.path, ec);
        if(ec) {
            error = "创建共享目录失败: " + ec.message();
            return false;
        }
    }
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    const std::string sql =
        "UPDATE shares SET name=" + SqlQuote(share.name)
        + ",protocol=" + SqlQuote(share.protocol)
        + ",path=" + SqlQuote(share.path)
        + ",smb_encrypt=" + (share.smbEncrypt ? "1" : "0")
        + ",guest_ok=" + (share.guestOk ? "1" : "0")
        + ",guest_write=" + (share.guestWrite ? "1" : "0")
        + ",updated_at=" + std::to_string(now)
        + " WHERE id=" + std::to_string(share.id) + ";";
    if(!m_db.Execute(sql)) {
        error = "更新共享失败（同协议下名称可能重复）";
        return false;
    }
    if(!SaveShareAcls(share.id, share, error))
        return false;
    Reload();
    LINAS_INFO("已更新共享: [%s] %s → %s", share.protocol.c_str(), share.name.c_str(),
               share.path.c_str());
    return true;
}

bool CShareManager::RemoveShare(int id, std::string& error) {
    error.clear();
    if(!m_storeOpen) {
        error = "共享数据库未打开";
        return false;
    }
    if(id <= 0 || FindShare(id) == nullptr) {
        error = "共享不存在";
        return false;
    }
    if(!m_db.Execute("DELETE FROM share_acls WHERE share_id=" + std::to_string(id) + ";")) {
        error = "清理共享授权失败";
        return false;
    }
    if(!m_db.Execute("DELETE FROM shares WHERE id=" + std::to_string(id) + ";")) {
        error = "删除共享失败";
        return false;
    }
    Reload();
    LINAS_INFO("已删除共享定义: id=%d（目录保留）", id);
    return true;
}

bool CShareManager::Reload() {
    // util::Settings 是「带进程内缓存」的惰性读取：必须清缓存并重读文件，
    // 否则配置已变但读到的仍是启动时的旧值（历史缺陷：热重载实际无效）
    const bool reloaded = CConfig::Reload();
    // app_settings 覆盖层可能包含旧的共享 ACL；重新加载，避免进程内旧值
    // 盖住刚写入配置文件的 read/write 列表（linas-web / linas-share 都适用）。
    {
        std::map<std::string, std::map<std::string, std::string>> overrides;
        std::string overrideError;
        if(CSettingsStore::Instance().LoadAll(overrides, overrideError))
            CConfig::LoadOverrides(overrides);
    }
    if(m_configFile.empty())
        m_configFile = CConfig::File();
    LoadShares();
    RefreshDbWatchStamp();
#if defined(LINAS_HAS_SFTP)
    BuildSftpExposed();               // 重建 SFTP 挂载表（FTP/WebDAV/SMB 每次请求查表，自动生效）
#endif
    m_lastReload = static_cast<int64_t>(std::time(nullptr));
    // 记录当前配置状态，避免配置轮询把本次写入当成"外部变更"再触发一次
    std::error_code ec;
    const auto t = fs::last_write_time(m_configFile, ec);
    m_lastStat = ec ? std::string() : (std::to_string(static_cast<long long>(t.time_since_epoch().count()))
        + ":" + std::to_string(fs::file_size(m_configFile, ec)));
    LINAS_INFO("共享配置已重载: %zu 个共享（配置文件 %s）", m_shares.size(),
               m_configFile.c_str());
    return !m_shares.empty();
}

void CShareManager::StartConfigWatch(unsigned intervalSec) {
    if(intervalSec == 0 || m_configFile.empty())
        return;
    m_watchTimer = m_app->Scheduler().Every(
        static_cast<uint64_t>(intervalSec) * 1000, [this]() {
            std::error_code ec;
            const auto t = fs::last_write_time(m_configFile, ec);
            if(ec)
                return;
            const std::string stamp =
                std::to_string(static_cast<long long>(t.time_since_epoch().count())) + ":"
                + std::to_string(fs::file_size(m_configFile, ec));
            if(stamp == m_lastStat)
                return;
            LINAS_INFO("检测到配置文件变更，热重载共享定义");
            Reload();
        });
}

void CShareManager::Stop() {
    if(GetShareProvider() == this)
        SetShareProvider(nullptr);
    if(m_dbWatchTimer != 0 && m_app != nullptr) {
        m_app->Scheduler().Cancel(m_dbWatchTimer);
        m_dbWatchTimer = 0;
    }
    if(m_storeOpen) {
        m_db.Close();
        m_storeOpen = false;
    }
    if(m_watchTimer != 0) {
        m_app->Scheduler().Cancel(m_watchTimer);
        m_watchTimer = 0;
    }
    StopControl();
    if(m_server) {
        m_server->Close();
        m_server.reset();
    }
    if(m_davServer) {
        m_davServer->Close();
        m_davServer.reset();
    }
    m_davShare.reset();
#if defined(LINAS_HAS_SFTP)
    if(m_sshServer) {
        m_sshServer->Close();
        m_sshServer.reset();
    }
#endif
#if defined(LINAS_HAS_SMB)
    if(m_smbServer) {
        m_smbServer->Close();
        m_smbServer.reset();
    }
#endif
    StopDiscover();
}

// ============================ 认证/授权 ============================

bool CShareManager::AuthenticateBasic(const uvNetPlus::Http::CHttpMsg& msg, User& user,
                                      const std::string& service) const {
    return BasicAuth(msg, user, service);
}

bool CShareManager::Authenticate(const std::string& name, const std::string& password, User& out,
                                 const std::string& service, const std::string& clientIp) const {
    const auto audit = [this, &name, &service, &clientIp](bool ok, const std::string& detail) {
        if(m_auth != nullptr && !service.empty())
            m_auth->Audit(name, "login", service, ok, detail, clientIp);
    };

    if(m_auth != nullptr) {
        // 手机自动上传：允许把 full 权限的 API Token 当作 Basic 口令，
        // 避免在手机上长期保存主口令；用户名必须与 Token 归属一致。
        if(password.size() == 64) {
            User tokenUser;
            if(m_auth->Validate(password, tokenUser) && tokenUser.scope == "full"
               && tokenUser.name == name) {
                out = tokenUser;
                audit(true, "API Token 登录成功（" + service + "）");
                return true;
            }
        }
        // 口令登录：与 Web 登录同一套失败限速（此前共享协议可无限次试口令），
        // 且启用 2FA 的账号被拒（这些协议无法承载二次验证，请改用 Token）。
        std::string error;
        if(m_auth->AuthenticateShare(name, password, out, error, clientIp)) {
            audit(true, "密码登录成功");
            return true;
        }
        audit(false, error.empty() ? "密码错误" : error);
        return false;
    }

    if(name == m_fallbackUser && password == m_fallbackPassword) {
        out.name = name;
        out.role = "admin";
        audit(true, "回退凭据登录成功（auth 模块不可用）");
        return true;
    }
    audit(false, "回退凭据错误（auth 模块不可用）");
    return false;
}

bool CShareManager::CanAccess(const User& user, const ShareDef& share) const {
    return CanAccess(user, share, std::string());
}

bool CShareManager::ServiceAllowed(const ShareDef& share, const std::string& service) const {
    return ShareServiceAllowed(share, service);
}

bool CShareManager::CanAccess(const User& user, const ShareDef& share,
                             const std::string& service) const {
    return ShareAllows(user, share, service);
}

bool CShareManager::CanWrite(const User& user, const ShareDef& share) const {
    return ShareAllowsWrite(user, share);
}

bool CShareManager::CheckUserQuota(const User& user, uint64_t bytes,
                                   std::string& error) const {
    error.clear();
    if(m_auth == nullptr)
        return true;                        // auth 模块未加载：不做用户级限制
    return m_auth->CheckUserQuota(user.name, bytes, error);
}

bool CShareManager::CanWrite(const User& user, const ShareDef& share,
                             const std::string& service) const {
    return ShareAllowsWrite(user, share, service);
}

const ShareDef* CShareManager::FindShare(int id) const {
    for(const auto& share : m_shares) {
        if(share.id == id)
            return &share;
    }
    return nullptr;
}

const ShareDef* CShareManager::FindShare(const std::string& name,
                                         const std::string& service) const {
    for(const auto& share : m_shares) {
        if(!service.empty() && share.protocol != service)
            continue;
        if(share.name == name)
            return &share;
    }
    return nullptr;
}

std::vector<const ShareDef*> CShareManager::SharesFor(const User& user) const {
    return SharesFor(user, std::string());
}

std::vector<const ShareDef*> CShareManager::SharesFor(const User& user,
                                                      const std::string& service) const {
    std::vector<const ShareDef*> shares;
    for(const auto& share : m_shares) {
        if(CanAccess(user, share, service))
            shares.push_back(&share);
    }
    return shares;
}

bool CShareManager::Resolve(const User& user, const std::string& vpath,
                            const ShareDef*& share, std::string& rest) const {
    return Resolve(user, vpath, share, rest, std::string());
}

bool CShareManager::Resolve(const User& user, const std::string& vpath,
                            const ShareDef*& share, std::string& rest,
                            const std::string& service) const {
    std::string normalized = NormalizeVPath("/", vpath);
    if(IsInternalVPath(normalized))
        return false;                    // .linas-part-* 暂存文件不对任何协议开放
    if(IsPrivateDirVPath(normalized))
        return false;                    // .users 私有空间不对共享协议开放
    if(normalized == "/") {
        share = nullptr;
        rest.clear();
        return true;
    }

    std::string name = FirstSegment(normalized, rest);
    const ShareDef* found = FindShare(name, service);
    if(found == nullptr || !CanAccess(user, *found, service))
        return false;

    share = found;
    return true;
}

// ============================ FTP ============================

void CShareManager::StartFtp() {
    if(!m_enable) {
        LINAS_INFO("FTP 共享未启用");
        return;
    }

    m_server = m_app->Net()->CreateFtpServer();
    m_server->OnRequest = [this](uvNetPlus::Ftp::CFtpServer& server,
                                 uvNetPlus::Ftp::CFtpMsg& msg,
                                 uvNetPlus::Ftp::CFtpResponse& response) {
        HandleFtp(server, msg, response);
    };
    // 每用户传输限速（uvnetplus 会话级：下载排队写出，上传暂停数据连接读取）
    m_server->OnRateLimit = [this](const std::string& user)
                                -> uvNetPlus::Ftp::CFtpServer::RateLimit {
        uvNetPlus::Ftp::CFtpServer::RateLimit lim;
        if(m_auth == nullptr)
            return lim;
        int upKbps = 0, downKbps = 0;
        m_auth->UserLimits(user, upKbps, downKbps);
        if(upKbps > 0)
            lim.uploadBytesPerSec = static_cast<uint64_t>(upKbps) * 1024;
        if(downKbps > 0)
            lim.downloadBytesPerSec = static_cast<uint64_t>(downKbps) * 1024;
        return lim;
    };
    m_server->OnListen = [](uvNetPlus::Ftp::CFtpServer&, std::string_view err) {
        if(err.empty())
            LINAS_INFO("FTP 服务已启动");
        else
            LINAS_ERROR("FTP 监听失败: %.*s", static_cast<int>(err.size()), err.data());
    };

#ifdef USE_TLS
    if(m_tls && !m_tlsCert.empty() && !m_tlsKey.empty()) {
        m_server->SetCrtFile(m_tlsCert);
        m_server->SetKeyFile(m_tlsKey);
        if(!m_tlsCa.empty())
            m_server->SetCAFile(m_tlsCa);
        m_server->EnableFtps();   // 显式 FTPS：AUTH TLS 后加密，数据通道随 PROT P
        LINAS_INFO("FTP 已启用显式 FTPS");
    }
#endif

    if(m_server->Listen("0.0.0.0", static_cast<uint32_t>(m_ftpPort)))
        LINAS_INFO("FTP 监听端口: %d", m_ftpPort);
}

void CShareManager::HandleFtp(uvNetPlus::Ftp::CFtpServer& server,
                              uvNetPlus::Ftp::CFtpMsg& msg,
                              uvNetPlus::Ftp::CFtpResponse& response) {
    (void)server;
    using Cmd = uvNetPlus::Ftp::FTP_CMD;

    if(!response.userData.has_value())
        response.userData = std::make_shared<FtpSession>();
    FtpSession& session = *std::any_cast<std::shared_ptr<FtpSession>>(response.userData);

    // REST 标记只作用于紧接着的传输命令；先取出再清空，允许 PASV/TYPE 夹在中间。
    const uint64_t restOffset = session.restOffset;
    if(msg.cmd == Cmd::RETR || msg.cmd == Cmd::STOR || msg.cmd == Cmd::APPE)
        session.restOffset = 0;

    // 解析当前路径 -> 文件系统路径
    auto fsPathOf = [&](const std::string& vpath, const ShareDef*& share, std::string& rest) -> fs::path {
        if(IsTrashVPath(vpath) || !Resolve(session.user, vpath, share, rest, "ftp"))
            return {};
        if(share == nullptr)
            return {};
        const fs::path p = ToFsPath(share->path, rest.empty() ? "/" : ("/" + rest));
        if(!IsPathWithinRoot(share->path, p))     // 软链不得把访问带出共享
            return {};
        return p;
    };

    switch(msg.cmd) {
        case Cmd::USER:
            session.pendingUser = msg.cmdParam;
            response.Accept();
            break;

        case Cmd::PASS: {
            if(!m_requireAuth) {
                session.user.name = session.pendingUser.empty() ? "guest" : session.pendingUser;
                session.user.role = "admin";
                session.loggedIn = true;
                response.Accept(session.user.name);
            } else if(Authenticate(session.pendingUser, msg.cmdParam, session.user, "ftp")) {
                session.loggedIn = true;
                response.Accept();
            } else {
                response.Reject("认证失败");
            }
            break;
        }

        case Cmd::REST: {
            uint64_t offset = 0;
            if(!ParseRestOffset(msg.cmdParam, offset)) {
                session.restOffset = 0;
                response.Reject("无效的偏移量");
                break;
            }
            session.restOffset = offset;
            response.Accept(std::to_string(offset));
            break;
        }

        case Cmd::PWD:
            response.Accept(session.cwd);
            break;

        case Cmd::CWD:
        case Cmd::CDUP: {
            std::string target = msg.cmd == Cmd::CDUP
                ? NormalizeVPath(session.cwd, "..")
                : NormalizeVPath(session.cwd, msg.cmdParam);
            if(IsTrashVPath(target)) {
                response.Reject("目录不存在");   // 回收站只由回收站 API 管理
                break;
            }

            const ShareDef* share = nullptr;
            std::string rest;
            if(!Resolve(session.user, target, share, rest, "ftp")) {
                response.Reject("目录不存在");
                break;
            }
            if(share == nullptr) {
                session.cwd = "/";
                response.Accept("/");
                break;
            }
            std::error_code ec;
            const fs::path dir = ToFsPath(share->path, rest.empty() ? "/" : ("/" + rest));
            if(fs::is_directory(dir, ec) && IsPathWithinRoot(share->path, dir)) {
                session.cwd = target;
                response.Accept(target);
            } else {
                response.Reject("目录不存在");
            }
            break;
        }

        case Cmd::LIST:
        case Cmd::NLST: {
            std::string target = msg.cmdParam.empty()
                ? session.cwd
                : NormalizeVPath(session.cwd, msg.cmdParam);
            const ShareDef* share = nullptr;
            std::string rest;
            if(!Resolve(session.user, target, share, rest, "ftp")) {
                response.Reject("目录不存在");
                break;
            }

            std::string listing;
            if(share == nullptr) {
                for(const ShareDef* s : SharesFor(session.user, "ftp"))
                    listing += DirLine(s->name);
            } else {
                fs::path dir = ToFsPath(share->path, rest.empty() ? "/" : ("/" + rest));
                std::error_code ec;
                if(IsTrashVPath(target) || !fs::is_directory(dir, ec)
                   || !IsPathWithinRoot(share->path, dir)) {
                    response.Reject("目录不存在");
                    break;
                }
                const std::string trashName = CShareTrash::TrashDirName();
                for(const auto& entry : fs::directory_iterator(dir, ec)) {
                    const std::string leaf = entry.path().filename().string();
                    if((!trashName.empty() && leaf == trashName)
                       || IsInternalVPath(leaf))
                        continue;                    // 不列出回收站/内部项
                    std::error_code lec;
                    if(entry.is_symlink(lec) && !IsPathWithinRoot(share->path, entry.path()))
                        continue;                    // 不列出越界软链
                    listing += FileLine(entry);
                }
            }
            response.WriteData(listing);
            response.EndData();
            break;
        }

        case Cmd::SIZE: {
            const ShareDef* share = nullptr;
            std::string rest;
            fs::path file = fsPathOf(NormalizeVPath(session.cwd, msg.cmdParam), share, rest);
            std::error_code ec;
            if(!file.empty() && fs::is_regular_file(file, ec))
                response.Accept(std::to_string(fs::file_size(file, ec)));
            else
                response.Reject("文件不存在");
            break;
        }

        case Cmd::RETR: {
            const ShareDef* share = nullptr;
            std::string rest;
            fs::path file = fsPathOf(NormalizeVPath(session.cwd, msg.cmdParam), share, rest);
            std::error_code ec;
            if(file.empty() || !fs::is_regular_file(file, ec) || ec) {
                response.Reject("无法打开文件");
                break;
            }
            const uint64_t size = fs::file_size(file, ec);
            if(ec || restOffset > size) {
                response.Reject("偏移超过文件大小");
                break;
            }
            std::ifstream in(file, std::ios::binary);
            if(!in) {
                response.Reject("无法打开文件");
                break;
            }
            in.seekg(static_cast<std::streamoff>(restOffset), std::ios::beg);
            if(!in) {
                response.Reject("偏移超过文件大小");
                break;
            }
            {
                std::string limitError;
                if(!BeginTransfer(limitError)) {
                    response.Reject("450 " + limitError);
                    break;
                }
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();
            response.WriteData(buffer.str());
            response.EndData();
            EndTransfer();
            break;
        }

        case Cmd::STOR:
        case Cmd::APPE: {
            const ShareDef* share = nullptr;
            std::string rest;
            const std::string vpath = NormalizeVPath(session.cwd, msg.cmdParam);
            fs::path file = fsPathOf(vpath, share, rest);
            if(file.empty() || share == nullptr || !CanWrite(session.user, *share, "ftp")
               || IsTrashVPath(vpath) || !IsSafeWritePath(share->path, file)) {
                response.Reject("无写入权限");
                break;
            }
            {
                std::string limitError;
                if(!BeginTransfer(limitError)) {
                    response.Reject("450 " + limitError);
                    break;
                }
            }
            // 用户级配额：先看是否还有余量（FTP 不预先告知大小）
            {
                std::string userQuotaError;
                if(!CheckUserQuota(session.user, 0, userQuotaError)) {
                    LINAS_WARN("FTP: 拒绝写入 %s（%s）", file.string().c_str(),
                               userQuotaError.c_str());
                    EndTransfer();
                    response.Reject("552 " + userQuotaError);
                    break;
                }
            }
            // STOR 写同目录 .linas-part-* 临时文件，完成后 rename 原子替换；失败/配额
            // 超限只清理临时文件，不破坏已有目标（APPE 语义是追加，保留直接写）。
            // REST + STOR：先把目标前缀复制到临时文件，再从偏移处写入剩余数据，
            // 这样续传不会把前缀截断，也不会在中途破坏已有文件。
            const bool atomic = (msg.cmd == Cmd::STOR);
            const bool resume = atomic && restOffset > 0;
            const std::string target = file.string();
            fs::path writePath = file;
            fs::perms targetPerms = fs::perms::unknown;
            bool hadOriginal = false;
            uint64_t originalSize = 0;
            std::error_code sec;
            if(atomic) {
                if(fs::is_directory(file, sec)) {
                    EndTransfer();
                    response.Reject("无法写入文件");
                    break;
                }
                if(resume) {
                    if(!fs::is_regular_file(file, sec)) {
                        EndTransfer();
                        response.Reject("偏移超过文件大小");
                        break;
                    }
                    originalSize = fs::file_size(file, sec);
                    if(sec || restOffset > originalSize) {
                        EndTransfer();
                        response.Reject("偏移超过文件大小");
                        break;
                    }
                }
                if(fs::is_regular_file(file, sec))
                    targetPerms = fs::status(file, sec).permissions();
                static std::atomic<uint64_t> seq{0};
                writePath = file.parent_path()
                    / (".linas-part-ftp-" + std::to_string(::getpid()) + "-"
                       + std::to_string(++seq));

                if(resume) {
                    std::ifstream prefixIn(file, std::ios::binary);
                    std::ofstream prefixOut(writePath, std::ios::binary | std::ios::trunc);
                    bool copied = prefixIn.good() && prefixOut.good();
                    uint64_t left = restOffset;
                    char buf[64 * 1024];
                    while(copied && left > 0) {
                        const size_t chunk = static_cast<size_t>(
                            std::min<uint64_t>(left, sizeof(buf)));
                        prefixIn.read(buf, static_cast<std::streamsize>(chunk));
                        if(prefixIn.gcount() != static_cast<std::streamsize>(chunk)) {
                            copied = false;
                            break;
                        }
                        prefixOut.write(buf, static_cast<std::streamsize>(chunk));
                        if(!prefixOut.good()) {
                            copied = false;
                            break;
                        }
                        left -= chunk;
                    }
                    prefixOut.close();
                    if(!copied || !prefixOut.good()) {
                        std::error_code ec;
                        fs::remove(writePath, ec);
                        EndTransfer();
                        response.Reject("无法写入文件");
                        break;
                    }
                }
            } else {
                hadOriginal = fs::is_regular_file(file, sec);
                if(hadOriginal) {
                    originalSize = fs::file_size(file, sec);
                    if(sec) {
                        hadOriginal = false;
                        originalSize = 0;
                    }
                }
            }
            auto mode = (msg.cmd == Cmd::APPE || resume)
                            ? (std::ios::binary | std::ios::app)
                            : (std::ios::binary | std::ios::trunc);
            auto out = std::make_shared<std::ofstream>(writePath, mode);
            if(!*out) {
                if(atomic) {
                    std::error_code ec;
                    fs::remove(writePath, ec);
                }
                EndTransfer();
                response.Reject("无法写入文件");
                break;
            }
            auto written = std::make_shared<uint64_t>(0);
            auto failed = std::make_shared<bool>(false);
            const std::string temp = writePath.string();
            response.OnReceiveData = [this, out, written, failed, temp, target, atomic,
                                      hadOriginal, originalSize](
                                         const char* data, uint32_t len) {
                if(*failed)
                    return;
                out->write(data, len);
                if(!*out) {                                 // 磁盘满/写失败：回滚
                    *failed = true;
                    out->close();
                    std::error_code ec;
                    if(atomic)
                        fs::remove(temp, ec);
                    else if(hadOriginal)
                        fs::resize_file(target, originalSize, ec);
                    else
                        fs::remove(target, ec);
                    return;
                }
                *written += len;
            };
            response.OnReceiveComplete = [this, out, failed, atomic, temp, target,
                                          targetPerms, hadOriginal, originalSize]() {
                if(!*failed) {
                    out->close();
                    if(!*out) {                             // 关闭失败：回滚
                        std::error_code ec;
                        if(atomic)
                            fs::remove(temp, ec);
                        else if(hadOriginal)
                            fs::resize_file(target, originalSize, ec);
                        else
                            fs::remove(target, ec);
                    } else if(atomic) {
                        std::error_code ec;
                        if(targetPerms != fs::perms::unknown)
                            fs::permissions(temp, targetPerms, ec);
                        ec.clear();
                        fs::rename(temp, target, ec);
                        if(ec) {
                            LINAS_ERROR("FTP: 原子替换失败 %s -> %s: %s",
                                        temp.c_str(), target.c_str(), ec.message().c_str());
                            fs::remove(temp, ec);
                        }
                    }
                }
                EndTransfer();
            };
            response.Accept();
            break;
        }

        case Cmd::DELE: {
            const ShareDef* share = nullptr;
            std::string rest;
            const std::string vpath = NormalizeVPath(session.cwd, msg.cmdParam);
            fs::path file = fsPathOf(vpath, share, rest);
            std::error_code ec;
            if(!file.empty() && share != nullptr && CanWrite(session.user, *share, "ftp")
               && !IsTrashVPath(vpath)) {
                std::string delError;
                const std::string rel = fs::relative(file, fs::path(share->path), ec).string();
                if(!ec && TrashOrDelete(*share, rel, delError))
                    response.Accept();
                else
                    response.Reject("删除失败");
            } else {
                response.Reject("删除失败");
            }
            break;
        }

        case Cmd::MKD: {
            const ShareDef* share = nullptr;
            std::string rest;
            const std::string vpath = NormalizeVPath(session.cwd, msg.cmdParam);
            fs::path dir = fsPathOf(vpath, share, rest);
            std::error_code ec;
            if(!dir.empty() && share != nullptr && CanWrite(session.user, *share, "ftp")
               && !IsTrashVPath(vpath) && fs::create_directory(dir, ec))
                response.Accept(NormalizeVPath(session.cwd, msg.cmdParam));
            else
                response.Reject("创建目录失败");
            break;
        }

        case Cmd::RMD: {
            const ShareDef* share = nullptr;
            std::string rest;
            const std::string vpath = NormalizeVPath(session.cwd, msg.cmdParam);
            fs::path dir = fsPathOf(vpath, share, rest);
            std::error_code ec;
            if(!dir.empty() && share != nullptr && CanWrite(session.user, *share, "ftp")
               && !IsTrashVPath(vpath)) {
                std::string delError;
                const std::string rel = fs::relative(dir, fs::path(share->path), ec).string();
                if(!ec && !rel.empty() && TrashOrDelete(*share, rel, delError))
                    response.Accept();
                else
                    response.Reject("删除目录失败");
            } else {
                response.Reject("删除目录失败");
            }
            break;
        }

        case Cmd::RNFR:
            session.renameFrom = NormalizeVPath(session.cwd, msg.cmdParam);
            response.Accept();
            break;

        case Cmd::RNTO: {
            const ShareDef* fromShare = nullptr;
            const ShareDef* toShare = nullptr;
            std::string fromRest, toRest;
            const std::string toVpath = NormalizeVPath(session.cwd, msg.cmdParam);
            fs::path from = fsPathOf(session.renameFrom, fromShare, fromRest);
            fs::path to = fsPathOf(toVpath, toShare, toRest);
            std::error_code ec;
            // 源与目标都必须在可写共享内，且都不是回收站目录
            if(!from.empty() && !to.empty() && fromShare != nullptr && toShare != nullptr
               && CanWrite(session.user, *fromShare, "ftp")
               && IsSafeWritePath(toShare->path, to)
               && CanWrite(session.user, *toShare, "ftp")
               && !IsTrashVPath(session.renameFrom) && !IsTrashVPath(toVpath)) {
                fs::rename(from, to, ec);
            }
            if(!ec)
                response.Accept();
            else
                response.Reject("重命名失败");
            break;
        }

        default:
            response.Reject("暂不支持的命令");
            break;
    }
}

// ============================ SFTP（SSH 文件传输） ============================

bool CShareManager::LookupUser(const std::string& name, User& out) const {
    // 免认证模式：任意来访者按管理员处理（与 WebDAV 的 guest 语义一致）
    if(!m_requireAuth) {
        out.name = name.empty() ? "guest" : name;
        out.role = "admin";
        return true;
    }
    if(m_auth != nullptr && m_auth->GetUser(name, out))
        return true;
    if(name == m_fallbackUser) {
        out.name = name;
        out.role = "admin";
        return true;
    }
    return false;
}

#if defined(LINAS_HAS_SFTP)

namespace {

/** a 是否为 b 的祖先目录（按路径段比较） */
bool IsAncestorVPath(const std::string& a, const std::string& b) {
    if(a == "/")
        return b != "/";
    if(b.size() <= a.size())
        return false;
    return b.compare(0, a.size(), a) == 0 && b[a.size()] == '/';
}

/** 用户名可安全用作文件名（非空、非 "."/".."、不含路径分隔符） */
bool IsSafeKeyUserName(const std::string& name) {
    if(name.empty() || name == "." || name == "..")
        return false;
    for(char c : name) {
        if(c == '/' || c == '\\' || c == '\0')
            return false;
    }
    return true;
}

} // namespace

bool CShareManager::EnsureHostKey(const std::string& path) const {
    std::error_code ec;
    if(fs::exists(path, ec))
        return true;
    fs::path p(path);
    if(p.has_parent_path())
        fs::create_directories(p.parent_path(), ec);
    // 与 sshd_demo 一致：缺省用 ssh-keygen 生成 PEM 主机密钥
    const std::string cmd =
        "ssh-keygen -t rsa -b 2048 -m PEM -f '" + path + "' -N '' -q >/dev/null 2>&1";
    return std::system(cmd.c_str()) == 0 && fs::exists(path, ec);
}

bool CShareManager::BuildSftpExposed() {
    m_sftpMounts.clear();
    m_sftpRootAbs.clear();
    if(m_shares.empty())
        return false;

    std::error_code ec;
    std::vector<fs::path> abs;
    for(const auto& share : m_shares) {
        fs::path p = fs::weakly_canonical(fs::path(share.path), ec);
        if(ec) {   // 在线编辑期间路径可能暂时无效：跳过该共享而非整体失败
            LINAS_WARN("SFTP: 共享 %s 路径无效（跳过）: %s", share.name.c_str(),
                       share.path.c_str());
            abs.push_back(fs::path("/nonexistent-linas-skip"));
            continue;
        }
        abs.push_back(p);
    }

    fs::path root;
    if(!m_sftpRoot.empty()) {
        root = fs::weakly_canonical(fs::path(m_sftpRoot), ec);
        if(ec) {
            LINAS_ERROR("SFTP: sftpRoot 无效: %s", m_sftpRoot.c_str());
            return false;
        }
    } else {
        // 自动：所有共享路径的公共父目录
        root = abs[0].parent_path();
        for(size_t i = 1; i < abs.size() && root != "/"; ++i) {
            const std::string as = abs[i].string();
            while(root != "/") {
                const std::string rs = root.string();
                if(as == rs)
                    break;
                if(as.size() > rs.size() && as.compare(0, rs.size(), rs) == 0 && as[rs.size()] == '/')
                    break;
                root = root.parent_path();
            }
        }
        if(root == "/") {
            LINAS_ERROR("SFTP: 共享没有公共父目录，请显式配置 [Share] sftpRoot");
            return false;
        }
    }

    if(!fs::is_directory(root, ec)) {
        LINAS_ERROR("SFTP: 根目录不存在: %s", root.string().c_str());
        return false;
    }

    const std::string rs = root.string();
    for(size_t i = 0; i < m_shares.size(); ++i) {
        const std::string as = abs[i].string();
        std::string rel;
        if(as == rs)
            rel = "/";
        else if(as.size() > rs.size() && as.compare(0, rs.size(), rs) == 0 && as[rs.size()] == '/')
            rel = as.substr(rs.size());
        if(rel.empty()) {
            LINAS_WARN("SFTP: 共享 %s(%s) 不在 sftpRoot(%s) 内，SFTP 不暴露",
                       m_shares[i].name.c_str(), as.c_str(), rs.c_str());
            continue;
        }
        if(!ServiceAllowed(m_shares[i], "sftp")) {
            LINAS_INFO("SFTP: 共享 %s 不是 sftp 协议共享，不暴露",
                       m_shares[i].name.c_str());
            continue;
        }
        SftpMount mount;
        mount.vpath = rel;
        mount.share = &m_shares[i];
        m_sftpMounts.push_back(mount);
    }

    if(m_sftpMounts.empty()) {
        LINAS_ERROR("SFTP: sftpRoot(%s) 内没有任何共享", rs.c_str());
        return false;
    }
    m_sftpRootAbs = rs;
    return true;
}

const ShareDef* CShareManager::ShareOfVPath(const std::string& vpath) const {
    const ShareDef* best = nullptr;
    size_t bestLen = 0;
    for(const auto& m : m_sftpMounts) {
        const std::string& p = m.vpath;
        if(p == "/") {
            if(bestLen < 1) {
                best = m.share;
                bestLen = 1;
            }
            continue;
        }
        if(vpath == p
           || (vpath.size() > p.size() && vpath.compare(0, p.size(), p) == 0
               && vpath[p.size()] == '/')) {
            if(p.size() > bestLen) {
                best = m.share;
                bestLen = p.size();
            }
        }
    }
    return best;
}

std::string CShareManager::FsPathOfVPath(const std::string& vpath) const {
    // SFTP 视角：vpath 是相对 sftp 根（m_sftpRootAbs）的路径
    if(m_sftpRootAbs.empty())
        return std::string();
    fs::path rel = fs::path(vpath).relative_path();      // 去掉前导 '/'
    return (fs::path(m_sftpRootAbs) / rel).lexically_normal().string();
}

bool CShareManager::SftpAllowed(const std::string& user, const std::string& vpath, bool write) const {
    User u;
    if(!LookupUser(user, u))
        return false;
    if(IsTrashVPath(vpath) || IsInternalVPath(vpath) || IsPrivateDirVPath(vpath))
        return false;                    // 回收站/暂存文件/私有空间只由内部 API 管理

    const ShareDef* share = ShareOfVPath(vpath);
    if(write) {
        if(share == nullptr || !CanWrite(u, *share, "sftp"))
            return false;
        {   // 用户级配额：无余量则拒绝写入
            User u;
            std::string quotaError;
            if(LookupUser(user, u) && !CheckUserQuota(u, 0, quotaError)) {
                LINAS_WARN("SFTP: 拒绝 %s 写入 %s（%s）", user.c_str(), vpath.c_str(),
                           quotaError.c_str());
                return false;
            }
        }
        return true;
    }
    if(share != nullptr)
        return CanAccess(u, *share, "sftp");
    // 中间目录（通往可访问共享的路径）放行以便导航；根目录本身允许列举
    if(vpath == "/")
        return true;
    for(const auto& m : m_sftpMounts) {
        if(CanAccess(u, *m.share, "sftp") && IsAncestorVPath(vpath, m.vpath))
            return true;
    }
    return false;
}

std::string CShareManager::AuthorizedKeysFile(const std::string& user) const {
    if(m_sftpAuthorizedKeys.empty() || !IsSafeKeyUserName(user))
        return "";
    return (fs::path(m_sftpAuthorizedKeys) / user).string();
}

bool CShareManager::AuthenticatePublicKey(const uvNetPlus::Ssh::SshAuthInfo& info) const {
    if(info.user.empty() || info.publicKeyBlob.empty())
        return false;
    if(!m_requireAuth)
        return true;   // 免认证模式：与口令认证一致，直接放行
    // 用户需存在（角色与共享授权按用户名判定）
    User u;
    if(!LookupUser(info.user, u))
        return false;
    const std::string file = AuthorizedKeysFile(info.user);
    if(file.empty())
        return false;  // 未配置公钥目录 → 不接受公钥认证
    return uvNetPlus::Ssh::MatchAuthorizedKey(file, info.publicKeyBlob);
}

void CShareManager::StartSftp() {
    if(!m_enable) {
        LINAS_INFO("SFTP 共享未启用（[Share] enable=false）");
        return;
    }
    if(m_sftpPort <= 0) {
        LINAS_INFO("SFTP 共享未启用（sftpPort=0）");
        return;
    }
    if(!BuildSftpExposed())
        return;

    auto server = m_app->Net()->CreateSshServer();
    if(server == nullptr) {
        LINAS_ERROR("SFTP: 创建 SSH 服务失败（uvnetplus 需以 TLS_BACKEND=mbedtls 构建）");
        return;
    }
    if(!EnsureHostKey(m_sftpHostKey)) {
        LINAS_ERROR("SFTP: 主机密钥不可用: %s（可用 ssh-keygen -t rsa -b 2048 -m PEM -f %s -N '' 生成）",
                    m_sftpHostKey.c_str(), m_sftpHostKey.c_str());
        return;
    }
    if(!server->AddHostKeyFile(m_sftpHostKey)) {
        LINAS_ERROR("SFTP: 主机密钥加载失败: %s", m_sftpHostKey.c_str());
        return;
    }

    // 公钥认证目录：<目录>/<用户名> 为该用户的 authorized_keys（OpenSSH 格式）
    if(m_sftpAuthorizedKeys.empty()) {
        LINAS_INFO("SFTP 公钥认证关闭（sftpAuthorizedKeys 为空，仅口令认证）");
    } else {
        std::error_code ec;
        if(fs::is_directory(m_sftpAuthorizedKeys, ec)) {
            LINAS_INFO("SFTP 公钥认证目录: %s", m_sftpAuthorizedKeys.c_str());
        } else if(fs::create_directories(m_sftpAuthorizedKeys, ec)) {
            LINAS_INFO("SFTP 公钥认证目录已创建: %s（<用户名> 文件 = 该用户公钥）",
                       m_sftpAuthorizedKeys.c_str());
        } else {
            LINAS_WARN("SFTP 公钥认证目录不可用: %s（仅口令认证）",
                       m_sftpAuthorizedKeys.c_str());
        }
    }

    server->OnAuth = [this](const uvNetPlus::Ssh::SshAuthInfo& info) {
        using uvNetPlus::Ssh::SshAuthMethod;
        if(info.user.empty())
            return false;
        if(info.method == SshAuthMethod::Password) {
            if(info.password.empty())
                return false;
            if(!m_requireAuth)
                return true;
            User u;
            return Authenticate(info.user, info.password, u, "sftp");
        }
        if(info.method == SshAuthMethod::PublicKey)
            return AuthenticatePublicKey(info);   // 探测与带签名请求走同一判定
        return false;   // none 等其它方法
    };
    server->OnSftpRoot = [this](const std::string&) { return m_sftpRootAbs; };
    server->OnSftpAccess = [this](const std::string& user, const std::string& path, bool write) {
        return SftpAllowed(user, path, write);
    };
    // 每用户传输限速：下载延迟 DATA 应答，上传延迟窗口回收（SSH 流控背压）
    server->OnSftpRateLimit = [this](const std::string& user)
                                  -> uvNetPlus::Ssh::CSSHServer::SshRateLimit {
        uvNetPlus::Ssh::CSSHServer::SshRateLimit lim;
        if(m_auth == nullptr)
            return lim;
        int upKbps = 0, downKbps = 0;
        m_auth->UserLimits(user, upKbps, downKbps);
        if(upKbps > 0)
            lim.uploadBytesPerSec = static_cast<uint64_t>(upKbps) * 1024;
        if(downKbps > 0)
            lim.downloadBytesPerSec = static_cast<uint64_t>(downKbps) * 1024;
        return lim;
    };
    // 共享根：SFTP 的 realpath 检查必须落在所属共享内，而不是仅落在 sftpRoot 内，
    // 否则共享内软链可指向 sftpRoot 下的其它共享/配置文件（跨共享越界）。
    server->OnSftpPathRoot = [this](const std::string&, const std::string& vpath) {
        const ShareDef* share = ShareOfVPath(vpath);
        if(share == nullptr)
            return std::string();
        std::error_code ec;
        const fs::path root = fs::weakly_canonical(fs::path(share->path), ec);
        return ec ? std::string() : root.string();
    };
    // 硬配额：SFTP 每次 WRITE 前按字节校验（拒绝时 PERMISSION_DENIED）
    server->OnSftpWrite = [this](const std::string& user, const std::string& path,
                                 uint64_t offset, size_t length) {
        if(length > 0) {
            std::string quotaError;
            User u;
            if(LookupUser(user, u) && !CheckUserQuota(u, length, quotaError)) {
                LINAS_WARN("SFTP: 拒绝 %s 写入 %s（+%zu@%llu，%s）", user.c_str(), path.c_str(),
                           length, static_cast<unsigned long long>(offset), quotaError.c_str());
                return false;
            }
        }
        return true;
    };
    server->OnListen = [](uvNetPlus::Ssh::CSSHServer&, std::string_view err) {
        if(err.empty())
            LINAS_INFO("SFTP 服务已就绪");
        else
            LINAS_ERROR("SFTP 监听失败: %.*s", static_cast<int>(err.size()), err.data());
    };

    if(server->Listen("0.0.0.0", static_cast<uint32_t>(m_sftpPort))) {
        LINAS_INFO("SFTP 监听端口: %d（根: %s）", m_sftpPort, m_sftpRootAbs.c_str());
        for(const auto& m : m_sftpMounts)
            LINAS_INFO("SFTP 共享映射: %s → %s（权限按用户显式授权）",
                       m.vpath.c_str(), m.share->name.c_str());
    }
    m_sshServer = server;
}

#else

void CShareManager::StartSftp() {
    LINAS_INFO("SFTP 未编译（需要 uvnetplus 的 SSH 接口：USE_SSH）");
}

#endif // LINAS_HAS_SFTP

// ============================ SMB2（SMB 文件共享） ============================

#if defined(LINAS_HAS_SMB)

bool CShareManager::SmbAuth(const std::string& user, std::string& ntHash) const {
    if(user.empty())
        return false;
    if(m_auth != nullptr)
        return m_auth->GetNtHash(user, ntHash);   // 用户存在 + 已存 NT 哈希
    if(!m_requireAuth || user == m_fallbackUser) {
        ntHash = uvNetPlus::Smb::NtlmHash(m_fallbackPassword);
        return ntHash.size() == 16;
    }
    return false;
}

const ShareDef* CShareManager::FindShareNoCase(const std::string& name,
                                               const std::string& service) const {
    auto lower = [](std::string s) {
        for(char& c : s)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    const std::string target = lower(name);
    for(const auto& share : m_shares) {
        if(!service.empty() && share.protocol != service)
            continue;
        if(lower(share.name) == target)
            return &share;
    }
    return nullptr;
}

void CShareManager::StartSmb() {
    if(!m_enable) {
        LINAS_INFO("SMB 共享未启用（[Share] enable=false）");
        return;
    }
    if(m_smbPort <= 0) {
        LINAS_INFO("SMB 共享未启用（smbPort=0）");
        return;
    }
    if(m_shares.empty()) {
        LINAS_ERROR("SMB: 没有可用的共享");
        return;
    }

    auto server = m_app->Net()->CreateSmbServer();
    if(server == nullptr) {
        LINAS_ERROR("SMB: 创建 SMB 服务失败（uvnetplus 需以 TLS_BACKEND=mbedtls 构建）");
        return;
    }
    if(!m_smbName.empty())
        server->SetServerName(m_smbName);
    server->SetSigningEnabled(m_smbSigning);
    server->SetSigningRequired(m_smbSigningRequired);
    if(m_smbMaxDialect == "2.0.2")
        server->SetMaxDialect(0x0202);
    else if(m_smbMaxDialect == "2.1")
        server->SetMaxDialect(0x0210);
    else if(m_smbMaxDialect == "3.0")
        server->SetMaxDialect(0x0300);
    else if(m_smbMaxDialect == "3.0.2")
        server->SetMaxDialect(0x0302);
    else if(m_smbMaxDialect == "3.1.1")
        server->SetMaxDialect(0x0311);
    // SMB 3.x 加密：smbEncrypt=true 要求整个会话加密（仅 3.x 方言，匿名会话被拒绝）
    if(m_smbEncryptData) {
        server->SetEncryptData(true);
        LINAS_INFO("SMB: 已要求会话加密（仅 SMB 3.x，匿名会话将被拒绝）");
    }
    if(m_smbIpc) {
        server->SetIpcShare(true);
        LINAS_INFO("SMB: 已开放 IPC$（srvsvc → 网络邻居可枚举共享）");
    }
    if(m_smbOplocks) {
        server->SetOplocksEnabled(true);
        LINAS_INFO("SMB: 已启用 oplock（客户端缓存；冲突时断链并等待应答）");
    }
    if(m_smbLeases) {
        server->SetLeasesEnabled(true);
        server->SetOplocksEnabled(true);   // 租约依赖同一套授予/断链机制
        LINAS_INFO("SMB: 已启用 SMB2 租约（R/H/W 缓存位；冲突时发送 LEASE_BREAK 等应答）");
    }
    if(m_smbCompress) {
        server->SetCompressionEnabled(true);
        LINAS_INFO("SMB: 已启用 SMB3.1.1 压缩协商（当前仅 COMPRESSION_NONE：验证帧格式，"
                   "无压缩收益；真实算法待真机验收后再放行）");
    }
    if(m_smbSignAlgo)
        server->SetSigningAlgorithm(m_smbSignAlgo);
    if(m_smbCiphers)
        server->SetAllowedCiphers(m_smbCiphers);
    if(!m_smbComment.empty())
        server->SetServerComment(m_smbComment);
    server->SetDomainName(m_smbDomain);

    // NTLMv2 认证：用户名/口令由 auth 模块校验（取存储的 NT 哈希）或回退凭据
    // 硬配额：SMB 每次 WRITE 前按字节校验（拒绝时回 STATUS_DISK_FULL）
    server->OnWrite = [this](const std::string& user, const std::string& share,
                             const std::string& path, uint64_t offset, uint32_t length) {
        if(CShareTrash::IsTrashPath(path))     // 回收站只由回收站 API 管理
            return false;
        if(length > 0) {
            std::string userQuotaError;
            User u;
            if(LookupUser(user, u) && !CheckUserQuota(u, length, userQuotaError)) {
                LINAS_WARN("SMB: 拒绝 %s 写入 %s/%s（+%u@%llu，%s）", user.c_str(),
                           share.c_str(), path.c_str(), length,
                           static_cast<unsigned long long>(offset), userQuotaError.c_str());
                return false;
            }
        }
        return true;
    };

    // 删除前接管：启用回收站时移入回收站并跳过库内 unlink
    server->OnDelete = [this](const std::string& user, const std::string& shareName,
                              const std::string& path, bool) -> int {
        if(CShareTrash::IsTrashPath(path))             // 回收站目录不可直接删除
            return -1;
        if(!CShareTrash::Enabled())
            return 0;                                  // 未启用：走默认删除
        const ShareDef* share = FindShare(shareName, "smb");
        if(share == nullptr)
            return 0;
        std::error_code ec;
        const std::string rel = fs::relative(path, fs::path(share->path), ec).string();
        if(ec || rel.empty() || rel.rfind("..", 0) == 0)
            return 0;
        std::string error;
        if(TrashOrDelete(*share, rel, error)) {
            LINAS_INFO("SMB: %s 删除 %s（已按回收站策略处理）", user.c_str(), rel.c_str());
            return 1;                                  // 已处理
        }
        LINAS_WARN("SMB: 回收站处理失败（拒绝删除）%s：%s", rel.c_str(), error.c_str());
        return -1;
    };

    server->OnAuth = [this](const std::string& user, const std::string&, std::string& ntHash) {
        if(SmbAuth(user, ntHash)) {
            if(m_auth != nullptr)
                m_auth->Audit(user, "login", "smb", true, "NTLM 认证成功");
            return true;
        }
        LINAS_WARN("SMB: 用户 %s 认证失败（不存在或无 NT 哈希；"
                   "存量用户需先用口令登录一次以自动回填）", user.c_str());
        if(m_auth != nullptr)
            m_auth->Audit(user, "login", "smb", false, "NTLM 认证失败（不存在或无 NT 哈希）");
        return false;
    };
    // 匿名/guest 会话：Samba 的 map to guest / public=yes 等价物（受 [Smb] guest 控制）
    server->OnAnonymous = [this]() { return m_guestEnabled || !m_requireAuth; };
    // Samba map to guest = bad user：用户名不存在才降级 guest，口令错误仍拒绝
    server->OnUserKnown = [this](const std::string& user) {
        User u;
        return LookupUser(user, u);
    };

    // 每用户传输限速：延迟 READ/WRITE 应答（客户端凭据耗尽后停流）
    server->OnRateLimit = [this](const std::string& user)
                              -> uvNetPlus::Smb::CSmbServer::SmbRateLimit {
        uvNetPlus::Smb::CSmbServer::SmbRateLimit lim;
        if(m_auth == nullptr)
            return lim;
        int upKbps = 0, downKbps = 0;
        m_auth->UserLimits(user, upKbps, downKbps);
        if(upKbps > 0)
            lim.uploadBytesPerSec = static_cast<uint64_t>(upKbps) * 1024;
        if(downKbps > 0)
            lim.downloadBytesPerSec = static_cast<uint64_t>(downKbps) * 1024;
        return lim;
    };

    // srvsvc 枚举：按角色给出可见共享（与 FTP 根目录/WebDAV 同一套可见性规则）
    server->OnShareEnum = [this](const std::string& user,
                                 std::vector<uvNetPlus::Smb::SmbShareEntry>& out) {
        User u;
        if(user.empty()) {
            u.name = "guest";
            u.role = "guest";
        } else if(!LookupUser(user, u)) {
            return;
        }
        for(const ShareDef* def : SharesFor(u, "smb")) {
            if(def == nullptr)
                continue;
            const bool writable = CanWrite(u, *def, "smb");
            uvNetPlus::Smb::SmbShareEntry e;
            e.name = def->name;
            e.comment = writable ? "读写共享" : "只读共享";
            e.readOnly = !writable;
            out.push_back(std::move(e));
        }
    };

    // 树连接：共享名 → 挂载路径 + 只读；按角色判定可见性（不可见 = 共享不存在）
    server->OnShareConnect = [this](const std::string& user, const std::string& share,
                                    uvNetPlus::Smb::SmbShareInfo& out) {
        const ShareDef* def = FindShareNoCase(share);
        if(def == nullptr) {
            LINAS_WARN("SMB: 共享不存在: %s", share.c_str());
            return false;
        }
        User u;
        if(user.empty()) {
            u.name = "guest";
            u.role = "guest";
        } else if(!LookupUser(user, u)) {
            LINAS_WARN("SMB: 用户 %s 不存在，拒绝共享 %s", user.c_str(), share.c_str());
            return false;
        }
        if(!CanAccess(u, *def, "smb")) {
            LINAS_WARN("SMB: 用户 %s(%s) 无权访问共享 %s", u.name.c_str(), u.role.c_str(),
                       def->name.c_str());
            return false;
        }
        const bool writable = CanWrite(u, *def, "smb");
        out.root = def->path;
        out.readOnly = !writable;
        out.caseInsensitive = true;
        out.encryptData = def->smbEncrypt;   // 共享级加密（3.x：TREE_CONNECT ShareFlags）
        const std::string trashName = CShareTrash::TrashDirName();
        if(!trashName.empty())
            out.hiddenNames.push_back(trashName);   // 回收站：SMB 上不可见/不可读写
        out.hiddenNames.push_back(".users");    // 私有空间：SMB 上不可见
        out.hiddenNames.push_back(".linas-downloads"); // 离线下载半成品
        out.hiddenPrefixes.push_back(".linas-");       // .linas-tmp / versions / uploads / part
        LINAS_INFO("SMB: %s 挂载共享 %s → %s%s", u.name.c_str(), def->name.c_str(),
                   def->path.c_str(), writable ? "" : "（只读）");
        return true;
    };

    server->OnListen = [](uvNetPlus::Smb::CSmbServer&, std::string_view err) {
        if(err.empty())
            LINAS_INFO("SMB 服务已就绪");
        else
            LINAS_ERROR("SMB 监听失败: %.*s", static_cast<int>(err.size()), err.data());
    };

    if(server->Listen("0.0.0.0", static_cast<uint32_t>(m_smbPort))) {
        LINAS_INFO("SMB 监听端口: %d（服务端名: %s，签名: %s，加密: %s，IPC$/srvsvc: %s，"
                   "oplock: %s，租约: %s）",
                   m_smbPort, m_smbName.empty() ? "(主机名)" : m_smbName.c_str(),
                   !m_smbSigning ? "关闭" : (m_smbSigningRequired ? "必须" : "允许"),
                   m_smbEncryptData ? "必须" : "可选（3.1.1）",
                   m_smbIpc ? "启用" : "关闭",
                   m_smbOplocks ? "授予" : "关闭",
                   m_smbLeases ? "授予" : "关闭");
        LINAS_INFO("SMB 压缩协商: %s", m_smbCompress ? "启用（仅 NONE）" : "关闭");
        for(const auto& share : m_shares) {
            if(share.protocol != "smb")
                continue;
            LINAS_INFO("SMB 共享映射: \\\\<主机>\\%s → %s（权限按用户显式授权）",
                       share.name.c_str(), share.path.c_str());
        }
    }
    m_smbServer = server;
}

#else

void CShareManager::StartSmb() {
    LINAS_INFO("SMB 未编译（需要 uvnetplus 的 SMB 接口：USE_SMB）");
}

#endif // LINAS_HAS_SMB

// ============================ 局域网发现（WSD / NBNS） ============================

void CShareManager::StartDiscover() {
    if(!m_discover) {
        LINAS_INFO("局域网发现未启用（[Share] discover=false）");
        return;
    }
    if(!m_enable)
        return;
    auto responder = m_app->Net()->CreateDiscoverResponder();
    if(responder == nullptr) {
        LINAS_ERROR("发现服务: 创建失败");
        return;
    }

    uvNetPlus::Discover::DiscoverInfo info;
    info.address = m_discoverAddress;           // 空 = 自动探测（跳过 tun/docker 等虚拟网卡）
    info.name = m_discoverName;                 // 空 = 主机名
    info.workgroup = m_discoverWorkgroup;
    info.comment = m_discoverComment;
    info.model = m_discoverModel;
    info.wsdPort = static_cast<uint16_t>(m_wsdPort);
    info.nbnsPort = static_cast<uint16_t>(m_nbnsPort);
    info.llmnrPort = static_cast<uint16_t>(m_llmnrPort);         // 0 = 关闭 LLMNR
    info.metaPort = static_cast<uint16_t>(m_discoverMetaPort);   // 0 = 不提供 WSD 元数据

    if(!responder->Start(info)) {
        LINAS_ERROR("发现服务: 启动失败");
        return;
    }
    // WSD Probe → ProbeMatch（资源管理器的「网络」）；NBNS 名称查询 → 正应答。
    LINAS_INFO("局域网发现已就绪: 名称=%s 工作组=%s WSD=%u NBNS=%u LLMNR=%u 元数据=%u",
               m_discoverName.empty() ? "(主机名)" : m_discoverName.c_str(),
               m_discoverWorkgroup.c_str(), static_cast<unsigned>(m_wsdPort),
               static_cast<unsigned>(m_nbnsPort), static_cast<unsigned>(m_llmnrPort),
               static_cast<unsigned>(m_discoverMetaPort));
    if(m_nbnsPort == 137)
        LINAS_INFO("提示: NBNS 使用标准端口 137，需 root 权限；非 root 时 WSD/LLMNR 仍可用");
    m_discoverer = responder;
}

void CShareManager::StopDiscover() {
    if(!m_discoverer)
        return;
    m_discoverer->Stop();
    m_discoverer.reset();
    LINAS_INFO("局域网发现已停止");
}

// ============================ WebDAV ============================

bool CShareManager::BasicAuth(const uvNetPlus::Http::CHttpMsg& msg, User& user,
                              const std::string& service) const {
    std::string header = GetHeader(msg, "Authorization");
    if(header.rfind("Basic ", 0) != 0)
        return false;

    size_t outLen = 0;
    std::string decoded = crypto::Base64::Decode(header.c_str() + 6, header.size() - 6, outLen);
    size_t colon = decoded.find(':');
    if(colon == std::string::npos)
        return false;

    std::string name = decoded.substr(0, colon);
    std::string password = decoded.substr(colon + 1);
    return Authenticate(name, password, user, service, msg.remoteAddr);
}

void CShareManager::StartWebDav() {
    if(m_davPort <= 0) {
        LINAS_INFO("WebDAV 共享未启用");
        return;
    }

    m_davShare = std::make_unique<CWebDavShare>(*this);
    m_davServer = m_app->Net()->CreateHttpServer();
    // 连接空闲回收（秒；0 = 不回收）：WebDAV 大文件传输不应被空闲超时切断
    m_davServer->SetKeepAlive(
        static_cast<uint32_t>(CConfig::GetInt("Share", "webdavKeepAliveSec", 0)));

    uvNetPlus::WebDav::CDavServer::Attach(*m_davServer, *m_davShare,
        [this](const uvNetPlus::Http::CHttpMsg& msg, uvNetPlus::Http::CHttpResponse& res) -> bool {
            using uvNetPlus::Http::METHOD;

            User user;
            if(!m_requireAuth) {
                user.name = "guest";
                user.role = "admin";
            } else if(!BasicAuth(msg, user, "webdav")) {
                res.WriteHead(401, "Unauthorized",
                    "WWW-Authenticate: Basic realm=\"Linas\"\r\nContent-Length: 0\r\n");
                res.End();
                return false;
            }

            // 预授权：解析虚拟路径（去掉查询串），读写都按共享权限判定
            std::string path = msg.path;
            size_t cut = path.find_first_of("?#");
            if(cut != std::string::npos)
                path = path.substr(0, cut);

            const ShareDef* share = nullptr;
            std::string rest;
            if(!Resolve(user, path, share, rest, "webdav")) {
                res.WriteHead(404, "Not Found", "Content-Length: 0\r\n");
                res.End();
                return false;
            }

            bool write = (msg.method == METHOD::PUT || msg.method == METHOD::DEL
                          || msg.method == METHOD::MKCOL || msg.method == METHOD::COPY
                          || msg.method == METHOD::MOVE || msg.method == METHOD::PROPPATCH
                          || msg.method == METHOD::LOCK || msg.method == METHOD::UNLOCK);
            if(write && (share == nullptr || !CanWrite(user, *share, "webdav"))) {
                res.WriteHead(403, "Forbidden", "Content-Length: 0\r\n");
                res.End();
                return false;
            }

            // 每用户传输限速：上传走 uvnetplus 请求体限速，下载走应答队列限速
            if(msg.method == METHOD::PUT) {
                int upKbps = 0, downKbps = 0;
                if(m_auth != nullptr)
                    m_auth->UserLimits(user.name, upKbps, downKbps);
                if(upKbps > 0)
                    const_cast<uvNetPlus::Http::CHttpMsg&>(msg).uploadBytesPerSec
                        = static_cast<uint64_t>(upKbps) * 1024;
            }
            if(msg.method == METHOD::GET) {
                int upKbps = 0, downKbps = 0;
                if(m_auth != nullptr)
                    m_auth->UserLimits(user.name, upKbps, downKbps);
                if(downKbps > 0)
                    res.SetSendRate(static_cast<uint64_t>(downKbps) * 1024);
            }

            m_davShare->SetUser(user);
            return true;
        });

    m_davServer->OnListen = [this](uvNetPlus::Http::CHttpServer&, std::string_view err) {
        if(err.empty())
            LINAS_INFO("WebDAV 监听端口: %d%s", m_davPort, m_tls ? " (HTTPS)" : "");
        else
            LINAS_ERROR("WebDAV 监听失败: %.*s", static_cast<int>(err.size()), err.data());
    };

#ifdef USE_TLS
    if(m_tls && !m_tlsCert.empty() && !m_tlsKey.empty()) {
        m_davServer->UseTls();
        m_davServer->SetCrtFile(m_tlsCert);
        m_davServer->SetKeyFile(m_tlsKey);
        if(!m_tlsCa.empty())
            m_davServer->SetCAFile(m_tlsCa);
    }
#endif

    if(!m_davServer->Listen("0.0.0.0", static_cast<uint32_t>(m_davPort)))
        LINAS_ERROR("WebDAV 启动失败: 端口 %d", m_davPort);
}

namespace {
IShareProvider* g_shareProvider = nullptr;
thread_local std::vector<ShareDef> g_fallbackShares;
} // namespace

void SetShareProvider(IShareProvider* provider) {
    g_shareProvider = provider;
}

IShareProvider* GetShareProvider() {
    return g_shareProvider;
}

std::vector<ShareDef> ListShares() {
    if(g_shareProvider != nullptr)
        return g_shareProvider->ListShares();
    return ParseSharesFromConfig();
}

const ShareDef* FindShareByName(const std::string& name, const std::string& service) {
    if(g_shareProvider != nullptr)
        return g_shareProvider->FindShare(name, service);
    g_fallbackShares = ParseSharesFromConfig();
    for(const auto& share : g_fallbackShares) {
        if(!service.empty() && share.protocol != service)
            continue;
        if(share.name == name)
            return &share;
    }
    return nullptr;
}

LINAS_REGISTER_MODULE("share", CShareManager);

} // namespace linas

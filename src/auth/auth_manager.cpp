#include "auth_manager.h"

#include "sql.h"
#include "module_registry.h"

#include <cctype>
#include <cstring>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>

#include "application.h"
#include "config.h"
#include "log.h"
#include "schema.h"
#include "random.h"
#include "sha1.h"

/* NT 哈希（MD4(UTF-16LE(口令))）来自 uvnetplus：SMB/NTLM 认证与 ntHash 列使用 */
#if defined(USE_SMB) || (defined(USE_TLS) && defined(USE_TLS_MBEDTLS))
#include "i_smb.h"
#define LINAS_HAS_NTLM 1
#endif

namespace fs = std::filesystem;

namespace linas {

namespace {

/** 递归统计目录占用（字节；跳过符号链接与不可读项） */
uint64_t DirUsage(const fs::path& dir) {
    std::error_code ec;
    if(!fs::is_directory(dir, ec))
        return 0;
    uint64_t total = 0;
    for(const auto& entry : fs::recursive_directory_iterator(
            dir, fs::directory_options::skip_permission_denied, ec)) {
        if(ec)
            break;
        std::error_code itemEc;
        if(entry.is_symlink(itemEc))
            continue;                       // 符号链接不计入占用（也不跟随）
        if(entry.is_regular_file(itemEc))
            total += fs::file_size(entry.path(), itemEc);
    }
    return total;
}

/** 密码学安全随机十六进制（统一走 core/random.h 的 CSPRNG） */
std::string RandomHex(int bytes) {
    return CryptoRandomHex(bytes);
}

std::string MakeSalt() {
    return RandomHex(8);
}

std::string MakeToken() {
    return RandomHex(24);
}

/** HMAC-SHA1（RFC 2104）；定义在文件后部，这里前置声明以便 PBKDF2 使用 */
std::string HmacSha1(const std::string& key, const std::string& data);

/** 字节串 → 小写 16 进制 */
std::string ToHex(const std::string& bytes) {
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for(unsigned char c : bytes) {
        out.push_back(kHex[c >> 4]);
        out.push_back(kHex[c & 0x0F]);
    }
    return out;
}

/** PBKDF2-HMAC-SHA1（RFC 2898）：口令派生密钥 */
std::string Pbkdf2Sha1(const std::string& password, const std::string& salt, int iterations) {
    if(iterations < 1)
        iterations = 1;
    std::string out;
    uint32_t block = 1;
    while(out.size() < 20) {
        std::string counter(4, '\0');
        counter[0] = static_cast<char>((block >> 24) & 0xFF);
        counter[1] = static_cast<char>((block >> 16) & 0xFF);
        counter[2] = static_cast<char>((block >> 8) & 0xFF);
        counter[3] = static_cast<char>(block & 0xFF);
        std::string u = HmacSha1(password, salt + counter);
        std::string t = u;
        for(int i = 1; i < iterations; ++i) {
            u = HmacSha1(password, u);
            for(size_t j = 0; j < t.size(); ++j)
                t[j] = static_cast<char>(t[j] ^ u[j]);
        }
        out += t;
        ++block;
    }
    return out;
}

constexpr int kPbkdf2Iterations = 100000;      // 口令派生迭代次数

/** 新式口令哈希：pbkdf2-sha1$<迭代次数>$<hex> */
std::string HashPassword(const std::string& salt, const std::string& password) {
    const std::string dk = Pbkdf2Sha1(password, salt, kPbkdf2Iterations);
    return "pbkdf2-sha1$" + std::to_string(kPbkdf2Iterations) + "$" + ToHex(dk);
}

/** 旧式口令哈希（单轮 SHA1(salt+口令)）：仅用于存量数据识别与登录时透明升级 */
bool IsLegacyPasswordHash(const std::string& hash) {
    return hash.size() == 40 && hash.find('$') == std::string::npos
           && hash.find_first_not_of("0123456789abcdef") == std::string::npos;
}

std::string LegacyHashPassword(const std::string& salt, const std::string& password) {
    const std::string input = salt + password;
    return crypto::SHA1::ComputeHex(reinterpret_cast<const uint8_t*>(input.data()), input.size());
}

std::string Escape(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for(char c : value) {
        if(c == '\'')
            out.push_back('\'');
        out.push_back(c);
    }
    return out;
}

int HexDigit(char c) {
    if(c >= '0' && c <= '9')
        return c - '0';
    if(c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if(c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/** 16 进制 → 字节串；长度非偶数或含非法字符返回 false */
bool FromHex(const std::string& hex, std::string& out) {
    if(hex.size() % 2 != 0)
        return false;
    out.clear();
    out.reserve(hex.size() / 2);
    for(size_t i = 0; i < hex.size(); i += 2) {
        const int hi = HexDigit(hex[i]);
        const int lo = HexDigit(hex[i + 1]);
        if(hi < 0 || lo < 0)
            return false;
        out.push_back(static_cast<char>((hi << 4) | lo));
    }
    return true;
}

/** 明文口令 → NT 哈希 hex（32 字符）；未编译 SMB 接口时返回空串 */
std::string NtHashHex(const std::string& password) {
#if defined(LINAS_HAS_NTLM)
    const std::string raw = uvNetPlus::Smb::NtlmHash(password);
    return raw.size() == 16 ? ToHex(raw) : std::string();
#else
    (void)password;
    return std::string();
#endif
}

} // namespace

bool CAuthManager::Open(const DbConfig& cfg) {
    if(!m_db.Open(cfg) || !InitSchema())
        return false;
    return true;
}

bool CAuthManager::Init(CApplication& app) {
    (void)app;

    // L2：数据库后端可切换（sqlite / mysql），配置见 CApplication::DatabaseConfig()
    const DbConfig dbConfig = CApplication::DatabaseConfig();
    std::error_code ec;
    if(dbConfig.backend == DbBackend::Sqlite)
        std::filesystem::create_directories(std::filesystem::path(dbConfig.file).parent_path(), ec);

    if(!Open(dbConfig)) {
        LINAS_ERROR("用户数据库初始化失败: %s", dbConfig.Describe().c_str());
        return false;
    }

    m_app = &app;
    SetAclProvider(this);
    m_auditRetentionDays = CConfig::GetInt("Auth", "auditRetentionDays", 90);
    m_ipFailLimit = CConfig::GetInt("Auth", "ipFailLimit", 30);
    m_ipFailWindowSec = CConfig::GetInt("Auth", "ipFailWindowSec", 300);
    m_ipLockSec = CConfig::GetInt("Auth", "ipLockSec", 300);
    if(m_auditRetentionDays > 0) {
        const int pruned = PruneAudit(m_auditRetentionDays);
        if(pruned > 0)
            LINAS_INFO("审计保留期 %d 天：启动清理 %d 条历史记录", m_auditRetentionDays, pruned);
        // 每日清理一次（事件循环线程；单次 DELETE 很快）
        m_auditPruneTimer = app.Scheduler().Every(24ull * 3600 * 1000, [this]() {
            const int n = PruneAudit(m_auditRetentionDays);
            if(n > 0)
                LINAS_INFO("审计保留期 %d 天：清理 %d 条历史记录", m_auditRetentionDays, n);
        });
    }


    // 首次运行时创建管理员账号
    auto result = m_db.Query("SELECT COUNT(*) FROM users;");
    long long count = (result != nullptr && result->Next()) ? result->GetInt64(1) : 0;
    if(count == 0) {
        // 引导策略：
        //   * conf 显式给了 adminPassword（非空）→ 沿用旧行为直接创建（兼容既有部署）；
        //   * 留空 → 不创建，由 Web 首次访问引导设置管理员口令（POST /api/bootstrap）。
        const std::string admin = CConfig::Get("Auth", "adminUser", "admin");
        const std::string password = CConfig::Get("Auth", "adminPassword", "");
        if(password.empty()) {
            LINAS_INFO("用户表为空且未配置 adminPassword：首次访问管理面时引导设置管理员口令");
        } else {
            if(CreateUser(admin, password, "admin", false))
                LINAS_INFO("已创建默认管理员: %s", admin.c_str());
        }
    }
    return true;
}

bool CAuthManager::InitSchema() {
    const SqlDialect sql = DialectOf(m_db);
    bool ok = m_db.Execute(
        "CREATE TABLE IF NOT EXISTS users ("
        "  id       " + std::string(sql.AutoIncrementPk()) + ","
        "  name     VARCHAR(255) UNIQUE,"
        "  salt     VARCHAR(255),"
        "  password VARCHAR(255),"
        "  role     VARCHAR(64),"
        "  ntHash   VARCHAR(64)"      // MD4(UTF-16LE(口令)) hex：SMB/NTLM 认证
        ");");
    ok = ok && m_db.Execute(
        "CREATE TABLE IF NOT EXISTS groups ("
        "  name        VARCHAR(128) PRIMARY KEY,"
        "  description VARCHAR(255),"
        "  is_default  INTEGER DEFAULT 0"
        ");");
    ok = ok && m_db.Execute(
        "CREATE TABLE IF NOT EXISTS feature_acl ("
        "  feature     VARCHAR(64),"
        "  subject_type VARCHAR(8),"
        "  subject     VARCHAR(128),"
        "  PRIMARY KEY(feature, subject_type, subject)"
        ");");
    ok = ok && m_db.Execute(
        "CREATE TABLE IF NOT EXISTS resource_acl ("
        "  feature     VARCHAR(64),"
        "  resource    VARCHAR(1024),"
        "  subject_type VARCHAR(8),"
        "  subject     VARCHAR(128),"
        "  PRIMARY KEY(feature, resource, subject_type, subject)"
        ");");
    // 细粒度 ACL：资源是否已配置 + 每个组/用户的允许/禁止位
    ok = ok && m_db.Execute(
        "CREATE TABLE IF NOT EXISTS acl_resources ("
        "  scope    VARCHAR(32),"
        "  resource VARCHAR(1024),"
        "  PRIMARY KEY(scope, resource)"
        ");");
    ok = ok && m_db.Execute(
        "CREATE TABLE IF NOT EXISTS acl_entries ("
        "  scope          VARCHAR(32),"
        "  resource       VARCHAR(1024),"
        "  principal_type VARCHAR(8),"
        "  principal      VARCHAR(128),"
        "  allow_mask     INTEGER DEFAULT 0,"
        "  deny_mask      INTEGER DEFAULT 0,"
        "  PRIMARY KEY(scope, resource, principal_type, principal)"
        ");");
    ok = ok && m_db.Execute(
        "CREATE TABLE IF NOT EXISTS sessions ("
        "  token    VARCHAR(255) PRIMARY KEY,"
        "  userId   INTEGER,"
        "  name     VARCHAR(255),"
        "  role     VARCHAR(64),"
        "  expireAt BIGINT,"
        "  ip       VARCHAR(64),"
        "  createdAt BIGINT,"
        "  lastSeenAt BIGINT"
        ");");
    EnsureIndex(m_db, "idx_sessions_expire", "sessions", "expireAt");
    // 用户级配额（字节，0 = 不限）
    if(!ColumnExists(m_db, "users", "quota"))
        m_db.Execute("ALTER TABLE users ADD COLUMN quota BIGINT DEFAULT 0;");
    // 每用户传输限速（KB/s，0 = 不限）
    if(!ColumnExists(m_db, "users", "uploadKbps"))
        m_db.Execute("ALTER TABLE users ADD COLUMN uploadKbps INTEGER DEFAULT 0;");
    if(!ColumnExists(m_db, "users", "downloadKbps"))
        m_db.Execute("ALTER TABLE users ADD COLUMN downloadKbps INTEGER DEFAULT 0;");
    // 兼容旧库（列已存在时失败，忽略）
    if(!ColumnExists(m_db, "sessions", "ip"))
            m_db.Execute("ALTER TABLE sessions ADD COLUMN ip VARCHAR(64);");
    if(!ColumnExists(m_db, "sessions", "createdAt"))
            m_db.Execute("ALTER TABLE sessions ADD COLUMN createdAt BIGINT;");
    if(!ColumnExists(m_db, "sessions", "lastSeenAt"))
            m_db.Execute("ALTER TABLE sessions ADD COLUMN lastSeenAt BIGINT;");
    if(!ColumnExists(m_db, "users", "totpSecret"))
            m_db.Execute("ALTER TABLE users ADD COLUMN totpSecret VARCHAR(128);");
    if(!ColumnExists(m_db, "users", "totpEnabled"))
            m_db.Execute("ALTER TABLE users ADD COLUMN totpEnabled INTEGER;");
    if(!ColumnExists(m_db, "users", "recoveryCodes"))
            m_db.Execute("ALTER TABLE users ADD COLUMN recoveryCodes VARCHAR(2048);");
    m_db.Execute("CREATE TABLE IF NOT EXISTS api_tokens ("
                 "  id        " + std::string(sql.AutoIncrementPk()) + ","
                 "  name      VARCHAR(128),"
                 "  user      VARCHAR(128),"
                 "  scope     VARCHAR(16),"
                 "  prefix    VARCHAR(16),"
                 "  salt      VARCHAR(64),"
                 "  digest    VARCHAR(64),"
                 "  expiresAt BIGINT,"
                 "  createdAt BIGINT,"
                 "  lastUsedAt BIGINT"
                 ");");
    EnsureIndex(m_db, "idx_api_tokens_user", "api_tokens", "user");
    // 审计日志（登录/管理操作）
    ok = ok && m_db.Execute(
        "CREATE TABLE IF NOT EXISTS audit_log ("
        "  id     " + std::string(sql.AutoIncrementPk()) + ","
        "  ts     BIGINT,"
        "  user   VARCHAR(255),"
        "  ip     VARCHAR(64),"
        "  action VARCHAR(64),"
        "  target VARCHAR(255),"
        "  ok     INTEGER,"
        "  detail VARCHAR(1024)"
        ");");
    EnsureIndex(m_db, "idx_audit_ts", "audit_log", "ts");
    // 默认组：仅在 groups 为空时建立；“组”与 users.role 同名。
    {
        auto gc = m_db.Query("SELECT COUNT(*) FROM groups;");
        const bool empty = gc != nullptr && gc->Next() && gc->GetInt64(1) == 0;
        if(empty) {
            const struct { const char* name; const char* desc; } defaults[] = {
                {"admin", "管理员：全部管理权限"},
                {"user", "普通用户"},
                {"child", "儿童用户"},
                {"guest", "访客"},
            };
            for(const auto& g : defaults)
                m_db.Execute("INSERT INTO groups(name,description,is_default) VALUES('"
                             + Escape(g.name) + "','" + Escape(g.desc) + "',1);");
        }
        // 兼容旧库中已经存在的自定义 role：把它们补成组，避免用户无法被选择。
        auto roles = m_db.Query("SELECT DISTINCT role FROM users WHERE role<>'';");
        if(roles != nullptr) {
            while(roles->Next()) {
                const std::string role = roles->GetString(1);
                if(!GroupExists(role))
                    m_db.Execute("INSERT INTO groups(name,description,is_default) VALUES('"
                                 + Escape(role) + "','自定义组（旧角色迁移）',0);");
            }
        }
    }
    m_db.Execute("CREATE TABLE IF NOT EXISTS user_prefs ("
                 "  user_name  VARCHAR(255),"
                 "  skey       VARCHAR(64),"
                 "  value      VARCHAR(2048),"
                 "  updated_at BIGINT,"
                 "  PRIMARY KEY(user_name, skey)"
                 ");");
    CSchema::Set(m_db, "auth", 6);              // 结构版本（+ groups/ACL/user_prefs）

    // 存量库迁移：users 表缺 ntHash 列时补齐（老库升级，口令验证成功后回填）
    if(!ColumnExists(m_db, "users", "ntHash"))
        m_db.Execute("ALTER TABLE users ADD COLUMN ntHash VARCHAR(64);");

    // 清理已过期会话
    m_db.Execute("DELETE FROM sessions WHERE expireAt < " +
                 std::to_string(static_cast<int64_t>(std::time(nullptr))) + ";");
    return ok;
}

void CAuthManager::Stop() {
    if(GetAclProvider() == this)
        SetAclProvider(nullptr);
    m_db.Close();
}

bool CAuthManager::CheckPasswordStrength(const std::string& password,
                                         std::string& error) const {
    error.clear();
    // 口令复杂度校验已按需求移除：只要求非空，长度与字符类别由管理员自行把握。
    if(password.empty()) {
        error = "口令不能为空";
        return false;
    }
    return true;
}

bool CAuthManager::CreateUser(const std::string& name, const std::string& password,
                              const std::string& role, bool enforcePolicy) {
    std::string ignored;
    return CreateUser(name, password, role, enforcePolicy, ignored);
}

namespace {

/** 用户名同时用作「私人空间」目录名：只允许可移植字符，避免路径穿越/平台差异 */
bool SafeUserName(const std::string& name) {
    if(name.empty() || name.size() > 64 || name == "." || name == "..")
        return false;
    for(char c : name) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                        || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if(!ok)
            return false;
    }
    return true;
}

} // namespace

bool CAuthManager::CreateUser(const std::string& name, const std::string& password,
                              const std::string& role, bool enforcePolicy,
                              std::string& error) {
    error.clear();
    if(!SafeUserName(name)) {
        error = "用户名只允许字母/数字/下划线/中划线/点（1-64 字符）";
        return false;
    }
    const std::string group = role.empty() ? "user" : role;
    if(!GroupExists(group)) {
        error = "组不存在: " + group;
        return false;
    }
    std::string strengthError;
    (void)enforcePolicy;                 // 复杂度校验已移除，仅保留非空检查
    if(!CheckPasswordStrength(password, strengthError)) {
        error = strengthError;
        return false;
    }
    std::string salt = MakeSalt();
    std::string hash = HashPassword(salt, password);
    // 同步派生 NT 哈希（SMB/NTLM 认证；未编译 SMB 接口时为空串）
    const std::string ntHash = NtHashHex(password);
    std::string sql = SqlDialect(m_db.Backend()).ReplacePrefix("users",
        "name,salt,password,role,ntHash") + " VALUES('"
        + Escape(name) + "','" + salt + "','" + hash + "','" + Escape(group) + "','"
        + ntHash + "');";
    if(!m_db.Execute(sql)) {
        error = "写入数据库失败";
        return false;
    }
    return true;
}

bool CAuthManager::UpdateUserRole(const std::string& name, const std::string& role,
                                  std::string& error) {
    error.clear();
    if(!GroupExists(role)) {
        error = "组不存在: " + role;
        return false;
    }
    User user;
    if(!GetUser(name, user)) {
        error = "用户不存在";
        return false;
    }
    if(user.role == role)
        return true;
    if(!m_db.Execute("UPDATE users SET role='" + Escape(role) + "' WHERE name='"
                     + Escape(name) + "';")) {
        error = "写入数据库失败";
        return false;
    }
    // 降权后旧会话仍带旧角色 → 吊销其会话，强制重新登录
    RevokeUserSessions(name);
    return true;
}

bool CAuthManager::AuthenticateShare(const std::string& name, const std::string& password,
                                     User& out, std::string& error,
                                     const std::string& clientIp) {
    error.clear();
    const std::string key = name + "|" + (clientIp.empty() ? "-" : clientIp);
    if(!clientIp.empty()) {
        const int ipLocked = IpLockRemaining(clientIp);
        if(ipLocked > 0) {
            error = "来源地址失败过于频繁，请 " + std::to_string(ipLocked) + " 秒后再试";
            return false;
        }
    }
    const int locked = LockRemaining(key);
    if(locked > 0) {
        error = "尝试过于频繁，请 " + std::to_string(locked) + " 秒后再试";
        return false;
    }
    if(!Verify(name, password)) {
        RecordFailure(key);
        int ipLockedSec = 0;
        RecordIpFailure(clientIp, ipLockedSec);
        error = "用户名或口令错误";
        return false;
    }
    if(!GetUser(name, out)) {
        error = "用户不存在";
        return false;
    }
    // 共享协议无法承载二次验证：启用 2FA 的账号必须改用 API Token
    if(TwoFactorEnabled(name)) {
        error = "该账号启用了两步验证，共享服务请改用 API Token 登录";
        Audit(name, "login", "share", false, "共享协议拒绝 2FA 账号");
        return false;
    }
    ClearFailures(key);
    return true;
}

bool CAuthManager::SetUserQuota(const std::string& name, int64_t quota, std::string& error) {
    error.clear();
    if(quota < 0) {
        error = "配额不能为负数（0 = 不限）";
        return false;
    }
    User user;
    if(!GetUser(name, user)) {
        error = "用户不存在";
        return false;
    }
    if(!m_db.Execute("UPDATE users SET quota=" + std::to_string(quota) + " WHERE name='"
                     + Escape(name) + "';")) {
        error = "写入数据库失败";
        return false;
    }
    m_usageCache.erase(name);
    return true;
}

int64_t CAuthManager::UserQuota(const std::string& name) {
    if(name.empty())
        return 0;
    auto r = m_db.Query("SELECT quota FROM users WHERE name='" + Escape(name) + "';");
    if(r == nullptr || !r->Next())
        return 0;
    return r->GetInt64(1);
}

bool CAuthManager::SetUserLimits(const std::string& name, int uploadKbps, int downloadKbps,
                                 std::string& error) {
    error.clear();
    if(uploadKbps < 0 || downloadKbps < 0) {
        error = "限速不能为负数（0 = 不限）";
        return false;
    }
    User user;
    if(!GetUser(name, user)) {
        error = "用户不存在";
        return false;
    }
    if(!m_db.Execute("UPDATE users SET uploadKbps=" + std::to_string(uploadKbps)
                     + ", downloadKbps=" + std::to_string(downloadKbps)
                     + " WHERE name='" + Escape(name) + "';")) {
        error = "写入数据库失败";
        return false;
    }
    m_limitsCache.erase(name);
    return true;
}

int CAuthManager::UserUploadKbps(const std::string& name) {
    if(name.empty())
        return 0;
    auto r = m_db.Query("SELECT uploadKbps FROM users WHERE name='" + Escape(name) + "';");
    if(r == nullptr || !r->Next())
        return 0;
    return r->GetInt(1);
}

int CAuthManager::UserDownloadKbps(const std::string& name) {
    if(name.empty())
        return 0;
    auto r = m_db.Query("SELECT downloadKbps FROM users WHERE name='" + Escape(name) + "';");
    if(r == nullptr || !r->Next())
        return 0;
    return r->GetInt(1);
}

void CAuthManager::UserLimits(const std::string& name, int& uploadKbps, int& downloadKbps) {
    uploadKbps = 0;
    downloadKbps = 0;
    if(name.empty())
        return;
    const int64_t nowMs = static_cast<int64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    if(auto it = m_limitsCache.find(name); it != m_limitsCache.end()
       && std::get<2>(it->second) > nowMs) {
        uploadKbps = std::get<0>(it->second);
        downloadKbps = std::get<1>(it->second);
        return;
    }
    uploadKbps = UserUploadKbps(name);
    downloadKbps = UserDownloadKbps(name);
    // 改限速时顺手清缓存，避免最多 10 秒的旧值窗口
    m_limitsCache[name] = {uploadKbps, downloadKbps, nowMs + 10 * 1000};
}

std::map<std::string, std::string> CAuthManager::UserPrefs(const std::string& name) {
    std::map<std::string, std::string> out;
    if(name.empty())
        return out;
    auto r = m_db.Query("SELECT skey,value FROM user_prefs WHERE user_name='"
                        + Escape(name) + "';");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        const std::string key = r->GetString(1);
        if(!key.empty())
            out[key] = r->GetString(2);
    }
    return out;
}

bool CAuthManager::SetUserPrefs(const std::string& name,
                                const std::map<std::string, std::string>& prefs,
                                std::string& error) {
    error.clear();
    User user;
    if(!GetUser(name, user)) {
        error = "用户不存在";
        return false;
    }
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    for(const auto& kv : prefs) {
        if(kv.first.empty() || kv.first.size() > 64) {
            error = "偏好键非法";
            return false;
        }
        std::string value = kv.second;
        if(value.size() > 2048)
            value.resize(2048);
        if(!m_db.Execute("REPLACE INTO user_prefs(user_name,skey,value,updated_at) VALUES('"
                         + Escape(name) + "','" + Escape(kv.first) + "','"
                         + Escape(value) + "'," + std::to_string(now) + ");")) {
            error = "写入偏好失败";
            return false;
        }
    }
    return true;
}

uint64_t CAuthManager::UserUsage(const std::string& name) {
    if(name.empty())
        return 0;
    // 递归统计开销大 → 10 秒缓存
    const int64_t nowMs = static_cast<int64_t>(std::chrono::duration_cast<
        std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count());
    {
        std::lock_guard<std::mutex> lock(m_failMutex);
        auto it = m_usageCache.find(name);
        if(it != m_usageCache.end() && nowMs - it->second.second < 10 * 1000)
            return it->second.first;
    }
    uint64_t total = 0;
    // 私人空间：<网盘根>/.users/<用户名>；私有相册：<相册根>/.users/<用户名>
    const std::string filesRoot = CConfig::Get("Files", "root", "./files");
    if(!filesRoot.empty())
        total += DirUsage(fs::path(filesRoot) / ".users" / name);
    const std::string mediaRoot = CConfig::Get("Media", "scanDir", "./photos");
    if(!mediaRoot.empty())
        total += DirUsage(fs::path(mediaRoot) / ".users" / name);
    {
        std::lock_guard<std::mutex> lock(m_failMutex);
        m_usageCache[name] = {total, nowMs};
    }
    return total;
}

bool CAuthManager::CheckUserQuota(const std::string& user, uint64_t addBytes,
                                  std::string& error) {
    error.clear();
    if(user.empty())
        return true;
    const int64_t quota = UserQuota(user);
    if(quota <= 0)
        return true;                        // 未设配额 / 不限
    const uint64_t used = UserUsage(user);
    const uint64_t limit = static_cast<uint64_t>(quota);
    if(addBytes == 0) {
        if(used >= limit) {
            error = "用户存储配额已用尽（配额 " + std::to_string(limit) + " 字节）";
            LINAS_WARN("用户配额拦截写入 %s：%s", user.c_str(), error.c_str());
            return false;
        }
        return true;
    }
    if(used + addBytes > limit) {
        error = "用户存储配额不足：配额 " + std::to_string(limit) + " 字节，已用 "
                + std::to_string(used) + "，本次需要 " + std::to_string(addBytes);
        LINAS_WARN("用户配额拦截写入 %s：%s", user.c_str(), error.c_str());
        return false;
    }
    return true;
}

bool CAuthManager::SetPassword(const std::string& name, const std::string& password,
                               std::string& error) {
    error.clear();
    User user;
    if(!GetUser(name, user)) {
        error = "用户不存在";
        return false;
    }
    std::string strengthError;
    if(!CheckPasswordStrength(password, strengthError)) {
        error = strengthError;
        return false;
    }
    const std::string salt = MakeSalt();
    const std::string hash = HashPassword(salt, password);
    const std::string ntHash = NtHashHex(password);
    std::string sql = "UPDATE users SET salt='" + Escape(salt) + "',password='" + Escape(hash)
                      + "'";
    if(!ntHash.empty())
        sql += ",ntHash='" + Escape(ntHash) + "'";
    sql += " WHERE name='" + Escape(name) + "';";
    if(!m_db.Execute(sql)) {
        error = "写入数据库失败";
        return false;
    }
    return true;
}

bool CAuthManager::HasUsers() {
    auto result = m_db.Query("SELECT COUNT(*) FROM users;");
    const long long count = (result != nullptr && result->Next()) ? result->GetInt64(1) : 0;
    return count > 0;
}

bool CAuthManager::RemoveUser(const std::string& name) {
    const bool ok = m_db.Execute("DELETE FROM users WHERE name='" + Escape(name) + "';");
    if(!ok)
        return false;
    // 账号删除后，其会话与 API Token 必须立即失效（否则删号仍可访问）
    RevokeUserSessions(name);
    m_db.Execute("DELETE FROM api_tokens WHERE user_name='" + Escape(name) + "';");
    return true;
}

int CAuthManager::RevokeUserSessions(const std::string& user,
                                     const std::string& keepToken) {
    int revoked = 0;
    std::vector<std::string> tokens;
    {
        std::lock_guard<std::mutex> lock(m_sessionMutex);
        for(auto it = m_sessions.begin(); it != m_sessions.end();) {
            if(it->second.name == user && it->first != keepToken) {
                tokens.push_back(it->first);
                it = m_sessions.erase(it);
                revoked++;
            } else {
                ++it;
            }
        }
    }
    for(const auto& token : tokens)
        m_db.Execute("DELETE FROM sessions WHERE token='" + Escape(token) + "';");
    return revoked;
}

bool CAuthManager::Verify(const std::string& name, const std::string& password) {
    auto result = m_db.Query(
        "SELECT salt,password FROM users WHERE name='" + Escape(name) + "';");
    if(result == nullptr || !result->Next())
        return false;

    std::string salt = result->GetString(1);
    const std::string expected = result->GetString(2);
    if(IsLegacyPasswordHash(expected)) {
        // 存量单轮 SHA1 口令：校验通过后透明升级为 PBKDF2
        if(LegacyHashPassword(salt, password) != expected)
            return false;
        m_db.Execute("UPDATE users SET password='" + Escape(HashPassword(salt, password))
                     + "' WHERE name='" + Escape(name) + "';");
        LINAS_INFO("用户 %s 的口令哈希已升级为 PBKDF2", name.c_str());
    } else {
        // pbkdf2-sha1$<迭代次数>$<hex>
        const size_t sep1 = expected.find('$');
        const size_t sep2 = sep1 == std::string::npos ? std::string::npos
                                                      : expected.find('$', sep1 + 1);
        if(sep1 == std::string::npos || sep2 == std::string::npos
           || expected.compare(0, sep1, "pbkdf2-sha1") != 0)
            return false;                   // 未知格式：不放行
        const int iterations = std::atoi(expected.substr(sep1 + 1, sep2 - sep1 - 1).c_str());
        if(iterations < 1000 || iterations > 1000000)
            return false;
        if(ToHex(Pbkdf2Sha1(password, salt, iterations)) != expected.substr(sep2 + 1))
            return false;
    }

    // 存量用户回填 NT 哈希（有明文口令时；仅当列为空，避免每次登录都写库）
    const std::string ntHash = NtHashHex(password);
    if(!ntHash.empty()) {
        m_db.Execute("UPDATE users SET ntHash='" + ntHash + "' WHERE name='" + Escape(name)
                     + "' AND (ntHash IS NULL OR ntHash='');");
    }
    return true;
}

bool CAuthManager::UpsertNtlmUser(const std::string& name, const std::string& ntHashHex,
                                  const std::string& role, std::string& error) {
    error.clear();
    if(!SafeUserName(name)) {
        error = "用户名只允许字母/数字/下划线/中划线/点（1-64 字符）";
        return false;
    }
    if(ntHashHex.size() != 32
       || ntHashHex.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos) {
        error = "NT 哈希必须是 32 位十六进制";
        return false;
    }
    const std::string group = role.empty() ? "user" : role;
    if(!GroupExists(group)) {
        error = "组不存在: " + group;
        return false;
    }

    auto existing = m_db.Query("SELECT id FROM users WHERE name='" + Escape(name) + "';");
    if(existing != nullptr && existing->Next()) {
        if(!m_db.Execute("UPDATE users SET ntHash='" + Escape(ntHashHex) + "' WHERE name='"
                         + Escape(name) + "';")) {
            error = "更新 NT 哈希失败";
            return false;
        }
        return true;
    }

    // 新用户：不设置可用口令（空 salt/password 无法通过 Verify），仅用于 SMB NTLM
    std::string sql = SqlDialect(m_db.Backend()).ReplacePrefix("users",
        "name,salt,password,role,ntHash") + " VALUES('" + Escape(name) + "','','','"
        + Escape(group) + "','" + Escape(ntHashHex) + "');";
    if(!m_db.Execute(sql)) {
        error = "写入数据库失败";
        return false;
    }
    return true;
}

bool CAuthManager::GetNtHash(const std::string& name, std::string& hash) {
    auto result = m_db.Query(
        "SELECT ntHash FROM users WHERE name='" + Escape(name) + "';");
    if(result == nullptr || !result->Next())
        return false;
    return FromHex(result->GetString(1), hash) && hash.size() == 16;
}

bool CAuthManager::GetUser(const std::string& name, User& out) {
    auto result = m_db.Query(
        "SELECT id,name,role,uploadKbps,downloadKbps FROM users WHERE name='"
        + Escape(name) + "';");
    if(result == nullptr || !result->Next())
        return false;
    out.id = result->GetInt(1);
    out.name = result->GetString(2);
    out.role = result->GetString(3);
    out.uploadKbps = result->GetInt(4);
    out.downloadKbps = result->GetInt(5);
    return true;
}

namespace {

int64_t NowMsMonotonic() {
    return static_cast<int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

constexpr int     kMaxFailures = 5;                  // 窗口内允许的失败次数
constexpr int64_t kFailWindowMs = 5 * 60 * 1000;     // 统计窗口（5 分钟）
constexpr int     kBaseLockSec = 30;                 // 首次锁定 30 秒，之后翻倍
constexpr int     kMaxLockSec = 15 * 60;             // 最长锁定 15 分钟

} // namespace

int CAuthManager::LockRemaining(const std::string& key) {
    std::lock_guard<std::mutex> lock(m_failMutex);
    auto it = m_failures.find(key);
    if(it == m_failures.end())
        return 0;
    const int64_t now = NowMsMonotonic();
    if(it->second.lockUntilMs > now)
        return static_cast<int>((it->second.lockUntilMs - now) / 1000 + 1);
    return 0;
}

void CAuthManager::RecordIpFailure(const std::string& ip, int& lockedSec) {
    lockedSec = 0;
    if(ip.empty() || m_ipFailLimit <= 0)
        return;
    std::lock_guard<std::mutex> lock(m_failMutex);
    const int64_t now = NowMsMonotonic();
    IpFailState& st = m_ipFailures[ip];
    if(st.firstMs == 0 || now - st.firstMs > static_cast<int64_t>(m_ipFailWindowSec) * 1000) {
        st.firstMs = now;
        st.count = 0;
    }
    st.count++;
    if(st.count >= m_ipFailLimit) {
        int lockSec = m_ipLockSec;
        for(int i = 0; i < st.lockLevel && lockSec < 3600; ++i)
            lockSec *= 2;
        if(lockSec > 3600)
            lockSec = 3600;
        st.lockLevel++;
        st.lockUntilMs = now + static_cast<int64_t>(lockSec) * 1000;
        st.firstMs = now - static_cast<int64_t>(m_ipFailWindowSec) * 1000;
        st.count = 0;
        lockedSec = lockSec;
    }
}

int CAuthManager::IpLockRemaining(const std::string& ip) {
    if(ip.empty() || m_ipFailLimit <= 0)
        return 0;
    std::lock_guard<std::mutex> lock(m_failMutex);
    auto it = m_ipFailures.find(ip);
    if(it == m_ipFailures.end())
        return 0;
    const int64_t now = NowMsMonotonic();
    if(it->second.lockUntilMs > now)
        return static_cast<int>((it->second.lockUntilMs - now) / 1000 + 1);
    return 0;
}

void CAuthManager::ClearFailures(const std::string& key) {
    std::lock_guard<std::mutex> lock(m_failMutex);
    m_failures.erase(key);
}

int CAuthManager::RecordFailure(const std::string& key) {
    std::lock_guard<std::mutex> lock(m_failMutex);
    const int64_t now = NowMsMonotonic();
    FailState& st = m_failures[key];
    if(st.firstMs == 0 || now - st.firstMs > kFailWindowMs) {   // 新窗口
        st.firstMs = now;
        st.count = 0;
    }
    st.count++;
    if(st.count >= kMaxFailures) {
        const int over = st.count - kMaxFailures;               // 第 5 次起锁定并逐次翻倍
        int lockSec = kBaseLockSec;
        for(int i = 0; i < over && lockSec < kMaxLockSec; ++i)
            lockSec *= 2;
        if(lockSec > kMaxLockSec)
            lockSec = kMaxLockSec;
        st.lockUntilMs = now + static_cast<int64_t>(lockSec) * 1000;
        st.firstMs = now - kFailWindowMs;                        // 锁定期间不再续期统计窗口
        return lockSec;
    }
    return 0;
}

std::string CAuthManager::Login(const std::string& name, const std::string& password,
                                int ttlSeconds, std::string* reason,
                                const std::string& clientIp) {
    const std::string key = name + "|" + (clientIp.empty() ? "-" : clientIp);
    if(reason != nullptr)
        reason->clear();

    // 来源 IP 全局限速（防用户名喷洒）：命中则直接 429（reason 含「频繁」）
    if(!clientIp.empty()) {
        const int ipLocked = IpLockRemaining(clientIp);
        if(ipLocked > 0) {
            if(reason != nullptr)
                *reason = "来源地址失败过于频繁，请 " + std::to_string(ipLocked) + " 秒后再试";
            Audit(name, "login", "", false,
                  "来源地址锁定中（剩余 " + std::to_string(ipLocked) + " 秒）", clientIp);
            LINAS_WARN("登录被来源限速: %s（来源 %s，剩余 %d 秒）", name.c_str(),
                       clientIp.c_str(), ipLocked);
            return "";
        }
    }

    const int locked = LockRemaining(key);
    if(locked > 0) {
        if(reason != nullptr)
            *reason = "尝试过于频繁，请 " + std::to_string(locked) + " 秒后再试";
        Audit(name, "login", "", false, "锁定中（剩余 " + std::to_string(locked) + " 秒）",
              clientIp);
        LINAS_WARN("登录被限速: %s（来源 %s，剩余 %d 秒）", name.c_str(),
                   clientIp.empty() ? "-" : clientIp.c_str(), locked);
        return "";
    }

    if(!Verify(name, password)) {
        int ipLockSec = 0;
        RecordIpFailure(clientIp, ipLockSec);
        if(ipLockSec > 0) {
            Audit(name, "ip.block", clientIp, false,
                  "来源地址失败次数达到阈值，锁定 " + std::to_string(ipLockSec) + " 秒", clientIp);
            LINAS_WARN("来源地址 %s 触发登录限速，锁定 %d 秒（最后用户名 %s）",
                       clientIp.c_str(), ipLockSec, name.c_str());
        }
        const int lockSec = RecordFailure(key);
        if(reason != nullptr) {
            *reason = lockSec > 0
                          ? "密码错误次数过多，已锁定 " + std::to_string(lockSec) + " 秒"
                          : "用户名或密码错误";
        }
        Audit(name, "login", "", false, lockSec > 0 ? "密码错误（触发锁定）" : "密码错误",
              clientIp);
        LINAS_WARN("登录失败: %s（来源 %s）%s", name.c_str(),
                   clientIp.empty() ? "-" : clientIp.c_str(),
                   lockSec > 0 ? "—— 已锁定" : "");
        return "";
    }

    User user;
    if(!GetUser(name, user)) {
        if(reason != nullptr)
            *reason = "用户不存在";
        Audit(name, "login", "", false, "用户不存在", clientIp);
        return "";
    }
    ClearFailures(key);                                  // 成功即清零失败计数

    // 已启用 2FA：第一步只签发一个短时 challenge，不直接给令牌
    if(TwoFactorEnabled(name)) {
        const std::string challenge = MakeToken();
        {
            std::lock_guard<std::mutex> lock(m_sessionMutex);
            m_twoFactorChallenges[challenge] = TwoFactorChallenge{
                name, static_cast<int64_t>(std::time(nullptr)) + 300, 0};   // 5 分钟有效
        }
        if(reason != nullptr)
            *reason = "2fa:" + challenge;
        Audit(name, "login", "", false, "等待 2FA 验证", clientIp);
        return "";
    }

    Session session;
    session.userId = user.id;
    session.name = user.name;
    session.role = user.role;
    session.expireAt = static_cast<int64_t>(std::time(nullptr)) + ttlSeconds;

    std::string token = MakeToken();
    {
        std::lock_guard<std::mutex> lock(m_sessionMutex);
        m_sessions[token] = session;
    }
    const int64_t nowSec = static_cast<int64_t>(std::time(nullptr));
    m_db.Execute(SqlDialect(m_db.Backend()).ReplacePrefix(
                     "sessions", "token,userId,name,role,expireAt,ip,createdAt,lastSeenAt")
                 + " VALUES('" + token + "'," + std::to_string(session.userId)
                 + ",'" + Escape(session.name) + "','" + Escape(session.role) + "',"
                 + std::to_string(session.expireAt) + ",'" + Escape(clientIp) + "',"
                 + std::to_string(nowSec) + "," + std::to_string(nowSec) + ");");
    LINAS_INFO("用户登录: %s（来源 %s）", name.c_str(),
               clientIp.empty() ? "-" : clientIp.c_str());
    Audit(user.name, "login", "", true, "登录成功", clientIp);
    return token;
}

/*====================== 审计日志 ======================*/

namespace {

/** 审计字段收敛：去控制字符 + 限长（避免超长/不可见内容进入日志与页面） */
std::string AuditField(const std::string& v, size_t maxLen) {
    std::string out;
    out.reserve(std::min(v.size(), maxLen));
    for(char c : v) {
        const unsigned char u = static_cast<unsigned char>(c);
        if(u < 0x20 || u == 0x7f)
            continue;                       // 去控制字符
        out.push_back(c);
        if(out.size() >= maxLen)
            break;
    }
    return out;
}

} // namespace

void CAuthManager::Audit(const std::string& user, const std::string& action,
                         const std::string& target, bool ok, const std::string& detail,
                         const std::string& clientIp) {
    if(!m_db.IsOpen())
        return;
    const std::string aUser = AuditField(user, 128);
    const std::string aAction = AuditField(action, 64);
    const std::string aTarget = AuditField(target, 256);
    const std::string aDetail = AuditField(detail, 512);
    const std::string aIp = AuditField(clientIp, 64);
    m_db.Execute(
        SqlDialect(m_db.Backend()).ReplacePrefix("audit_log",
            "ts,user,ip,action,target,ok,detail")
        + " VALUES(" + std::to_string(static_cast<int64_t>(std::time(nullptr))) + ",'"
        + Escape(aUser) + "','" + Escape(aIp) + "','" + Escape(aAction) + "','"
        + Escape(aTarget) + "'," + (ok ? "1" : "0") + ",'" + Escape(aDetail) + "');");
}

std::vector<CAuthManager::AuditEntry> CAuthManager::ListAudit(int limit, int offset,
                                                             const std::string& userFilter) {
    std::vector<AuditEntry> out;
    if(limit <= 0 || limit > 500)
        limit = 100;
    if(offset < 0)
        offset = 0;
    std::string sql = "SELECT ts,user,ip,action,target,ok,detail FROM audit_log";
    if(!userFilter.empty())
        sql += " WHERE user='" + Escape(userFilter) + "'";
    sql += " ORDER BY ts DESC, id DESC LIMIT " + std::to_string(limit)
         + " OFFSET " + std::to_string(offset) + ";";
    auto r = m_db.Query(sql);
    if(r == nullptr)
        return out;
    while(r->Next()) {
        AuditEntry e;
        e.ts = r->GetInt64(1);
        e.user = r->GetString(2);
        e.ip = r->GetString(3);
        e.action = r->GetString(4);
        e.target = r->GetString(5);
        e.ok = r->GetInt(6) != 0;
        e.detail = r->GetString(7);
        out.push_back(std::move(e));
    }
    return out;
}


/*====================== 会话管理 ======================*/

namespace {

std::string Sha1HexOf(const std::string& input) {
    return crypto::SHA1::ComputeHex(reinterpret_cast<const uint8_t*>(input.data()),
                                    input.size());
}

} // namespace

std::string CAuthManager::SessionIdOf(const std::string& token) const {
    if(token.empty())
        return std::string();
    return Sha1HexOf(token).substr(0, 16);
}

std::vector<CAuthManager::SessionInfo> CAuthManager::ListSessions(const std::string& user) {
    std::vector<SessionInfo> out;
    std::string sql = "SELECT token,userId,name,role,expireAt,ip,createdAt,lastSeenAt FROM sessions";
    if(!user.empty())
        sql += " WHERE name='" + Escape(user) + "'";
    sql += " ORDER BY lastSeenAt DESC;";
    auto r = m_db.Query(sql);
    if(r == nullptr)
        return out;
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    while(r->Next()) {
        SessionInfo info;
        const std::string token = r->GetString(1);
        info.id = Sha1HexOf(token).substr(0, 16);
        info.user = r->GetString(3);
        info.role = r->GetString(4);
        info.expiresAt = r->GetInt64(5);
        if(info.expiresAt > 0 && info.expiresAt < now)
            continue;                                  // 过期会话不展示
        info.ip = r->GetString(6);
        info.createdAt = r->GetInt64(7);
        info.lastSeenAt = r->GetInt64(8);
        out.push_back(std::move(info));
    }
    return out;
}

bool CAuthManager::KickSession(const std::string& id, const std::string& requester,
                               bool isAdmin, std::string& error) {
    error.clear();
    if(id.empty()) {
        error = "缺少会话 id";
        return false;
    }
    auto r = m_db.Query("SELECT token,name FROM sessions;");
    if(r == nullptr) {
        error = "会话不存在";
        return false;
    }
    std::string target;
    std::string owner;
    while(r->Next()) {
        const std::string token = r->GetString(1);
        if(Sha1HexOf(token).substr(0, 16) == id) {
            target = token;
            owner = r->GetString(2);
            break;
        }
    }
    if(target.empty()) {
        error = "会话不存在";
        return false;
    }
    if(!isAdmin && owner != requester) {
        error = "无权终止他人的会话";
        return false;
    }
    m_db.Execute("DELETE FROM sessions WHERE token='" + Escape(target) + "';");
    {
        std::lock_guard<std::mutex> lock(m_sessionMutex);
        m_sessions.erase(target);
    }
    LINAS_INFO("会话已终止: %s（操作者 %s）", owner.c_str(), requester.c_str());
    return true;
}

/*====================== API Token ======================*/

bool CAuthManager::CreateApiToken(const std::string& user, const std::string& name,
                                  const std::string& scope, int64_t expiresAt,
                                  std::string& token, std::string& error) {
    error.clear();
    if(user.empty() || name.empty()) {
        error = "缺少用户或名称";
        return false;
    }
    std::string normalized = "full";
    if(scope == "read" || scope == "ai")
        normalized = scope;                       // ai = 只读媒体 + 读写 AI 结果
    // 32 字节随机 → 64 位十六进制
    static const char* kHex = "0123456789abcdef";
    std::string raw;
    raw.reserve(64);
    std::random_device rd;
    std::mt19937_64 gen(rd() ^ static_cast<uint64_t>(std::time(nullptr)));
    std::uniform_int_distribution<int> dist(0, 255);
    for(int i = 0; i < 32; ++i) {
        const int value = dist(gen);
        raw.push_back(kHex[value >> 4]);
        raw.push_back(kHex[value & 0x0F]);
    }
    const std::string prefix = raw.substr(0, 8);
    const std::string salt = raw.substr(8, 8);
    const std::string digest = Sha1HexOf(salt + raw);
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    if(!m_db.Execute(
           SqlDialect(m_db.Backend()).ReplacePrefix(
               "api_tokens", "name,user,scope,prefix,salt,digest,expiresAt,createdAt,lastUsedAt")
           + " VALUES('" + Escape(name) + "','" + Escape(user) + "','" + normalized + "','"
           + prefix + "','" + salt + "','" + digest + "'," + std::to_string(expiresAt) + ","
           + std::to_string(now) + ",0);")) {
        error = "写入数据库失败";
        return false;
    }
    token = raw;
    LINAS_INFO("已创建 API Token: %s（用户 %s，范围 %s）", name.c_str(), user.c_str(),
               normalized.c_str());
    return true;
}

std::vector<CAuthManager::ApiToken> CAuthManager::ListApiTokens(const std::string& user) {
    std::vector<ApiToken> out;
    std::string sql = "SELECT id,name,user,scope,prefix,expiresAt,createdAt,lastUsedAt "
                      "FROM api_tokens";
    if(!user.empty())
        sql += " WHERE user='" + Escape(user) + "'";
    sql += " ORDER BY id DESC;";
    auto r = m_db.Query(sql);
    if(r == nullptr)
        return out;
    while(r->Next()) {
        ApiToken token;
        token.id = r->GetInt64(1);
        token.name = r->GetString(2);
        token.user = r->GetString(3);
        token.scope = r->GetString(4);
        token.prefix = r->GetString(5);
        token.expiresAt = r->GetInt64(6);
        token.createdAt = r->GetInt64(7);
        token.lastUsedAt = r->GetInt64(8);
        out.push_back(std::move(token));
    }
    return out;
}

bool CAuthManager::RemoveApiToken(int64_t id, const std::string& requester, bool isAdmin,
                                  std::string& error) {
    error.clear();
    auto r = m_db.Query("SELECT user FROM api_tokens WHERE id=" + std::to_string(id) + ";");
    if(r == nullptr || !r->Next()) {
        error = "Token 不存在";
        return false;
    }
    if(!isAdmin && r->GetString(1) != requester) {
        error = "无权删除他人的 Token";
        return false;
    }
    return m_db.Execute("DELETE FROM api_tokens WHERE id=" + std::to_string(id) + ";");
}

/*====================== 2FA（TOTP）======================*/

namespace {

const char* kBase32 = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";

std::string Base32Encode(const std::string& data) {
    std::string out;
    int buffer = 0;
    int bits = 0;
    for(unsigned char c : data) {
        buffer = (buffer << 8) | c;
        bits += 8;
        while(bits >= 5) {
            out.push_back(kBase32[(buffer >> (bits - 5)) & 0x1F]);
            bits -= 5;
        }
    }
    if(bits > 0)
        out.push_back(kBase32[(buffer << (5 - bits)) & 0x1F]);
    return out;
}

std::string Base32Decode(const std::string& text) {
    std::string out;
    int buffer = 0;
    int bits = 0;
    for(char c : text) {
        if(c == '=')
            break;
        const char* pos = std::strchr(kBase32, std::toupper(static_cast<unsigned char>(c)));
        if(pos == nullptr)
            continue;
        buffer = (buffer << 5) | static_cast<int>(pos - kBase32);
        bits += 5;
        if(bits >= 8) {
            out.push_back(static_cast<char>((buffer >> (bits - 8)) & 0xFF));
            bits -= 8;
        }
    }
    return out;
}

/** HMAC-SHA1（RFC 2104）：密钥先按 64 字节块处理 */
std::string HmacSha1(const std::string& key, const std::string& data) {
    std::string k = key;
    if(k.size() > 64)
        k = std::string(reinterpret_cast<const char*>(crypto::SHA1().Compute(
                            reinterpret_cast<const uint8_t*>(k.data()), k.size(), nullptr)),
                        20);
    k.resize(64, '\0');
    std::string inner(64, '\0'), outer(64, '\0');
    for(int i = 0; i < 64; ++i) {
        inner[static_cast<size_t>(i)] = static_cast<char>(k[static_cast<size_t>(i)] ^ 0x36);
        outer[static_cast<size_t>(i)] = static_cast<char>(k[static_cast<size_t>(i)] ^ 0x5C);
    }
    std::string innerData = inner + data;
    uint8_t innerDigest[20] = {0};
    {
        crypto::SHA1 sha;
        sha.Compute(reinterpret_cast<const uint8_t*>(innerData.data()), innerData.size(),
                    innerDigest);
    }
    std::string outerData = outer;
    outerData.append(reinterpret_cast<const char*>(innerDigest), 20);
    uint8_t digest[20] = {0};
    {
        crypto::SHA1 sha;
        sha.Compute(reinterpret_cast<const uint8_t*>(outerData.data()), outerData.size(),
                    digest);
    }
    return std::string(reinterpret_cast<const char*>(digest), 20);
}

/** 计算 TOTP（RFC 6238，SHA-1，6 位，30 秒步长，允许 ±1 步） */
bool TotpMatches(const std::string& secret, const std::string& code, int64_t now) {
    if(code.size() != 6)
        return false;
    const std::string key = Base32Decode(secret);
    if(key.empty())
        return false;
    const int64_t step = now / 30;
    for(int offset = -1; offset <= 1; ++offset) {
        const uint64_t counter = static_cast<uint64_t>(step + offset);
        std::string message(8, '\0');
        for(int i = 7; i >= 0; --i)
            message[static_cast<size_t>(i)] = static_cast<char>((counter >> ((7 - i) * 8)) & 0xFF);
        const std::string mac = HmacSha1(key, message);
        if(mac.size() < 20)
            continue;
        const int start = mac[19] & 0x0F;
        const uint32_t binary = ((static_cast<uint8_t>(mac[static_cast<size_t>(start)]) & 0x7F)
                                 << 24)
                                | ((static_cast<uint8_t>(mac[static_cast<size_t>(start) + 1])
                                    & 0xFF) << 16)
                                | ((static_cast<uint8_t>(mac[static_cast<size_t>(start) + 2])
                                    & 0xFF) << 8)
                                | (static_cast<uint8_t>(mac[static_cast<size_t>(start) + 3])
                                   & 0xFF);
        const int otp = static_cast<int>(binary % 1000000);
        char buf[8] = {0};
        snprintf(buf, sizeof(buf), "%06d", otp);
        if(code == buf)
            return true;
    }
    return false;
}

} // namespace

bool CAuthManager::TwoFactorEnabled(const std::string& user) {
    auto r = m_db.Query("SELECT totpEnabled FROM users WHERE name='" + Escape(user) + "';");
    return r != nullptr && r->Next() && r->GetInt(1) != 0;
}

bool CAuthManager::NeedTwoFactor(const std::string& name) {
    return TwoFactorEnabled(name);
}

bool CAuthManager::StartTwoFactorSetup(const std::string& user, std::string& secret,
                                       std::string& otpauth) {
    if(TwoFactorEnabled(user))
        return false;                                  // 已启用：需先关闭
    static const char* kSeed = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
    std::random_device rd;
    std::mt19937 gen(rd() ^ static_cast<unsigned>(std::time(nullptr)));
    (void)gen;
    std::uniform_int_distribution<int> dist(0, 31);
    std::string key(20, '\0');
    for(auto& c : key)
        c = static_cast<char>(dist(gen));
    secret = Base32Encode(key);
    otpauth = "otpauth://totp/" + std::string("Linas:") + user + "?secret=" + secret
              + "&issuer=Linas&algorithm=SHA1&digits=6&period=30";
    // 仅保存密钥，等待验证码确认后再置 enabled
    return m_db.Execute("UPDATE users SET totpSecret='" + Escape(secret)
                        + "', totpEnabled=0 WHERE name='" + Escape(user) + "';");
}

bool CAuthManager::EnableTwoFactor(const std::string& user, const std::string& code,
                                   std::vector<std::string>& recoveryCodes,
                                   std::string& error) {
    error.clear();
    auto r = m_db.Query("SELECT totpSecret FROM users WHERE name='" + Escape(user) + "';");
    if(r == nullptr || !r->Next()) {
        error = "用户不存在";
        return false;
    }
    const std::string secret = r->GetString(1);
    if(secret.empty()) {
        error = "请先获取密钥";
        return false;
    }
    if(!TotpMatches(secret, code, static_cast<int64_t>(std::time(nullptr)))) {
        error = "验证码不正确";
        return false;
    }
    // 生成 8 个一次性恢复码（存摘要）
    recoveryCodes.clear();
    std::string stored;
    for(int i = 0; i < 8; ++i) {
        // 恢复码是可用的凭据 → 必须用 CSPRNG
        const std::string codeText = CryptoRandomHex(5);
        recoveryCodes.push_back(codeText);
        if(!stored.empty())
            stored += ",";
        stored += Sha1HexOf("recovery:" + codeText);
    }
    if(!m_db.Execute("UPDATE users SET totpEnabled=1, recoveryCodes='" + Escape(stored)
                     + "' WHERE name='" + Escape(user) + "';")) {
        error = "写入数据库失败";
        return false;
    }
    LINAS_INFO("用户 %s 已启用 2FA", user.c_str());
    return true;
}

bool CAuthManager::DisableTwoFactor(const std::string& user, const std::string& password,
                                    const std::string& code, std::string& error) {
    error.clear();
    if(!Verify(user, password)) {
        error = "口令错误";
        return false;
    }
    if(!CheckTotp(user, code)) {
        error = "验证码不正确";
        return false;
    }
    return m_db.Execute("UPDATE users SET totpEnabled=0, totpSecret='', recoveryCodes='' "
                        "WHERE name='" + Escape(user) + "';");
}

bool CAuthManager::CheckTotp(const std::string& user, const std::string& code) {
    auto r = m_db.Query("SELECT totpSecret,totpEnabled FROM users WHERE name='" + Escape(user)
                        + "';");
    if(r == nullptr || !r->Next())
        return false;
    if(r->GetInt(2) == 0)
        return true;                                   // 未启用：视为通过
    return TotpMatches(r->GetString(1), code, static_cast<int64_t>(std::time(nullptr)));
}

std::string CAuthManager::LoginTwoFactor(const std::string& challenge, const std::string& code,
                                         std::string* reason) {
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    std::string user;
    {
        std::lock_guard<std::mutex> lock(m_sessionMutex);
        // 清理过期挑战
        for(auto it = m_twoFactorChallenges.begin(); it != m_twoFactorChallenges.end();) {
            if(it->second.expireAt < now)
                it = m_twoFactorChallenges.erase(it);
            else
                ++it;
        }
        auto it = m_twoFactorChallenges.find(challenge);
        if(it == m_twoFactorChallenges.end()) {
            if(reason != nullptr)
                *reason = "验证已过期，请重新登录";
            return "";
        }
        user = it->second.user;
    }

    // 2FA 已被关闭/用户消失 → 挑战作废（不得免码通过）
    if(!TwoFactorEnabled(user)) {
        {
            std::lock_guard<std::mutex> lock(m_sessionMutex);
            m_twoFactorChallenges.erase(challenge);
        }
        if(reason != nullptr)
            *reason = "验证已过期，请重新登录";
        return "";
    }
    bool ok = CheckTotp(user, code);
    if(!ok) {
        // 尝试恢复码（一次性）
        auto r = m_db.Query("SELECT recoveryCodes FROM users WHERE name='" + Escape(user)
                            + "';");
        if(r != nullptr && r->Next()) {
            const std::string stored = r->GetString(1);
            const std::string digest = Sha1HexOf("recovery:" + code);
            std::string updated;
            std::vector<std::string> parts;
            std::stringstream ss(stored);
            std::string item;
            while(std::getline(ss, item, ','))
                parts.push_back(item);
            for(const auto& part : parts) {
                if(part == digest && !ok) {
                    ok = true;                         // 命中：消耗该恢复码
                    continue;
                }
                if(!updated.empty())
                    updated += ",";
                updated += part;
            }
            if(ok)
                m_db.Execute("UPDATE users SET recoveryCodes='" + Escape(updated)
                             + "' WHERE name='" + Escape(user) + "';");
        }
    }
    if(!ok) {
        // 失败次数累计：达到上限即作废挑战（6 位码只有约 100 万组合，不可无限试）
        {
            std::lock_guard<std::mutex> lock(m_sessionMutex);
            auto it = m_twoFactorChallenges.find(challenge);
            if(it != m_twoFactorChallenges.end()) {
                it->second.attempts++;
                if(it->second.attempts >= m_twoFactorMaxAttempts) {
                    m_twoFactorChallenges.erase(it);
                    Audit(user, "login", "", false, "2FA 挑战作废（错误次数超限）");
                    if(reason != nullptr)
                        *reason = "验证码错误次数过多，请重新登录";
                    return "";
                }
            }
        }
        if(reason != nullptr)
            *reason = "验证码不正确";
        Audit(user, "login", "", false, "2FA 验证码错误");
        return "";
    }
    {
        std::lock_guard<std::mutex> lock(m_sessionMutex);
        m_twoFactorChallenges.erase(challenge);
    }

    User foundUser;
    if(!GetUser(user, foundUser))
        return "";
    // 复用会话签发逻辑：生成令牌并持久化
    const std::string token = MakeToken();
    const int64_t expireAt = now + 86400;
    {
        std::lock_guard<std::mutex> lock(m_sessionMutex);
        m_sessions[token] = Session{foundUser.id, foundUser.name, foundUser.role, expireAt};
    }
    m_db.Execute(SqlDialect(m_db.Backend()).ReplacePrefix(
                     "sessions", "token,userId,name,role,expireAt,ip,createdAt,lastSeenAt")
                 + " VALUES('" + Escape(token) + "'," + std::to_string(foundUser.id) + ",'"
                 + Escape(foundUser.name) + "','" + Escape(foundUser.role) + "',"
                 + std::to_string(expireAt) + ",''," + std::to_string(now) + ","
                 + std::to_string(now) + ");");
    Audit(foundUser.name, "login", "", true, "2FA 验证成功");
    return token;
}

std::vector<CAuthManager::AuditEntry> CAuthManager::ListAuditRange(int64_t fromTs, int limit) {
    std::vector<AuditEntry> out;
    if(limit <= 0 || limit > 100000)
        limit = 10000;
    std::string sql = "SELECT ts,user,ip,action,target,ok,detail FROM audit_log";
    if(fromTs > 0)
        sql += " WHERE ts >= " + std::to_string(fromTs);
    sql += " ORDER BY ts DESC, id DESC LIMIT " + std::to_string(limit) + ";";
    auto r = m_db.Query(sql);
    if(r == nullptr)
        return out;
    while(r->Next()) {
        AuditEntry e;
        e.ts = r->GetInt64(1);
        e.user = r->GetString(2);
        e.ip = r->GetString(3);
        e.action = r->GetString(4);
        e.target = r->GetString(5);
        e.ok = r->GetInt(6) != 0;
        e.detail = r->GetString(7);
        out.push_back(std::move(e));
    }
    return out;
}

int CAuthManager::PruneAudit(int retentionDays) {
    if(retentionDays <= 0)
        return 0;                       // 0 = 永久保留
    const int64_t cutoff = static_cast<int64_t>(std::time(nullptr))
                           - static_cast<int64_t>(retentionDays) * 86400;
    auto before = m_db.Query("SELECT COUNT(*) FROM audit_log WHERE ts < "
                             + std::to_string(cutoff) + ";");
    int64_t count = 0;
    if(before != nullptr && before->Next())
        count = before->GetInt64(1);
    if(count <= 0)
        return 0;
    if(!m_db.Execute("DELETE FROM audit_log WHERE ts < " + std::to_string(cutoff) + ";"))
        return 0;
    return static_cast<int>(count);
}

bool CAuthManager::SummarizeAudit(int days, AuditSummary& out) {
    out = AuditSummary();
    if(!m_db.IsOpen())
        return false;
    if(days < 1)
        days = 1;
    if(days > 90)
        days = 90;                          // 图表上限，避免一次扫过长的历史
    out.days = days;

    // 起点取「当地零点往前 days-1 天」，保证首日也是完整一天
    std::time_t nowT = std::time(nullptr);
    std::tm tm{};
    localtime_r(&nowT, &tm);
    tm.tm_hour = 0;
    tm.tm_min = 0;
    tm.tm_sec = 0;
    const int64_t today = static_cast<int64_t>(std::mktime(&tm));
    const int64_t from = today - static_cast<int64_t>(days - 1) * 86400;
    out.from = from;

    // 日期标签（升序；与分桶表达式同为本地时区，空白日补零）
    std::vector<std::string> dates;
    dates.reserve(static_cast<size_t>(days));
    for(int i = days - 1; i >= 0; --i) {
        const std::time_t t = static_cast<std::time_t>(
            today - static_cast<int64_t>(i) * 86400);
        std::tm day{};
        localtime_r(&t, &day);
        char buf[16] = {0};
        std::strftime(buf, sizeof(buf), "%Y-%m-%d", &day);
        dates.push_back(buf);
    }

    const SqlDialect sql(m_db.Backend());
    std::map<std::string, std::pair<long long, long long>> byDate;   // 日期 → (总数, 成功数)
    auto rows = m_db.Query("SELECT " + sql.UnixToDay("ts") + " AS d, COUNT(*), "
                           "SUM(CASE WHEN ok=1 THEN 1 ELSE 0 END) FROM audit_log "
                           "WHERE ts >= " + std::to_string(from) + " GROUP BY d;");
    if(rows != nullptr) {
        while(rows->Next()) {
            byDate[rows->GetString(1)] = {rows->GetInt64(2), rows->GetInt64(3)};
        }
    }
    for(const auto& date : dates) {
        AuditSummary::Day day;
        day.date = date;
        const auto it = byDate.find(date);
        if(it != byDate.end()) {
            day.total = it->second.first;
            day.ok = it->second.second;
            day.fail = day.total - day.ok;
        }
        out.daily.push_back(day);
        out.total += day.total;
        out.ok += day.ok;
        out.fail += day.fail;
    }

    // 高频动作 / 用户（前 8）
    auto top = [this, from](const char* column, std::vector<AuditSummary::Count>& sink) {
        sink.clear();
        auto result = m_db.Query(std::string("SELECT ") + column + ", COUNT(*) AS c "
                                 "FROM audit_log WHERE ts >= " + std::to_string(from)
                                 + " GROUP BY " + column + " ORDER BY c DESC LIMIT 8;");
        if(result == nullptr)
            return;
        while(result->Next()) {
            AuditSummary::Count count;
            count.name = result->GetString(1);
            count.count = result->GetInt64(2);
            sink.push_back(count);
        }
    };
    top("action", out.actions);
    top("user", out.users);
    return true;
}

bool CAuthManager::Validate(const std::string& token, User& out) {
    if(token.empty())
        return false;

    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    {
        std::lock_guard<std::mutex> lock(m_sessionMutex);
        auto it = m_sessions.find(token);
        if(it != m_sessions.end()) {
            if(it->second.expireAt < now) {
                m_sessions.erase(it);
                m_db.Execute("DELETE FROM sessions WHERE token='" + Escape(token) + "';");
                return false;
            }
            out.id = it->second.userId;
            out.name = it->second.name;
            out.role = it->second.role;
            return true;
        }
    }

    // 内存未命中：查数据库（进程重启后的持久化会话）
    auto result = m_db.Query(
        "SELECT userId,name,role,expireAt FROM sessions WHERE token='" + Escape(token) + "';");
    if(result == nullptr || !result->Next()) {
        // 再尝试 API Token：格式 <prefix8><salt8><random48>
        if(token.size() >= 16) {
            const std::string prefix = token.substr(0, 8);
            const std::string salt = token.substr(8, 8);
            const std::string digest = Sha1HexOf(salt + token);
            auto tr = m_db.Query(
                "SELECT id,name,user,scope,expiresAt FROM api_tokens WHERE prefix='"
                + Escape(prefix) + "' AND digest='" + Escape(digest) + "';");
            if(tr != nullptr && tr->Next()) {
                const int64_t expiresAt = tr->GetInt64(5);
                if(expiresAt > 0 && expiresAt < now) {
                    m_db.Execute("DELETE FROM api_tokens WHERE id=" + std::to_string(tr->GetInt64(1))
                                 + ";");
                    return false;
                }
                out.name = tr->GetString(3);
                out.scope = tr->GetString(4);
                User full;
                if(GetUser(out.name, full))
                    out.role = full.role;
                else
                    out.role = "user";
                // 节流更新 lastUsedAt（每 60 秒最多一次）
                m_db.Execute("UPDATE api_tokens SET lastUsedAt=" + std::to_string(now)
                             + " WHERE id=" + std::to_string(tr->GetInt64(1))
                             + " AND (lastUsedAt=0 OR lastUsedAt<" + std::to_string(now - 60)
                             + ");");
                return true;
            }
        }
        return false;
    }

    Session session;
    session.userId = result->GetInt(1);
    session.name = result->GetString(2);
    session.role = result->GetString(3);
    session.expireAt = result->GetInt64(4);
    if(session.expireAt < now) {
        m_db.Execute("DELETE FROM sessions WHERE token='" + Escape(token) + "';");
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(m_sessionMutex);
        m_sessions[token] = session;
    }
    m_db.Execute("UPDATE sessions SET lastSeenAt=" + std::to_string(now)
                 + " WHERE token='" + Escape(token) + "' AND (lastSeenAt IS NULL OR lastSeenAt<"
                 + std::to_string(now - 60) + ");");
    out.id = session.userId;
    out.name = session.name;
    out.role = session.role;
    return true;
}

int64_t CAuthManager::Refresh(const std::string& token, int ttlSeconds) {
    User user;
    if(!Validate(token, user))
        return 0;

    int64_t expireAt = static_cast<int64_t>(std::time(nullptr)) + ttlSeconds;
    {
        std::lock_guard<std::mutex> lock(m_sessionMutex);
        auto it = m_sessions.find(token);
        if(it != m_sessions.end())
            it->second.expireAt = expireAt;
    }
    m_db.Execute("UPDATE sessions SET expireAt=" + std::to_string(expireAt)
                 + " WHERE token='" + Escape(token) + "';");
    return expireAt;
}

void CAuthManager::Logout(const std::string& token) {
    {
        std::lock_guard<std::mutex> lock(m_sessionMutex);
        m_sessions.erase(token);
    }
    m_db.Execute("DELETE FROM sessions WHERE token='" + Escape(token) + "';");
}

std::vector<User> CAuthManager::ListUsers() {
    std::vector<User> users;
    auto result = m_db.Query("SELECT id,name,role FROM users ORDER BY id;");
    if(result == nullptr)
        return users;

    while(result->Next()) {
        User user;
        user.id = result->GetInt(1);
        user.name = result->GetString(2);
        user.role = result->GetString(3);
        users.push_back(std::move(user));
    }
    return users;
}


std::vector<GroupInfo> CAuthManager::ListGroups() const {
    std::vector<GroupInfo> out;
    // 授权界面/用户管理按创建顺序（SQLite rowid）排列，而不是名称字母序；
    // 组名是主键、没有显式 id，rowid 即插入顺序。MySQL 无 rowid，回退名称序。
    const std::string order = DialectOf(m_db).IsSqlite()
                                  ? "g.rowid" : "g.is_default DESC,g.name";
    auto r = m_db.Query(
        "SELECT g.name,g.description,g.is_default,"
        "(SELECT COUNT(*) FROM users u WHERE u.role=g.name) "
        "FROM groups g ORDER BY " + order + ";");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        GroupInfo g;
        g.name = r->GetString(1);
        g.description = r->GetString(2);
        g.isDefault = r->GetInt(3) != 0;
        g.users = r->GetInt(4);
        out.push_back(std::move(g));
    }
    return out;
}

bool CAuthManager::GroupExists(const std::string& name) const {
    if(name.empty())
        return false;
    auto r = m_db.Query("SELECT COUNT(*) FROM groups WHERE name='" + Escape(name) + "';");
    return r != nullptr && r->Next() && r->GetInt64(1) > 0;
}

bool CAuthManager::CreateGroup(const std::string& name, const std::string& description,
                               std::string& error) {
    error.clear();
    if(name.empty() || name.size() > 64) {
        error = "组名需 1-64 个字符";
        return false;
    }
    for(char c : name) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                        || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if(!ok) {
            error = "组名只允许字母/数字/下划线/中划线";
            return false;
        }
    }
    if(GroupExists(name)) {
        error = "组已存在";
        return false;
    }
    if(!m_db.Execute("INSERT INTO groups(name,description,is_default) VALUES('"
                     + Escape(name) + "','" + Escape(description) + "',0);")) {
        error = "写入数据库失败";
        return false;
    }
    return true;
}

bool CAuthManager::RemoveGroup(const std::string& name, std::string& error) {
    error.clear();
    if(name == "admin" || name == "user") {
        error = "admin/user 为系统默认组，不能删除";
        return false;
    }
    if(!GroupExists(name)) {
        error = "组不存在";
        return false;
    }
    auto r = m_db.Query("SELECT COUNT(*) FROM users WHERE role='" + Escape(name) + "';");
    if(r != nullptr && r->Next() && r->GetInt64(1) > 0) {
        error = "组内仍有用户，请先调整用户所属组";
        return false;
    }
    if(!m_db.Execute("DELETE FROM groups WHERE name='" + Escape(name) + "';")) {
        error = "删除失败";
        return false;
    }
    m_db.Execute("DELETE FROM feature_acl WHERE subject_type='group' AND subject='"
                 + Escape(name) + "';");
    m_db.Execute("DELETE FROM resource_acl WHERE subject_type='group' AND subject='"
                 + Escape(name) + "';");
    return true;
}

namespace {

Acl LoadAcl(CDatabase& db, const std::string& sql) {
    Acl acl;
    auto r = db.Query(sql);
    if(r == nullptr)
        return acl;
    while(r->Next()) {
        const std::string type = r->GetString(1);
        if(type == "group")
            acl.groups.push_back(r->GetString(2));
        else if(type == "user")
            acl.users.push_back(r->GetString(2));
    }
    return acl;
}

std::string MatchSubjectSql(const std::string& user, const std::string& group) {
    return "((subject_type='group' AND subject='" + Escape(group)
         + "') OR (subject_type='user' AND subject='" + Escape(user) + "'))";
}

} // namespace

Acl CAuthManager::GetFeatureAcl(const std::string& feature) const {
    return LoadAcl(const_cast<CDatabase&>(m_db),
                   "SELECT subject_type,subject FROM feature_acl WHERE feature='"
                   + Escape(feature) + "';");
}

Acl CAuthManager::GetResourceAcl(const std::string& feature,
                                 const std::string& resource) const {
    return LoadAcl(const_cast<CDatabase&>(m_db),
                   "SELECT subject_type,subject FROM resource_acl WHERE feature='"
                   + Escape(feature) + "' AND resource='" + Escape(resource) + "';");
}

std::map<std::string, Acl> CAuthManager::ListResourceAcls(const std::string& feature) const {
    std::map<std::string, Acl> out;
    auto r = m_db.Query("SELECT resource,subject_type,subject FROM resource_acl "
                        "WHERE feature='" + Escape(feature) + "';");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        const std::string resource = r->GetString(1);
        const std::string type = r->GetString(2);
        if(type == "group")
            out[resource].groups.push_back(r->GetString(3));
        else if(type == "user")
            out[resource].users.push_back(r->GetString(3));
    }
    return out;
}

bool CAuthManager::FeatureAllowed(const std::string& feature, const std::string& user,
                                  const std::string& group) const {
    if(group == "admin")
        return true;
    auto c = m_db.Query("SELECT COUNT(*) FROM feature_acl WHERE feature='"
                        + Escape(feature) + "';");
    if(c == nullptr || !c->Next() || c->GetInt64(1) == 0)
        return true;                        // 未配置 = 不限制（管理员默认全开）
    auto r = m_db.Query("SELECT COUNT(*) FROM feature_acl WHERE feature='"
                        + Escape(feature) + "' AND " + MatchSubjectSql(user, group) + ";");
    return r != nullptr && r->Next() && r->GetInt64(1) > 0;
}

bool CAuthManager::ResourceAllowed(const std::string& feature, const std::string& resource,
                                   const std::string& user, const std::string& group) const {
    if(group == "admin")
        return true;
    if(AclConfigured(feature, resource))
        return AclAllowed(feature, resource, user, group, kAclView);
    auto c = m_db.Query("SELECT COUNT(*) FROM resource_acl WHERE feature='"
                        + Escape(feature) + "' AND resource='" + Escape(resource) + "';");
    if(c == nullptr || !c->Next() || c->GetInt64(1) == 0)
        return FeatureAllowed(feature, user, group);
    auto r = m_db.Query("SELECT COUNT(*) FROM resource_acl WHERE feature='"
                        + Escape(feature) + "' AND resource='" + Escape(resource)
                        + "' AND " + MatchSubjectSql(user, group) + ";");
    return r != nullptr && r->Next() && r->GetInt64(1) > 0;
}

bool CAuthManager::SetFeatureAcl(const std::string& feature, const Acl& acl,
                                 std::string& error) {
    error.clear();
    if(feature.empty()) {
        error = "feature 不能为空";
        return false;
    }
    if(!m_db.Execute("DELETE FROM feature_acl WHERE feature='" + Escape(feature) + "';")) {
        error = "清理旧权限失败";
        return false;
    }
    for(const auto& g : acl.groups) {
        if(!GroupExists(g)) {
            error = "组不存在: " + g;
            return false;
        }
        if(!m_db.Execute("INSERT INTO feature_acl(feature,subject_type,subject) VALUES('"
                         + Escape(feature) + "','group','" + Escape(g) + "');")) {
            error = "写入组权限失败";
            return false;
        }
    }
    for(const auto& u : acl.users) {
        if(!m_db.Execute("INSERT INTO feature_acl(feature,subject_type,subject) VALUES('"
                         + Escape(feature) + "','user','" + Escape(u) + "');")) {
            error = "写入用户权限失败";
            return false;
        }
    }
    return true;
}

bool CAuthManager::SetResourceAcl(const std::string& feature, const std::string& resource,
                                  const Acl& acl, std::string& error) {
    error.clear();
    if(feature.empty() || resource.empty()) {
        error = "feature/resource 不能为空";
        return false;
    }
    if(!m_db.Execute("DELETE FROM resource_acl WHERE feature='" + Escape(feature)
                     + "' AND resource='" + Escape(resource) + "';")) {
        error = "清理旧权限失败";
        return false;
    }
    for(const auto& g : acl.groups) {
        if(!GroupExists(g)) {
            error = "组不存在: " + g;
            return false;
        }
        if(!m_db.Execute("INSERT INTO resource_acl(feature,resource,subject_type,subject) "
                         "VALUES('" + Escape(feature) + "','" + Escape(resource)
                         + "','group','" + Escape(g) + "');")) {
            error = "写入组权限失败";
            return false;
        }
    }
    for(const auto& u : acl.users) {
        if(!m_db.Execute("INSERT INTO resource_acl(feature,resource,subject_type,subject) "
                         "VALUES('" + Escape(feature) + "','" + Escape(resource)
                         + "','user','" + Escape(u) + "');")) {
            error = "写入用户权限失败";
            return false;
        }
    }
    return true;
}


bool CAuthManager::AclConfigured(const std::string& scope,
                                 const std::string& resource) const {
    if(scope.empty() || resource.empty())
        return false;
    auto r = const_cast<CDatabase&>(m_db).Query(
        "SELECT COUNT(*) FROM acl_resources WHERE scope='" + Escape(scope)
        + "' AND resource='" + Escape(resource) + "';");
    return r != nullptr && r->Next() && r->GetInt64(1) > 0;
}

bool CAuthManager::AclAllowed(const std::string& scope, const std::string& resource,
                              const std::string& user, const std::string& group,
                              int permission) const {
    if(permission == 0 || scope.empty() || resource.empty())
        return false;
    // 组优先：组明确允许/禁止时覆盖用户自身的选择。
    if(!group.empty()) {
        auto g = const_cast<CDatabase&>(m_db).Query(
            "SELECT allow_mask,deny_mask FROM acl_entries WHERE scope='" + Escape(scope)
            + "' AND resource='" + Escape(resource)
            + "' AND principal_type='group' AND principal='" + Escape(group) + "';");
        if(g != nullptr && g->Next()) {
            const int allow = g->GetInt(1);
            const int deny = g->GetInt(2);
            if(deny & permission)
                return false;
            if(allow & permission)
                return true;
        }
    }
    if(user.empty())
        return false;
    auto u = const_cast<CDatabase&>(m_db).Query(
        "SELECT allow_mask FROM acl_entries WHERE scope='" + Escape(scope)
        + "' AND resource='" + Escape(resource)
        + "' AND principal_type='user' AND principal='" + Escape(user) + "';");
    return u != nullptr && u->Next() && (u->GetInt(1) & permission) != 0;
}

bool CAuthManager::GetAclState(const std::string& scope, const std::string& resource,
                               AclTreeState& out, std::string& error) const {
    error.clear();
    out = AclTreeState();
    if(scope.empty() || resource.empty()) {
        error = "scope/resource 不能为空";
        return false;
    }
    out.configured = AclConfigured(scope, resource);
    auto r = const_cast<CDatabase&>(m_db).Query(
        "SELECT principal_type,principal,allow_mask,deny_mask FROM acl_entries"
        " WHERE scope='" + Escape(scope) + "' AND resource='" + Escape(resource) + "';");
    if(r == nullptr)
        return true;
    while(r->Next()) {
        const std::string type = r->GetString(1);
        const std::string principal = r->GetString(2);
        const int allow = r->GetInt(3);
        const int deny = r->GetInt(4);
        if(type == "group") {
            out.groups[principal].allowMask = allow;
            out.groups[principal].denyMask = deny;
        } else if(type == "user") {
            out.users[principal] = allow;
        }
    }
    return true;
}

bool CAuthManager::SetAclState(const std::string& scope, const std::string& resource,
                               const AclTreeState& state, std::string& error) {
    error.clear();
    if(scope.empty() || resource.empty()) {
        error = "scope/resource 不能为空";
        return false;
    }
    if(!m_db.Execute("DELETE FROM acl_entries WHERE scope='" + Escape(scope)
                     + "' AND resource='" + Escape(resource) + "';")) {
        error = "清理旧权限失败";
        return false;
    }
    m_db.Execute("DELETE FROM acl_resources WHERE scope='" + Escape(scope)
                 + "' AND resource='" + Escape(resource) + "';");
    if(!m_db.Execute("INSERT INTO acl_resources(scope,resource) VALUES('"
                     + Escape(scope) + "','" + Escape(resource) + "');")) {
        error = "标记资源权限失败";
        return false;
    }
    for(const auto& kv : state.groups) {
        const int allow = kv.second.allowMask & kAclAll;
        const int deny = kv.second.denyMask & kAclAll;
        if(allow == 0 && deny == 0)
            continue;
        if(!GroupExists(kv.first)) {
            error = "组不存在: " + kv.first;
            return false;
        }
        if(!m_db.Execute("INSERT INTO acl_entries(scope,resource,principal_type,principal,"
                         "allow_mask,deny_mask) VALUES('" + Escape(scope) + "','"
                         + Escape(resource) + "','group','" + Escape(kv.first) + "',"
                         + std::to_string(allow) + "," + std::to_string(deny) + ");")) {
            error = "写入组权限失败";
            return false;
        }
    }
    for(const auto& kv : state.users) {
        const int allow = kv.second & kAclAll;
        if(allow == 0)
            continue;
        if(!m_db.Execute("INSERT INTO acl_entries(scope,resource,principal_type,principal,"
                         "allow_mask,deny_mask) VALUES('" + Escape(scope) + "','"
                         + Escape(resource) + "','user','" + Escape(kv.first) + "',"
                         + std::to_string(allow) + ",0);")) {
            error = "写入用户权限失败";
            return false;
        }
    }
    return true;
}

LINAS_REGISTER_MODULE("auth", CAuthManager);

} // namespace linas

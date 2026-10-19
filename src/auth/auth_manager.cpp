#include "auth_manager.h"

#include "sql.h"
#include "module_registry.h"

#include <cctype>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <random>

#include "application.h"
#include "config.h"
#include "log.h"
#include "schema.h"
#include "sha1.h"

/* NT 哈希（MD4(UTF-16LE(口令))）来自 uvnetplus：SMB/NTLM 认证与 ntHash 列使用 */
#if defined(USE_SMB) || (defined(USE_TLS) && defined(USE_TLS_MBEDTLS))
#include "i_smb.h"
#define LINAS_HAS_NTLM 1
#endif

namespace linas {

namespace {

std::string RandomHex(int bytes) {
    static const char* kHex = "0123456789abcdef";
    std::random_device rd;
    std::string out;
    out.reserve(static_cast<size_t>(bytes) * 2);
    for(int i = 0; i < bytes * 2; ++i)
        out.push_back(kHex[rd() & 0x0F]);
    return out;
}

std::string MakeSalt() {
    return RandomHex(8);
}

std::string MakeToken() {
    return RandomHex(24);
}

std::string HashPassword(const std::string& salt, const std::string& password) {
    std::string input = salt + password;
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

bool CAuthManager::Init(CApplication& app) {
    (void)app;

    // L2：数据库后端可切换（sqlite / mysql），配置见 CApplication::DatabaseConfig()
    const DbConfig dbConfig = CApplication::DatabaseConfig();
    std::error_code ec;
    if(dbConfig.backend == DbBackend::Sqlite)
        std::filesystem::create_directories(std::filesystem::path(dbConfig.file).parent_path(), ec);

    if(!m_db.Open(dbConfig) || !InitSchema()) {
        LINAS_ERROR("用户数据库初始化失败: %s", dbConfig.Describe().c_str());
        return false;
    }

    m_app = &app;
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

    m_minPasswordLength = static_cast<unsigned>(
        CConfig::GetInt("Auth", "minPasswordLength", 8));
    m_requireStrongPassword = CConfig::GetBool("Auth", "requireStrongPassword", false);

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
            std::string strengthError;
            if(!CheckPasswordStrength(password, strengthError))
                LINAS_WARN("默认管理员口令偏弱（%s），建议登录后在 Web 管理面重置",
                           strengthError.c_str());
            if(CreateUser(admin, password, "admin", false))   // 引导账号：策略告警放行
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
        "CREATE TABLE IF NOT EXISTS sessions ("
        "  token    VARCHAR(255) PRIMARY KEY,"
        "  userId   INTEGER,"
        "  name     VARCHAR(255),"
        "  role     VARCHAR(64),"
        "  expireAt BIGINT"
        ");");
    m_db.Execute("CREATE INDEX IF NOT EXISTS idx_sessions_expire ON sessions(expireAt);");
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
    m_db.Execute("CREATE INDEX IF NOT EXISTS idx_audit_ts ON audit_log(ts);");
    CSchema::Set(m_db, "auth", 3);              // 结构版本（users/sessions/audit_log）

    // 存量库迁移：users 表缺 ntHash 列时补齐（老库升级，口令验证成功后回填）
    bool hasNtHash = false;
    if(auto cols = m_db.Query(sql.ColumnExistsSql("users", "ntHash"))) {
        while(cols->Next()) {
            const std::string col = sql.IsSqlite() ? cols->GetString(2) : cols->GetString(1);
            if(col == "ntHash") {
                hasNtHash = true;
                break;
            }
        }
    }
    if(!hasNtHash)
        m_db.Execute("ALTER TABLE users ADD COLUMN ntHash VARCHAR(64);");

    // 清理已过期会话
    m_db.Execute("DELETE FROM sessions WHERE expireAt < " +
                 std::to_string(static_cast<int64_t>(std::time(nullptr))) + ";");
    return ok;
}

void CAuthManager::Stop() {
    m_db.Close();
}

bool CAuthManager::CheckPasswordStrength(const std::string& password,
                                         std::string& error) const {
    error.clear();
    if(password.size() < m_minPasswordLength) {
        error = "口令至少 " + std::to_string(m_minPasswordLength) + " 个字符";
        return false;
    }
    if(m_requireStrongPassword) {
        bool hasLower = false, hasUpper = false, hasDigit = false, hasOther = false;
        for(unsigned char c : password) {
            if(std::islower(c)) hasLower = true;
            else if(std::isupper(c)) hasUpper = true;
            else if(std::isdigit(c)) hasDigit = true;
            else hasOther = true;
        }
        const int classes = (hasLower ? 1 : 0) + (hasUpper ? 1 : 0) + (hasDigit ? 1 : 0)
                            + (hasOther ? 1 : 0);
        if(classes < 2) {
            error = "口令需包含至少两类字符（小写/大写/数字/符号）";
            return false;
        }
    }
    return true;
}

bool CAuthManager::CreateUser(const std::string& name, const std::string& password,
                              const std::string& role, bool enforcePolicy) {
    std::string ignored;
    return CreateUser(name, password, role, enforcePolicy, ignored);
}

bool CAuthManager::CreateUser(const std::string& name, const std::string& password,
                              const std::string& role, bool enforcePolicy,
                              std::string& error) {
    error.clear();
    std::string strengthError;
    if(!CheckPasswordStrength(password, strengthError)) {
        if(enforcePolicy) {
            LINAS_WARN("创建/重置用户 %s 被拒：%s", name.c_str(), strengthError.c_str());
            error = strengthError;
            return false;
        }
        // 引导场景（首个管理员）：策略不阻止启动，仅告警，便于登录后立即重置
        LINAS_WARN("引导账号 %s 口令不符合强度策略（%s）：已放行，请尽快在管理面重置",
                   name.c_str(), strengthError.c_str());
    }
    std::string salt = MakeSalt();
    std::string hash = HashPassword(salt, password);
    // 同步派生 NT 哈希（SMB/NTLM 认证；未编译 SMB 接口时为空串）
    const std::string ntHash = NtHashHex(password);
    std::string sql = SqlDialect(m_db.Backend()).ReplacePrefix("users",
        "name,salt,password,role,ntHash") + " VALUES('"
        + Escape(name) + "','" + salt + "','" + hash + "','" + Escape(role) + "','"
        + ntHash + "');";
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
    return m_db.Execute("DELETE FROM users WHERE name='" + Escape(name) + "';");
}

bool CAuthManager::Verify(const std::string& name, const std::string& password) {
    auto result = m_db.Query(
        "SELECT salt,password FROM users WHERE name='" + Escape(name) + "';");
    if(result == nullptr || !result->Next())
        return false;

    std::string salt = result->GetString(1);
    std::string expected = result->GetString(2);
    if(HashPassword(salt, password) != expected)
        return false;

    // 存量用户回填 NT 哈希（有明文口令时；仅当列为空，避免每次登录都写库）
    const std::string ntHash = NtHashHex(password);
    if(!ntHash.empty()) {
        m_db.Execute("UPDATE users SET ntHash='" + ntHash + "' WHERE name='" + Escape(name)
                     + "' AND (ntHash IS NULL OR ntHash='');");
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
        "SELECT id,name,role FROM users WHERE name='" + Escape(name) + "';");
    if(result == nullptr || !result->Next())
        return false;
    out.id = result->GetInt(1);
    out.name = result->GetString(2);
    out.role = result->GetString(3);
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
    m_db.Execute(SqlDialect(m_db.Backend()).ReplacePrefix("sessions",
                     "token,userId,name,role,expireAt")
                 + " VALUES('" + token + "'," + std::to_string(session.userId)
                 + ",'" + Escape(session.name) + "','" + Escape(session.role) + "',"
                 + std::to_string(session.expireAt) + ");");
    LINAS_INFO("用户登录: %s（来源 %s）", name.c_str(),
               clientIp.empty() ? "-" : clientIp.c_str());
    Audit(user.name, "login", "", true, "登录成功", clientIp);
    return token;
}

/*====================== 审计日志 ======================*/

void CAuthManager::Audit(const std::string& user, const std::string& action,
                         const std::string& target, bool ok, const std::string& detail,
                         const std::string& clientIp) {
    if(!m_db.IsOpen())
        return;
    m_db.Execute(
        SqlDialect(m_db.Backend()).ReplacePrefix("audit_log",
            "ts,user,ip,action,target,ok,detail")
        + " VALUES(" + std::to_string(static_cast<int64_t>(std::time(nullptr))) + ",'"
        + Escape(user) + "','" + Escape(clientIp) + "','" + Escape(action) + "','"
        + Escape(target) + "'," + (ok ? "1" : "0") + ",'" + Escape(detail) + "');");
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
    if(result == nullptr || !result->Next())
        return false;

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

LINAS_REGISTER_MODULE("auth", CAuthManager);

} // namespace linas

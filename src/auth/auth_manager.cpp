#include "auth_manager.h"

#include "sql.h"
#include "module_registry.h"

#include <ctime>
#include <filesystem>
#include <random>

#include "application.h"
#include "config.h"
#include "log.h"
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

    // 首次运行时创建管理员账号
    auto result = m_db.Query("SELECT COUNT(*) FROM users;");
    long long count = (result != nullptr && result->Next()) ? result->GetInt64(1) : 0;
    if(count == 0) {
        std::string admin = CConfig::Get("Auth", "adminUser", "admin");
        std::string password = CConfig::Get("Auth", "adminPassword", "admin");
        if(CreateUser(admin, password, "admin"))
            LINAS_INFO("已创建默认管理员: %s", admin.c_str());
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

bool CAuthManager::CreateUser(const std::string& name, const std::string& password,
                              const std::string& role) {
    std::string salt = MakeSalt();
    std::string hash = HashPassword(salt, password);
    // 同步派生 NT 哈希（SMB/NTLM 认证；未编译 SMB 接口时为空串）
    const std::string ntHash = NtHashHex(password);
    std::string sql = SqlDialect(m_db.Backend()).ReplacePrefix("users",
        "name,salt,password,role,ntHash") + " VALUES('"
        + Escape(name) + "','" + salt + "','" + hash + "','" + Escape(role) + "','"
        + ntHash + "');";
    return m_db.Execute(sql);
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

std::string CAuthManager::Login(const std::string& name, const std::string& password,
                                int ttlSeconds) {
    if(!Verify(name, password))
        return "";

    User user;
    if(!GetUser(name, user))
        return "";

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
    LINAS_INFO("用户登录: %s", name.c_str());
    return token;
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

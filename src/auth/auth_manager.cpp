#include "auth_manager.h"
#include "module_registry.h"

#include <ctime>
#include <filesystem>
#include <random>

#include "application.h"
#include "config.h"
#include "log.h"
#include "sha1.h"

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

} // namespace

bool CAuthManager::Init(CApplication& app) {
    (void)app;

    std::string dbFile = CConfig::Get("Database", "file", "./data/linas.db");
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path(dbFile).parent_path(), ec);

    if(!m_db.Open(dbFile) || !InitSchema()) {
        LINAS_ERROR("用户数据库初始化失败: %s", dbFile.c_str());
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
    bool ok = m_db.Execute(
        "CREATE TABLE IF NOT EXISTS users ("
        "  id       INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  name     TEXT UNIQUE,"
        "  salt     TEXT,"
        "  password TEXT,"
        "  role     TEXT"
        ");");
    ok = ok && m_db.Execute(
        "CREATE TABLE IF NOT EXISTS sessions ("
        "  token    TEXT PRIMARY KEY,"
        "  userId   INTEGER,"
        "  name     TEXT,"
        "  role     TEXT,"
        "  expireAt INTEGER"
        ");");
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
    std::string sql = "INSERT OR REPLACE INTO users(name,salt,password,role) VALUES('"
        + Escape(name) + "','" + salt + "','" + hash + "','" + Escape(role) + "');";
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
    return HashPassword(salt, password) == expected;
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
    m_db.Execute("INSERT OR REPLACE INTO sessions(token,userId,name,role,expireAt) VALUES('"
                 + token + "'," + std::to_string(session.userId)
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

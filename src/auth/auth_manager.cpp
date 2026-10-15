#include "auth_manager.h"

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
    return m_db.Execute(
        "CREATE TABLE IF NOT EXISTS users ("
        "  id       INTEGER PRIMARY KEY AUTOINCREMENT,"
        "  name     TEXT UNIQUE,"
        "  salt     TEXT,"
        "  password TEXT,"
        "  role     TEXT"
        ");");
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
    std::lock_guard<std::mutex> lock(m_sessionMutex);
    m_sessions[token] = session;
    LINAS_INFO("用户登录: %s", name.c_str());
    return token;
}

bool CAuthManager::Validate(const std::string& token, User& out) {
    if(token.empty())
        return false;

    std::lock_guard<std::mutex> lock(m_sessionMutex);
    auto it = m_sessions.find(token);
    if(it == m_sessions.end())
        return false;
    if(it->second.expireAt < static_cast<int64_t>(std::time(nullptr))) {
        m_sessions.erase(it);
        return false;
    }
    out.id = it->second.userId;
    out.name = it->second.name;
    out.role = it->second.role;
    return true;
}

void CAuthManager::Logout(const std::string& token) {
    std::lock_guard<std::mutex> lock(m_sessionMutex);
    m_sessions.erase(token);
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

} // namespace linas

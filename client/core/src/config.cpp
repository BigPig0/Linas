#include "rdcore/config.h"

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "rdcore/path_util.h"
#include "rdcore/random.h"

namespace lrd {

namespace {

std::string Trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

bool ParseBool(const std::string& v) {
    return v == "1" || v == "true" || v == "TRUE" || v == "True" || v == "yes";
}

std::string GenId() {
    // 官方风格：10 位数字、首位非 0（id 长度要求 [6,253]）
    std::vector<uint8_t> r = RandomBytes(4);
    uint32_t n = 0;
    for (auto b : r) n = (n << 8) | b;
    uint64_t id = 1000000000ull + (n % 9000000000ull);
    return std::to_string(id);
}

} // namespace

std::string ClientConfig::DefaultPath() {
    // 开发/多实例调试：环境变量可覆盖配置路径（不影响用户默认配置）
    if (const char* overridePath = std::getenv("LINAS_CLIENT_CONF");
        overridePath != nullptr && *overridePath != '\0') {
        return overridePath;
    }
#ifdef _WIN32
    const char* base = std::getenv("APPDATA");
    if (base == nullptr || *base == '\0') base = std::getenv("LOCALAPPDATA");
    if (base == nullptr || *base == '\0') return "linas-client.conf";
    const std::string dir = std::string(base) + "\\Linas";
    std::error_code ec;
    std::filesystem::create_directories(FsPath(dir), ec);
    return dir + "\\linas-client.conf";
#else
    const char* home = std::getenv("HOME");
    if (home == nullptr || *home == '\0') return "linas-client.conf";
    const std::string dir = std::string(home) + "/.config/linas";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    return dir + "/linas-client.conf";
#endif
}

bool ClientConfig::LoadOrCreate(const std::string& path) {
    // 首次使用固定路径时，把当前目录里的旧配置迁移过来（保留原有登录/身份信息）
    {
        std::error_code ec;
        if (!std::filesystem::exists(FsPath(path), ec) &&
            std::filesystem::exists(FsPath("linas-client.conf"), ec)) {
            std::filesystem::copy_file(FsPath("linas-client.conf"), FsPath(path),
                                       std::filesystem::copy_options::overwrite_existing, ec);
        }
    }
    std::ifstream in(path);
    if (in.is_open()) {
        std::string line;
        while (std::getline(in, line)) {
            const size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            const std::string k = Trim(line.substr(0, eq));
            const std::string v = Trim(line.substr(eq + 1));
            if (k == "server_url") serverUrl = v;
            else if (k == "server_host") serverHost = v;
            else if (k == "server_port") serverPort = static_cast<uint16_t>(std::stoi(v));
            else if (k == "id") id = v;
            else if (k == "uuid") uuid = FromHex(v);
            else if (k == "pk") pk = FromHex(v);
            else if (k == "token") token = v;
            else if (k == "username") username = v;
            else if (k == "role") role = v;
            else if (k == "password") password = v;
            else if (k == "server_history") serverHistory.push_back(v);
            else if (k == "user_history") userHistory.push_back(v);
            else if (k == "remember_password") rememberPassword = ParseBool(v);
            else if (k == "nav_collapsed") navCollapsed = ParseBool(v);
            else if (k == "auto_login") autoLogin = ParseBool(v);
        }
    }

    bool dirty = false;
    if (id.empty() || id.size() < 6) {
        id = GenId();
        dirty = true;
    }
    if (uuid.size() != 16) {
        uuid = RandomBytes(16);
        dirty = true;
    }
    if (pk.size() != 32) {
        pk = RandomBytes(32);   // M0 占位；M1 换 Ed25519 真实密钥对
        dirty = true;
    }
    if (dirty || !in.is_open()) {
        if (!Save(path)) return false;
    }
    return true;
}

bool ClientConfig::Save(const std::string& path) const {
    std::ofstream out(path);
    if (!out.is_open()) return false;
    out << "server_url = " << serverUrl << "\n"
        << "server_host = " << serverHost << "\n"
        << "server_port = " << serverPort << "\n"
        << "id = " << id << "\n"
        << "uuid = " << ToHex(uuid) << "\n"
        << "pk = " << ToHex(pk) << "\n"
        << "token = " << token << "\n"
        << "username = " << username << "\n"
        << "role = " << role << "\n"
        << "password = " << password << "\n";
    for (const auto& s : serverHistory) out << "server_history = " << s << "\n";
    for (const auto& u : userHistory) out << "user_history = " << u << "\n";
    out << "remember_password = " << (rememberPassword ? "true" : "false") << "\n"
        << "auto_login = " << (autoLogin ? "true" : "false") << "\n"
        << "nav_collapsed = " << (navCollapsed ? "true" : "false") << "\n";
    return out.good();
}

} // namespace lrd

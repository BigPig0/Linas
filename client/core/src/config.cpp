#include "rdcore/config.h"

#include <cstdio>
#include <ctime>
#include <fstream>
#include <sstream>

#include "rdcore/random.h"

namespace lrd {

namespace {

std::string Trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return {};
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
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

bool ClientConfig::LoadOrCreate(const std::string& path) {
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
        << "role = " << role << "\n";
    return out.good();
}

} // namespace lrd

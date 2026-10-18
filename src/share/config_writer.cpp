#include "config_writer.h"

#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <system_error>

#include "share.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

/** 去掉首尾空白 */
std::string Trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while(b < e && std::isspace(static_cast<unsigned char>(s[b]))) b++;
    while(e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) e--;
    return s.substr(b, e - b);
}

/** 逗号分隔列表 → 字符串（保持输入顺序，去空白） */
std::string JoinList(const std::vector<std::string>& items) {
    std::string out;
    for(const auto& item : items) {
        const std::string v = Trim(item);
        if(v.empty())
            continue;
        if(!out.empty())
            out.push_back(',');
        out += v;
    }
    return out;
}

bool WriteAll(const std::string& path, const std::string& content, std::string& error) {
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if(!out.is_open()) {
            error = "无法写入临时文件: " + tmp;
            return false;
        }
        out << content;
        if(!out.good()) {
            error = "写入失败: " + tmp;
            return false;
        }
    }
    std::error_code ec;
    fs::rename(tmp, path, ec);
    if(ec) {
        error = "替换配置文件失败: " + ec.message();
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

} // namespace

bool CConfigWriter::WriteShares(const std::string& file, const std::vector<ShareDef>& shares,
                                std::string& error) {
    error.clear();
    if(file.empty()) {
        error = "未指定配置文件";
        return false;
    }
    std::ifstream in(file);
    if(!in.is_open()) {
        error = "无法读取配置文件: " + file;
        return false;
    }

    std::vector<std::string> lines;
    std::string line;
    while(std::getline(in, line))
        lines.push_back(line);
    in.close();

    // 1) 保留除 [Share.<name>] 之外的所有行；同时记录 [Share] 段内 shares= 的位置
    std::vector<std::string> kept;
    bool inShareRoot = false;
    bool sharesLineUpdated = false;
    const std::string sharesValue = JoinList([&shares] {
        std::vector<std::string> names;
        for(const auto& s : shares)
            names.push_back(s.name);
        return names;
    }());

    for(const auto& raw : lines) {
        const std::string trimmed = Trim(raw);
        if(!trimmed.empty() && trimmed[0] == '[') {
            // section 头：判断是否 [Share.<name>]（丢弃）或 [Share]（保留并进入）
            const std::string name = trimmed.substr(1, trimmed.find(']') == std::string::npos
                                                     ? std::string::npos
                                                     : trimmed.find(']') - 1);
            inShareRoot = (name == "Share");
            if(name.rfind("Share.", 0) == 0)
                continue;                       // 丢弃既有共享段（稍后重写）
            kept.push_back(raw);
            continue;
        }
        if(inShareRoot) {
            const size_t eq = trimmed.find('=');
            if(eq != std::string::npos && Trim(trimmed.substr(0, eq)) == "shares") {
                kept.push_back("shares=" + sharesValue);
                sharesLineUpdated = true;
                continue;
            }
        }
        kept.push_back(raw);
    }

    // 2) 若 [Share] 段原本没有 shares=，在 [Share] 段头之后插入
    if(!sharesLineUpdated) {
        std::vector<std::string> withShares;
        bool inserted = false;
        for(const auto& l : kept) {
            withShares.push_back(l);
            if(!inserted && Trim(l) == "[Share]") {
                withShares.push_back("shares=" + sharesValue);
                inserted = true;
            }
        }
        if(!inserted) {                          // 连 [Share] 段都没有：追加
            withShares.push_back("");
            withShares.push_back("[Share]");
            withShares.push_back("shares=" + sharesValue);
        }
        kept.swap(withShares);
    }

    // 3) 追加新的共享段
    std::ostringstream out;
    for(const auto& l : kept)
        out << l << "\n";
    for(const auto& s : shares) {
        out << "\n[Share." << s.name << "]\n";
        out << "path=" << s.path << "\n";
        out << "writable=" << (s.writable ? "true" : "false") << "\n";
        out << "roles=" << JoinList(s.roles) << "\n";
        if(!s.users.empty())
            out << "users=" << JoinList(s.users) << "\n";
        if(!s.services.empty())
            out << "services=" << JoinList(s.services) << "\n";
        out << "smbEncrypt=" << (s.smbEncrypt ? "true" : "false") << "\n";
    }

    return WriteAll(file, out.str(), error);
}

} // namespace linas

#include "share.h"

#include <cctype>
#include <filesystem>
#include <string>
#include <vector>

#include "config.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

std::vector<std::string> SplitList(const std::string& text) {
    std::vector<std::string> out;
    std::string cur;
    for(char c : text) {
        if(c == ',') {
            if(!cur.empty())
                out.push_back(cur);
            cur.clear();
        } else if(!std::isspace(static_cast<unsigned char>(c))) {
            cur.push_back(c);
        }
    }
    if(!cur.empty())
        out.push_back(cur);
    return out;
}

bool SameName(const std::string& a, const std::string& b) {
    if(a.size() != b.size())
        return false;
    for(size_t i = 0; i < a.size(); ++i) {
        if(std::tolower(static_cast<unsigned char>(a[i]))
           != std::tolower(static_cast<unsigned char>(b[i])))
            return false;
    }
    return true;
}

} // namespace

std::vector<ShareDef> ParseSharesFromConfig() {
    std::vector<ShareDef> shares;
    for(const auto& name : SplitList(CConfig::Get("Share", "shares", ""))) {
        ShareDef share;
        share.name = name;
        share.path = CConfig::Get("Share." + name, "path", "");
        if(share.path.empty())
            continue;
        share.writable = CConfig::GetBool("Share." + name, "writable", true);
        share.roles = SplitList(CConfig::Get("Share." + name, "roles", ""));
        share.users = SplitList(CConfig::Get("Share." + name, "users", ""));
        for(auto& svc : SplitList(CConfig::Get("Share." + name, "services", ""))) {
            for(char& c : svc)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            share.services.push_back(svc);
        }
        share.smbEncrypt = CConfig::GetBool("Share." + name, "smbEncrypt", false);
        shares.push_back(std::move(share));
    }
    return shares;
}

bool ValidateShareChange(const std::vector<ShareDef>& current, const ShareDef& candidate,
                         bool isNew, std::string& error) {
    error.clear();
    if(candidate.name.empty() || candidate.name.size() > 32) {
        error = "共享名需 1-32 个字符";
        return false;
    }
    for(char c : candidate.name) {
        // 允许 '$'：SMB 约定用后缀 '$' 表示隐藏共享（IPC$ 仍单独拒绝）
        const bool ok = std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-'
                        || c == '.' || c == '$';
        if(!ok) {
            error = "共享名只允许字母/数字/下划线/中划线/点/\$";
            return false;
        }
    }
    if(candidate.name == "IPC$") {
        error = "IPC$ 为系统保留名";
        return false;
    }
    if(candidate.path.empty()) {
        error = "共享路径不能为空";
        return false;
    }
    std::error_code ec;
    const fs::path path = fs::path(candidate.path);
    if(path.lexically_normal() == fs::path("/")) {
        error = "不允许把文件系统根目录作为共享";
        return false;
    }
    if(fs::exists(path, ec) && !fs::is_directory(path, ec)) {
        error = "共享路径已存在且不是目录";
        return false;
    }
    bool exists = false;
    for(const auto& other : current) {
        if(SameName(other.name, candidate.name)) {
            exists = true;
            continue;                       // 与自身比较：跳过目录重复检查
        }
        std::error_code aEc, bEc;
        const fs::path a = fs::weakly_canonical(fs::path(other.path), aEc);
        const fs::path b = fs::weakly_canonical(path, bEc);
        if(!aEc && !bEc && a == b) {
            error = "已有共享使用同一目录: " + other.name;
            return false;
        }
    }
    if(isNew && exists) {
        error = "同名共享已存在";
        return false;
    }
    if(!isNew && !exists) {
        error = "共享不存在";
        return false;
    }
    return true;
}

} // namespace linas

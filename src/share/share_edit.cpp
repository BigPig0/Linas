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

bool IsValidProtocol(const std::string& protocol) {
    return protocol == "ftp" || protocol == "smb" || protocol == "sftp" || protocol == "webdav";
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
        share.protocol = CConfig::Get("Share." + name, "protocol", "");
        for(char& c : share.protocol)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if(!IsValidProtocol(share.protocol))
            continue;                       // 旧式多协议段不再加载
        share.readUsers = SplitList(CConfig::Get("Share." + name, "readUsers", ""));
        share.writeUsers = SplitList(CConfig::Get("Share." + name, "writeUsers", ""));
        share.readGroups = SplitList(CConfig::Get("Share." + name, "readGroups", ""));
        share.writeGroups = SplitList(CConfig::Get("Share." + name, "writeGroups", ""));
        share.smbEncrypt = share.protocol == "smb"
                           && CConfig::GetBool("Share." + name, "smbEncrypt", false);
        // 兼容 Samba 的 public=yes（guest ok）：两种写法都接受
        share.guestOk = CConfig::GetBool("Share." + name, "guestOk",
                                         CConfig::GetBool("Share." + name, "public", false));
        share.guestWrite = CConfig::GetBool("Share." + name, "guestWrite", false);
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
    if(!IsValidProtocol(candidate.protocol)) {
        error = "共享协议必须是 ftp/smb/sftp/webdav 之一";
        return false;
    }
    if(candidate.smbEncrypt && candidate.protocol != "smb") {
        error = "只有 SMB 共享可以要求加密";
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
        if(other.protocol != candidate.protocol)
            continue;                       // 同一目录可用不同协议分别共享
        std::error_code aEc, bEc;
        const fs::path a = fs::weakly_canonical(fs::path(other.path), aEc);
        const fs::path b = fs::weakly_canonical(path, bEc);
        if(!aEc && !bEc && a == b) {
            error = "已有共享使用同一目录: " + other.name;
            return false;
        }
    }
    if(isNew && exists) {
        error = "共享名在所有协议中唯一（SMB/WebDAV 也不能同名）；"
                "同一目录请用不同名称分别共享，例如 media-smb / media-webdav";
        return false;
    }
    if(!isNew && !exists) {
        error = "共享不存在";
        return false;
    }
    return true;
}

} // namespace linas

#include "destination.h"

#include <cctype>
#include <sstream>

#include "share_path.h"     // IsPathWithinRoot / IsSameOrChildPath

namespace fs = std::filesystem;

namespace linas {

namespace {

std::string ToLower(std::string text) {
    for(char& c : text)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

std::string Trim(const std::string& text) {
    const size_t begin = text.find_first_not_of(" \t\r\n");
    if(begin == std::string::npos)
        return std::string();
    const size_t end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

/** 按 UTF-8 边界截断（不产生半个多字节字符）。 */
std::string TruncateUtf8(const std::string& text, size_t maxBytes) {
    if(text.size() <= maxBytes)
        return text;
    size_t cut = maxBytes;
    while(cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80)
        --cut;
    return text.substr(0, cut);
}

bool IsReservedDeviceName(const std::string& name) {
    std::string stem = name;
    const size_t dot = stem.find('.');
    if(dot != std::string::npos)
        stem = stem.substr(0, dot);
    stem = ToLower(stem);
    static const char* kReserved[] = {"con", "prn", "aux", "nul",
                                      "com1", "com2", "com3", "com4", "com5",
                                      "com6", "com7", "com8", "com9",
                                      "lpt1", "lpt2", "lpt3", "lpt4", "lpt5",
                                      "lpt6", "lpt7", "lpt8", "lpt9"};
    for(const char* item : kReserved) {
        if(stem == item)
            return true;
    }
    return false;
}

bool StartsWithNoCase(const std::string& text, const std::string& prefix) {
    if(text.size() < prefix.size())
        return false;
    return ToLower(text.substr(0, prefix.size())) == prefix;
}

} // namespace

std::vector<std::string> ParseRootWhitelist(const std::string& text) {
    std::vector<std::string> out;
    std::stringstream ss(text);
    std::string item;
    while(std::getline(ss, item, ',')) {
        const std::string key = Trim(item);
        if(key.empty())
            continue;
        bool duplicate = false;
        for(const auto& existing : out) {
            if(ToLower(existing) == ToLower(key)) {
                duplicate = true;
                break;
            }
        }
        if(!duplicate)
            out.push_back(key);
    }
    return out;
}

bool IsSafeUserName(const std::string& name) {
    if(name.empty() || name == "." || name == "..")
        return false;
    for(char c : name) {
        const auto uc = static_cast<unsigned char>(c);
        const bool ok = (uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z')
                        || (uc >= '0' && uc <= '9') || c == '_' || c == '-' || c == '.';
        if(!ok)
            return false;
    }
    return true;
}

bool IsInternalRelPath(const std::string& relPath) {
    std::stringstream ss(relPath);
    std::string seg;
    while(std::getline(ss, seg, '/')) {
        if(seg.empty() || seg == ".")
            continue;
        if(seg == ".users")
            return true;
        if(seg.rfind(".linas-", 0) == 0)
            return true;
    }
    return false;
}

std::vector<DownloadRoot> BuildRoots(const std::string& filesRoot,
                                     const std::string& username,
                                     const std::vector<std::string>& whitelist,
                                     const std::vector<ShareRoot>& shares,
                                     const std::vector<MountRoot>& mounts) {
    std::vector<DownloadRoot> out;
    // 白名单可能同时写 mount:* 和 mount:2，去重避免下拉出现重复项
    auto pushRoot = [&out](DownloadRoot root) {
        for(const auto& existing : out) {
            if(existing.key == root.key)
                return;
        }
        out.push_back(std::move(root));
    };
    auto addMount = [&pushRoot](const MountRoot& mount) {
        if(mount.path.empty())
            return;                         // 目录无效
        // 只读本地文件夹也列出（writable=false），前端置灰并提示；
        // 新建任务时仍由 writable 检查拒绝。
        DownloadRoot root;
        root.key = "mount:" + std::to_string(mount.id);
        root.label = mount.name.empty() ? root.key : mount.name;
        root.path = mount.path;
        root.writable = mount.writable;
        pushRoot(std::move(root));
    };
    for(const auto& key : whitelist) {
        if(ToLower(key) == "@private") {
            if(!IsSafeUserName(username))
                continue;
            DownloadRoot root;
            root.key = "@private";
            root.label = "我的网盘";
            root.path = (fs::path(filesRoot) / ".users" / username).string();
            root.writable = true;       // 网盘恒可写
            pushRoot(std::move(root));
        } else if(ToLower(key) == "mount:*") {
            for(const auto& mount : mounts)
                addMount(mount);
        } else if(StartsWithNoCase(key, "mount:")) {
            const std::string idText = Trim(key.substr(6));
            if(idText.empty() || idText == "*")
                continue;
            for(const auto& mount : mounts) {
                if(std::to_string(mount.id) != idText)
                    continue;
                addMount(mount);
                break;
            }
        } else if(StartsWithNoCase(key, "share:")) {
            ShareRoot match;
            bool found = false;
            const std::string name = Trim(key.substr(6));
            for(const auto& share : shares) {
                if(share.name == name) {
                    match = share;
                    found = true;
                    break;
                }
            }
            if(!found || name.empty())
                continue;
            DownloadRoot root;
            root.key = "share:" + name;
            root.label = name;
            root.path = match.path;
            root.writable = match.writable;
            pushRoot(std::move(root));
        }
        // 其它取值（拼写错误/未登记）一律忽略，白名单只认上述几类。
    }
    return out;
}

bool ResolveRelative(const DownloadRoot& root, const std::string& relPath,
                     fs::path& target, std::string& error) {
    error.clear();
    if(root.path.empty()) {
        error = "目标位置不可用";
        return false;
    }
    if(!root.writable) {
        error = "目标位置不可写";
        return false;
    }
    if(relPath.find('\0') != std::string::npos
       || relPath.find('\\') != std::string::npos) {
        error = "路径包含非法字符";
        return false;
    }

    std::string rel = relPath;
    while(!rel.empty() && rel.front() == '/')
        rel.erase(rel.begin());
    if(IsInternalRelPath(rel)) {
        error = "不能写入内部目录";
        return false;
    }

    const fs::path relFs(rel);
    if(relFs.is_absolute() || relFs.has_root_name() || relFs.has_root_directory()) {
        error = "路径必须是相对路径";
        return false;
    }
    const fs::path normalized = relFs.lexically_normal();
    if(normalized.is_absolute() || normalized.has_root_name()) {
        error = "路径必须是相对路径";
        return false;
    }
    for(const auto& part : normalized) {
        if(part == "..") {
            error = "路径不能越出目标位置";
            return false;
        }
    }

    fs::path out(root.path);
    if(!normalized.empty() && normalized != ".")
        out /= normalized;
    if(!IsPathWithinRoot(root.path, out)) {
        error = "路径越出目标位置";
        return false;
    }
    target = out;
    return true;
}

fs::path StagingDir(const std::string& rootPath, int64_t taskId) {
    return fs::path(rootPath) / ".linas-downloads" / std::to_string(taskId);
}

std::string SanitizeName(const std::string& name, int64_t taskId) {
    std::string out;
    out.reserve(name.size());
    for(const char raw : name) {
        const auto c = static_cast<unsigned char>(raw);
        if(c < 0x20 || c == 0x7F)
            continue;                               // 控制字符直接丢弃
        switch(raw) {
            case '/': case '\\': case ':': case '*': case '?':
            case '"': case '<': case '>': case '|':
                out.push_back('_');
                break;
            default:
                out.push_back(raw);
                break;
        }
    }

    auto trimEdges = [](std::string& text) {
        size_t begin = text.find_first_not_of(" .");
        if(begin == std::string::npos) {
            text.clear();
            return;
        }
        size_t end = text.find_last_not_of(" .");
        text = text.substr(begin, end - begin + 1);
    };
    trimEdges(out);
    out = TruncateUtf8(out, 200);
    trimEdges(out);

    if(out.empty() || out == "." || out == "..")
        return "download-" + std::to_string(taskId > 0 ? taskId : 0);
    if(IsReservedDeviceName(out))
        out.insert(out.begin(), '_');
    return out;
}

fs::path UniqueTarget(const fs::path& desired) {
    std::error_code ec;
    if(!fs::exists(desired, ec))
        return desired;

    const fs::path parent = desired.parent_path();
    std::string stem = desired.stem().string();
    std::string ext = desired.extension().string();
    if(stem.empty()) {                    // ".hidden" / 无主名
        stem = desired.filename().string();
        ext.clear();
    }
    for(int i = 2; i < 10000; ++i) {
        const std::string candidate = stem + " (" + std::to_string(i) + ")" + ext;
        const fs::path path = parent / candidate;
        ec.clear();
        if(!fs::exists(path, ec))
            return path;
    }
    return desired;
}

} // namespace linas

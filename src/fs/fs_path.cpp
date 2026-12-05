#include "fs_path.h"

#include <cctype>
#include <sstream>

#include "sha1.h"

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace fs = std::filesystem;

namespace linas {

namespace {

bool StartsWith(const std::string& text, const char* prefix) {
    const size_t len = std::char_traits<char>::length(prefix);
    return text.size() >= len && text.compare(0, len, prefix) == 0;
}

bool IsControlChar(char c) {
    const auto uc = static_cast<unsigned char>(c);
    return uc < 0x20 || uc == 0x7F;
}

bool IsSafeShareName(const std::string& name) {
    if(name.empty() || name.size() > 32 || name == "." || name == ".." || name == "IPC$")
        return false;
    for(char c : name) {
        const bool ok = std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-'
                        || c == '.' || c == '$';
        if(!ok)
            return false;
    }
    return true;
}

} // namespace

std::string CFsPath::Trim(const std::string& text) {
    const size_t begin = text.find_first_not_of(" \t\r\n");
    if(begin == std::string::npos)
        return std::string();
    const size_t end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

bool CFsPath::IsValidOwner(const std::string& owner) {
    if(owner.empty() || owner.size() > 128 || owner == "." || owner == "..")
        return false;
    for(char c : owner) {
        const bool ok = std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-'
                        || c == '.';
        if(!ok)
            return false;
    }
    return true;
}

bool CFsPath::ParseRoot(const std::string& text, std::string& rootKey,
                        std::string& owner, std::string& error) {
    error.clear();
    rootKey.clear();
    owner.clear();

    const std::string trimmed = Trim(text);
    if(trimmed.empty()) {
        error = "根键不能为空";
        return false;
    }

    if(trimmed == "@private") {
        rootKey = "@private";
        return true;                        // owner 由调用方按当前用户补齐
    }

    if(StartsWith(trimmed, "mount:")) {
        const std::string id = trimmed.substr(6);
        if(id.empty() || id.find_first_not_of("0123456789") != std::string::npos) {
            error = "本地文件夹根键非法（应为 mount:<数字 id>）";
            return false;
        }
        rootKey = "mount:" + id;
        return true;
    }

    if(StartsWith(trimmed, "share:")) {
        const std::string name = trimmed.substr(6);
        if(!IsSafeShareName(name)) {
            error = "共享根名非法（只允许字母/数字/下划线/中划线/点/$，1-32 字符）";
            return false;
        }
        rootKey = "share:" + name;
        return true;
    }

    error = "未知根键（应为 @private、share:<名称> 或 mount:<id>）";
    return false;
}

bool CFsPath::NormalizeRel(const std::string& input, std::string& out, std::string& error) {
    error.clear();
    out.clear();

    if(input.size() > kMaxRelBytes * 2) {   // 先挡明显异常输入，避免无谓遍历
        error = "路径过长";
        return false;
    }

    std::vector<std::string> parts;
    size_t begin = 0;
    while(begin <= input.size()) {
        const size_t slash = input.find('/', begin);
        const size_t end = (slash == std::string::npos) ? input.size() : slash;
        const std::string seg = input.substr(begin, end - begin);

        if(seg.empty() || seg == ".") {
            // 跳过空分量与当前目录
        } else if(seg == "..") {
            if(parts.empty()) {
                error = "路径越界（.. 超出根目录）";
                return false;
            }
            parts.pop_back();
        } else {
            if(seg.size() > kMaxNameBytes) {
                error = "文件名过长（超过 255 字节）";
                return false;
            }
            for(char c : seg) {
                if(c == '\\') {
                    error = "路径不允许反斜杠";
                    return false;
                }
                if(c == '\0' || IsControlChar(c)) {
                    error = "路径包含非法字符";
                    return false;
                }
            }
            parts.push_back(seg);
        }

        if(slash == std::string::npos)
            break;
        begin = slash + 1;
    }

    std::string joined;
    for(size_t i = 0; i < parts.size(); ++i) {
        if(i > 0)
            joined.push_back('/');
        joined += parts[i];
    }

    if(joined.size() > kMaxRelBytes) {
        error = "路径过长";
        return false;
    }

    out = std::move(joined);
    return true;
}

bool CFsPath::Join(const std::string& rootAbs, const std::string& rel,
                   std::filesystem::path& out, std::string& error) {
    error.clear();
    if(rootAbs.empty()) {
        error = "根目录为空";
        return false;
    }

    std::string normalized;
    if(!NormalizeRel(rel, normalized, error))
        return false;

    const fs::path root = fs::path(rootAbs).lexically_normal();
    fs::path target = root;
    if(!normalized.empty())
        target /= fs::path(normalized);
    target = target.lexically_normal();

    if(!IsSameOrChildPath(root, target)) {
        error = "路径越界";
        return false;
    }

    out = std::move(target);
    return true;
}

bool CFsPath::IsInternalName(const std::string& name) {
    if(name.empty())
        return false;
    return name == ".users" || StartsWith(name, ".linas-");
}

bool CFsPath::IsInternal(const std::string& rel) {
    for(const auto& seg : Split(rel)) {
        if(IsInternalName(seg))
            return true;
    }
    return false;
}

std::string CFsPath::PathHash(const std::string& root, const std::string& owner,
                              const std::string& rel) {
    // 用分隔符避免 ("ab","c") 与 ("a","bc") 之类的拼接歧义
    const std::string material = root + "|" + owner + "|" + rel;
    return crypto::SHA1::ComputeHex(reinterpret_cast<const uint8_t*>(material.data()),
                                    material.size());
}

std::vector<std::string> CFsPath::Split(const std::string& rel) {
    std::vector<std::string> parts;
    std::stringstream ss(rel);
    std::string seg;
    while(std::getline(ss, seg, '/')) {
        if(!seg.empty())
            parts.push_back(seg);
    }
    return parts;
}

std::string CFsPath::ParentOf(const std::string& rel) {
    const size_t slash = rel.rfind('/');
    if(slash == std::string::npos)
        return std::string();
    return rel.substr(0, slash);
}

std::string CFsPath::NameOf(const std::string& rel) {
    const size_t slash = rel.rfind('/');
    if(slash == std::string::npos)
        return rel;
    return rel.substr(slash + 1);
}

bool CFsPath::IsSameOrChildPath(const std::filesystem::path& parent,
                                const std::filesystem::path& child) {
    auto ip = parent.begin();
    auto ic = child.begin();
    for(; ip != parent.end(); ++ip, ++ic) {
        if(ic == child.end() || *ip != *ic)
            return false;
    }
    return true;
}

bool CFsPath::IsPathWithinRoot(const std::string& rootAbs,
                               const std::filesystem::path& path) {
    std::error_code ec;
    const fs::path root = fs::weakly_canonical(fs::path(rootAbs), ec);
    if(ec || root.empty())
        return false;
    ec.clear();
    const fs::path target = fs::weakly_canonical(path, ec);
    if(ec)
        return false;
    return IsSameOrChildPath(root.lexically_normal(), target.lexically_normal());
}

bool CFsPath::IsSafeWritePath(const std::string& rootAbs,
                              const std::filesystem::path& path) {
    std::error_code ec;
    if(fs::is_symlink(path, ec))
        return false;
    return IsPathWithinRoot(rootAbs, path.parent_path());
}

std::string CFsPath::InodeOf(const std::filesystem::path& path) {
#ifdef _WIN32
    (void)path;
    return std::string();
#else
    struct stat st;
    if(::stat(path.c_str(), &st) != 0)
        return std::string();
    return std::to_string(static_cast<unsigned long long>(st.st_dev)) + ":"
           + std::to_string(static_cast<unsigned long long>(st.st_ino));
#endif
}

} // namespace linas

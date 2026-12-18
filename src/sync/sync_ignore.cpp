#include "sync_ignore.h"

#include <cctype>
#include <cstring>

#include <cJSON.h>

namespace linas {

namespace {

/** 内置忽略：Office 锁文件与系统元数据（.linas-* 内部目录由路径校验另拒）。 */
bool BuiltinIgnored(const std::string& relPath) {
    const size_t slash = relPath.rfind('/');
    const std::string name =
        slash == std::string::npos ? relPath : relPath.substr(slash + 1);
    if(name == ".DS_Store" || name == "Thumbs.db")
        return true;
    return name.size() >= 2 && name[0] == '~' && name[1] == '$';
}

/** glob → 全锚定正则：`**`→`.*`、`*`→`[^/]*`、`?`→`[^/]`、`[...]` 字符类。 */
std::string GlobToRegex(const std::string& glob) {
    std::string out = "^";
    for(size_t i = 0; i < glob.size(); ++i) {
        const char c = glob[i];
        if(c == '*') {
            bool doubleStar = false;
            while(i + 1 < glob.size() && glob[i + 1] == '*') {
                ++i;
                doubleStar = true;
            }
            out += doubleStar ? ".*" : "[^/]*";
            continue;
        }
        if(c == '?') {
            out += "[^/]";
            continue;
        }
        if(c == '[') {
            // 字符类：`[!abc]` → `[^abc]`；未闭合按字面量处理
            size_t j = i + 1;
            bool negated = false;
            if(j < glob.size() && (glob[j] == '!' || glob[j] == '^')) {
                negated = true;
                ++j;
            }
            std::string body;
            bool closed = false;
            while(j < glob.size()) {
                if(glob[j] == ']' && j > i + 1) {
                    closed = true;
                    break;
                }
                if(glob[j] == '\\' || glob[j] == '[')
                    body += '\\';
                body += glob[j];
                ++j;
            }
            if(!closed) {
                out += "\\[";
                continue;
            }
            out += "[" + std::string(negated ? "^" : "") + body + "]";
            i = j;
            continue;
        }
        if(std::strchr(".+(){}|^$", c) != nullptr)
            out += '\\';
        out += c;
    }
    return out + "$";
}

std::string ToLower(const std::string& s) {
    std::string out = s;
    for(char& c : out)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

} // namespace

void CSyncIgnore::Parse(const std::string& text) {
    m_lines.clear();
    m_rules.clear();

    size_t pos = 0;
    while(pos <= text.size()) {
        const size_t nl = text.find('\n', pos);
        std::string line = nl == std::string::npos ? text.substr(pos)
                                                   : text.substr(pos, nl - pos);
        pos = nl == std::string::npos ? text.size() + 1 : nl + 1;
        if(!line.empty() && line.back() == '\r')
            line.pop_back();
        while(!line.empty() && (line.front() == ' ' || line.front() == '\t'))
            line.erase(line.begin());
        while(!line.empty() && (line.back() == ' ' || line.back() == '\t'))
            line.pop_back();
        if(line.empty() || line.rfind("//", 0) == 0)
            continue;

        SyncIgnoreLine info;
        info.line = line;
        std::string pattern = line;

        // 前缀：任意顺序，各自最多一次（对齐 parseLine）
        bool seenNeg = false;
        bool seenD = false;
        bool seenI = false;
        while(true) {
            if(pattern[0] == '!' && !seenNeg && pattern.size() > 1) {
                seenNeg = true;
                info.negated = true;
                pattern = pattern.substr(1);
            } else if(pattern.rfind("(?d)", 0) == 0 && !seenD) {
                seenD = true;
                info.deletable = true;
                pattern = pattern.substr(4);
            } else if(pattern.rfind("(?i)", 0) == 0 && !seenI) {
                seenI = true;
                info.foldCase = true;
                pattern = pattern.substr(4);
            } else {
                break;
            }
        }
        if(pattern.empty()) {
            info.error = "missing pattern";
            m_lines.push_back(std::move(info));
            continue;
        }
        if(info.foldCase)
            pattern = ToLower(pattern);

        // 展开：/ 开头仅锚定根；**/ 前缀与其余形式补 **/ 前缀各一条
        std::vector<std::string> globs;
        if(pattern[0] == '/') {
            globs.push_back(pattern.substr(1));
        } else if(pattern.rfind("**/", 0) == 0) {
            globs.push_back(pattern);
            if(pattern.size() > 3)
                globs.push_back(pattern.substr(3));
        } else {
            globs.push_back(pattern);
            globs.push_back("**/" + pattern);
        }

        Rule rule;
        rule.negated = info.negated;
        rule.deletable = info.deletable;
        bool ok = true;
        for(const auto& glob : globs) {
            std::regex::flag_type flags = std::regex::extended;
            if(info.foldCase)
                flags |= std::regex::icase;
            try {
                rule.res.emplace_back(GlobToRegex(glob), flags);
            } catch(const std::regex_error&) {
                info.error = "invalid pattern";
                ok = false;
                break;
            }
        }
        info.ok = ok;
        if(ok)
            m_rules.push_back(std::move(rule));
        m_lines.push_back(std::move(info));
    }
}

int CSyncIgnore::Match(const std::string& relPath) const {
    if(BuiltinIgnored(relPath))
        return 1;
    // 祖先目录命中忽略 → 子树整体忽略（对齐 Syncthing 跳过目录扫描）
    size_t pos = relPath.find('/');
    while(pos != std::string::npos) {
        if(MatchRules(relPath.substr(0, pos)) == 1)
            return 1;
        pos = relPath.find('/', pos + 1);
    }
    return MatchRules(relPath);
}

int CSyncIgnore::MatchRules(const std::string& relPath) const {
    for(const auto& rule : m_rules) {
        for(const auto& re : rule.res) {
            if(std::regex_match(relPath, re))
                return rule.negated ? -1 : 1;
        }
    }
    return 0;
}

std::string CSyncIgnore::ColumnToText(const std::string& column) {
    size_t begin = column.find_first_not_of(" \t\r\n");
    if(begin == std::string::npos)
        return "";
    if(column[begin] != '[')
        return column;                       // 已是按行文本
    cJSON* array = cJSON_Parse(column.c_str());
    if(array == nullptr)
        return "";
    std::string out;
    for(cJSON* item = array->child; item != nullptr; item = item->next) {
        if(item->type != cJSON_String || item->valuestring == nullptr)
            continue;
        if(!out.empty())
            out += '\n';
        out += item->valuestring;
    }
    cJSON_Delete(array);
    return out;
}

} // namespace linas

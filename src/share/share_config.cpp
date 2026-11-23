#include "share_config.h"

#include <cctype>
#include <fstream>

#include "config_writer.h"
#include "share.h"

namespace linas {

namespace {

std::string Trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while(b < e && std::isspace(static_cast<unsigned char>(s[b]))) b++;
    while(e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) e--;
    return s.substr(b, e - b);
}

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

std::string SectionName(const std::string& line) {
    const std::string trimmed = Trim(line);
    if(trimmed.size() < 2 || trimmed.front() != '[')
        return std::string();
    const size_t close = trimmed.find(']');
    if(close == std::string::npos)
        return std::string();
    return trimmed.substr(1, close - 1);
}

} // namespace

bool WriteSharesToConfig(const std::string& file, const std::vector<ShareDef>& shares,
                         std::string& error) {
    error.clear();
    if(file.empty()) {
        error = "未指定配置文件";
        return false;
    }

    std::vector<std::string> out;
    {
        std::ifstream in(file);
        if(!in.is_open()) {
            error = "无法读取配置文件: " + file;
            return false;
        }
        std::string line;
        bool inShareRoot = false;
        bool inDroppedShare = false;
        bool shareRootSeen = false;
        bool sharesLineWritten = false;
        std::vector<std::string> names;
        for(const auto& s : shares)
            names.push_back(s.name);
        const std::string sharesValue = JoinList(names);

        while(std::getline(in, line)) {
            const std::string section = SectionName(line);
            if(!section.empty()) {
                // 共享子段（[Share.<name>]）整体重写：段头与段体全部丢弃
                inDroppedShare = (section.rfind("Share.", 0) == 0);
                if(inDroppedShare)
                    continue;
                inShareRoot = (section == "Share");
                if(inShareRoot) {
                    shareRootSeen = true;
                    out.push_back(line);
                    out.push_back("shares=" + sharesValue);   // 段首统一写入
                    sharesLineWritten = true;
                    continue;
                }
                out.push_back(line);
                continue;
            }
            if(inDroppedShare)
                continue;                            // 丢弃共享子段体
            if(inShareRoot) {
                const std::string trimmed = Trim(line);
                if(trimmed.rfind("shares", 0) == 0 && trimmed.find('=') != std::string::npos)
                    continue;                        // 丢弃旧 shares= 行（上面已写新的）
            }
            out.push_back(line);
        }
        if(!shareRootSeen) {
            out.push_back("");
            out.push_back("[Share]");
            out.push_back("shares=" + sharesValue);
        }
    }

    for(const auto& s : shares) {
        out.push_back("");
        out.push_back("[Share." + s.name + "]");
        out.push_back("path=" + s.path);
        out.push_back("protocol=" + s.protocol);
        out.push_back("readUsers=" + JoinList(s.readUsers));
        out.push_back("writeUsers=" + JoinList(s.writeUsers));
        out.push_back("readGroups=" + JoinList(s.readGroups));
        out.push_back("writeGroups=" + JoinList(s.writeGroups));
        if(s.protocol == "smb")
            out.push_back(std::string("smbEncrypt=") + (s.smbEncrypt ? "true" : "false"));
        out.push_back(std::string("guestOk=") + (s.guestOk ? "true" : "false"));
        out.push_back(std::string("guestWrite=") + (s.guestWrite ? "true" : "false"));
    }

    std::string content;
    for(const auto& l : out)
        content += l + "\n";
    return CConfigWriter::WriteFileAtomically(file, content, error);
}

} // namespace linas

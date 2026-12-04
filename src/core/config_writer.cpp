#include "config_writer.h"

#include <cctype>
#include <filesystem>
#include <fstream>
#include <system_error>

namespace fs = std::filesystem;

namespace linas {

namespace {

std::string Trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while(b < e && std::isspace(static_cast<unsigned char>(s[b]))) b++;
    while(e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) e--;
    return s.substr(b, e - b);
}

/** 段名（"[Section]" → "Section"）；非段头返回空 */
std::string SectionName(const std::string& line) {
    const std::string trimmed = Trim(line);
    if(trimmed.size() < 2 || trimmed.front() != '[')
        return std::string();
    const size_t close = trimmed.find(']');
    if(close == std::string::npos)
        return std::string();
    return trimmed.substr(1, close - 1);
}

/** key（"k = v" → "k"）；非键值行返回空 */
std::string KeyName(const std::string& line) {
    const std::string trimmed = Trim(line);
    const size_t eq = trimmed.find('=');
    if(eq == std::string::npos)
        return std::string();
    return Trim(trimmed.substr(0, eq));
}

} // namespace

bool CConfigWriter::WriteFileAtomically(const std::string& file, const std::string& content,
                                        std::string& error) {
    // 配置路径可能是指向部署目录（如 ~/.linas/linas.conf）的软链接；
    // 原子替换会把它变成普通文件，必须写到软链接目标并保留链接。
    std::error_code ec;
    fs::path target(file);
    if(fs::is_symlink(target, ec)) {
        ec.clear();
        const fs::path link = fs::read_symlink(target, ec);
        if(!ec) {
            target = link.is_relative() ? (target.parent_path() / link) : link;
            target = target.lexically_normal();
        }
    }
    const std::string real = target.string();
    const std::string tmp = real + ".tmp";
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
    fs::rename(tmp, real, ec);
    if(ec) {
        error = "替换配置文件失败: " + ec.message();
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

bool CConfigWriter::SetValues(const std::string& file, const std::vector<SectionValues>& values,
                              std::string& error) {
    error.clear();
    if(file.empty()) {
        error = "未指定配置文件";
        return false;
    }
    std::vector<std::string> lines;
    {
        std::ifstream in(file);
        if(!in.is_open()) {
            error = "无法读取配置文件: " + file;
            return false;
        }
        std::string line;
        while(std::getline(in, line))
            lines.push_back(line);
    }

    for(const auto& item : values) {
        const std::string& section = item.first;
        // 定位段范围
        size_t sectionStart = lines.size();
        size_t sectionEnd = lines.size();
        for(size_t i = 0; i < lines.size(); ++i) {
            if(SectionName(lines[i]) == section) {
                sectionStart = i;
                sectionEnd = lines.size();
                for(size_t j = i + 1; j < lines.size(); ++j) {
                    if(!SectionName(lines[j]).empty()) {
                        sectionEnd = j;
                        break;
                    }
                }
                break;
            }
        }
        for(const auto& kv : item.second) {
            const std::string& key = kv.first;
            const std::string& value = kv.second;
            bool replaced = false;
            for(size_t i = sectionStart + 1; i < sectionEnd; ++i) {
                if(KeyName(lines[i]) == key) {
                    lines[i] = key + "=" + value;
                    replaced = true;
                    break;
                }
            }
            if(!replaced) {
                if(sectionStart == lines.size()) {          // 段不存在：新建
                    lines.push_back("");
                    lines.push_back("[" + section + "]");
                    lines.push_back(key + "=" + value);
                    sectionStart = lines.size() - 2;
                    sectionEnd = lines.size();
                } else {
                    lines.insert(lines.begin() + static_cast<long>(sectionEnd), key + "=" + value);
                    sectionEnd++;
                }
            }
        }
    }

    std::string content;
    for(const auto& l : lines)
        content += l + "\n";
    return WriteFileAtomically(file, content, error);
}

} // namespace linas

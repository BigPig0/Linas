#pragma once

#include <string>
#include <utility>
#include <vector>

namespace linas {

/**
 * 配置文件（INI）写回工具：只改指定片段，保留其余内容（注释、其它 section、顺序）。
 * 所有写入都是「临时文件 + rename」原子替换。
 */
class CConfigWriter {
public:
    using KeyValue = std::pair<std::string, std::string>;              // key, value
    using SectionValues = std::pair<std::string, std::vector<KeyValue>>; // section, kv 列表

    /** 原子写入文件内容 */
    static bool WriteFileAtomically(const std::string& file, const std::string& content,
                                    std::string& error);

    /**
     * 更新若干 `[section] key=value`：
     *   * 已存在则原地替换该行（保留同段其它键与注释）；
     *   * 段内缺该键则在段内追加；段不存在则在文件末尾新建段。
     */
    static bool SetValues(const std::string& file, const std::vector<SectionValues>& values,
                          std::string& error);
};

} // namespace linas

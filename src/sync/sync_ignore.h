#pragma once

#include <regex>
#include <string>
#include <vector>

namespace linas {

/** 单条忽略模式解析结果（.stignore 语法，对齐 Syncthing v2.2.0 lib/ignore）。 */
struct SyncIgnoreLine {
    std::string line;        // 去空白后的原始行（不含前缀）
    bool ok = false;         // 语法有效
    std::string error;
    bool negated = false;    // ! 前缀（显式不忽略）
    bool deletable = false;  // (?d) 前缀（允许客户端删除）
    bool foldCase = false;   // (?i) 前缀（忽略大小写）
};

/**
 * Syncthing 兼容忽略匹配器（服务端过滤 changes/manifest 用）。
 *
 * 语法：`!` 反选、`(?d)` 可删、`(?i)` 忽略大小写、`//` 注释、`*`/`**`/`?`/`[a-z]` glob；
 * 不含 `/` 的模式匹配任意层级的文件/目录名；`/` 开头仅锚定配对根；
 * 首条命中生效；内置忽略 `~$*`、`.DS_Store`、`Thumbs.db`。
 * 解析失败的行跳过（整体仍可用），逐行错误见 Lines()。
 */
class CSyncIgnore {
public:
    /** 解析并编译按行文本。可重复调用（整体替换）。 */
    void Parse(const std::string& text);
    /** 1=忽略，0=不匹配，-1=反选命中（不忽略）。 */
    int Match(const std::string& relPath) const;
    const std::vector<SyncIgnoreLine>& Lines() const { return m_lines; }
    bool Empty() const { return m_rules.empty(); }

    /** sync_folders.ignore_json 列（旧 JSON 数组或按行文本）→ 按行文本。 */
    static std::string ColumnToText(const std::string& column);

private:
    /** 只做规则匹配（不含祖先目录传播与内置项）。 */
    int MatchRules(const std::string& relPath) const;

private:
    struct Rule {
        bool negated = false;
        bool deletable = false;
        std::vector<std::regex> res;   // 无斜杠模式展开 1–2 条（自身 + **/自身）
    };
    std::vector<SyncIgnoreLine> m_lines;
    std::vector<Rule> m_rules;
};

} // namespace linas

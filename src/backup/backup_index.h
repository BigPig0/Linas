#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace linas {

/**
 * 备份差异清单的纯逻辑（便于单元测试，不依赖模块状态）。
 *
 * 清单文件为 TSV：`<mtime>\t<size>\t[<sha1>\t]<相对路径>` 每行一条
 * （旧清单没有 sha1 列，读取时兼容），写入采用「临时文件 + rename」原子替换。
 */
class CBackupIndex {
public:
    struct Entry {
        int64_t     mtime = 0;
        uint64_t    size = 0;
        std::string sha1;         // 内容 SHA-1（十六进制）；旧清单无此列 → 空
    };
    using Map = std::map<std::string, Entry>;                // 相对路径 -> 条目

    /** 清单文件路径：<target>/.linas-backup-index */
    static std::string IndexPath(const std::string& target);
    /** 读取清单（文件不存在返回 true 且 out 为空：首次执行） */
    static bool Load(const std::string& path, Map& out);
    /** 原子写入清单 */
    static bool Save(const std::string& path, const Map& index);

    /**
     * 拆分多源目录（支持 `,` 与 `;` 分隔，去空白，忽略空项）。
     */
    static std::vector<std::string> SourceRoots(const std::string& source);

    /**
     * 是否需要复制：目标已存在且清单记录的 (mtime,size) 与当前一致则跳过。
     * @param destExists 目标文件是否存在
     * @param previous   清单中该相对路径的记录（不存在传 nullptr）
     */
    static bool NeedCopy(bool destExists, const Entry* previous, int64_t mtime, uint64_t size);
};

} // namespace linas

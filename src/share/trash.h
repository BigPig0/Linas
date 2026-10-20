#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace linas {

struct ShareDef;

/**
 * 共享内回收站。
 *
 * 布局（每次删除一个批次，天然避免同名冲突，且能精确还原原路径）：
 *   <share.path>/<trashDir>/<YYYYmmdd-HHMMSS[-N]>/
 *        meta   内容 = 原相对路径（一行）
 *        item   被删除的文件/目录（整体移动，内容不变）
 *
 * 说明：
 * - 与共享同文件系统，移动用 rename（失败时退化为复制 + 删除）；
 * - 目录整体移入；还原时按 meta 中的原路径放回（目标已存在则报错）；
 * - 回收站目录默认 `.linas-trash`（`[Share] trashDir` 可改），
 *   `[Share] trash=false` 关闭（删除即永久删除）；
 * - 媒体扫描跳过以 `.` 开头的目录；文件管理器隐藏回收站目录。
 */
struct TrashEntry {
    std::string id;          // 批次目录名（YYYYmmdd-HHMMSS[-N]）
    int64_t     ts = 0;      // 同一批次名解析出的时间戳（YYYYmmddHHMMSS）
    std::string relPath;     // 原相对路径
    bool        isDir = false;
    uint64_t    size = 0;    // 文件大小（目录为 0）
};

class CShareTrash {
public:
    /** 回收站目录名（[Share] trashDir，默认 .linas-trash） */
    static std::string TrashDirName();
    /** 该共享的回收站绝对路径 */
    static std::string TrashRoot(const ShareDef& share);
    /** 是否启用（[Share] trash，默认 true） */
    static bool Enabled();
    /** 路径是否位于回收站内（绝对路径匹配） */
    static bool IsTrashPath(const std::string& fsPath);
    /** 相对路径是否指向回收站目录（按路径分段精确比较） */
    static bool IsTrashRelPath(const std::string& relPath);
    /** 回收站条目 id 是否合法批次名（YYYYMMDD-HHMMSS[-N]） */
    static bool IsBatchName(const std::string& name);
    /**
     * 清理回收站里超过 days 天的条目（条目目录名为 YYYYMMDD-HHMMSS）。
     * @return 删除的条目数；days<=0 表示不清理
     */
    static int PruneOlderThan(const ShareDef& share, int days);

    /** 把共享内 relPath 移入回收站（error 给出原因） */
    static bool MoveToTrash(const ShareDef& share, const std::string& relPath,
                            std::string& error);

    /** 列出回收站条目（新→旧，最多 limit 条） */
    static std::vector<TrashEntry> List(const ShareDef& share, int limit = 500);

    /** 还原条目到原路径（父目录不存在时自动创建；目标已存在则失败） */
    static bool Restore(const ShareDef& share, const std::string& id, std::string& error);

    /** 彻底删除条目（id 为空 = 清空回收站） */
    static bool Purge(const ShareDef& share, const std::string& id, std::string& error);
};

} // namespace linas

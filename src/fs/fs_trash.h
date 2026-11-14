#pragma once

#include <string>

namespace linas {

/**
 * 文件服务回收站（底层复用共享回收站的目录布局）。
 *
 * 布局：`<root>/<trashDir>/<YYYYmmdd-HHMMSS[-N]>/{meta,item}`，
 * `meta` 内容为原相对路径（一行）。共享侧的 CShareTrash 可直接列出/还原
 * 本模块产生的批次，因此 `linas_fs` 不需要反向依赖 `linas_share`。
 */
class CFsTrash {
public:
    /** 默认回收站目录名（与 [Share] trashDir 的默认值一致）。 */
    static std::string DefaultDirName();

    /** 批次名是否合法（`YYYYmmdd-HHMMSS` 或带 `-N` 后缀）。 */
    static bool IsBatchName(const std::string& name);

    /**
     * 把根内相对路径移入回收站。
     *
     * @param rootAbs      根绝对路径
     * @param relPath      根内相对路径（不可为根）
     * @param trashDirName 回收站目录名（空则用 DefaultDirName）
     * @param batchId      输出批次名
     */
    static bool MoveToTrash(const std::string& rootAbs, const std::string& relPath,
                            const std::string& trashDirName, std::string& batchId,
                            std::string& error);
};

} // namespace linas

#pragma once

#include <string>
#include <vector>

namespace linas {

struct ShareDef;

/**
 * 配置文件（INI）写回：只改共享相关片段，保留其余内容（注释、其它 section、顺序）。
 *
 * 背景：共享定义在 `linas.conf` 的 `[Share] shares=` 与 `[Share.<name>]` 段中，
 * Web 管理面需要在线增删改共享 → 重写这两部分，再由各进程热重载（见 CShareManager）。
 */
class CConfigWriter {
public:
    /**
     * 用新的共享定义集重写配置文件的共享片段：
     *   * 更新 `[Share]` 段中的 `shares=` 列表（缺失则追加）；
     *   * 删除所有既有 `[Share.<name>]` 段，按 shares 顺序重新写入；
     *   * 其余内容原样保留。
     * 写入采用「临时文件 + rename」原子替换；失败返回 false（error 给原因）。
     */
    static bool WriteShares(const std::string& file, const std::vector<ShareDef>& shares,
                            std::string& error);
};

} // namespace linas

#pragma once

#include <string>
#include <vector>

namespace linas {

struct ShareDef;

/**
 * 把共享定义集写回配置文件：更新 `[Share] shares=`、按定义重写 `[Share.<name>]` 段，
 * 并删除已移除的共享段；其余内容（注释、其它 section）原样保留。
 * 空值键（users/services）会写为空，便于人工查看。
 */
bool WriteSharesToConfig(const std::string& file, const std::vector<ShareDef>& shares,
                         std::string& error);

} // namespace linas

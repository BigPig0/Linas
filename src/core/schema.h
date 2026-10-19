#pragma once

#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "database.h"

namespace linas {

/**
 * 数据库 schema 版本管理。
 *
 * 表 `schema_version`：每模块一行（module 主键 / version / applied_at）。
 * 现有各模块的建表语句本身是**幂等**的（CREATE TABLE IF NOT EXISTS + ALTER 容错），
 * 启动时直接执行即可；本类用于：
 *   1) 记录并对外暴露每个模块的 schema 版本（`/api/system`）；
 *   2) 为**新增**表/列提供有序迁移（`Migrate`：只执行 version > current 的步骤）。
 *
 * 约定：模块在 InitSchema 成功后调用 Set() 打标；新增结构时把版本号 +1，
 * 并把对应步骤追加到 Migrate() 的列表末尾（步骤必须可重复执行或由版本号保证只跑一次）。
 */
class CSchema {
public:
    using Step = std::function<bool(CDatabase&)>;

    /** 建版本表（幂等） */
    static bool EnsureTable(CDatabase& db);

    /** 读取模块当前版本（无记录 = 0） */
    static int Current(CDatabase& db, const std::string& module);

    /** 写入/更新模块版本 */
    static bool Set(CDatabase& db, const std::string& module, int version);

    /**
     * 按顺序执行迁移步骤：第 i 个步骤把版本从 i 升到 i+1。
     * 只执行 current 之后的步骤；每步成功后立即记录版本（失败可安全重试）。
     */
    static bool Migrate(CDatabase& db, const std::string& module,
                        const std::vector<Step>& steps, std::string& error);

    /** 所有模块的版本（按模块名排序） */
    static std::vector<std::pair<std::string, int>> All(CDatabase& db);
};

} // namespace linas

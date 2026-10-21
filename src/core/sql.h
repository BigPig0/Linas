#pragma once

#include <string>

#include "database.h"

namespace linas {

/**
 * SQL 方言适配（L2）：把与后端相关的 SQL 片段集中在此，
 * 使 sqlite 与 mysql/mariadb 共用同一套上层代码。
 *
 * 覆盖范围（Linas 实际用到的差异）：
 *   * `INSERT OR REPLACE`（sqlite） ↔ `REPLACE INTO`（mysql）
 *   * 自增主键 `INTEGER PRIMARY KEY AUTOINCREMENT` ↔ `INTEGER PRIMARY KEY AUTO_INCREMENT`
 *   * 列存在性探测：`PRAGMA table_info(t)` ↔ `information_schema.COLUMNS`
 *   * unix 秒 → 年/月、年/月/日：`strftime(...,'unixepoch','localtime')` ↔ `DATE_FORMAT(FROM_UNIXTIME(...))`
 *   * 两位小数拼接：`printf('%.2f,%.2f',a,b)` ↔ `CONCAT(ROUND(a,2),',',ROUND(b,2))`
 */
struct SqlDialect {
    explicit SqlDialect(DbBackend backend) : m_backend(backend) {}

    bool IsSqlite() const { return m_backend == DbBackend::Sqlite; }

    /** REPLACE 语义的插入前缀（含表名与列清单） */
    std::string ReplacePrefix(const std::string& table, const std::string& columns) const;
    /** 自增主键列定义（用于 CREATE TABLE） */
    const char* AutoIncrementPk() const;
    /** 探测列是否存在的查询（结果为一行一列：列名） */
    std::string ColumnExistsSql(const std::string& table, const std::string& column) const;
    /** unix 秒表达式 → "YYYY-MM" */
    std::string UnixToMonth(const std::string& expr) const;
    /** unix 秒表达式 → "YYYY-MM-DD" */
    std::string UnixToDay(const std::string& expr) const;
    /** 两个 double 表达式 → "aa.bb,cc.dd"（两位小数） */
    std::string FormatLatLon(const std::string& latExpr, const std::string& lonExpr) const;
    /** 索引是否已存在（查询语句：命中返回一行一列） */
    std::string IndexExistsSql(const std::string& table, const std::string& index) const;
    /** 建索引语句（MySQL 不支持 IF NOT EXISTS，须先查存在性） */
    std::string CreateIndexSql(const std::string& index, const std::string& table,
                                const std::string& columns) const;
    /** 大小写不敏感的排序表达式 */
    std::string CaseInsensitiveOrder(const std::string& expr) const;
    /**
     * 前缀匹配（可走索引）：column 存的是**小写**副本。
     * sqlite 用范围比较（BINARY 排序，LIKE 的优化在默认 case_sensitive_like=OFF 时不可用）；
     * MySQL 用前缀 LIKE（默认排序规则不区分大小写，可走索引）。
     */
    std::string PrefixMatch(const std::string& column, const std::string& value) const;

private:
    DbBackend m_backend;
};

/** 由连接取方言 */
inline SqlDialect DialectOf(const CDatabase& db) { return SqlDialect(db.Backend()); }

/**
 * 列是否已存在。
 * 用于「先查列、再 ALTER TABLE ADD COLUMN」：否则每次启动都会刷
 * "duplicate column name" 错误日志（看着像故障，其实是幂等迁移的正常现象）。
 */
inline bool ColumnExists(CDatabase& db, const std::string& table, const std::string& column) {
    const SqlDialect dialect(db.Backend());
    auto existing = db.Query(dialect.ColumnExistsSql(table, column));
    if(existing == nullptr)
        return false;
    // sqlite 的 PRAGMA table_info 返回**全部**列，必须逐行比对列名；
    // （只取第一行会把"表里还有别的列"误判成"目标列已存在"）
    while(existing->Next()) {
        if(existing->GetString(1) == column)
            return true;
    }
    return false;
}

/**
 * 确保索引存在。
 * MySQL 8 不支持 `CREATE INDEX IF NOT EXISTS`（此前这些语句在 MySQL 下被静默跳过，
 * 索引全部缺失 → 查询退化为全表扫描），故先查存在性再创建。
 */
inline bool EnsureIndex(CDatabase& db, const std::string& index, const std::string& table,
                        const std::string& columns) {
    const SqlDialect dialect(db.Backend());
    auto existing = db.Query(dialect.IndexExistsSql(table, index));
    if(existing != nullptr && existing->Next())
        return true;                       // 已存在
    return db.Execute(dialect.CreateIndexSql(index, table, columns));
}

} // namespace linas

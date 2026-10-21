#include "sql.h"

namespace linas {

std::string SqlDialect::ReplacePrefix(const std::string& table,
                                      const std::string& columns) const {
    // sqlite: INSERT OR REPLACE INTO t(cols) VALUES(...)
    // mysql : REPLACE INTO t(cols) VALUES(...)
    if(IsSqlite())
        return "INSERT OR REPLACE INTO " + table + "(" + columns + ")";
    return "REPLACE INTO " + table + "(" + columns + ")";
}

const char* SqlDialect::AutoIncrementPk() const {
    return IsSqlite() ? "INTEGER PRIMARY KEY AUTOINCREMENT"
                      : "INTEGER PRIMARY KEY AUTO_INCREMENT";
}

std::string SqlDialect::ColumnExistsSql(const std::string& table,
                                        const std::string& column) const {
    if(IsSqlite())
        // pragma_table_info 的列名在第 2 列（cid|name|type|...），用表函数把列名
        // 放到第 1 列并直接过滤 —— 与 MySQL 的 information_schema 查询保持一致
        // （否则调用方按"第 1 列是列名"判断会误判）。
        return "SELECT name FROM pragma_table_info('" + table + "') WHERE name='"
               + column + "';";
    // mysql/mariadb：当前库内该表的列名
    return "SELECT COLUMN_NAME FROM information_schema.COLUMNS WHERE TABLE_SCHEMA=DATABASE()"
           " AND TABLE_NAME='" + table + "' AND COLUMN_NAME='" + column + "';";
}

std::string SqlDialect::UnixToMonth(const std::string& expr) const {
    if(IsSqlite())
        return "strftime('%Y-%m', " + expr + ", 'unixepoch', 'localtime')";
    // FROM_UNIXTIME 按会话时区转换，等价于 sqlite 的 'localtime'
    return "DATE_FORMAT(FROM_UNIXTIME(" + expr + "), '%Y-%m')";
}

std::string SqlDialect::UnixToDay(const std::string& expr) const {
    if(IsSqlite())
        return "strftime('%Y-%m-%d', " + expr + ", 'unixepoch', 'localtime')";
    return "DATE_FORMAT(FROM_UNIXTIME(" + expr + "), '%Y-%m-%d')";
}

std::string SqlDialect::IndexExistsSql(const std::string& table,
                                       const std::string& index) const {
    if(IsSqlite())
        return "SELECT name FROM sqlite_master WHERE type='index' AND name='" + index + "';";
    return "SELECT DISTINCT INDEX_NAME FROM information_schema.STATISTICS "
           "WHERE TABLE_SCHEMA=DATABASE() AND TABLE_NAME='" + table + "' AND INDEX_NAME='"
           + index + "';";
}

std::string SqlDialect::CreateIndexSql(const std::string& index, const std::string& table,
                                        const std::string& columns) const {
    if(IsSqlite())
        return "CREATE INDEX IF NOT EXISTS " + index + " ON " + table + "(" + columns + ");";
    return "CREATE INDEX " + index + " ON " + table + "(" + columns + ");";
}

std::string SqlDialect::CaseInsensitiveOrder(const std::string& expr) const {
    // sqlite：COLLATE NOCASE；MySQL：默认排序规则通常已不区分大小写，用 LOWER 显式表达
    if(IsSqlite())
        return expr + " COLLATE NOCASE";
    return "LOWER(" + expr + ")";
}

std::string SqlDialect::PrefixMatch(const std::string& column,
                                    const std::string& value) const {
    // 转义单引号（值来自用户输入）
    std::string escaped;
    escaped.reserve(value.size() + 4);
    for(char c : value) {
        if(c == '\'')
            escaped.push_back('\'');
        escaped.push_back(c);
    }
    // 值统一用 LOWER()（与列的写入方式一致；两侧同一函数 → 大小写规则不会打架）
    const std::string lowered = "LOWER('" + escaped + "')";
    if(IsSqlite()) {
        // 上界 = 值 + 最大码点（memcmp 语义下的"下一个字符串"）
        return column + ">=" + lowered + " AND " + column + "<" + lowered
               + "||char(1114111)";
    }
    // MySQL：转义 LIKE 通配符后用前缀匹配（默认排序规则不区分大小写）
    std::string like;
    like.reserve(escaped.size() * 2 + 4);
    for(char c : escaped) {
        if(c == '%' || c == '_' || c == '\\')
            like.push_back('\\');
        like.push_back(c);
    }
    return column + " LIKE LOWER('" + like + "%')";
}

std::string SqlDialect::FormatLatLon(const std::string& latExpr,
                                     const std::string& lonExpr) const {
    if(IsSqlite())
        return "printf('%.2f,%.2f', " + latExpr + ", " + lonExpr + ")";
    return "CONCAT(CONCAT(ROUND(" + latExpr + ",2), ','), ROUND(" + lonExpr + ",2))";
}

} // namespace linas

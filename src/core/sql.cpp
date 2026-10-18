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
        return "PRAGMA table_info(" + table + ");";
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

std::string SqlDialect::FormatLatLon(const std::string& latExpr,
                                     const std::string& lonExpr) const {
    if(IsSqlite())
        return "printf('%.2f,%.2f', " + latExpr + ", " + lonExpr + ")";
    return "CONCAT(CONCAT(ROUND(" + latExpr + ",2), ','), ROUND(" + lonExpr + ",2))";
}

} // namespace linas

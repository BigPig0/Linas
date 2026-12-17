#pragma once

#include <memory>
#include <string>

namespace linas {

/** 查询结果游标：对 ludb_rest_t 的轻量封装（列下标从 1 开始）。 */
class CQueryResult {
public:
    explicit CQueryResult(void* rest);
    ~CQueryResult();

    CQueryResult(const CQueryResult&) = delete;
    CQueryResult& operator=(const CQueryResult&) = delete;

    /** 前进到下一行；无更多行返回 false。 */
    bool Next();

    /** 文本列（按后端 TEXT 语义读取）。 */
    std::string GetString(unsigned column) const;
    /** 二进制列：完整字节（含 0x00），不经 C 字符串截断。 */
    std::string GetBlob(unsigned column) const;
    int         GetInt(unsigned column) const;
    long long   GetInt64(unsigned column) const;

private:
    void* m_rest = nullptr;
};

/** 数据库后端类型（L2：可切换）。 */
enum class DbBackend {
    Sqlite = 0,
    MySql
};

/**
 * 数据库连接配置（L2）：
 *   sqlite：file（数据库文件路径）
 *   mysql ：dsn（`host[:port]/dbname`，由 ludb 解析）+ user/password
 */
struct DbConfig {
    DbBackend   backend = DbBackend::Sqlite;
    std::string file = "./data/linas.db";   // sqlite
    std::string host = "127.0.0.1";         // mysql
    int         port = 3306;
    std::string dbname;                     // mysql 库名
    std::string user;                       // mysql 用户
    std::string password;                   // mysql 口令

    /** ludb 的 mysql 连接串：`host[:port]/dbname` */
    std::string MySqlDsn() const;
    /** 诊断用描述 */
    std::string Describe() const;
};

/**
 * 基于 ludb 的数据库连接封装（L2：sqlite / mysql 可切换）。
 *
 * 后端通过 `DbConfig::backend` 选择；mysql 需要链接 ludb_mysql 与 libmariadb。
 * SQL 方言差异由 `sql.h` 的辅助函数（SqlDialect）按后端生成。
 */
class CDatabase {
public:
    CDatabase() = default;
    ~CDatabase();

    CDatabase(const CDatabase&) = delete;
    CDatabase& operator=(const CDatabase&) = delete;

    /** 按配置打开连接（失败返回 false，并记录错误日志）。 */
    bool Open(const DbConfig& config);
    /** 兼容旧接口：以 sqlite 打开指定文件。 */
    bool Open(const std::string& file);
    void Close();
    bool IsOpen() const { return m_conn != nullptr; }

    DbBackend Backend() const { return m_backend; }
    bool IsSqlite() const { return m_backend == DbBackend::Sqlite; }
    /** 当前连接对应的库名（sqlite：文件路径；mysql：dbname） */
    const std::string& DatabaseName() const { return m_dbName; }

    /** 执行非查询语句。 */
    bool Execute(const std::string& sql);

    /**
     * 一致性快照（仅 sqlite）：用 sqlite3 在线备份 API 生成数据库副本，
     * 不会带上 wal 里的半截数据（系统状态导出用）。
     */
    bool SnapshotTo(const std::string& path, std::string& error);

    /** 执行查询；失败返回 nullptr。 */
    std::unique_ptr<CQueryResult> Query(const std::string& sql);

private:
    void*     m_conn = nullptr;   // ludb_conn_t*
    DbBackend m_backend = DbBackend::Sqlite;
    std::string m_dbName;
};

} // namespace linas

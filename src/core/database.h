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

    std::string GetString(unsigned column) const;
    int         GetInt(unsigned column) const;
    long long   GetInt64(unsigned column) const;

private:
    void* m_rest = nullptr;
};

/**
 * 基于 ludb 的 sqlite 连接封装。
 *
 * 当前 NAS 元数据与用户数据默认使用 sqlite；后续可扩展其它 ludb 后端。
 */
class CDatabase {
public:
    CDatabase() = default;
    ~CDatabase();

    CDatabase(const CDatabase&) = delete;
    CDatabase& operator=(const CDatabase&) = delete;

    /** 打开（或创建）sqlite 数据库文件。 */
    bool Open(const std::string& file);
    void Close();
    bool IsOpen() const { return m_conn != nullptr; }

    /** 执行非查询语句。 */
    bool Execute(const std::string& sql);

    /** 执行查询；失败返回 nullptr。 */
    std::unique_ptr<CQueryResult> Query(const std::string& sql);

private:
    void* m_conn = nullptr; // ludb_conn_t*
};

} // namespace linas

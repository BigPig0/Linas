#include "database.h"

#include "ludb.h"
#include "log.h"

namespace linas {

CQueryResult::CQueryResult(void* rest) : m_rest(rest) {}

CQueryResult::~CQueryResult() {
    if(m_rest != nullptr)
        ludb_free_result(static_cast<ludb_rest_t*>(m_rest));
}

bool CQueryResult::Next() {
    return ludb_result_next(static_cast<ludb_rest_t*>(m_rest));
}

std::string CQueryResult::GetString(unsigned column) const {
    return ludb_rest_get_char(static_cast<ludb_rest_t*>(m_rest), column);
}

int CQueryResult::GetInt(unsigned column) const {
    return ludb_rest_get_int(static_cast<ludb_rest_t*>(m_rest), column);
}

long long CQueryResult::GetInt64(unsigned column) const {
    return ludb_rest_get_int64(static_cast<ludb_rest_t*>(m_rest), column);
}

CDatabase::~CDatabase() {
    Close();
}

bool CDatabase::Open(const std::string& file) {
    Close();

    static bool sqliteReady = false;
    if(!sqliteReady)
        sqliteReady = ludb_init(ludb_db_sqlite);
    if(!sqliteReady) {
        LINAS_ERROR("ludb sqlite 后端未注册或初始化失败");
        return false;
    }

    m_conn = ludb_connect(ludb_db_sqlite, file.c_str(), "", "");
    if(m_conn == nullptr) {
        LINAS_ERROR("打开数据库失败: %s", file.c_str());
        return false;
    }
    LINAS_INFO("数据库已打开: %s", file.c_str());
    return true;
}

void CDatabase::Close() {
    if(m_conn != nullptr) {
        ludb_free_conn(static_cast<ludb_conn_t*>(m_conn));
        m_conn = nullptr;
    }
}

bool CDatabase::Execute(const std::string& sql) {
    if(m_conn == nullptr)
        return false;
    return ludb_execute(static_cast<ludb_conn_t*>(m_conn), sql.c_str());
}

std::unique_ptr<CQueryResult> CDatabase::Query(const std::string& sql) {
    if(m_conn == nullptr)
        return nullptr;
    ludb_rest_t* rest = ludb_query(static_cast<ludb_conn_t*>(m_conn), sql.c_str());
    if(rest == nullptr)
        return nullptr;
    return std::make_unique<CQueryResult>(rest);
}

} // namespace linas

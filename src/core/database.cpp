#include "database.h"

#include "ludb.h"
#include <sqlite3.h>
#include "ludb_sqlite.h"
#include "ludb_mysql.h"
#include "log.h"

namespace {

/* 强制链接 ludb 各后端的归档成员，使其静态自注册生效（mysql/sqlite 均按需链接）。
 * volatile 防止编译器丢弃这些引用。 */
const void* volatile g_ludbSqliteAnchor = reinterpret_cast<const void*>(&ludb_sqlite_init);
const void* volatile g_ludbMysqlAnchor  = reinterpret_cast<const void*>(&ludb_mysql_init);

} // namespace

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

std::string CQueryResult::GetBlob(unsigned column) const {
    return ludb_rest_get_blob(static_cast<ludb_rest_t*>(m_rest), column);
}

int CQueryResult::GetInt(unsigned column) const {
    return ludb_rest_get_int(static_cast<ludb_rest_t*>(m_rest), column);
}

long long CQueryResult::GetInt64(unsigned column) const {
    return ludb_rest_get_int64(static_cast<ludb_rest_t*>(m_rest), column);
}

std::string DbConfig::MySqlDsn() const {
    return host + ":" + std::to_string(port) + "/" + dbname;
}

std::string DbConfig::Describe() const {
    if(backend == DbBackend::MySql)
        return "mysql://" + host + ":" + std::to_string(port) + "/" + dbname;
    return "sqlite://" + file;
}

CDatabase::~CDatabase() {
    Close();
}

bool CDatabase::Open(const std::string& file) {
    DbConfig config;
    config.backend = DbBackend::Sqlite;
    config.file = file;
    return Open(config);
}

bool CDatabase::Open(const DbConfig& config) {
    Close();
    m_backend = config.backend;

    bool ok = false;
    if(config.backend == DbBackend::MySql) {
        static bool mysqlReady = false;
        if(!mysqlReady)
            mysqlReady = ludb_init(ludb_db_mysql);
        if(!mysqlReady) {
            LINAS_ERROR("ludb mysql 后端未注册或初始化失败（需链接 ludb_mysql + libmariadb）");
            return false;
        }
        m_dbName = config.dbname;
        m_conn = ludb_connect(ludb_db_mysql, config.MySqlDsn().c_str(),
                              config.user.c_str(), config.password.c_str());
        if(m_conn == nullptr) {
            LINAS_ERROR("连接 MySQL 失败: %s（用户 %s）", config.Describe().c_str(),
                        config.user.c_str());
            return false;
        }
        // MySQL 默认把反斜杠当转义符：上层按 SQL 标准只倍写单引号，
        // 必须关掉反斜杠转义，否则 \' 之类输入可闭合字符串。
        ludb_execute(static_cast<ludb_conn_t*>(m_conn),
                     "SET SESSION sql_mode = IF(FIND_IN_SET('NO_BACKSLASH_ESCAPES',@@sql_mode)>0,"
                     "@@sql_mode, CONCAT(@@sql_mode,',NO_BACKSLASH_ESCAPES'));");
        ok = true;
    } else {
        static bool sqliteReady = false;
        if(!sqliteReady)
            sqliteReady = ludb_init(ludb_db_sqlite);
        if(!sqliteReady) {
            LINAS_ERROR("ludb sqlite 后端未注册或初始化失败");
            return false;
        }
        m_dbName = config.file;
        m_conn = ludb_connect(ludb_db_sqlite, config.file.c_str(), "", "");
        if(m_conn == nullptr) {
            LINAS_ERROR("打开数据库失败: %s", config.file.c_str());
            return false;
        }
        ok = true;
        // 多进程（linas-web + linas-share + …）共用同一个 sqlite 文件：
        // 开启 WAL 并设置忙等待，避免并发建表/迁移时出现 "database is locked"
        Execute("PRAGMA busy_timeout=10000;");
        Execute("PRAGMA journal_mode=WAL;");
        Execute("PRAGMA synchronous=NORMAL;");
    }

    if(!ok) {
        m_dbName.clear();
        return false;
    }
    LINAS_INFO("数据库已打开: %s", config.Describe().c_str());
    return true;
}

void CDatabase::Close() {
    if(m_conn != nullptr) {
        ludb_free_conn(static_cast<ludb_conn_t*>(m_conn));
        m_conn = nullptr;
    }
}

bool CDatabase::SnapshotTo(const std::string& path, std::string& error) {
    error.clear();
    if(m_backend != DbBackend::Sqlite) {
        error = "仅 sqlite 后端支持文件级快照";
        return false;
    }
    if(path.empty()) {
        error = "缺少目标路径";
        return false;
    }
    if(m_dbName.empty()) {
        error = "缺少源数据库路径";
        return false;
    }
    // 用 sqlite3 在线备份 API 而非 VACUUM INTO：后者要求 SQLite 3.27+，
    // 而 build-deps 里的 sqlite3 是 3.24（CI 依赖缓存）。
    sqlite3* src = nullptr;
    sqlite3* dst = nullptr;
    int rc = sqlite3_open_v2(m_dbName.c_str(), &src, SQLITE_OPEN_READONLY, nullptr);
    if(rc != SQLITE_OK) {
        error = std::string("打开源数据库失败: ")
            + (src != nullptr ? sqlite3_errmsg(src) : "未知错误");
        if(src != nullptr)
            sqlite3_close(src);
        return false;
    }
    rc = sqlite3_open_v2(path.c_str(), &dst,
                         SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    if(rc != SQLITE_OK) {
        error = std::string("打开目标数据库失败: ")
            + (dst != nullptr ? sqlite3_errmsg(dst) : "未知错误");
        if(dst != nullptr)
            sqlite3_close(dst);
        sqlite3_close(src);
        return false;
    }
    sqlite3_busy_timeout(src, 10000);
    sqlite3_backup* backup = sqlite3_backup_init(dst, "main", src, "main");
    if(backup == nullptr) {
        error = std::string("初始化快照失败: ") + sqlite3_errmsg(dst);
        sqlite3_close(dst);
        sqlite3_close(src);
        return false;
    }
    do {
        rc = sqlite3_backup_step(backup, -1);
    } while(rc == SQLITE_BUSY || rc == SQLITE_LOCKED);
    const int finish = sqlite3_backup_finish(backup);
    const bool ok = (rc == SQLITE_DONE && finish == SQLITE_OK);
    if(!ok) {
        error = std::string("写入快照失败: ")
            + (finish == SQLITE_OK ? sqlite3_errmsg(src) : sqlite3_errmsg(dst));
    }
    sqlite3_close(dst);
    sqlite3_close(src);
    return ok;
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

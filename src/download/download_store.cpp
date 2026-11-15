#include "download_store.h"

#include <cctype>
#include <ctime>

#include "schema.h"
#include "sql.h"

namespace linas {

namespace {

int64_t Now() {
    return static_cast<int64_t>(std::time(nullptr));
}

std::string ToLowerCopy(const std::string& value) {
    std::string out = value;
    for(char& c : out)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string Escape(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for(char c : value) {
        if(c == '\'')
            out.push_back('\'');
        out.push_back(c);
    }
    return out;
}

/** 自增主键（同一连接内查询；CDatabase 为单连接、无连接池）。 */
int64_t LastInsertId(CDatabase& db) {
    auto r = db.Query(db.IsSqlite() ? "SELECT last_insert_rowid();"
                                    : "SELECT LAST_INSERT_ID();");
    if(r == nullptr || !r->Next())
        return 0;
    return r->GetInt64(1);
}

const char* kTaskColumns =
    "id,owner,kind,source,info_hash,name,dest_root,dest_path,staging_path,torrent_path,"
    "status,total_bytes,downloaded_bytes,uploaded_bytes,download_rate,upload_rate,"
    "progress,eta_seconds,ratio,error,options_json,resume_path,"
    "created_at,started_at,finished_at,updated_at,final_path";

void ReadTaskRow(CQueryResult& r, DownloadTask& task) {
    task.id = r.GetInt64(1);
    task.owner = r.GetString(2);
    task.kind = r.GetString(3);
    task.source = r.GetString(4);
    task.infoHash = r.GetString(5);
    task.name = r.GetString(6);
    task.destRoot = r.GetString(7);
    task.destPath = r.GetString(8);
    task.stagingPath = r.GetString(9);
    task.torrentPath = r.GetString(10);
    task.status = DownloadStatus::Queued;
    ParseDownloadStatus(r.GetString(11), task.status);
    task.totalBytes = r.GetInt64(12);
    task.downloadedBytes = r.GetInt64(13);
    task.uploadedBytes = r.GetInt64(14);
    task.downloadRate = r.GetInt64(15);
    task.uploadRate = r.GetInt64(16);
    task.progress = r.GetInt(17);
    task.etaSeconds = r.GetInt64(18);
    task.ratio = r.GetInt(19);
    task.error = r.GetString(20);
    task.optionsJson = r.GetString(21);
    task.resumePath = r.GetString(22);
    task.createdAt = r.GetInt64(23);
    task.startedAt = r.GetInt64(24);
    task.finishedAt = r.GetInt64(25);
    task.updatedAt = r.GetInt64(26);
    task.finalPath = r.GetString(27);
}

} // namespace

bool CDownloadStore::EnsureSchema(std::string& error) {
    error.clear();
    const std::string autoPk = SqlDialect(m_db.Backend()).AutoIncrementPk();
    const bool ok = m_db.Execute(
        "CREATE TABLE IF NOT EXISTS download_tasks ("
        "  id               " + autoPk + ","
        "  owner            VARCHAR(128),"
        "  kind             VARCHAR(8),"
        "  source           VARCHAR(4096),"
        "  info_hash        VARCHAR(64),"
        "  name             VARCHAR(512),"
        "  dest_root        VARCHAR(128),"
        "  dest_path        VARCHAR(2048),"
        "  staging_path     VARCHAR(2048),"
        "  torrent_path     VARCHAR(2048),"
        "  status           VARCHAR(24),"
        "  total_bytes      BIGINT DEFAULT 0,"
        "  downloaded_bytes BIGINT DEFAULT 0,"
        "  uploaded_bytes   BIGINT DEFAULT 0,"
        "  download_rate    BIGINT DEFAULT 0,"
        "  upload_rate      BIGINT DEFAULT 0,"
        "  progress         INTEGER DEFAULT 0,"
        "  eta_seconds      BIGINT DEFAULT -1,"
        "  ratio            INTEGER DEFAULT 0,"
        "  error            VARCHAR(1024),"
        "  options_json     VARCHAR(2048),"
        "  resume_path      VARCHAR(2048),"
        "  created_at       BIGINT,"
        "  started_at       BIGINT,"
        "  finished_at      BIGINT,"
        "  updated_at       BIGINT,"
        "  final_path       VARCHAR(4096)"
        ");")
        && m_db.Execute(
            "CREATE TABLE IF NOT EXISTS download_files ("
            "  task_id    INTEGER,"
            "  file_index INTEGER,"
            "  path       VARCHAR(4096),"
            "  size       BIGINT,"
            "  downloaded BIGINT DEFAULT 0,"
            "  selected   INTEGER DEFAULT 1,"
            "  PRIMARY KEY(task_id, file_index)"
            ");");
    if(!ok) {
        error = "离线下载建表失败";
        return false;
    }
    // 旧库升级：final_path 为后续新增列（记录完成后落点，删除数据/前端跳转用）
    if(!ColumnExists(m_db, "download_tasks", "final_path")) {
        if(!m_db.Execute("ALTER TABLE download_tasks ADD COLUMN final_path VARCHAR(4096);")) {
            error = "离线下载升级表结构失败";
            return false;
        }
    }
    EnsureIndex(m_db, "idx_download_tasks_owner", "download_tasks", "owner,status");
    EnsureIndex(m_db, "idx_download_tasks_status", "download_tasks", "status");
    CSchema::Set(m_db, "download", 1);
    return true;
}

int64_t CDownloadStore::Insert(const DownloadTask& task, std::string& error) {
    error.clear();
    DownloadTask copy = task;
    if(copy.createdAt == 0)
        copy.createdAt = Now();
    copy.updatedAt = copy.createdAt;

    const std::string sql =
        "INSERT INTO download_tasks(" + std::string(
            "owner,kind,source,info_hash,name,dest_root,dest_path,staging_path,torrent_path,"
            "status,total_bytes,downloaded_bytes,uploaded_bytes,download_rate,upload_rate,"
            "progress,eta_seconds,ratio,error,options_json,resume_path,"
            "created_at,started_at,finished_at,updated_at,final_path)")
        + " VALUES('" + Escape(copy.owner) + "','" + Escape(copy.kind) + "','"
        + Escape(copy.source) + "','" + Escape(copy.infoHash) + "','"
        + Escape(copy.name) + "','" + Escape(copy.destRoot) + "','"
        + Escape(copy.destPath) + "','" + Escape(copy.stagingPath) + "','"
        + Escape(copy.torrentPath) + "','" + DownloadStatusName(copy.status) + "',"
        + std::to_string(copy.totalBytes) + "," + std::to_string(copy.downloadedBytes) + ","
        + std::to_string(copy.uploadedBytes) + "," + std::to_string(copy.downloadRate) + ","
        + std::to_string(copy.uploadRate) + "," + std::to_string(copy.progress) + ","
        + std::to_string(copy.etaSeconds) + "," + std::to_string(copy.ratio) + ",'"
        + Escape(copy.error) + "','" + Escape(copy.optionsJson) + "','"
        + Escape(copy.resumePath) + "'," + std::to_string(copy.createdAt) + ","
        + std::to_string(copy.startedAt) + "," + std::to_string(copy.finishedAt) + ","
        + std::to_string(copy.updatedAt) + ",'" + Escape(copy.finalPath) + "');";
    if(!m_db.Execute(sql)) {
        error = "写入下载任务失败";
        return 0;
    }
    const int64_t id = LastInsertId(m_db);
    if(id <= 0) {
        error = "读取下载任务 id 失败";
        return 0;
    }
    return id;
}

bool CDownloadStore::UpdatePaths(int64_t id, const std::string& stagingPath,
                                 const std::string& torrentPath,
                                 const std::string& resumePath) {
    return m_db.Execute("UPDATE download_tasks SET staging_path='" + Escape(stagingPath)
                        + "',torrent_path='" + Escape(torrentPath) + "',resume_path='"
                        + Escape(resumePath) + "',updated_at=" + std::to_string(Now())
                        + " WHERE id=" + std::to_string(id) + ";");
}

bool CDownloadStore::UpdateStatus(int64_t id, DownloadStatus status, std::string& error) {
    error.clear();
    auto r = m_db.Query("SELECT status,started_at FROM download_tasks WHERE id="
                        + std::to_string(id) + ";");
    if(r == nullptr || !r->Next()) {
        error = "任务不存在";
        return false;
    }
    DownloadStatus current = DownloadStatus::Queued;
    ParseDownloadStatus(r->GetString(1), current);
    int64_t startedAt = r->GetInt64(2);
    if(!IsValidDownloadTransition(current, status)) {
        error = std::string("非法状态迁移: ") + DownloadStatusName(current) + " -> "
                + DownloadStatusName(status);
        return false;
    }
    const int64_t now = Now();
    if(startedAt == 0 && status != DownloadStatus::Queued
       && status != DownloadStatus::Paused && status != DownloadStatus::Cancelled)
        startedAt = now;
    const bool terminal = IsTerminalDownloadStatus(status);
    const int64_t finishedAt = terminal ? now : 0;
    return m_db.Execute("UPDATE download_tasks SET status='" + std::string(DownloadStatusName(status))
                        + "',started_at=" + std::to_string(startedAt) + ",finished_at="
                        + std::to_string(finishedAt) + ",updated_at=" + std::to_string(now)
                        + " WHERE id=" + std::to_string(id) + ";");
}

bool CDownloadStore::UpdateRuntime(const DownloadTask& task) {
    return m_db.Execute(
        "UPDATE download_tasks SET total_bytes=" + std::to_string(task.totalBytes)
        + ",downloaded_bytes=" + std::to_string(task.downloadedBytes)
        + ",uploaded_bytes=" + std::to_string(task.uploadedBytes)
        + ",download_rate=" + std::to_string(task.downloadRate)
        + ",upload_rate=" + std::to_string(task.uploadRate)
        + ",progress=" + std::to_string(task.progress)
        + ",eta_seconds=" + std::to_string(task.etaSeconds)
        + ",ratio=" + std::to_string(task.ratio)
        + ",updated_at=" + std::to_string(Now())
        + " WHERE id=" + std::to_string(task.id) + ";");
}

bool CDownloadStore::UpdateMetadata(int64_t id, const std::string& infoHash,
                                    const std::string& name, int64_t totalBytes) {
    return m_db.Execute("UPDATE download_tasks SET info_hash='" + Escape(infoHash)
                        + "',name='" + Escape(name) + "',total_bytes="
                        + std::to_string(totalBytes) + ",updated_at="
                        + std::to_string(Now()) + " WHERE id=" + std::to_string(id) + ";");
}

bool CDownloadStore::SetError(int64_t id, const std::string& error) {
    return m_db.Execute("UPDATE download_tasks SET error='" + Escape(error)
                        + "',updated_at=" + std::to_string(Now())
                        + " WHERE id=" + std::to_string(id) + ";");
}

bool CDownloadStore::UpdateFinalPath(int64_t id, const std::string& finalPath) {
    return m_db.Execute("UPDATE download_tasks SET final_path='" + Escape(finalPath)
                        + "',updated_at=" + std::to_string(Now())
                        + " WHERE id=" + std::to_string(id) + ";");
}

bool CDownloadStore::UpdateOptions(int64_t id, const std::string& optionsJson) {
    return m_db.Execute("UPDATE download_tasks SET options_json='" + Escape(optionsJson)
                        + "',updated_at=" + std::to_string(Now())
                        + " WHERE id=" + std::to_string(id) + ";");
}

bool CDownloadStore::Get(int64_t id, DownloadTask& out) {
    auto r = m_db.Query("SELECT " + std::string(kTaskColumns)
                        + " FROM download_tasks WHERE id=" + std::to_string(id) + ";");
    if(r == nullptr || !r->Next())
        return false;
    ReadTaskRow(*r, out);
    return true;
}

bool CDownloadStore::List(const std::string& owner, const std::string& status,
                          std::vector<DownloadTask>& out) {
    return ListFiltered(owner, status, "id", "desc", 500, 0, out, nullptr);
}

bool CDownloadStore::ListFiltered(const std::string& owner, const std::string& status,
                                  const std::string& sort, const std::string& order,
                                  int limit, int offset, std::vector<DownloadTask>& out,
                                  int* total) {
    out.clear();
    if(total != nullptr)
        *total = 0;
    std::string where = "1=1";
    if(!owner.empty())
        where += " AND owner='" + Escape(owner) + "'";
    if(!status.empty())
        where += " AND status='" + Escape(status) + "'";

    if(total != nullptr) {
        auto count = m_db.Query("SELECT COUNT(*) FROM download_tasks WHERE " + where + ";");
        if(count == nullptr || !count->Next())
            return false;
        *total = count->GetInt(1);
    }

    // 排序字段白名单（禁止拼入任意 SQL）
    std::string column = "id";
    if(sort == "name")          column = "name";
    else if(sort == "status")   column = "status";
    else if(sort == "progress") column = "progress";
    else if(sort == "size")     column = "total_bytes";
    else if(sort == "created")  column = "created_at";
    else if(sort == "updated")  column = "updated_at";
    else if(sort == "rate")     column = "download_rate";
    const std::string direction = ToLowerCopy(order) == "asc" ? "ASC" : "DESC";

    int pageSize = limit <= 0 ? 500 : limit;
    if(pageSize > 500)
        pageSize = 500;
    const int pageOffset = offset > 0 ? offset : 0;

    auto r = m_db.Query("SELECT " + std::string(kTaskColumns) + " FROM download_tasks WHERE "
                        + where + " ORDER BY " + column + " " + direction
                        + ", id DESC LIMIT " + std::to_string(pageSize)
                        + " OFFSET " + std::to_string(pageOffset) + ";");
    if(r == nullptr)
        return false;
    while(r->Next()) {
        DownloadTask task;
        ReadTaskRow(*r, task);
        out.push_back(std::move(task));
    }
    return true;
}

bool CDownloadStore::ListByStatus(const std::string& status,
                                  std::vector<DownloadTask>& out) {
    return List(std::string(), status, out);
}

bool CDownloadStore::FindActiveByInfoHash(const std::string& owner,
                                          const std::string& infoHash, int64_t& id) {
    id = 0;
    if(infoHash.empty())
        return false;
    std::string where = "info_hash='" + Escape(infoHash)
                        + "' AND status IN ('queued','fetching_metadata','downloading',"
                          "'paused','moving')";
    if(!owner.empty())
        where += " AND owner='" + Escape(owner) + "'";
    auto r = m_db.Query("SELECT id FROM download_tasks WHERE " + where
                        + " ORDER BY id DESC LIMIT 1;");
    if(r == nullptr || !r->Next())
        return false;
    id = r->GetInt64(1);
    return id > 0;
}

bool CDownloadStore::CountActive(const std::string& owner, int& count) {
    count = 0;
    std::string where = "status IN ('fetching_metadata','downloading','moving')";
    if(!owner.empty())
        where += " AND owner='" + Escape(owner) + "'";
    auto r = m_db.Query("SELECT COUNT(*) FROM download_tasks WHERE " + where + ";");
    if(r == nullptr || !r->Next())
        return false;
    count = r->GetInt(1);
    return true;
}

bool CDownloadStore::Remove(int64_t id) {
    const std::string key = std::to_string(id);
    return m_db.Execute("DELETE FROM download_files WHERE task_id=" + key + ";")
           && m_db.Execute("DELETE FROM download_tasks WHERE id=" + key + ";");
}

bool CDownloadStore::ReplaceFiles(int64_t id, const std::vector<DownloadFileEntry>& files) {
    const std::string key = std::to_string(id);
    if(!m_db.Execute("BEGIN;"))
        return false;
    if(!m_db.Execute("DELETE FROM download_files WHERE task_id=" + key + ";")) {
        m_db.Execute("ROLLBACK;");
        return false;
    }
    for(const auto& file : files) {
        const std::string sql =
            "INSERT INTO download_files(task_id,file_index,path,size,downloaded,selected)"
            " VALUES(" + key + "," + std::to_string(file.fileIndex) + ",'"
            + Escape(file.path) + "'," + std::to_string(file.size) + ","
            + std::to_string(file.downloaded) + ","
            + (file.selected ? "1" : "0") + ");";
        if(!m_db.Execute(sql)) {
            m_db.Execute("ROLLBACK;");
            return false;
        }
    }
    return m_db.Execute("COMMIT;");
}

bool CDownloadStore::ListFiles(int64_t id, std::vector<DownloadFileEntry>& out) {
    out.clear();
    auto r = m_db.Query("SELECT file_index,path,size,downloaded,selected FROM download_files"
                        " WHERE task_id=" + std::to_string(id)
                        + " ORDER BY file_index;");
    if(r == nullptr)
        return false;
    while(r->Next()) {
        DownloadFileEntry file;
        file.fileIndex = r->GetInt(1);
        file.path = r->GetString(2);
        file.size = r->GetInt64(3);
        file.downloaded = r->GetInt64(4);
        file.selected = r->GetInt(5) != 0;
        out.push_back(std::move(file));
    }
    return true;
}

} // namespace linas

#include "api_server.h"
#include "api_server_util.h"

#include "api_server.h"
#include "module_registry.h"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <chrono>
#include "application.h"
#include "auth_manager.h"
#include "config.h"
#include "config_writer.h"
#include "schema.h"
#include "share.h"
#include "share_access.h"
#include "trash.h"
#include "share_config.h"
#include "cJSON.h"
#include "event_bus.h"
#include "sha1.h"
#include "log.h"
#include "notify.h"
#include "random.h"
#include "media_library.h"
#include "mount_manager.h"
#include "transcoder.h"
#include "video_library.h"
#include "remux.h"
#include "storage_manager.h"

namespace linas {

namespace {

/** 恢复任务（uv_queue_work） */
struct RestoreJob {
    uv_work_t   req{};
    CApiServer* self = nullptr;
    std::string task;
    std::string version;
    std::string contentRoot;
    std::string target;                       // 空 = 恢复到源目录
    std::vector<std::string> paths;
    bool        overwrite = false;
    int         restored = 0;
    int         skipped = 0;
    int         failed = 0;
    std::string error;
};

/** 递归复制（保持相对路径），返回复制文件数；overwrite=false 时跳过已存在文件 */
int CopyTreeForRestore(const fs::path& src, const fs::path& dst, bool overwrite,
                       int& skipped, std::string& error) {
    std::error_code ec;
    if(!fs::exists(src, ec)) {
        error = "源不存在: " + src.string();
        return -1;
    }
    if(!fs::is_directory(src, ec)) {
        if(!overwrite && fs::exists(dst, ec)) {
            skipped++;
            return 0;
        }
        fs::create_directories(dst.parent_path(), ec);
        fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
        if(ec) {
            error = "复制失败: " + src.string() + "（" + ec.message() + "）";
            return -1;
        }
        return 1;
    }
    int copied = 0;
    for(const auto& entry : fs::recursive_directory_iterator(
            src, fs::directory_options::skip_permission_denied, ec)) {
        if(ec)
            break;
        if(!entry.is_regular_file(ec))
            continue;
        if(entry.path().filename().string().rfind(".linas-backup-", 0) == 0)
            continue;                                  // 跳过内部清单/块级清单
        const fs::path relative = fs::relative(entry.path(), src, ec);
        const fs::path out = dst / relative;
        if(!overwrite && fs::exists(out, ec)) {
            skipped++;
            continue;
        }
        std::error_code mkEc;
        fs::create_directories(out.parent_path(), mkEc);
        std::error_code copyEc;
        fs::copy_file(entry.path(), out, fs::copy_options::overwrite_existing, copyEc);
        if(copyEc) {
            error = "复制失败: " + entry.path().string() + "（" + copyEc.message() + "）";
            return -1;
        }
        copied++;
    }
    return copied;
}

} // namespace

void CApiServer::HandleBackup(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                              const std::string& query,
                              uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;

    auto* backup = dynamic_cast<CBackupManager*>(m_app->FindModule("backup"));
    if(backup == nullptr) {
        SendError(response, 503, "backup module not available");
        return;
    }

    auto jsonField = [&msg](const char* key) -> std::string {
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr)
            return "";
        cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
        std::string value = cJSON_IsString(item) ? item->valuestring : "";
        cJSON_Delete(body);
        return value;
    };
    auto jsonInt = [&msg](const char* key, int64_t fallback) -> int64_t {
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr)
            return fallback;
        cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
        int64_t value = cJSON_IsNumber(item) ? static_cast<int64_t>(item->valuedouble) : fallback;
        cJSON_Delete(body);
        return value;
    };
    auto jsonBool = [&msg](const char* key, bool fallback) -> bool {
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr)
            return fallback;
        cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
        bool value = cJSON_IsBool(item) ? cJSON_IsTrue(item) : fallback;
        cJSON_Delete(body);
        return value;
    };

    if(path == "/api/backup/system/export" && msg.method == METHOD::POST) {
        // 系统状态导出（数据库 + 配置 + 清单）
        const std::string target = jsonField("target");
        std::string dir;
        std::string error;
        if(!backup->ExportSystem(target, dir, error)) {
            AuditAdmin("system.export", target, false, error);
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("system.export", target, true, dir);
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "dir", dir.c_str());
        cJSON_AddBoolToObject(root, "ok", true);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/backup/system/import" && msg.method == METHOD::POST) {
        // 系统状态恢复：写入待恢复标记，下次启动时应用（此时数据库尚未打开）
        const std::string dir = jsonField("dir");
        std::string error;
        if(!backup->PrepareImportSystem(dir, error)) {
            AuditAdmin("system.import", dir, false, error);
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("system.import", dir, true, "将在下次启动时应用");
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddStringToObject(root, "message", "已就绪，将在下次启动 linas 时应用");
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/backup/tasks" && msg.method == METHOD::GET) {
        cJSON* root = cJSON_CreateArray();
        for(const auto& t : backup->ListTasks()) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddNumberToObject(item, "id", t.id);
            cJSON_AddStringToObject(item, "name", t.name.c_str());
            cJSON_AddStringToObject(item, "source", t.source.c_str());
            cJSON_AddStringToObject(item, "target", t.target.c_str());
            cJSON_AddNumberToObject(item, "interval", t.interval);
            cJSON_AddBoolToObject(item, "mirror", t.mirror);
            cJSON_AddBoolToObject(item, "snapshot", t.snapshot);
            cJSON_AddNumberToObject(item, "keepCount", t.keepCount);
            cJSON_AddNumberToObject(item, "retryCount", t.retryCount);
            cJSON_AddNumberToObject(item, "retryDelaySec", t.retryDelaySec);
            cJSON_AddNumberToObject(item, "maxBytesPerSec", static_cast<double>(t.maxBytesPerSec));
            if(t.lastRetries)
                cJSON_AddNumberToObject(item, "retries", t.lastRetries);
            cJSON_AddBoolToObject(item, "enabled", t.enabled);
            cJSON_AddBoolToObject(item, "running", t.running);
            cJSON_AddBoolToObject(item, "verifying", backup->IsVerifying(t.name));
            if(t.running) {
                BackupProgress progress;
                if(backup->RunState(t.name, progress)) {
                    cJSON_AddNumberToObject(item, "runFiles",
                                            static_cast<double>(progress.files));
                    cJSON_AddNumberToObject(item, "runBytes",
                                            static_cast<double>(progress.bytes));
                    cJSON_AddStringToObject(item, "runCurrent", progress.current.c_str());
                    cJSON_AddBoolToObject(item, "cancelling", progress.cancelling);
                }
            }
            cJSON_AddNumberToObject(item, "lastRun", static_cast<double>(t.lastRun));
            cJSON_AddNumberToObject(item, "lastDurationMs",
                                    static_cast<double>(t.lastDurationMs));
            cJSON_AddNumberToObject(item, "copied", static_cast<double>(t.lastCopied));
            cJSON_AddNumberToObject(item, "deleted", static_cast<double>(t.lastDeleted));
            cJSON_AddNumberToObject(item, "skipped", static_cast<double>(t.lastSkipped));
            cJSON_AddNumberToObject(item, "bytes", static_cast<double>(t.lastBytes));
            cJSON_AddNumberToObject(item, "verified", static_cast<double>(t.lastVerified));
            cJSON_AddBoolToObject(item, "verify", t.verify);
            if(!t.lastError.empty())
                cJSON_AddStringToObject(item, "error", t.lastError.c_str());
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/backup/tasks" && msg.method == METHOD::POST) {
        BackupTask task;
        task.name = jsonField("name");
        task.source = jsonField("source");
        task.target = jsonField("target");
        task.interval = static_cast<unsigned>(jsonInt("interval", 3600));
        task.mirror = jsonBool("mirror", false);
        task.snapshot = jsonBool("snapshot", false);
        task.keepCount = static_cast<int>(jsonInt("keepCount", 0));
        task.retryCount = static_cast<int>(jsonInt("retryCount", 0));
        task.retryDelaySec = static_cast<int>(jsonInt("retryDelaySec", 60));
        task.maxBytesPerSec = jsonInt("maxBytesPerSec", 0);
        task.verify = jsonBool("verify", false);
        task.enabled = jsonBool("enabled", true);
        std::string error;
        if(backup->AddTask(task, error)) {
            AuditAdmin("backup.create", task.name, true, task.source + " → " + task.target);
            SendOk(response, 201, "created");
        }
        else
            SendError(response, 400, error.c_str());
        return;
    }

    if(path == "/api/backup/tasks/update" && msg.method == METHOD::POST) {
        BackupTask task;
        task.name = jsonField("name");
        task.source = jsonField("source");
        task.target = jsonField("target");
        task.interval = static_cast<unsigned>(jsonInt("interval", 3600));
        task.mirror = jsonBool("mirror", false);
        task.snapshot = jsonBool("snapshot", false);
        task.keepCount = static_cast<int>(jsonInt("keepCount", 0));
        task.retryCount = static_cast<int>(jsonInt("retryCount", 0));
        task.retryDelaySec = static_cast<int>(jsonInt("retryDelaySec", 60));
        task.maxBytesPerSec = jsonInt("maxBytesPerSec", 0);
        task.verify = jsonBool("verify", false);
        task.enabled = jsonBool("enabled", true);
        std::string error;
        if(backup->UpdateTask(task, error)) {
            AuditAdmin("backup.update", task.name, true, task.source + " → " + task.target);
            SendOk(response, 200, "updated");
        }
        else
            SendError(response, 400, error.c_str());
        return;
    }

    if(path == "/api/backup/tasks" && msg.method == METHOD::DEL) {
        std::string error;
        const std::string taskName = UrlDecode(QueryValue(query, "name"));
        if(backup->RemoveTask(taskName, error)) {
            AuditAdmin("backup.remove", taskName, true);
            SendOk(response, 200, "removed");
        }
        else
            SendError(response, 400, error.c_str());
        return;
    }

    // ---- 执行历史（最近 N 次；可按任务过滤）----
    if(path == "/api/backup/history" && msg.method == METHOD::GET) {
        const std::string task = UrlDecode(QueryValue(query, "task"));
        const int limit = QueryInt(query, "limit", 100);
        const int offset = QueryInt(query, "offset", 0);
        cJSON* root = cJSON_CreateArray();
        for(const auto& h : backup->ListHistory(task, limit, offset)) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddNumberToObject(item, "id", static_cast<double>(h.id));
            cJSON_AddStringToObject(item, "task", h.task.c_str());
            cJSON_AddNumberToObject(item, "started", static_cast<double>(h.started));
            cJSON_AddNumberToObject(item, "finished", static_cast<double>(h.finished));
            cJSON_AddBoolToObject(item, "ok", h.ok);
            cJSON_AddNumberToObject(item, "copied", static_cast<double>(h.copied));
            cJSON_AddNumberToObject(item, "skipped", static_cast<double>(h.skipped));
            cJSON_AddNumberToObject(item, "deleted", static_cast<double>(h.deleted));
            cJSON_AddNumberToObject(item, "verified", static_cast<double>(h.verified));
            cJSON_AddNumberToObject(item, "bytes", static_cast<double>(h.bytes));
            cJSON_AddStringToObject(item, "error", h.error.c_str());
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/backup/run" && msg.method == METHOD::POST) {
        std::string error;
        if(backup->RunTask(jsonField("name"), error)) {
            AuditAdmin("backup.run", jsonField("name"), true);
            SendOk(response, 202, "started");
        }
        else
            SendError(response, 400, error.c_str());
        return;
    }

    if(path == "/api/backup/cancel" && msg.method == METHOD::POST) {
        const std::string name = jsonField("name");
        std::string error;
        if(backup->CancelTask(name, error)) {
            AuditAdmin("backup.cancel", name, true, "请求取消运行中的任务");
            SendOk(response, 202, "cancelling");
        }
        else
            SendError(response, 409, error.c_str());
        return;
    }

    // ---- 完整校验：只读目标文件，与差异清单里的 SHA-1 比对 ----
    if(path == "/api/backup/verify" && msg.method == METHOD::POST) {
        const std::string name = jsonField("name");
        std::string error;
        if(backup->StartVerify(name, error)) {
            AuditAdmin("backup.verify", name, true, "只读目标比对清单 SHA-1");
            SendOk(response, 202, "started");
        }
        else
            SendError(response, 400, error.c_str());
        return;
    }

    if(path == "/api/backup/verify" && msg.method == METHOD::GET) {
        const std::string name = UrlDecode(QueryValue(query, "name"));
        if(name.empty()) {
            SendError(response, 400, "缺少任务名");
            return;
        }
        VerifyResult v;
        const bool found = backup->VerifyState(name, v);
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "task", name.c_str());
        cJSON_AddBoolToObject(item, "found", found);
        if(found) {
            cJSON_AddBoolToObject(item, "running", v.running);
            cJSON_AddBoolToObject(item, "okAll", v.okAll);
            cJSON_AddNumberToObject(item, "started", static_cast<double>(v.started));
            cJSON_AddNumberToObject(item, "finished", static_cast<double>(v.finished));
            cJSON_AddNumberToObject(item, "durationMs", static_cast<double>(v.durationMs));
            cJSON_AddNumberToObject(item, "total", static_cast<double>(v.total));
            cJSON_AddNumberToObject(item, "checked", static_cast<double>(v.checked));
            cJSON_AddNumberToObject(item, "ok", static_cast<double>(v.ok));
            cJSON_AddNumberToObject(item, "mismatch", static_cast<double>(v.mismatch));
            cJSON_AddNumberToObject(item, "missing", static_cast<double>(v.missing));
            cJSON_AddNumberToObject(item, "sizeMismatch", static_cast<double>(v.sizeMismatch));
            cJSON_AddNumberToObject(item, "noDigest", static_cast<double>(v.noDigest));
            cJSON_AddNumberToObject(item, "unreadable", static_cast<double>(v.unreadable));
            cJSON_AddNumberToObject(item, "extra", static_cast<double>(v.extra));
            cJSON_AddNumberToObject(item, "badBlocks", static_cast<double>(v.badBlocks));
            cJSON_AddNumberToObject(item, "blockChecked", static_cast<double>(v.blockChecked));
            cJSON_AddNumberToObject(item, "blockNoDigest", static_cast<double>(v.blockNoDigest));
            cJSON_AddNumberToObject(item, "blockSize", static_cast<double>(v.blockSize));
            cJSON_AddNumberToObject(item, "bytes", static_cast<double>(v.bytes));
            cJSON_AddNumberToObject(item, "problemsTruncated",
                                    static_cast<double>(v.problemsTruncated));
            cJSON_AddStringToObject(item, "error", v.error.c_str());
            cJSON* problems = cJSON_CreateArray();
            for(const auto& p : v.problems)
                cJSON_AddItemToArray(problems, cJSON_CreateString(p.c_str()));
            cJSON_AddItemToObject(item, "problems", problems);
        }
        SendJson(response, item);
        cJSON_Delete(item);
        return;
    }

    if(path == "/api/backup/verify/history" && msg.method == METHOD::GET) {
        const std::string task = UrlDecode(QueryValue(query, "task"));
        const int limit = QueryInt(query, "limit", 100);
        const int offset = QueryInt(query, "offset", 0);
        cJSON* root = cJSON_CreateArray();
        for(const auto& v : backup->ListVerifyHistory(task, limit, offset)) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "task", v.task.c_str());
            cJSON_AddBoolToObject(item, "okAll", v.okAll);
            cJSON_AddNumberToObject(item, "started", static_cast<double>(v.started));
            cJSON_AddNumberToObject(item, "finished", static_cast<double>(v.finished));
            cJSON_AddNumberToObject(item, "durationMs", static_cast<double>(v.durationMs));
            cJSON_AddNumberToObject(item, "total", static_cast<double>(v.total));
            cJSON_AddNumberToObject(item, "checked", static_cast<double>(v.checked));
            cJSON_AddNumberToObject(item, "ok", static_cast<double>(v.ok));
            cJSON_AddNumberToObject(item, "mismatch", static_cast<double>(v.mismatch));
            cJSON_AddNumberToObject(item, "missing", static_cast<double>(v.missing));
            cJSON_AddNumberToObject(item, "sizeMismatch", static_cast<double>(v.sizeMismatch));
            cJSON_AddNumberToObject(item, "noDigest", static_cast<double>(v.noDigest));
            cJSON_AddNumberToObject(item, "unreadable", static_cast<double>(v.unreadable));
            cJSON_AddNumberToObject(item, "extra", static_cast<double>(v.extra));
            cJSON_AddNumberToObject(item, "badBlocks", static_cast<double>(v.badBlocks));
            cJSON_AddNumberToObject(item, "blockChecked", static_cast<double>(v.blockChecked));
            cJSON_AddNumberToObject(item, "blockNoDigest", static_cast<double>(v.blockNoDigest));
            cJSON_AddNumberToObject(item, "blockSize", static_cast<double>(v.blockSize));
            cJSON_AddNumberToObject(item, "bytes", static_cast<double>(v.bytes));
            cJSON_AddNumberToObject(item, "problemsTruncated",
                                    static_cast<double>(v.problemsTruncated));
            cJSON_AddStringToObject(item, "error", v.error.c_str());
            cJSON* problems = cJSON_CreateArray();
            for(const auto& p : v.problems)
                cJSON_AddItemToArray(problems, cJSON_CreateString(p.c_str()));
            cJSON_AddItemToObject(item, "problems", problems);
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    SendError(response, 404, "not found");
}

void CApiServer::HandleBackupBrowse(const std::string& query,
                                    uvNetPlus::Http::CHttpResponse& response) {
    auto* backup = dynamic_cast<CBackupManager*>(m_app->FindModule("backup"));
    if(backup == nullptr) {
        SendError(response, 503, "backup module not available");
        return;
    }
    const std::string task = UrlDecode(QueryValue(query, "task"));
    const std::string version = UrlDecode(QueryValue(query, "version"));
    const std::string path = UrlDecode(QueryValue(query, "path"));
    const int targetIndex = QueryInt(query, "targetIndex", 0);   // 多目标：浏览第 N 个目标

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "task", task.c_str());
    cJSON_AddStringToObject(root, "version", version.c_str());
    cJSON_AddStringToObject(root, "path", path.c_str());
    cJSON_AddNumberToObject(root, "targetIndex", targetIndex);

    cJSON* versions = cJSON_CreateArray();
    for(const auto& v : backup->ListVersions(task, targetIndex))
        cJSON_AddItemToArray(versions, cJSON_CreateString(v.c_str()));
    cJSON_AddItemToObject(root, "versions", versions);

    std::vector<CBackupManager::BrowseEntry> entries;
    std::string contentRoot;
    std::string error;
    if(version.empty() && !backup->ListVersions(task, targetIndex).empty()) {
        // 版本化任务：先让前端挑一个版本（200，不当作错误）
        cJSON_AddBoolToObject(root, "needsVersion", true);
        cJSON_AddItemToObject(root, "entries", cJSON_CreateArray());
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    if(!backup->Browse(task, version, path, entries, contentRoot, error, targetIndex)) {
        cJSON_AddStringToObject(root, "error", error.c_str());
        SendJson(response, root, error == "路径越界" ? 403 : 404);
        cJSON_Delete(root);
        return;
    }
    cJSON* list = cJSON_CreateArray();
    for(const auto& item : entries) {
        cJSON* node = cJSON_CreateObject();
        cJSON_AddStringToObject(node, "name", item.name.c_str());
        cJSON_AddBoolToObject(node, "isDir", item.isDir);
        cJSON_AddNumberToObject(node, "size", static_cast<double>(item.size));
        cJSON_AddNumberToObject(node, "mtime", static_cast<double>(item.mtime));
        cJSON_AddItemToArray(list, node);
    }
    cJSON_AddItemToObject(root, "entries", list);
    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::HandleBackupDownload(const uvNetPlus::Http::CHttpMsg& msg,
                                      const std::string& query,
                                      uvNetPlus::Http::CHttpResponse& response) {
    auto* backup = dynamic_cast<CBackupManager*>(m_app->FindModule("backup"));
    if(backup == nullptr) {
        SendError(response, 503, "backup module not available");
        return;
    }
    const std::string task = UrlDecode(QueryValue(query, "task"));
    const std::string version = UrlDecode(QueryValue(query, "version"));
    const std::string path = UrlDecode(QueryValue(query, "path"));
    const int targetIndex = QueryInt(query, "targetIndex", 0);   // 多目标：下载第 N 个目标
    std::string contentRoot;
    std::string error;
    if(!backup->ContentRoot(task, version, contentRoot, error, targetIndex)) {
        SendError(response, 404, error.c_str());
        return;
    }
    std::error_code ec;
    const fs::path root = fs::weakly_canonical(fs::path(contentRoot), ec);
    const fs::path target = path.empty() ? root : fs::weakly_canonical(root / path, ec);
    const std::string targetStr = target.string();
    const std::string rootStr = root.string();
    if(ec || targetStr.size() <= rootStr.size()
       || targetStr.compare(0, rootStr.size(), rootStr) != 0) {
        SendError(response, 403, "路径越界");
        return;
    }
    if(!fs::is_regular_file(targetStr, ec)) {
        SendError(response, 404, "not found");
        return;
    }
    const std::string name = fs::path(targetStr).filename().string();
    ServeFileWithRange(msg, response, targetStr, MimeType(targetStr),
                       "attachment; filename=\"" + name + "\"; filename*=UTF-8''"
                       + UrlEncode(name),
                       static_cast<uint64_t>(CConfig::GetInt("Web", "downloadMaxBytesPerSec", 0)));
}

void CApiServer::HandleBackupRestore(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                                     uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    auto* backup = dynamic_cast<CBackupManager*>(m_app->FindModule("backup"));
    if(backup == nullptr) {
        SendError(response, 503, "backup module not available");
        return;
    }
    if(msg.method != METHOD::POST) {
        SendError(response, 405, "method not allowed");
        return;
    }
    std::string task, version, target, error;
    std::vector<std::string> paths;
    bool overwrite = false;
    int targetIndex = 0;                       // 多目标：从第 N 个目标恢复
    {
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr) {
            SendError(response, 400, "invalid json");
            return;
        }
        auto text = [body](const char* key) -> std::string {
            cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
            return cJSON_IsString(item) ? item->valuestring : std::string();
        };
        task = text("task");
        version = text("version");
        target = text("target");
        cJSON* tix = cJSON_GetObjectItemCaseSensitive(body, "targetIndex");
        if(cJSON_IsNumber(tix))
            targetIndex = static_cast<int>(tix->valuedouble);
        cJSON* ov = cJSON_GetObjectItemCaseSensitive(body, "overwrite");
        overwrite = cJSON_IsTrue(ov) || (cJSON_IsNumber(ov) && ov->valuedouble != 0);
        cJSON* arr = cJSON_GetObjectItemCaseSensitive(body, "paths");
        if(cJSON_IsArray(arr)) {
            const int count = cJSON_GetArraySize(arr);
            for(int i = 0; i < count; ++i) {
                cJSON* item = cJSON_GetArrayItem(arr, i);
                if(cJSON_IsString(item))
                    paths.push_back(item->valuestring);
            }
        }
        cJSON_Delete(body);
    }
    if(target.empty()) {
        SendError(response, 400, "必须指定 target（恢复目标目录）");
        return;
    }
    if(paths.empty())
        paths.push_back("");                      // 空路径 = 整个备份

    std::string contentRoot;
    if(!backup->ContentRoot(task, version, contentRoot, error, targetIndex)) {
        SendError(response, 404, error.c_str());
        return;
    }

    auto job = new RestoreJob();
    job->self = this;
    job->req.data = job;
    job->task = task;
    job->version = version;
    job->contentRoot = contentRoot;
    job->target = target;
    job->paths = paths;
    job->overwrite = overwrite;
    uv_queue_work(m_app->Loop(), &job->req,
        [](uv_work_t* req) {
            RestoreJob* job = static_cast<RestoreJob*>(req->data);
            std::error_code ec;
            if(!fs::exists(job->target, ec)) {
                fs::create_directories(job->target, ec);
                if(ec) {
                    job->error = "无法创建恢复目标目录";
                    job->failed++;
                    return;
                }
            }
            for(const auto& path : job->paths) {
                const fs::path src = path.empty() ? fs::path(job->contentRoot)
                                                  : (fs::path(job->contentRoot) / path);
                const fs::path dst = path.empty() ? fs::path(job->target)
                                                  : (fs::path(job->target) / path);
                std::string copyError;
                const int copied = CopyTreeForRestore(src, dst, job->overwrite,
                                                      job->skipped, copyError);
                if(copied < 0) {
                    job->failed++;
                    if(job->error.empty())
                        job->error = copyError;
                } else {
                    job->restored += copied;
                }
            }
        },
        [](uv_work_t* req, int) {
            RestoreJob* job = static_cast<RestoreJob*>(req->data);
            CApiServer* self = job->self;
            LINAS_INFO("备份恢复完成: 任务 %s → %s（恢复 %d，跳过 %d，失败 %d）",
                       job->task.c_str(), job->target.c_str(), job->restored, job->skipped,
                       job->failed);
            cJSON* payload = cJSON_CreateObject();
            cJSON_AddStringToObject(payload, "state", job->failed > 0 ? "error" : "done");
            cJSON_AddStringToObject(payload, "task", job->task.c_str());
            cJSON_AddNumberToObject(payload, "restored", job->restored);
            cJSON_AddNumberToObject(payload, "skipped", job->skipped);
            cJSON_AddNumberToObject(payload, "failed", job->failed);
            char* text = cJSON_PrintUnformatted(payload);
            CEventBus::Instance().Publish("backup.restore", text != nullptr ? text : "{}");
            cJSON_free(text);
            cJSON_Delete(payload);
            delete job;
        });

    AuditAdmin("backup.restore", task + " → " + target, true,
               std::to_string(paths.size()) + " 项，overwrite=" + (overwrite ? "1" : "0"));
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "started", true);
    SendJson(response, root, 202);
    cJSON_Delete(root);
}

void CApiServer::HandleUsers(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                             const std::string& query, uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    (void)path;

    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }

    if(path == "/api/users/usage" && msg.method == METHOD::GET) {
        const std::string target = UrlDecode(QueryValue(query, "username"));
        if(target.empty()) {
            SendError(response, 400, "缺少 username");
            return;
        }
        const int64_t quota = auth->UserQuota(target);
        const uint64_t used = auth->UserUsage(target);
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "username", target.c_str());
        cJSON_AddNumberToObject(root, "used", static_cast<double>(used));
        cJSON_AddNumberToObject(root, "quota", static_cast<double>(quota));
        cJSON_AddNumberToObject(root, "free",
                                static_cast<double>(quota > 0
                                                   && used < static_cast<uint64_t>(quota)
                                                       ? static_cast<uint64_t>(quota) - used
                                                       : 0));
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(msg.method == METHOD::GET) {
        cJSON* root = cJSON_CreateArray();
        for(const auto& user : auth->ListUsers()) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddNumberToObject(item, "id", user.id);
            cJSON_AddStringToObject(item, "name", user.name.c_str());
            cJSON_AddStringToObject(item, "role", user.role.c_str());
            cJSON_AddNumberToObject(item, "quota", static_cast<double>(auth->UserQuota(user.name)));
            cJSON_AddNumberToObject(item, "uploadKbps", auth->UserUploadKbps(user.name));
            cJSON_AddNumberToObject(item, "downloadKbps", auth->UserDownloadKbps(user.name));
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(msg.method == METHOD::POST && path == "/api/users/quota") {
        const std::string target = JsonString(msg.content, "username");
        const int64_t quota = static_cast<int64_t>(JsonUint(msg.content, "quota"));
        if(target.empty()) {
            SendError(response, 400, "缺少 username");
            return;
        }
        std::string error;
        if(!auth->SetUserQuota(target, quota, error)) {
            AuditAdmin("user.quota", target, false, error);
            SendError(response, 400, error.empty() ? "设置失败" : error.c_str());
            return;
        }
        AuditAdmin("user.quota", target, true,
                   std::to_string(quota) + " 字节" + (quota == 0 ? "（不限）" : ""));
        SendOk(response, 200, "quota updated");
        return;
    }

    if(msg.method == METHOD::POST && path == "/api/users/limits") {
        const std::string target = JsonString(msg.content, "username");
        const int uploadKbps = static_cast<int>(JsonUint(msg.content, "uploadKbps"));
        const int downloadKbps = static_cast<int>(JsonUint(msg.content, "downloadKbps"));
        if(target.empty()) {
            SendError(response, 400, "缺少 username");
            return;
        }
        std::string error;
        if(!auth->SetUserLimits(target, uploadKbps, downloadKbps, error)) {
            AuditAdmin("user.limits", target, false, error);
            SendError(response, 400, error.empty() ? "设置失败" : error.c_str());
            return;
        }
        AuditAdmin("user.limits", target, true,
                   "上传 " + std::to_string(uploadKbps) + " KB/s，下载 "
                   + std::to_string(downloadKbps) + " KB/s");
        SendOk(response, 200, "limits updated");
        return;
    }

    if(msg.method == METHOD::POST && (path == "/api/users/password"
                                      || path == "/api/users/role")) {
        // 管理员重置口令 / 改角色
        const std::string target = JsonString(msg.content, "username");
        if(target.empty()) {
            SendError(response, 400, "缺少 username");
            return;
        }
        if(path == "/api/users/password") {
            const std::string password = JsonString(msg.content, "password");
            if(password.empty()) {
                SendError(response, 400, "缺少 password");
                return;
            }
            std::string error;
            if(!auth->SetPassword(target, password, error)) {
                AuditAdmin("user.password.reset", target, false, error);
                SendError(response, 400, error.empty() ? "重置失败" : error.c_str());
                return;
            }
            // 改密后吊销该用户全部会话（含其 API Token 之外的会话）
            const int revoked = auth->RevokeUserSessions(target);
            AuditAdmin("user.password.reset", target, true,
                       "吊销会话 " + std::to_string(revoked) + " 个");
            SendOk(response, 200, "password reset");
            return;
        }
        const std::string role = JsonString(msg.content, "role");
        std::string error;
        if(!auth->UpdateUserRole(target, role, error)) {
            AuditAdmin("user.role", target, false, error);
            SendError(response, 400, error.empty() ? "修改失败" : error.c_str());
            return;
        }
        AuditAdmin("user.role", target, true, "角色 " + role + "（会话已吊销）");
        SendOk(response, 200, "role updated");
        return;
    }

    if(msg.method == METHOD::POST) {
        std::string name = JsonString(msg.content, "username");
        std::string password = JsonString(msg.content, "password");
        std::string role = JsonString(msg.content, "role");
        if(role.empty())
            role = "user";
        if(name.empty() || password.empty()) {
            SendError(response, 400, "username/password required");
            return;
        }
        std::string createError;
        if(auth->CreateUser(name, password, role, true, createError)) {
            AuditAdmin("user.create", name, true, "角色 " + role);
            SendOk(response, 201, "created");
        }
        else {
            if(createError.empty())
                createError = "创建失败";
            AuditAdmin("user.create", name, false, createError);
            SendError(response, 400, createError.c_str());
        }
        return;
    }

    if(msg.method == METHOD::DEL) {
        const std::string removed = UrlDecode(QueryValue(query, "name"));
        if(auth->RemoveUser(removed)) {
            if(auto* mounts = dynamic_cast<CMountManager*>(m_app->FindModule("mount")))
                mounts->RemoveUserAcls(removed);
            AuditAdmin("user.remove", removed, true);
            SendOk(response, 200, "removed");
        }
        else
            SendError(response, 404, "not found");
        return;
    }

    SendError(response, 405, "method not allowed");
}


void CApiServer::HandleSessions(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                                uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }
    User user;
    if(m_authRequired && !Authorize(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }

    if(msg.method == METHOD::GET) {
        const bool isAdmin = user.role == "admin";
        const std::string currentId = auth->SessionIdOf(ExtractToken(msg, query));
        cJSON* root = cJSON_CreateArray();
        for(const auto& session : auth->ListSessions(isAdmin ? "" : user.name)) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "id", session.id.c_str());
            cJSON_AddStringToObject(item, "user", session.user.c_str());
            cJSON_AddStringToObject(item, "role", session.role.c_str());
            cJSON_AddStringToObject(item, "ip", session.ip.c_str());
            cJSON_AddNumberToObject(item, "createdAt", static_cast<double>(session.createdAt));
            cJSON_AddNumberToObject(item, "lastSeenAt", static_cast<double>(session.lastSeenAt));
            cJSON_AddNumberToObject(item, "expiresAt", static_cast<double>(session.expiresAt));
            cJSON_AddBoolToObject(item, "current", session.id == currentId);
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(msg.method == METHOD::DEL) {
        const std::string id = UrlDecode(QueryValue(query, "id"));
        std::string error;
        if(!auth->KickSession(id, user.name, user.role == "admin", error)) {
            AuditAdmin("session.kick", id, false, error);
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("session.kick", id, true);
        SendOk(response, 200, "kicked");
        return;
    }

    SendError(response, 405, "method not allowed");
}

void CApiServer::HandleApiTokens(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                                 uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }
    User user;
    if(m_authRequired && !Authorize(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }

    if(msg.method == METHOD::GET) {
        const bool isAdmin = user.role == "admin";
        cJSON* root = cJSON_CreateArray();
        for(const auto& token : auth->ListApiTokens(isAdmin ? "" : user.name)) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddNumberToObject(item, "id", static_cast<double>(token.id));
            cJSON_AddStringToObject(item, "name", token.name.c_str());
            cJSON_AddStringToObject(item, "user", token.user.c_str());
            cJSON_AddStringToObject(item, "scope", token.scope.c_str());
            cJSON_AddStringToObject(item, "prefix", token.prefix.c_str());
            cJSON_AddNumberToObject(item, "expiresAt", static_cast<double>(token.expiresAt));
            cJSON_AddNumberToObject(item, "createdAt", static_cast<double>(token.createdAt));
            cJSON_AddNumberToObject(item, "lastUsedAt", static_cast<double>(token.lastUsedAt));
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(msg.method == METHOD::POST) {
        const std::string name = JsonString(msg.content, "name");
        std::string scope = JsonString(msg.content, "scope");
        int64_t expiresSec = 0;
        {
            cJSON* body = cJSON_Parse(msg.content.c_str());
            if(body != nullptr) {
                cJSON* item = cJSON_GetObjectItemCaseSensitive(body, "expiresSec");
                if(cJSON_IsNumber(item))
                    expiresSec = static_cast<int64_t>(item->valuedouble);
                cJSON_Delete(body);
            }
        }
        if(name.empty()) {
            SendError(response, 400, "缺少名称");
            return;
        }
        if(scope != "read" && scope != "ai")
            scope = "full";
        // ai 范围 Token 能读写全部 AI 结果与媒体路径：仅管理员可创建
        if(scope == "ai" && user.role != "admin") {
            SendError(response, 403, "forbidden");
            return;
        }
        const int64_t expiresAt = expiresSec > 0
                                      ? static_cast<int64_t>(std::time(nullptr)) + expiresSec
                                      : 0;
        std::string token, error;
        if(!auth->CreateApiToken(user.name, name, scope, expiresAt, token, error)) {
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("apitoken.create", name, true, scope);
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddStringToObject(root, "token", token.c_str());   // 仅此一次返回完整令牌
        cJSON_AddStringToObject(root, "scope", scope.c_str());
        cJSON_AddNumberToObject(root, "expiresAt", static_cast<double>(expiresAt));
        SendJson(response, root, 201);
        cJSON_Delete(root);
        return;
    }

    if(msg.method == METHOD::DEL) {
        const int64_t id = std::strtoll(UrlDecode(QueryValue(query, "id")).c_str(), nullptr, 10);
        std::string error;
        if(!auth->RemoveApiToken(id, user.name, user.role == "admin", error)) {
            AuditAdmin("apitoken.remove", std::to_string(id), false, error);
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("apitoken.remove", std::to_string(id), true);
        SendOk(response, 200, "removed");
        return;
    }

    SendError(response, 405, "method not allowed");
}

void CApiServer::HandleTwoFactor(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                                 uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }
    User user;
    std::string query;
    {
        const size_t qpos = msg.path.find('?');
        if(qpos != std::string::npos)
            query = msg.path.substr(qpos + 1);
    }
    if(m_authRequired && !Authorize(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    if(msg.method != METHOD::POST) {
        SendError(response, 405, "method not allowed");
        return;
    }

    if(path == "/api/2fa/status" || path == "/api/2fa/setup") {
        if(path == "/api/2fa/status") {
            cJSON* root = cJSON_CreateObject();
            cJSON_AddBoolToObject(root, "enabled", auth->TwoFactorEnabled(user.name));
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        std::string secret, otpauth;
        if(!auth->StartTwoFactorSetup(user.name, secret, otpauth)) {
            SendError(response, 409, "已启用 2FA，请先关闭");
            return;
        }
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddStringToObject(root, "secret", secret.c_str());
        cJSON_AddStringToObject(root, "otpauth", otpauth.c_str());
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/2fa/enable") {
        const std::string code = JsonString(msg.content, "code");
        std::vector<std::string> recovery;
        std::string error;
        if(!auth->EnableTwoFactor(user.name, code, recovery, error)) {
            AuditAdmin("2fa.enable", user.name, false, error);
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("2fa.enable", user.name, true);
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON* arr = cJSON_CreateArray();
        for(const auto& item : recovery)
            cJSON_AddItemToArray(arr, cJSON_CreateString(item.c_str()));
        cJSON_AddItemToObject(root, "recoveryCodes", arr);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/2fa/disable") {
        const std::string password = JsonString(msg.content, "password");
        const std::string code = JsonString(msg.content, "code");
        std::string error;
        if(!auth->DisableTwoFactor(user.name, password, code, error)) {
            AuditAdmin("2fa.disable", user.name, false, error);
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("2fa.disable", user.name, true);
        SendOk(response, 200, "disabled");
        return;
    }

    SendError(response, 404, "not found");
}

void CApiServer::HandleLogin2FA(uvNetPlus::Http::CHttpMsg& msg,
                                uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    if(msg.method != METHOD::POST) {
        SendError(response, 405, "method not allowed");
        return;
    }
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }
    const std::string challenge = JsonString(msg.content, "challenge");
    const std::string code = JsonString(msg.content, "code");
    std::string reason;
    const std::string token = auth->LoginTwoFactor(challenge, code, &reason);
    if(token.empty()) {
        SendError(response, 401, reason.empty() ? "验证失败" : reason.c_str());
        return;
    }
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "token", token.c_str());
    cJSON_AddNumberToObject(root, "expiresIn", m_sessionTtl);
    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::HandleSettings(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                                uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    (void)query;

    auto jsonNumber = [&msg](const char* key, int fallback) -> int {
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr)
            return fallback;
        cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
        int value = cJSON_IsNumber(item) ? static_cast<int>(item->valuedouble) : fallback;
        cJSON_Delete(body);
        return value;
    };
    auto jsonText = [&msg](const char* key) -> std::string {
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr)
            return "";
        cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
        std::string value = cJSON_IsString(item) ? item->valuestring : "";
        cJSON_Delete(body);
        return value;
    };
    auto hasField = [&msg](const char* key) -> bool {
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr)
            return false;
        const bool found = cJSON_GetObjectItemCaseSensitive(body, key) != nullptr;
        cJSON_Delete(body);
        return found;
    };

    if(msg.method == METHOD::GET) {
        CConfig::Reload();                       // 以磁盘上的当前值为准
        cJSON* root = cJSON_CreateObject();
        cJSON* media = cJSON_CreateObject();
        cJSON_AddStringToObject(media, "scanDir", CConfig::Get("Media", "scanDir", "./media").c_str());
        cJSON_AddNumberToObject(media, "scanInterval", CConfig::GetInt("Media", "scanInterval", 300));
        cJSON_AddBoolToObject(media, "incremental", CConfig::GetBool("Media", "incremental", true));
        cJSON_AddNumberToObject(media, "thumbSize", CConfig::GetInt("Media", "thumbSize", 320));
        cJSON_AddStringToObject(media, "thumbDir", CConfig::Get("Media", "thumbDir", "./data/thumbs").c_str());
        cJSON_AddItemToObject(root, "media", media);

        cJSON* metadata = cJSON_CreateObject();
        cJSON_AddStringToObject(metadata, "provider", CConfig::Get("Metadata", "provider", "off").c_str());
        cJSON_AddStringToObject(metadata, "tmdbApiKey", CConfig::Get("Metadata", "tmdbApiKey", "").c_str());
        cJSON_AddStringToObject(metadata, "tmdbAccessToken",
                                CConfig::Get("Metadata", "tmdbAccessToken", "").c_str());
        cJSON_AddStringToObject(metadata, "tmdbLanguage",
                                CConfig::Get("Metadata", "tmdbLanguage", "zh-CN").c_str());
        cJSON_AddBoolToObject(metadata, "autoScrape",
                              CConfig::GetBool("Metadata", "autoScrape", true));
        cJSON_AddItemToObject(root, "metadata", metadata);

        cJSON* storage = cJSON_CreateObject();
        cJSON_AddNumberToObject(storage, "pollInterval", CConfig::GetInt("Storage", "pollInterval", 30));
        cJSON_AddNumberToObject(storage, "smartInterval", CConfig::GetInt("Storage", "smartInterval", 0));
        cJSON_AddItemToObject(root, "storage", storage);

        // 网盘（Files）：根目录（用户网盘恒可写；本地文件夹在存储/文件设置中管理）
        cJSON* files = cJSON_CreateObject();
        cJSON_AddStringToObject(files, "root",
                                CConfig::Get("Files", "root", "./files").c_str());
        cJSON_AddItemToObject(root, "files", files);

        cJSON* web = cJSON_CreateObject();
        cJSON_AddNumberToObject(web, "sessionTtl", CConfig::GetInt("Web", "sessionTtl", 86400));
        cJSON_AddNumberToObject(web, "staticStreamMinBytes",
                                CConfig::GetInt("Web", "staticStreamMinBytes", 1024 * 1024));
        cJSON_AddItemToObject(root, "web", web);

        // 内存占用（Core 节；mallopt/trim 在进程启动时读取，改动需重启进程）
        cJSON* core = cJSON_CreateObject();
        cJSON_AddNumberToObject(core, "mallocArenaMax",
                                CConfig::GetInt("Core", "mallocArenaMax", 0));
        cJSON_AddNumberToObject(core, "trimIntervalSec",
                                CConfig::GetInt("Core", "trimIntervalSec", 15));
        cJSON_AddNumberToObject(core, "trimQuietSec",
                                CConfig::GetInt("Core", "trimQuietSec", 30));
        cJSON_AddNumberToObject(core, "threadPoolSize",
                                CConfig::GetInt("Core", "threadPoolSize", 8));
        cJSON_AddItemToObject(root, "core", core);

        cJSON* notifyObj = cJSON_CreateObject();
        cJSON_AddNumberToObject(notifyObj, "diskFreePercent",
                                CConfig::GetInt("Notify", "diskFreePercent", 10));
        cJSON_AddBoolToObject(notifyObj, "smartFail",
                              CConfig::GetBool("Notify", "smartFail", true));
        cJSON_AddBoolToObject(notifyObj, "smartWarn",
                              CConfig::GetBool("Notify", "smartWarn", true));
        cJSON_AddBoolToObject(notifyObj, "backupFail",
                              CConfig::GetBool("Notify", "backupFail", true));
        cJSON_AddNumberToObject(notifyObj, "silenceSec",
                                CConfig::GetInt("Notify", "silenceSec", 3600));
        cJSON_AddNumberToObject(notifyObj, "historyRetentionDays",
                                CConfig::GetInt("Notify", "historyRetentionDays", 30));
        cJSON_AddItemToObject(root, "notify", notifyObj);

        cJSON* authObj = cJSON_CreateObject();
        cJSON_AddNumberToObject(authObj, "auditRetentionDays",
                                CConfig::GetInt("Auth", "auditRetentionDays", 90));
        cJSON_AddItemToObject(root, "auth", authObj);

        // 端口集中展示（设置页「网络端口」一节统一编辑）
        cJSON* ports = cJSON_CreateObject();
        cJSON_AddNumberToObject(ports, "webPort", CConfig::GetInt("Web", "port", 8080));
        cJSON_AddNumberToObject(ports, "tlsRedirectPort",
                                CConfig::GetInt("Web", "tlsRedirectPort", 0));
        cJSON_AddNumberToObject(ports, "ftpPort", CConfig::GetInt("Share", "ftpPort", 2121));
        cJSON_AddNumberToObject(ports, "webdavPort",
                                CConfig::GetInt("Share", "webdavPort", 0));
        cJSON_AddNumberToObject(ports, "sftpPort", CConfig::GetInt("Share", "sftpPort", 2022));
        cJSON_AddNumberToObject(ports, "smbPort", CConfig::GetInt("Share", "smbPort", 445));
        cJSON_AddNumberToObject(ports, "wsdPort", CConfig::GetInt("Share", "wsdPort", 3702));
        cJSON_AddNumberToObject(ports, "nbnsPort", CConfig::GetInt("Share", "nbnsPort", 137));
        cJSON_AddBoolToObject(ports, "discover", CConfig::GetBool("Share", "discover", false));
        cJSON_AddNumberToObject(ports, "discoverMetaPort",
                                CConfig::GetInt("Share", "discoverMetaPort", 5357));
        cJSON_AddNumberToObject(ports, "rdeskPort", CConfig::GetInt("RDesk", "port", 21116));
        cJSON_AddNumberToObject(ports, "rdeskRelayPort",
                                CConfig::GetInt("RDesk", "relayPort", 21117));
        cJSON_AddNumberToObject(ports, "rdeskApiPort",
                                CConfig::GetInt("RDesk", "apiPort", 21114));
        cJSON_AddNumberToObject(ports, "btPort",
                                CConfig::GetInt("Download", "listenPort", 6881));
        cJSON_AddNumberToObject(ports, "btPortMax",
                                CConfig::GetInt("Download", "listenPortMax", 6891));
        cJSON_AddNumberToObject(ports, "smtpPort", CConfig::GetInt("Notify", "smtpPort", 0));
        cJSON_AddItemToObject(root, "ports", ports);

        // 需重启才能生效的设置（只读展示）
        cJSON* restart = cJSON_CreateObject();
        cJSON* share = cJSON_CreateObject();
        cJSON_AddNumberToObject(share, "ftpPort", CConfig::GetInt("Share", "ftpPort", 2121));
        cJSON_AddNumberToObject(share, "webdavPort", CConfig::GetInt("Share", "webdavPort", 8081));
        cJSON_AddNumberToObject(share, "sftpPort", CConfig::GetInt("Share", "sftpPort", 2022));
        cJSON_AddNumberToObject(share, "smbPort", CConfig::GetInt("Share", "smbPort", 445));
        cJSON_AddItemToObject(restart, "share", share);
        cJSON* webR = cJSON_CreateObject();
        cJSON_AddNumberToObject(webR, "port", m_port);
        cJSON_AddBoolToObject(webR, "tls", m_tls);
        cJSON_AddStringToObject(webR, "scheme", Scheme().c_str());
        cJSON_AddNumberToObject(webR, "tlsRedirectPort", m_tlsRedirectPort);
        cJSON_AddItemToObject(restart, "web", webR);
        cJSON* live = cJSON_CreateObject();
        bool haveLive = false;
        // 读取 linas-share 写回的生效端口（跨进程）
        const auto addState = [&live, &haveLive](const std::string& path) {
            std::ifstream in(path);
            std::string line;
            while(std::getline(in, line)) {
                const size_t eq = line.find('=');
                if(eq == std::string::npos || line.rfind("seen", 0) == 0)
                    continue;
                cJSON_AddNumberToObject(live, line.substr(0, eq).c_str(),
                                        std::atoi(line.c_str() + eq + 1));
                haveLive = true;
            }
        };
        addState(CShareManager::StateFilePath(CConfig::File()));
        if(!haveLive) {
            if(auto* shareMod = dynamic_cast<CShareManager*>(m_app->FindModule("share"))) {
                for(const auto& kv : shareMod->LivePorts()) {
                    cJSON_AddNumberToObject(live, kv.first.c_str(), kv.second);
                    haveLive = true;
                }
            }
        }
        if(haveLive)
            cJSON_AddItemToObject(restart, "shareLive", live);
        else
            cJSON_Delete(live);
        cJSON_AddItemToObject(root, "restartRequired", restart);

        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(msg.method != METHOD::POST) {
        SendError(response, 405, "method not allowed");
        return;
    }

    // 收集变更（仅接受白名单字段）
    std::vector<CConfigWriter::SectionValues> values;
    std::vector<std::string> changed;
    CConfigWriter::SectionValues mediaValues{"Media", {}};
    CConfigWriter::SectionValues storageValues{"Storage", {}};
    CConfigWriter::SectionValues webValues{"Web", {}};
    std::string error;

    if(hasField("scanDir") || hasField("scanInterval") || hasField("incremental")
       || hasField("thumbSize")) {
        auto* media = dynamic_cast<CMediaLibrary*>(m_app->FindModule("media"));
        CConfig::Reload();
        const std::string scanDir = hasField("scanDir") ? jsonText("scanDir")
                                                        : CConfig::Get("Media", "scanDir", "./media");
        const int interval = hasField("scanInterval") ? jsonNumber("scanInterval", 300)
                                                      : CConfig::GetInt("Media", "scanInterval", 300);
        const int thumbSize = hasField("thumbSize") ? jsonNumber("thumbSize", 320)
                                                    : CConfig::GetInt("Media", "thumbSize", 320);
        bool incremental = hasField("incremental")
                               ? jsonNumber("incremental", 1) != 0
                               : CConfig::GetBool("Media", "incremental", true);
        if(scanDir.empty()) {
            SendError(response, 400, "scanDir 不能为空");
            return;
        }
        if(interval < 0 || interval > 86400) {
            SendError(response, 400, "scanInterval 需为 0-86400 秒");
            return;
        }
        if(thumbSize < 0 || thumbSize > 4096) {
            SendError(response, 400, "thumbSize 需为 0-4096 像素");
            return;
        }
        std::error_code ec;
        if(!fs::exists(scanDir, ec) || !fs::is_directory(scanDir, ec)) {
            SendError(response, 400, "scanDir 不存在或不是目录");
            return;
        }
        mediaValues.second = {{"scanDir", scanDir},
                              {"scanInterval", std::to_string(interval)},
                              {"incremental", incremental ? "true" : "false"},
                              {"thumbSize", std::to_string(thumbSize)}};
        changed.push_back("media");
        values.push_back(mediaValues);
        if(media == nullptr)
            changed.push_back("media（本进程未加载，已写配置，其它进程重启后生效）");
    }

    CConfigWriter::SectionValues metadataValues{"Metadata", {}};
    if(hasField("provider"))
        metadataValues.second.push_back({"provider", jsonText("provider")});
    if(hasField("tmdbApiKey"))
        metadataValues.second.push_back({"tmdbApiKey", jsonText("tmdbApiKey")});
    if(hasField("tmdbAccessToken"))
        metadataValues.second.push_back({"tmdbAccessToken", jsonText("tmdbAccessToken")});
    if(hasField("tmdbLanguage"))
        metadataValues.second.push_back({"tmdbLanguage", jsonText("tmdbLanguage")});
    if(hasField("autoScrape"))
        metadataValues.second.push_back({"autoScrape",
                                         jsonNumber("autoScrape", 1) != 0 ? "true" : "false"});
    if(!metadataValues.second.empty()) {
        changed.push_back("metadata");
        values.push_back(metadataValues);
    }

    // 网盘（Files）：根目录（网盘恒可写，不再提供只读开关）
    CConfigWriter::SectionValues filesValues{"Files", {}};
    if(hasField("root")) {
        CConfig::Reload();
        const std::string root = jsonText("root");
        if(root.empty() || root == "/") {
            SendError(response, 400, "网盘根目录不能为空且不能是文件系统根");
            return;
        }
        std::error_code mkEc;
        fs::create_directories(root, mkEc);
        std::error_code ec;
        if(!fs::is_directory(root, ec)) {
            SendError(response, 400, ("网盘根目录不存在且无法创建: " + root).c_str());
            return;
        }
        filesValues.second.push_back({"root", root});
        changed.push_back("files");
        values.push_back(filesValues);
    }

    // 共享服务端口（需重启共享服务才生效；0 = 禁用，FTP 不支持 0）
    CConfigWriter::SectionValues shareValues{"Share", {}};
    if(hasField("ftpPort") || hasField("smbPort") || hasField("sftpPort")
       || hasField("webdavPort") || hasField("wsdPort") || hasField("nbnsPort")
       || hasField("discoverMetaPort") || hasField("discover")) {
        CConfig::Reload();
        auto portField = [&](const char* key, int fallback, bool allowZero) -> bool {
            if(!hasField(key))
                return true;
            const int v = jsonNumber(key, fallback);
            if(v < (allowZero ? 0 : 1) || v > 65535) {
                const std::string msg = std::string(key) +
                    (allowZero ? " 需为 0-65535（0=禁用）" : " 需为 1-65535");
                SendError(response, 400, msg.c_str());
                return false;
            }
            shareValues.second.push_back({key, std::to_string(v)});
            return true;
        };
        if(!portField("ftpPort", 2121, false))
            return;
        if(!portField("smbPort", 445, true))
            return;
        if(!portField("sftpPort", 2022, true))
            return;
        if(!portField("webdavPort", 0, true))
            return;
        if(!portField("wsdPort", 3702, true))
            return;
        if(!portField("nbnsPort", 137, true))
            return;
        if(!portField("discoverMetaPort", 5357, true))
            return;
        if(hasField("discover"))
            shareValues.second.push_back(
                {"discover", jsonNumber("discover", 0) != 0 ? "true" : "false"});
        if(!shareValues.second.empty()) {
            changed.push_back("share（需重启共享服务）");
            values.push_back(shareValues);
        }
    }

    // Web 监听端口 / HTTPS 跳转端口（需重启 Web 监听）
    if(hasField("webPort") || hasField("tlsRedirectPort")) {
        CConfigWriter::SectionValues webPortValues{"Web", {}};
        CConfig::Reload();
        if(hasField("webPort")) {
            const int v = jsonNumber("webPort", 8080);
            if(v < 1 || v > 65535) {
                SendError(response, 400, "Web 服务端口需为 1-65535");
                return;
            }
            webPortValues.second.push_back({"port", std::to_string(v)});
        }
        if(hasField("tlsRedirectPort")) {
            const int v = jsonNumber("tlsRedirectPort", 0);
            if(v < 0 || v > 65535) {
                SendError(response, 400, "HTTPS 跳转端口需为 0-65535（0=不启用）");
                return;
            }
            webPortValues.second.push_back({"tlsRedirectPort", std::to_string(v)});
        }
        changed.push_back("web（端口，需重启 Web 监听）");
        values.push_back(webPortValues);
    }

    // 远程桌面端口（需重启 linas-web）
    if(hasField("rdeskPort") || hasField("rdeskRelayPort") || hasField("rdeskApiPort")) {
        CConfig::Reload();
        const int port = hasField("rdeskPort")
            ? jsonNumber("rdeskPort", 21116) : CConfig::GetInt("RDesk", "port", 21116);
        const int relayPort = hasField("rdeskRelayPort")
            ? jsonNumber("rdeskRelayPort", 21117)
            : CConfig::GetInt("RDesk", "relayPort", 21117);
        const int apiPort = hasField("rdeskApiPort")
            ? jsonNumber("rdeskApiPort", 21114) : CConfig::GetInt("RDesk", "apiPort", 21114);
        // RustDesk 服务端固定占用 6 个监听端口：
        //   API = apiPort；UDP/TCP 信令 = port；NAT 测试/在线查询 = port-1；
        //   中继 = relayPort；WS 信令 = port+2；WS 中继 = relayPort+2。
        if(port < 2 || port > 65533) {
            SendError(response, 400, "信令端口需为 2-65533（自动占用 信令-1 与 信令+2）");
            return;
        }
        if(relayPort < 1 || relayPort > 65533) {
            SendError(response, 400, "中继端口需为 1-65533（自动占用 中继+2）");
            return;
        }
        if(apiPort < 0 || apiPort > 65535) {
            SendError(response, 400, "API 端口需为 0-65535（0 = 禁用）");
            return;
        }
        // 派生端口不能与其它监听端口重叠，否则启动时会因端口占用而失败
        const std::vector<std::pair<std::string, int>> listeners = {
            {"API", apiPort}, {"信令", port}, {"NAT 测试/在线查询", port - 1},
            {"中继", relayPort}, {"WS 信令", port + 2}, {"WS 中继", relayPort + 2},
        };
        for(size_t i = 0; i < listeners.size(); ++i) {
            if(listeners[i].second == 0)
                continue;
            for(size_t j = i + 1; j < listeners.size(); ++j) {
                if(listeners[j].second == 0)
                    continue;
                if(listeners[i].second == listeners[j].second) {
                    SendError(response, 400,
                              (listeners[i].first + " 与 " + listeners[j].first +
                               " 端口相同（" + std::to_string(listeners[i].second) +
                               "），请错开").c_str());
                    return;
                }
            }
        }
        CConfigWriter::SectionValues rdeskValues{"RDesk", {}};
        if(hasField("rdeskPort"))
            rdeskValues.second.push_back({"port", std::to_string(port)});
        if(hasField("rdeskRelayPort"))
            rdeskValues.second.push_back({"relayPort", std::to_string(relayPort)});
        if(hasField("rdeskApiPort"))
            rdeskValues.second.push_back({"apiPort", std::to_string(apiPort)});
        changed.push_back("rdesk（需重启 linas-web）");
        values.push_back(rdeskValues);
    }

    // BT 监听端口（需重启 linas-web）
    if(hasField("btPort") || hasField("btPortMax")) {
        CConfigWriter::SectionValues downloadValues{"Download", {}};
        CConfig::Reload();
        const int port = hasField("btPort")
            ? jsonNumber("btPort", 6881) : CConfig::GetInt("Download", "listenPort", 6881);
        const int maxPort = hasField("btPortMax")
            ? jsonNumber("btPortMax", 6891)
            : CConfig::GetInt("Download", "listenPortMax", 6891);
        if(port < 0 || port > 65535 || maxPort < 0 || maxPort > 65535) {
            SendError(response, 400, "BT 监听端口需为 0-65535（0=自动选择）");
            return;
        }
        if(port > 0 && maxPort > 0 && maxPort < port) {
            SendError(response, 400, "BT 端口上限不能小于起始端口");
            return;
        }
        if(hasField("btPort"))
            downloadValues.second.push_back({"listenPort", std::to_string(port)});
        if(hasField("btPortMax"))
            downloadValues.second.push_back({"listenPortMax", std::to_string(maxPort)});
        changed.push_back("download（端口，需重启 linas-web）");
        values.push_back(downloadValues);
    }

    if(hasField("pollInterval") || hasField("smartInterval")) {
        CConfig::Reload();
        const int poll = hasField("pollInterval") ? jsonNumber("pollInterval", 30)
                                                  : CConfig::GetInt("Storage", "pollInterval", 30);
        const int smart = hasField("smartInterval") ? jsonNumber("smartInterval", 0)
                                                    : CConfig::GetInt("Storage", "smartInterval", 0);
        if(poll < 0 || poll > 86400 || smart < 0 || smart > 86400) {
            SendError(response, 400, "周期需为 0-86400 秒");
            return;
        }
        storageValues.second = {{"pollInterval", std::to_string(poll)},
                                {"smartInterval", std::to_string(smart)}};
        changed.push_back("storage");
        values.push_back(storageValues);
    }

    if(hasField("sessionTtl") || hasField("staticStreamMinBytes")) {
        CConfig::Reload();
        if(hasField("sessionTtl")) {
            const int ttl = jsonNumber("sessionTtl", m_sessionTtl);
            if(ttl < 60 || ttl > 30 * 86400) {
                SendError(response, 400, "sessionTtl 需为 60 秒 - 30 天");
                return;
            }
            webValues.second = {{"sessionTtl", std::to_string(ttl)}};
            changed.push_back("web");
        }
        if(hasField("staticStreamMinBytes")) {
            const int v = jsonNumber("staticStreamMinBytes", 1024 * 1024);
            if(v < 0 || v > 64 * 1024 * 1024) {
                SendError(response, 400, "staticStreamMinBytes 需为 0-67108864（0=全部流式）");
                return;
            }
            webValues.second.push_back({"staticStreamMinBytes", std::to_string(v)});
            changed.push_back("web（静态流式阈值，重启 Web 监听生效）");
        }
        if(!webValues.second.empty())
            values.push_back(webValues);
    }

    // 内存占用（Core 节；mallopt/trim 在进程启动时读取，需重启进程生效）
    if(hasField("mallocArenaMax") || hasField("trimIntervalSec")
       || hasField("trimQuietSec") || hasField("threadPoolSize")) {
        CConfigWriter::SectionValues coreValues{"Core", {}};
        CConfig::Reload();
        auto intField = [&](const char* key, int fallback, int lo, int hi,
                            const char* range) -> bool {
            if(!hasField(key))
                return true;
            const int v = jsonNumber(key, fallback);
            if(v < lo || v > hi) {
                SendError(response, 400, range);
                return false;
            }
            coreValues.second.push_back({key, std::to_string(v)});
            return true;
        };
        if(!intField("mallocArenaMax", 0, 0, 16, "mallocArenaMax 需为 0-16（0=自动，按 CPU 核数）"))
            return;
        if(!intField("trimIntervalSec", 15, 0, 3600, "trimIntervalSec 需为 0-3600（0=关闭归还）"))
            return;
        if(!intField("trimQuietSec", 30, 0, 3600, "trimQuietSec 需为 0-3600（0=总是归还）"))
            return;
        if(!intField("threadPoolSize", 8, 1, 64, "threadPoolSize 需为 1-64"))
            return;
        if(!coreValues.second.empty()) {
            changed.push_back("core（内存占用，需重启 linas-web 进程）");
            values.push_back(coreValues);
        }
    }

    CConfigWriter::SectionValues notifyValues{"Notify", {}};
    if(hasField("diskFreePercent")) {
        const int pct = jsonNumber("diskFreePercent", 10);
        if(pct < 0 || pct > 100) {
            SendError(response, 400, "磁盘告警阈值需为 0-100（0=不检查）");
            return;
        }
        notifyValues.second.push_back({"diskFreePercent", std::to_string(pct)});
    }
    if(hasField("smartFail"))
        notifyValues.second.push_back({"smartFail",
                                       jsonNumber("smartFail", 1) != 0 ? "true" : "false"});
    if(hasField("smartWarn"))
        notifyValues.second.push_back({"smartWarn",
                                       jsonNumber("smartWarn", 1) != 0 ? "true" : "false"});
    if(hasField("backupFail"))
        notifyValues.second.push_back({"backupFail",
                                       jsonNumber("backupFail", 1) != 0 ? "true" : "false"});
    if(hasField("silenceSec")) {
        const int sec = jsonNumber("silenceSec", 3600);
        if(sec < 0 || sec > 7 * 86400) {
            SendError(response, 400, "通知静默期需为 0-604800 秒（0=不静默）");
            return;
        }
        notifyValues.second.push_back({"silenceSec", std::to_string(sec)});
    }
    if(hasField("historyRetentionDays")) {
        const int days = jsonNumber("historyRetentionDays", 30);
        if(days < 0 || days > 3650) {
            SendError(response, 400, "通知历史保留期需为 0-3650 天（0=永久）");
            return;
        }
        notifyValues.second.push_back({"historyRetentionDays", std::to_string(days)});
    }
    if(hasField("smtpPort")) {
        const int port = jsonNumber("smtpPort", 0);
        if(port < 0 || port > 65535) {
            SendError(response, 400, "SMTP 端口需为 0-65535（0=不发送邮件）");
            return;
        }
        notifyValues.second.push_back({"smtpPort", std::to_string(port)});
    }
    if(!notifyValues.second.empty()) {
        changed.push_back("notify");
        values.push_back(notifyValues);
    }

    CConfigWriter::SectionValues authValues{"Auth", {}};
    if(hasField("auditRetentionDays")) {
        const int days = jsonNumber("auditRetentionDays", 90);
        if(days < 0 || days > 3650) {
            SendError(response, 400, "审计保留期需为 0-3650 天");
            return;
        }
        authValues.second.push_back({"auditRetentionDays", std::to_string(days)});
    }
    if(!authValues.second.empty()) {
        changed.push_back("auth");
        values.push_back(authValues);
    }

    if(values.empty()) {
        SendError(response, 400, "没有可修改的字段");
        return;
    }
    if(!CConfig::SetRuntimeValues(values, error)) {
        AuditAdmin("settings.update", "config", false, error);
        SendError(response, 500, error.c_str());
        return;
    }

    // 热应用
    if(auto* media = dynamic_cast<CMediaLibrary*>(m_app->FindModule("media")))
        media->ReloadSettings(error);
    if(auto* storage = dynamic_cast<CStorageManager*>(m_app->FindModule("storage")))
        storage->ReloadSettings(error);
    m_sessionTtl = CConfig::GetInt("Web", "sessionTtl", m_sessionTtl);
    if(!notifyValues.second.empty()) {
        CConfig::Reload();
        CNotifier::Instance().ReloadRules();
    }
    if(!authValues.second.empty()) {
        if(auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"))) {
            CConfig::Reload();
            auth->SetAuditRetentionDays(CConfig::GetInt("Auth", "auditRetentionDays", 90));
            const int removed = auth->PruneAudit(auth->AuditRetentionDays());
            if(removed > 0)
                LINAS_INFO("审计保留期调整：清理 %d 条历史记录", removed);
        }
    }

    std::string joined;
    for(const auto& c : changed) {
        if(!joined.empty())
            joined += ",";
        joined += c;
    }
    AuditAdmin("settings.update", "config", true, "字段: " + joined);
    LINAS_INFO("运行时设置已更新: %s", joined.c_str());

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "result", "updated");
    cJSON* applied = cJSON_CreateArray();
    for(const auto& c : changed)
        cJSON_AddItemToArray(applied, cJSON_CreateString(c.c_str()));
    cJSON_AddItemToObject(root, "applied", applied);
    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::HandleRestart(const uvNetPlus::Http::CHttpMsg& msg,
                               uvNetPlus::Http::CHttpResponse& response) {
    std::string want = "share";
    {
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body != nullptr) {
            cJSON* item = cJSON_GetObjectItemCaseSensitive(body, "target");
            if(cJSON_IsString(item) && item->valuestring[0] != '\0')
                want = item->valuestring;
            cJSON_Delete(body);
        }
    }
    if(want != "share" && want != "web" && want != "all" && want != "app") {
        SendError(response, 400, "target 需为 share/web/all/app");
        return;
    }

    bool ok = true;
    std::string detail;
    cJSON* root = cJSON_CreateObject();
    cJSON* live = cJSON_CreateObject();

    if(want == "share" || want == "all") {
        // 共享服务可能在本进程（linas-share）或独立进程（linas-web 内嵌 share 时）。
        // 本进程非嵌入式 → 直接重启；否则先刷新内嵌视图，再通过控制套接字通知
        // 独立的 linas-share 重建监听（不再依赖 .restart 文件轮询）。
        auto* share = dynamic_cast<CShareManager*>(m_app->FindModule("share"));
        const bool localShare = share != nullptr && !share->Embedded();
        if(localShare) {
            std::string error;
            if(share->RestartServices(error)) {
                for(const auto& kv : share->LivePorts())
                    cJSON_AddNumberToObject(live, kv.first.c_str(), kv.second);
                detail += "共享服务已在本进程重启；";
            } else {
                ok = false;
                detail += "共享服务重启失败：" + error + "；";
            }
        } else {
            if(share != nullptr) {
                std::string error;
                if(!share->RestartServices(error))
                    LINAS_WARN("嵌入式共享重载失败: %s", error.c_str());
            }
            if(share == nullptr) {
                ok = false;
                detail += "共享模块未加载，无法通知 linas-share；";
            } else if(want == "share") {
                // 等独立进程应答后再返回（客户端需要知道端口是否真的重建成功）
                response.async = true;
                const bool scheduled = share->NotifyPeerRestart(
                    [this, responsePtr = &response](bool peerOk, const std::string& peerDetail,
                                                    const std::map<std::string, int>& ports) {
                        cJSON* body = cJSON_CreateObject();
                        cJSON* portJson = cJSON_CreateObject();
                        for(const auto& kv : ports)
                            cJSON_AddNumberToObject(portJson, kv.first.c_str(), kv.second);
                        cJSON_AddBoolToObject(body, "ok", peerOk);
                        cJSON_AddStringToObject(body, "target", "share");
                        cJSON_AddStringToObject(body, "detail", peerDetail.c_str());
                        cJSON_AddItemToObject(body, "ports", portJson);
                        AuditAdmin("settings.restart", "share", peerOk, peerDetail);
                        SendJson(*responsePtr, body, peerOk ? 200 : 503);
                        cJSON_Delete(body);
                    });
                if(!scheduled) {
                    ok = false;
                    detail += "无法通知 linas-share；";
                } else {
                    cJSON_Delete(root);
                    cJSON_Delete(live);
                    return;
                }
            } else {
                // all：尽力通知，不等待应答，随后继续重启 Web 监听
                share->NotifyPeerRestart(nullptr);
                detail += "已通知 linas-share 重启共享服务；";
            }
        }
    }
    if(want == "web" || want == "all") {
        // 应答写完后延迟重启（当前连接会断开，客户端需重连）；
        // 一次性定时器：回调内取消自身（id 存成员，避免捕获未赋值变量）
        m_restartTimer = m_app->Scheduler().Every(400, [this]() {
            m_app->Scheduler().Cancel(m_restartTimer);
            m_restartTimer = 0;
            RestartWebServer();
        });
        detail += "Web 监听将在 0.4 秒后重启（需重连）；";
    }
    if(want == "app") {
        // 端口等只能在进程启动时绑定的设置：优雅退出，由 systemd（Restart=always）拉起。
        m_app->Scheduler().Every(0x7FFFFFFF, [this]() { m_app->Stop(); }, 500);
        detail += "linas-web 将在 0.5 秒后重启（由 systemd 拉起）；";
    }

    cJSON_AddBoolToObject(root, "ok", ok);
    cJSON_AddStringToObject(root, "target", want.c_str());
    cJSON_AddStringToObject(root, "detail", detail.c_str());
    cJSON_AddItemToObject(root, "ports", live);
    AuditAdmin("settings.restart", want, ok, detail);
    SendJson(response, root, ok ? 200 : 500);
    cJSON_Delete(root);
}


namespace {

/** 审计动作是否属于「用户私有数据」（聚合外站、网盘、私有相册、下载、同步等）。
 *  管理员可以知道“发生过什么”，但看不到他人私有数据的对象与细节。 */
bool IsPrivateAuditAction(const std::string& action) {
    static const char* kPrefixes[] = {
        "mount.", "fs.", "file.", "album.", "photo.", "download.", "sync.",
    };
    for(const char* p : kPrefixes) {
        const size_t n = std::strlen(p);
        if(action.size() >= n && action.compare(0, n, p) == 0)
            return true;
    }
    return false;
}

} // namespace

void CApiServer::HandleAudit(const std::string& query, uvNetPlus::Http::CHttpResponse& response) {
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }
    const int limit = QueryInt(query, "limit", 100);
    const int offset = QueryInt(query, "offset", 0);
    const std::string userFilter = UrlDecode(QueryValue(query, "user"));
    cJSON* root = cJSON_CreateArray();
    const std::string me = m_currentUser;
    for(const auto& e : auth->ListAudit(limit, offset, userFilter)) {
        const bool priv = IsPrivateAuditAction(e.action) && !e.user.empty() && e.user != me;
        cJSON* item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "ts", static_cast<double>(e.ts));
        cJSON_AddStringToObject(item, "user", e.user.c_str());
        cJSON_AddStringToObject(item, "ip", e.ip.c_str());
        cJSON_AddStringToObject(item, "action", e.action.c_str());
        cJSON_AddStringToObject(item, "target", priv ? "（私有数据）" : e.target.c_str());
        cJSON_AddBoolToObject(item, "ok", e.ok);
        cJSON_AddStringToObject(item, "detail", priv ? "仅本人可见" : e.detail.c_str());
        if(priv)
            cJSON_AddBoolToObject(item, "private", true);
        cJSON_AddItemToArray(root, item);
    }
    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::HandleAuditStats(const std::string& query,
                                  uvNetPlus::Http::CHttpResponse& response) {
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }
    CAuthManager::AuditSummary sum;
    if(!auth->SummarizeAudit(QueryInt(query, "days", 14), sum)) {
        SendError(response, 500, "audit stats unavailable");
        return;
    }
    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "days", sum.days);
    cJSON_AddNumberToObject(root, "from", static_cast<double>(sum.from));
    cJSON_AddNumberToObject(root, "total", static_cast<double>(sum.total));
    cJSON_AddNumberToObject(root, "ok", static_cast<double>(sum.ok));
    cJSON_AddNumberToObject(root, "fail", static_cast<double>(sum.fail));
    cJSON* daily = cJSON_CreateArray();
    for(const auto& day : sum.daily) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "date", day.date.c_str());
        cJSON_AddNumberToObject(item, "total", static_cast<double>(day.total));
        cJSON_AddNumberToObject(item, "ok", static_cast<double>(day.ok));
        cJSON_AddNumberToObject(item, "fail", static_cast<double>(day.fail));
        cJSON_AddItemToArray(daily, item);
    }
    cJSON_AddItemToObject(root, "daily", daily);
    auto countList = [](const std::vector<CAuthManager::AuditSummary::Count>& items) {
        cJSON* arr = cJSON_CreateArray();
        for(const auto& one : items) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "name", one.name.c_str());
            cJSON_AddNumberToObject(node, "count", static_cast<double>(one.count));
            cJSON_AddItemToArray(arr, node);
        }
        return arr;
    };
    cJSON_AddItemToObject(root, "actions", countList(sum.actions));
    cJSON_AddItemToObject(root, "users", countList(sum.users));
    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::HandleAuditExport(const std::string& query,
                                   uvNetPlus::Http::CHttpResponse& response) {
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }
    const int64_t from = static_cast<int64_t>(QueryInt(query, "from", 0));
    int limit = QueryInt(query, "limit", 10000);
    if(limit <= 0 || limit > 100000)
        limit = 10000;
    const auto rows = auth->ListAuditRange(from, limit);

    auto csvField = [](const std::string& value) {
        std::string out = "\"";
        for(char c : value) {
            if(c == '"')
                out += "\"\"";
            else if(c == '\n' || c == '\r')
                out += ' ';
            else
                out += c;
        }
        out += '"';
        return out;
    };

    std::string csv = "\xEF\xBB\xBF";                  // UTF-8 BOM，便于 Excel 直接打开
    csv += "ts,time,user,ip,action,target,ok,detail\n";
    const std::string me = m_currentUser;
    for(const auto& e : rows) {
        char stamp[32] = {0};
        std::time_t t = static_cast<std::time_t>(e.ts);
        std::tm tm{};
        localtime_r(&t, &tm);
        std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &tm);
        // 他人私有数据：导出时同样脱敏（只保留动作与时间）
        const bool priv = IsPrivateAuditAction(e.action) && !e.user.empty() && e.user != me;
        csv += std::to_string(e.ts) + "," + csvField(stamp) + "," + csvField(e.user) + ","
               + csvField(e.ip) + "," + csvField(e.action) + ","
               + csvField(priv ? "（私有数据）" : e.target) + ","
               + (e.ok ? "1" : "0") + ","
               + csvField(priv ? "仅本人可见" : e.detail) + "\n";
    }

    AuditAdmin("audit.export", "audit_log", true,
               "导出 " + std::to_string(rows.size()) + " 条" + (from > 0 ? "（from=" + std::to_string(from) + "）" : ""));
    SendBinary(response, 200, "text/csv; charset=utf-8", csv,
               "Content-Disposition: attachment; filename=\"linas-audit.csv\"\r\n");
}

void CApiServer::HandleAuditPrune(uvNetPlus::Http::CHttpResponse& response) {
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }
    const int days = auth->AuditRetentionDays();
    const int removed = auth->PruneAudit(days);
    AuditAdmin("audit.prune", "audit_log", true,
               "保留 " + std::to_string(days) + " 天，清理 " + std::to_string(removed) + " 条");
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddNumberToObject(root, "retentionDays", days);
    cJSON_AddNumberToObject(root, "removed", removed);
    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::HandleSystem(uvNetPlus::Http::CHttpResponse& response)
{
    CConfig::Reload();                 // 配置摘要以磁盘当前值为准
    const auto uptime = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - m_started).count();

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "app", m_app->Name().c_str());
    cJSON_AddStringToObject(root, "version", Version());
    cJSON_AddNumberToObject(root, "uptime", static_cast<double>(uptime));
    cJSON_AddStringToObject(root, "host", m_host.c_str());
    cJSON_AddNumberToObject(root, "port", m_port);
    cJSON_AddStringToObject(root, "scheme", Scheme().c_str());   // http / https
    cJSON_AddBoolToObject(root, "tls", m_tls);
    cJSON_AddBoolToObject(root, "authRequired", m_authRequired);
    cJSON_AddStringToObject(root, "user", m_currentUser.c_str());

    if(m_currentRole != "admin") {
        // 普通用户：仅基本信息 + 媒体计数；配置/磁盘/模块细节不返回
        cJSON* rt = cJSON_CreateObject();
        cJSON_AddNumberToObject(rt, "media", static_cast<double>(m_store.CountMedia()));
        cJSON_AddItemToObject(root, "runtime", rt);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    // 本进程已加载的模块（决定本进程实际提供哪些服务）
    cJSON* modules = cJSON_CreateArray();
    for(const auto& name : m_app->ModuleNames())
        cJSON_AddItemToArray(modules, cJSON_CreateString(name.c_str()));
    cJSON_AddItemToObject(root, "modules", modules);

    // 数据库结构版本（各模块自报）
    {
        cJSON* schema = cJSON_CreateObject();
        {
            CDatabase db;
            if(db.Open(CApplication::DatabaseConfig())) {
                for(const auto& kv : CSchema::All(db))
                    cJSON_AddNumberToObject(schema, kv.first.c_str(), kv.second);
            }
        }
        cJSON_AddItemToObject(root, "schema", schema);
    }

    // 配置摘要（只读展示；改配置请编辑 conf 后重启对应程序）
    cJSON* config = cJSON_CreateObject();
    const DbConfig db = CApplication::DatabaseConfig();
    cJSON_AddStringToObject(config, "database", db.Describe().c_str());
    cJSON_AddStringToObject(config, "logFile", m_app->LogFilePath().c_str());

    cJSON* media = cJSON_CreateObject();
    cJSON_AddStringToObject(media, "scanDir", CConfig::Get("Media", "scanDir", "./media").c_str());
    cJSON_AddNumberToObject(media, "scanInterval",
                            CConfig::GetInt("Media", "scanInterval", 300));
    cJSON_AddNumberToObject(media, "thumbSize", CConfig::GetInt("Media", "thumbSize", 320));
    cJSON_AddBoolToObject(media, "incremental", CConfig::GetBool("Media", "incremental", true));
    cJSON_AddItemToObject(config, "media", media);

    cJSON* share = cJSON_CreateObject();
    cJSON_AddBoolToObject(share, "enable", CConfig::GetBool("Share", "enable", true));
    cJSON_AddNumberToObject(share, "ftpPort", CConfig::GetInt("Share", "ftpPort", 2121));
    cJSON_AddNumberToObject(share, "webdavPort", CConfig::GetInt("Share", "webdavPort", 8081));
    cJSON_AddNumberToObject(share, "sftpPort", CConfig::GetInt("Share", "sftpPort", 2022));
    cJSON_AddNumberToObject(share, "smbPort", CConfig::GetInt("Share", "smbPort", 445));
    cJSON_AddBoolToObject(share, "smbEncrypt", CConfig::GetBool("Share", "smbEncrypt", false));
    cJSON_AddBoolToObject(share, "smbOplocks", CConfig::GetBool("Share", "smbOplocks", false));
    cJSON_AddBoolToObject(share, "smbLeases", CConfig::GetBool("Share", "smbLeases", false));
    cJSON_AddBoolToObject(share, "smbCompress", CConfig::GetBool("Share", "smbCompress", false));
    cJSON_AddBoolToObject(share, "smbIpc", CConfig::GetBool("Share", "smbIpc", false));
    cJSON_AddStringToObject(share, "smbDomain",
                            CConfig::Get("Share", "smbDomain", "WORKGROUP").c_str());
    cJSON_AddBoolToObject(share, "discover", CConfig::GetBool("Share", "discover", false));
    cJSON_AddNumberToObject(share, "wsdPort", CConfig::GetInt("Share", "wsdPort", 3702));
    cJSON_AddNumberToObject(share, "nbnsPort", CConfig::GetInt("Share", "nbnsPort", 137));
    cJSON_AddItemToObject(config, "share", share);

    cJSON* web = cJSON_CreateObject();
    cJSON_AddStringToObject(web, "staticDir", m_staticDir.c_str());
    cJSON_AddNumberToObject(web, "sessionTtl", m_sessionTtl);
    cJSON_AddItemToObject(config, "web", web);
    cJSON_AddItemToObject(root, "config", config);

    // 运行时概览：磁盘 / 存储池卷 / 媒体库
    cJSON* runtime = cJSON_CreateObject();
    cJSON_AddNumberToObject(runtime, "media", static_cast<double>(m_store.CountMedia()));
    if(auto* storage = dynamic_cast<CStorageManager*>(m_app->FindModule("storage"))) {
        cJSON* disks = cJSON_CreateArray();
        for(const auto& disk : storage->Disks()) {
            cJSON* d = cJSON_CreateObject();
            cJSON_AddStringToObject(d, "mountPoint", disk.mountPoint.c_str());
            cJSON_AddNumberToObject(d, "total", static_cast<double>(disk.totalBytes));
            cJSON_AddNumberToObject(d, "free", static_cast<double>(disk.freeBytes));
            cJSON_AddItemToArray(disks, d);
        }
        cJSON_AddItemToObject(runtime, "disks", disks);
        cJSON_AddNumberToObject(runtime, "pools", static_cast<double>(storage->ListPools().size()));
        cJSON_AddNumberToObject(runtime, "volumes",
                                static_cast<double>(storage->ListVolumes().size()));
    }
    cJSON_AddItemToObject(root, "runtime", runtime);

    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::HandleSystemDb(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                                uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    (void)query;

    // 公共字段：文件/页统计 + 缓存的完整性结果与缩略图统计
    auto fill = [this](cJSON* root, const CMetadataStore::DbDiagnostics& d, bool quickChecked) {
        cJSON_AddStringToObject(root, "backend", d.backend.c_str());
        cJSON_AddBoolToObject(root, "sqlite", d.sqlite);
        cJSON_AddStringToObject(root, "path", d.path.c_str());
        cJSON_AddNumberToObject(root, "fileBytes", static_cast<double>(d.fileBytes));
        cJSON_AddNumberToObject(root, "walBytes", static_cast<double>(d.walBytes));
        cJSON_AddNumberToObject(root, "shmBytes", static_cast<double>(d.shmBytes));
        cJSON_AddNumberToObject(root, "pageSize", static_cast<double>(d.pageSize));
        cJSON_AddNumberToObject(root, "pageCount", static_cast<double>(d.pageCount));
        cJSON_AddNumberToObject(root, "freelist", static_cast<double>(d.freelist));
        cJSON_AddStringToObject(root, "journalMode", d.journalMode.c_str());
        const std::string& quick = quickChecked ? d.quickCheck : m_dbHealth.quickCheck;
        cJSON_AddStringToObject(root, "quickCheck", quick.c_str());
        cJSON_AddNumberToObject(root, "quickCheckAt",
            static_cast<double>(quickChecked ? d.checkedAt : m_dbHealth.checkedAt));
        cJSON_AddNumberToObject(root, "missingThumbs",
                                static_cast<double>(m_dbHealth.missingThumbs));
        cJSON_AddNumberToObject(root, "thumbsChecked",
                                static_cast<double>(m_dbHealth.thumbsChecked));
        cJSON_AddNumberToObject(root, "thumbsCheckedAt",
                                static_cast<double>(m_dbHealth.thumbsCheckedAt));
    };
    auto elapsedMs = [](std::chrono::steady_clock::time_point start) {
        return static_cast<double>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count());
    };

    if(msg.method == METHOD::GET) {
        const auto d = m_store.Diagnostics(false);
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", m_dbHealth.ok);
        fill(root, d, false);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    if(msg.method != METHOD::POST) {
        SendError(response, 405, "method not allowed");
        return;
    }
    if(!m_currentAdmin) {
        SendError(response, 403, "forbidden");
        return;
    }

    std::string action;
    cJSON* body = cJSON_Parse(msg.content.c_str());
    if(body != nullptr) {
        cJSON* item = cJSON_GetObjectItemCaseSensitive(body, "action");
        if(cJSON_IsString(item))
            action = item->valuestring;
        cJSON_Delete(body);
    }
    if(action != "check" && action != "optimize" && action != "vacuum") {
        SendError(response, 400, "action 必须是 check/optimize/vacuum");
        return;
    }

    const auto start = std::chrono::steady_clock::now();

    if(action == "check") {
        // 完整性检查 + 缩略图缺失统计，并写入健康缓存（/api/health 与通知复用）
        const auto d = m_store.Diagnostics(true);
        long long checked = 0;
        const long long missing = m_store.CountMissingThumbs(checked);
        m_dbHealth.ok = d.ok && missing >= 0;
        m_dbHealth.quickCheck = d.quickCheck;
        m_dbHealth.checkedAt = d.checkedAt;
        if(missing >= 0) {
            m_dbHealth.missingThumbs = missing;
            m_dbHealth.thumbsChecked = checked;
            m_dbHealth.thumbsCheckedAt = d.checkedAt;
        }
        std::string error;
        if(!d.ok)
            error = d.quickCheck;
        else if(missing < 0)
            error = "缩略图扫描失败";

        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "action", action.c_str());
        cJSON_AddBoolToObject(root, "ok", m_dbHealth.ok);
        if(!error.empty())
            cJSON_AddStringToObject(root, "error", error.c_str());
        fill(root, d, true);
        cJSON_AddNumberToObject(root, "durationMs", elapsedMs(start));
        AuditAdmin("db.check", "database", m_dbHealth.ok, error.empty() ? d.quickCheck : error);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    // optimize / vacuum：仅 sqlite 支持（mysql 返回 400 与原因）
    std::string error;
    const bool ok = action == "optimize" ? m_store.Optimize(error) : m_store.Vacuum(error);
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "action", action.c_str());
    cJSON_AddBoolToObject(root, "ok", ok);
    if(!error.empty())
        cJSON_AddStringToObject(root, "error", error.c_str());
    fill(root, m_store.Diagnostics(false), false);
    cJSON_AddNumberToObject(root, "durationMs", elapsedMs(start));
    AuditAdmin("db." + action, "database", ok, error);
    SendJson(response, root, ok ? 200 : 400);
    cJSON_Delete(root);
}

void CApiServer::RunDbMaintenance(bool deep) {
    // 每日：optimize 统计 +（深检时）quick_check + 缩略图缺失统计；结果缓存给 /api/health
    const auto probe = m_store.Diagnostics(false);
    if(probe.sqlite) {
        std::string error;
        if(m_store.Optimize(error))
            LINAS_INFO("数据库维护：PRAGMA optimize 完成");
        else
            LINAS_WARN("数据库维护：PRAGMA optimize 失败（%s）", error.c_str());
    }
    if(deep) {
        const auto d = m_store.Diagnostics(true);
        m_dbHealth.ok = d.ok;
        m_dbHealth.quickCheck = d.quickCheck;
        m_dbHealth.checkedAt = d.checkedAt;
        if(!d.ok)
            LINAS_WARN("数据库维护：quick_check 失败（%s）", d.quickCheck.c_str());
    }

    long long checked = 0;
    const long long missing = m_store.CountMissingThumbs(checked);
    if(missing >= 0) {
        m_dbHealth.missingThumbs = missing;
        m_dbHealth.thumbsChecked = checked;
        m_dbHealth.thumbsCheckedAt = static_cast<int64_t>(std::time(nullptr));
        if(missing > 0)
            LINAS_WARN("数据库维护：缩略图缺失 %lld / %lld（可在系统页重新检查）",
                       missing, checked);
    } else {
        LINAS_WARN("数据库维护：缩略图统计失败");
    }
}

void CApiServer::HandleLogs(const std::string& query, uvNetPlus::Http::CHttpResponse& response)
{
    int lines = QueryInt(query, "lines", 200);
    if(lines <= 0)
        lines = 200;
    if(lines > 500)
        lines = 500;                    // 限制返回量

    const std::string logFile = m_app->LogFilePath();
    if(logFile.empty()) {
        SendError(response, 503, "log file not configured");
        return;
    }
    std::ifstream in(logFile, std::ios::binary);
    if(!in.is_open()) {
        SendError(response, 404, "log file not found");
        return;
    }
    // 从文件尾向前扫描取最后 lines 行（避免整文件读入内存）
    in.seekg(0, std::ios::end);
    const std::streamoff size = in.tellg();
    const std::streamoff window = 256 * 1024;   // 最多回看 256 KiB
    const std::streamoff begin = size > window ? size - window : 0;
    in.seekg(begin);
    std::string buf(static_cast<size_t>(size - begin), '\0');
    in.read(&buf[0], static_cast<std::streamsize>(buf.size()));
    buf.resize(static_cast<size_t>(in.gcount()));

    std::vector<std::string> all;
    std::string cur;
    for(char c : buf) {
        if(c == '\n') {
            all.push_back(cur);
            cur.clear();
        } else if(c != '\r') {
            cur.push_back(c);
        }
    }
    if(!cur.empty())
        all.push_back(cur);
    const size_t from = all.size() > static_cast<size_t>(lines)
                            ? all.size() - static_cast<size_t>(lines) : 0;

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "file", logFile.c_str());
    cJSON_AddNumberToObject(root, "total", static_cast<double>(all.size()));
    cJSON_AddBoolToObject(root, "truncated", begin > 0);
    cJSON* arr = cJSON_CreateArray();
    for(size_t i = from; i < all.size(); ++i)
        cJSON_AddItemToArray(arr, cJSON_CreateString(all[i].c_str()));
    cJSON_AddItemToObject(root, "lines", arr);
    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::HandleShares(uvNetPlus::Http::CHttpResponse& response)
{
    // 以磁盘上的当前配置为准（写回共享/设置后本进程快照可能滞后）
    CConfig::Reload();
    User user;
    user.name = m_currentUser;
    user.role = m_currentRole;
    const bool admin = m_currentRole == "admin";

    cJSON* root = cJSON_CreateArray();
    for(const auto& share : ParseSharesFromConfig()) {
        const bool canRead = ShareAllows(user, share);
        if(!admin && !canRead)
            continue;

        cJSON* item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "name", share.name.c_str());
        cJSON_AddStringToObject(item, "protocol", share.protocol.c_str());
        cJSON_AddBoolToObject(item, "canRead", canRead);
        cJSON_AddBoolToObject(item, "canWrite", ShareAllowsWrite(user, share));
        cJSON_AddBoolToObject(item, "smbEncrypt", share.smbEncrypt);
        cJSON_AddBoolToObject(item, "guestOk", share.guestOk);
        cJSON_AddBoolToObject(item, "guestWrite", share.guestWrite);
        std::error_code ec;
        cJSON_AddBoolToObject(item, "pathExists", fs::exists(share.path, ec));
        if(admin) {
            // 服务器目录与授权名单只有管理员可见
            cJSON_AddStringToObject(item, "path", share.path.c_str());
            auto addList = [item](const char* key, const std::vector<std::string>& values) {
                cJSON* arr = cJSON_CreateArray();
                for(const auto& value : values)
                    cJSON_AddItemToArray(arr, cJSON_CreateString(value.c_str()));
                cJSON_AddItemToObject(item, key, arr);
            };
            addList("readUsers", share.readUsers);
            addList("writeUsers", share.writeUsers);
            addList("readGroups", share.readGroups);
            addList("writeGroups", share.writeGroups);
        }
        cJSON_AddItemToArray(root, item);
    }
    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::HandleStorage(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                               const std::string& query, uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;

    auto* storage = dynamic_cast<CStorageManager*>(m_app->FindModule("storage"));
    if(storage == nullptr) {
        SendError(response, 503, "storage module not available");
        return;
    }

    auto jsonField = [&msg](const char* key) -> std::string {
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr)
            return "";
        cJSON* item = cJSON_GetObjectItemCaseSensitive(body, key);
        std::string value = cJSON_IsString(item) ? item->valuestring : "";
        cJSON_Delete(body);
        return value;
    };

    // ---- 存储池 ----
    if(path == "/api/storage/pools") {
        if(msg.method == METHOD::GET) {
            cJSON* root = cJSON_CreateArray();
            for(const auto& pool : storage->ListPools()) {
                cJSON* item = cJSON_CreateObject();
                cJSON_AddNumberToObject(item, "id", pool.id);
                cJSON_AddStringToObject(item, "name", pool.name.c_str());
                cJSON_AddStringToObject(item, "path", pool.path.c_str());
                cJSON_AddNumberToObject(item, "total", static_cast<double>(pool.totalBytes));
                cJSON_AddNumberToObject(item, "free", static_cast<double>(pool.freeBytes));
                cJSON_AddItemToArray(root, item);
            }
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        if(msg.method == METHOD::POST) {
            if(storage->CreatePool(jsonField("name"), jsonField("path"))) {
                AuditAdmin("pool.create", jsonField("name"), true, jsonField("path"));
                SendOk(response, 201, "created");
            }
            else
                SendError(response, 400, "create failed");
            return;
        }
        if(msg.method == METHOD::DEL) {
            const std::string pool = UrlDecode(QueryValue(query, "name"));
            if(storage->RemovePool(pool)) {
                AuditAdmin("pool.remove", pool, true);
                SendOk(response, 200, "removed");
            }
            else
                SendError(response, 404, "not found");
            return;
        }
    }

    // ---- 存储卷 ----
    if(path == "/api/storage/volumes") {
        if(msg.method == METHOD::GET) {
            cJSON* root = cJSON_CreateArray();
            for(const auto& volume : storage->ListVolumes()) {
                cJSON* item = cJSON_CreateObject();
                cJSON_AddNumberToObject(item, "id", volume.id);
                cJSON_AddStringToObject(item, "name", volume.name.c_str());
                cJSON_AddStringToObject(item, "pool", volume.pool.c_str());
                cJSON_AddStringToObject(item, "path", volume.path.c_str());
                cJSON_AddNumberToObject(item, "total", static_cast<double>(volume.totalBytes));
                cJSON_AddNumberToObject(item, "free", static_cast<double>(volume.freeBytes));
                cJSON_AddNumberToObject(item, "quota", static_cast<double>(volume.quota));
                cJSON_AddBoolToObject(item, "enforce", volume.enforce);
                cJSON_AddNumberToObject(item, "used", static_cast<double>(volume.usedBytes));
                cJSON_AddItemToArray(root, item);
            }
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        if(msg.method == METHOD::POST) {
            if(storage->CreateVolume(jsonField("pool"), jsonField("name"), JsonUint(msg.content, "quota")))
                SendOk(response, 201, "created");
            else
                SendError(response, 400, "create failed");
            return;
        }
        if(msg.method == METHOD::DEL) {
            if(storage->RemoveVolume(UrlDecode(QueryValue(query, "name"))))
                SendOk(response, 200, "removed");
            else
                SendError(response, 404, "not found");
            return;
        }
    }

    // ---- 卷配额 ----
    if(path == "/api/storage/volumes/quota" && msg.method == METHOD::POST) {
        const bool enforce = JsonBool(msg.content, "enforce");
        if(storage->SetQuota(jsonField("name"), JsonUint(msg.content, "quota"), enforce)) {
            AuditAdmin("storage.quota", jsonField("name"), true,
                       std::string(enforce ? "硬配额 " : "配额 ")
                       + std::to_string(JsonUint(msg.content, "quota")) + " 字节");
            SendOk(response, 200, "updated");
        }
        else
            SendError(response, 404, "not found");
        return;
    }

    // ---- 卷改名 / 换池 ----
    if(path == "/api/storage/volumes/rename" && msg.method == METHOD::POST) {
        std::string error;
        if(storage->RenameVolume(jsonField("name"), jsonField("newName"), error)) {
            AuditAdmin("volume.rename", jsonField("name"), true, "→ " + jsonField("newName"));
            SendOk(response, 200, "renamed");
        }
        else
            SendError(response, 400, error.empty() ? "rename failed" : error.c_str());
        return;
    }
    if(path == "/api/storage/volumes/move" && msg.method == METHOD::POST) {
        std::string error;
        if(storage->MoveVolume(jsonField("name"), jsonField("pool"), error)) {
            AuditAdmin("volume.move", jsonField("name"), true, "→ 池 " + jsonField("pool"));
            SendOk(response, 200, "moved");
        }
        else
            SendError(response, 400, error.empty() ? "move failed" : error.c_str());
        return;
    }

    // ---- 磁盘健康汇总（读取后台采样缓存，不阻塞事件循环）----
    if(path == "/api/storage/health" && msg.method == METHOD::GET) {
        cJSON* root = cJSON_CreateArray();
        for(const auto& disk : storage->Disks()) {
            const SmartInfo info = storage->CachedSmart(disk.name);
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "device", disk.name.c_str());
            cJSON_AddStringToObject(item, "mountPoint", disk.mountPoint.c_str());
            cJSON_AddBoolToObject(item, "available", info.available);
            cJSON_AddStringToObject(item, "health",
                                    info.health.empty() ? "UNKNOWN" : info.health.c_str());
            cJSON_AddStringToObject(item, "detail", info.detail.c_str());
            if(info.temperatureC >= 0)
                cJSON_AddNumberToObject(item, "temperature", info.temperatureC);
            if(info.reallocatedSectors >= 0)
                cJSON_AddNumberToObject(item, "reallocatedSectors",
                                        static_cast<double>(info.reallocatedSectors));
            if(info.pendingSectors >= 0)
                cJSON_AddNumberToObject(item, "pendingSectors",
                                        static_cast<double>(info.pendingSectors));
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    // ---- 磁盘 SMART ----
    if(path == "/api/storage/smart" && msg.method == METHOD::GET) {
        response.async = true;
        const std::string device = UrlDecode(QueryValue(query, "device"));
        storage->SmartAsync(device, [responsePtr = &response](const SmartInfo& info) {
            cJSON* root = cJSON_CreateObject();
            cJSON_AddStringToObject(root, "device", info.device.c_str());
            cJSON_AddBoolToObject(root, "available", info.available);
            cJSON_AddStringToObject(root, "health", info.health.c_str());
            cJSON_AddStringToObject(root, "detail", info.detail.c_str());
            if(info.temperatureC >= 0)
                cJSON_AddNumberToObject(root, "temperature", info.temperatureC);
            if(info.powerOnHours >= 0)
                cJSON_AddNumberToObject(root, "powerOnHours",
                                        static_cast<double>(info.powerOnHours));
            if(info.reallocatedSectors >= 0)
                cJSON_AddNumberToObject(root, "reallocatedSectors",
                                        static_cast<double>(info.reallocatedSectors));
            if(info.pendingSectors >= 0)
                cJSON_AddNumberToObject(root, "pendingSectors",
                                        static_cast<double>(info.pendingSectors));
            if(info.mediaErrors >= 0)
                cJSON_AddNumberToObject(root, "mediaErrors",
                                        static_cast<double>(info.mediaErrors));
            if(!info.model.empty())
                cJSON_AddStringToObject(root, "model", info.model.c_str());
            SendJson(*responsePtr, root);
            cJSON_Delete(root);
        });
        return;
    }

    // ---- 挂载/卸载 ----
    if(path == "/api/storage/mount" && msg.method == METHOD::POST) {
        response.async = true;
        storage->MountAsync(jsonField("device"), jsonField("mountPoint"), jsonField("fsType"),
                            [responsePtr = &response](bool ok, const std::string& error) {
            if(ok) {
                SendOk(*responsePtr, 200, "mounted");
                return;
            }
            const int status = error.find("权限服务离线") != std::string::npos ? 503 : 400;
            SendError(*responsePtr, status, error.c_str());
        });
        return;
    }
    if(path == "/api/storage/unmount" && msg.method == METHOD::POST) {
        response.async = true;
        storage->UnmountAsync(jsonField("mountPoint"),
                              [responsePtr = &response](bool ok, const std::string& error) {
            if(ok) {
                SendOk(*responsePtr, 200, "unmounted");
                return;
            }
            const int status = error.find("权限服务离线") != std::string::npos ? 503 : 400;
            SendError(*responsePtr, status, error.c_str());
        });
        return;
    }

    SendError(response, 404, "not found");
}

void CApiServer::HandleMetrics(uvNetPlus::Http::CHttpResponse& response) {
    const auto uptime = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::steady_clock::now() - m_started).count();
    std::ostringstream out;
    out << "# HELP linas_info 应用信息（值恒为 1）\n# TYPE linas_info gauge\n";
    out << "linas_info{app=\"" << m_app->Name() << "\",version=\"" << Version()
        << "\"} 1\n";
    out << "# HELP linas_uptime_seconds 进程运行时长\n# TYPE linas_uptime_seconds gauge\n";
    out << "linas_uptime_seconds " << uptime << "\n";

    out << "# HELP linas_module_up 模块加载状态\n# TYPE linas_module_up gauge\n";
    for(const auto& name : m_app->ModuleNames())
        out << "linas_module_up{name=\"" << name << "\"} 1\n";

    // 健康状态（0=ok / 1=degraded）
    {
        cJSON* health = cJSON_CreateObject();
        HealthSummary(health);
        cJSON* status = cJSON_GetObjectItemCaseSensitive(health, "status");
        const bool degraded = cJSON_IsString(status) && std::string(status->valuestring) == "degraded";
        out << "# HELP linas_degraded 是否存在降级项（磁盘满/SMART 失败/备份失败）\n"
               "# TYPE linas_degraded gauge\n";
        out << "linas_degraded " << (degraded ? 1 : 0) << "\n";
        cJSON_Delete(health);
    }

    // 媒体库
    const long long mediaCount = m_store.CountMedia();
    const long long mediaBytes = m_store.TotalMediaBytes();
    out << "# HELP linas_media_files 媒体条目数\n# TYPE linas_media_files gauge\n";
    out << "linas_media_files " << mediaCount << "\n";
    out << "# HELP linas_media_bytes 媒体文件总字节数\n# TYPE linas_media_bytes gauge\n";
    out << "linas_media_bytes " << mediaBytes << "\n";

    // 存储
    if(auto* storage = dynamic_cast<CStorageManager*>(m_app->FindModule("storage"))) {
        out << "# HELP linas_storage_pools 存储池数量\n# TYPE linas_storage_pools gauge\n";
        out << "linas_storage_pools " << storage->ListPools().size() << "\n";
        out << "# HELP linas_storage_volumes 存储卷数量\n# TYPE linas_storage_volumes gauge\n";
        out << "linas_storage_volumes " << storage->ListVolumes().size() << "\n";
        out << "# HELP linas_disk_total_bytes 挂载点总容量\n# TYPE linas_disk_total_bytes gauge\n";
        out << "# HELP linas_disk_free_bytes 挂载点可用容量\n# TYPE linas_disk_free_bytes gauge\n";
        for(const auto& disk : storage->Disks()) {
            out << "linas_disk_total_bytes{mount=\"" << disk.mountPoint << "\"} "
                << disk.totalBytes << "\n";
            out << "linas_disk_free_bytes{mount=\"" << disk.mountPoint << "\"} "
                << disk.freeBytes << "\n";
            const SmartInfo smart = storage->CachedSmart(disk.name);
            if(smart.available && smart.temperatureC >= 0)
                out << "linas_disk_temperature_celsius{device=\"" << disk.name << "\"} "
                    << smart.temperatureC << "\n";
            if(smart.available && smart.reallocatedSectors >= 0)
                out << "linas_disk_reallocated_sectors{device=\"" << disk.name << "\"} "
                    << smart.reallocatedSectors << "\n";
        }
    }

    // 备份任务
    if(auto* backup = dynamic_cast<CBackupManager*>(m_app->FindModule("backup"))) {
        out << "# HELP linas_backup_tasks 备份任务数量\n# TYPE linas_backup_tasks gauge\n";
        out << "linas_backup_tasks " << backup->ListTasks().size() << "\n";
        out << "# HELP linas_backup_last_run_timestamp 任务上次执行时间（unix 秒）\n"
               "# TYPE linas_backup_last_run_timestamp gauge\n";
        out << "# HELP linas_backup_last_copied 上次复制文件数\n"
               "# TYPE linas_backup_last_copied gauge\n";
        out << "# HELP linas_backup_last_error 上次是否失败（1=失败）\n"
               "# TYPE linas_backup_last_error gauge\n";
        for(const auto& t : backup->ListTasks()) {
            out << "linas_backup_last_run_timestamp{task=\"" << t.name << "\"} " << t.lastRun
                << "\n";
            out << "linas_backup_last_copied{task=\"" << t.name << "\"} " << t.lastCopied
                << "\n";
            out << "linas_backup_last_error{task=\"" << t.name << "\"} "
                << (t.lastError.empty() ? 0 : 1) << "\n";
        }
    }

    // HTTP 请求计数
    out << "# HELP linas_http_requests_total HTTP 请求数（按方法/归一化路径/状态）\n"
           "# TYPE linas_http_requests_total counter\n";
    for(const auto& kv : m_reqCounts) {
        const size_t p1 = kv.first.find('|');
        const size_t p2 = kv.first.find('|', p1 + 1);
        if(p1 == std::string::npos || p2 == std::string::npos)
            continue;
        out << "linas_http_requests_total{method=\"" << kv.first.substr(0, p1)
            << "\",path=\"" << kv.first.substr(p1 + 1, p2 - p1 - 1)
            << "\",status=\"" << kv.first.substr(p2 + 1) << "\"} " << kv.second << "\n";
    }

    // HTTP 请求耗时直方图（按方法/归一化路径）
    {
        static const int64_t kBuckets[] = {5, 10, 25, 50, 100, 250, 500, 1000, 2500, 5000};
        const size_t bucketCount = sizeof(kBuckets) / sizeof(kBuckets[0]);
        out << "# HELP linas_http_request_duration_seconds HTTP 请求处理耗时（秒）\n"
               "# TYPE linas_http_request_duration_seconds histogram\n";
        for(const auto& kv : m_reqDurations) {
            if(kv.second.size() != bucketCount + 1)
                continue;
            const size_t sep = kv.first.find('|');
            if(sep == std::string::npos)
                continue;
            const std::string method = kv.first.substr(0, sep);
            const std::string path = kv.first.substr(sep + 1);
            uint64_t cumulative = 0;
            for(size_t i = 0; i < bucketCount; ++i) {
                cumulative += kv.second[i];
                out << "linas_http_request_duration_seconds_bucket{method=\"" << method
                    << "\",path=\"" << path << "\",le=\"" << (kBuckets[i] / 1000.0)
                    << "\"} " << cumulative << "\n";
            }
            out << "linas_http_request_duration_seconds_bucket{method=\"" << method
                << "\",path=\"" << path << "\",le=\"+Inf\"} " << kv.second.back() << "\n";
            out << "linas_http_request_duration_seconds_sum{method=\"" << method
                << "\",path=\"" << path << "\"} "
                << (kv.second.back() / 1000.0) << "\n";
            out << "linas_http_request_duration_seconds_count{method=\"" << method
                << "\",path=\"" << path << "\"} " << kv.second.back() << "\n";
        }
    }

    const std::string body = out.str();
    response.SetHeader("Content-Type", "text/plain; version=0.0.4; charset=utf-8");
    response.End(body);
}

void CApiServer::SampleMetrics() {
    CMetadataStore::MetricSample sample;
    sample.ts = static_cast<int64_t>(std::time(nullptr));
    sample.mediaFiles = m_store.CountMedia();
    sample.mediaBytes = m_store.TotalMediaBytes();
    if(auto* storage = dynamic_cast<CStorageManager*>(m_app->FindModule("storage"))) {
        for(const auto& disk : storage->Disks()) {
            sample.diskTotal += disk.totalBytes;
            sample.diskUsed += (disk.totalBytes - disk.freeBytes);
        }
    }
    m_store.AddMetricSample(sample);

    // 健康降级边沿：仅在 ok → degraded 的状态变化时通知一次
    {
        cJSON* health = cJSON_CreateObject();
        HealthSummary(health);
        cJSON* status = cJSON_GetObjectItemCaseSensitive(health, "status");
        const bool degraded = cJSON_IsString(status)
                              && std::string(status->valuestring) == "degraded";
        if(degraded && !m_lastDegraded) {
            std::string issues;
            cJSON* list = cJSON_GetObjectItemCaseSensitive(health, "issues");
            const int count = cJSON_GetArraySize(list);
            for(int i = 0; i < count; ++i) {
                cJSON* item = cJSON_GetArrayItem(list, i);
                if(cJSON_IsString(item)) {
                    if(!issues.empty())
                        issues += "；";
                    issues += item->valuestring;
                }
            }
            CNotifier::Instance().Notify("存储/备份状态降级", issues, "warn");
        }
        m_lastDegraded = degraded;
        cJSON_Delete(health);
    }

    // 卷用量（按卷所在文件系统；与硬配额口径一致，开销恒定）
    if(auto* storage = dynamic_cast<CStorageManager*>(m_app->FindModule("storage"))) {
        for(const auto& volume : storage->ListVolumes()) {
            std::error_code ec;
            const auto space = fs::space(volume.path, ec);
            if(ec)
                continue;
            const uint64_t used = space.capacity > space.available
                                      ? space.capacity - space.available : 0;
            storage->AddVolumeSample(volume.name, used, space.capacity);
        }
    }
    if(m_metricRetentionDays > 0) {
        const int64_t cutoff = sample.ts - static_cast<int64_t>(m_metricRetentionDays) * 86400;
        m_store.PruneMetricSamples(cutoff);
        if(auto* storage = dynamic_cast<CStorageManager*>(m_app->FindModule("storage")))
            storage->PruneVolumeSamples(cutoff);
    }
}

void CApiServer::HandleMetricHistory(const std::string& query,
                                     uvNetPlus::Http::CHttpResponse& response) {
    int hours = QueryInt(query, "hours", 24);
    if(hours < 1 || hours > 24 * 30)
        hours = 24;
    const std::string scope = QueryValue(query, "scope");
    const std::string volumeName = UrlDecode(QueryValue(query, "name"));
    int points = QueryInt(query, "points", 60);
    if(points < 5 || points > 500)
        points = 60;

    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    const int64_t from = now - static_cast<int64_t>(hours) * 3600;
    if(scope == "volume") {
        if(volumeName.empty()) {
            SendError(response, 400, "缺少 name");
            return;
        }
        auto* storage = dynamic_cast<CStorageManager*>(m_app->FindModule("storage"));
        if(storage == nullptr) {
            SendError(response, 503, "storage module not available");
            return;
        }
        const auto raw = storage->ListVolumeSamples(volumeName, from);
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "volume", volumeName.c_str());
        cJSON_AddNumberToObject(root, "from", static_cast<double>(from));
        cJSON_AddNumberToObject(root, "to", static_cast<double>(now));
        cJSON* series = cJSON_CreateArray();
        for(const auto& item : raw) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddNumberToObject(node, "ts", static_cast<double>(item.ts));
            cJSON_AddNumberToObject(node, "used", static_cast<double>(item.used));
            cJSON_AddNumberToObject(node, "total", static_cast<double>(item.total));
            cJSON_AddItemToArray(series, node);
        }
        cJSON_AddItemToObject(root, "series", series);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    std::vector<MetricPoint> samples;
    for(const auto& s : m_store.ListMetricSamples(from)) {
        MetricPoint p;
        p.ts = s.ts;
        p.mediaFiles = s.mediaFiles;
        p.mediaBytes = s.mediaBytes;
        p.diskUsed = s.diskUsed;
        p.diskTotal = s.diskTotal;
        samples.push_back(p);
    }
    const auto seriesPoints = BucketMetricSamples(samples, from, now, points);

    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "from", static_cast<double>(from));
    cJSON_AddNumberToObject(root, "to", static_cast<double>(now));
    cJSON_AddNumberToObject(root, "interval", static_cast<double>(m_metricInterval));
    cJSON* series = cJSON_CreateArray();
    for(const auto& p : seriesPoints) {
        cJSON* item = cJSON_CreateObject();
        cJSON_AddNumberToObject(item, "ts", static_cast<double>(p.ts));
        cJSON_AddNumberToObject(item, "mediaFiles", static_cast<double>(p.mediaFiles));
        cJSON_AddNumberToObject(item, "mediaBytes", static_cast<double>(p.mediaBytes));
        cJSON_AddNumberToObject(item, "diskUsed", static_cast<double>(p.diskUsed));
        cJSON_AddNumberToObject(item, "diskTotal", static_cast<double>(p.diskTotal));
        cJSON_AddItemToArray(series, item);
    }
    cJSON_AddItemToObject(root, "series", series);
    SendJson(response, root);
    cJSON_Delete(root);
}

int CApiServer::PruneTrashes(bool verbose) {
    const int days = CConfig::GetInt("Share", "trashRetentionDays", 0);
    if(days <= 0)
        return 0;
    CConfig::Reload();
    std::vector<ShareDef> roots;
    auto add = [&roots](const std::string& path, const std::string& name) {
        if(path.empty())
            return;
        ShareDef share;
        share.name = name;
        share.path = path;
        share.protocol = "webdav";
        roots.push_back(std::move(share));
    };
    add(CConfig::Get("Media", "scanDir", "./photos"), "@album");
    const std::string filesRoot = CConfig::Get("Files", "root", "./files");
    if(auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"))) {
        for(const auto& user : auth->ListUsers())
            add((fs::path(filesRoot) / ".users" / user.name).string(),
                "@private:" + user.name);
    }
    if(auto* mounts = dynamic_cast<CMountManager*>(m_app->FindModule("mount"))) {
        for(const auto& mount : mounts->ListMounts()) {
            if(!mount.enabled || mount.driver != "local")
                continue;
            std::string root;
            std::string error;
            if(mounts->LocalRootPath(mount.id, root, error))
                add(root, "mount:" + std::to_string(mount.id));
        }
    }
    for(const auto& share : ParseSharesFromConfig())
        add(share.path, share.name);

    int total = 0;
    for(const auto& root : roots) {
        const int removed = CShareTrash::PruneOlderThan(root, days);
        if(verbose && removed > 0)
            LINAS_INFO("回收站清理 %s：%d 个条目", root.name.c_str(), removed);
        total += removed;
    }
    return total;
}


namespace {

cJSON* AclToJson(const Acl& acl) {
    cJSON* node = cJSON_CreateObject();
    cJSON* g = cJSON_CreateArray();
    for(const auto& v : acl.groups)
        cJSON_AddItemToArray(g, cJSON_CreateString(v.c_str()));
    cJSON_AddItemToObject(node, "groups", g);
    cJSON* u = cJSON_CreateArray();
    for(const auto& v : acl.users)
        cJSON_AddItemToArray(u, cJSON_CreateString(v.c_str()));
    cJSON_AddItemToObject(node, "users", u);
    return node;
}
} // namespace

void CApiServer::HandleGroups(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                              const std::string& query,
                              uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    (void)path;
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }
    if(msg.method == METHOD::GET) {
        cJSON* root = cJSON_CreateArray();
        for(const auto& g : auth->ListGroups()) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "name", g.name.c_str());
            cJSON_AddStringToObject(item, "description", g.description.c_str());
            cJSON_AddBoolToObject(item, "isDefault", g.isDefault);
            cJSON_AddNumberToObject(item, "users", g.users);
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    if(msg.method == METHOD::POST) {
        const std::string name = JsonString(msg.content, "name");
        const std::string description = JsonString(msg.content, "description");
        std::string error;
        if(!auth->CreateGroup(name, description, error)) {
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("group.create", name, true, description);
        SendOk(response, 201, "created");
        return;
    }
    if(msg.method == METHOD::DEL) {
        const std::string name = UrlDecode(QueryValue(query, "name"));
        std::string error;
        if(!auth->RemoveGroup(name, error)) {
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("group.remove", name, true);
        SendOk(response, 200, "removed");
        return;
    }
    SendError(response, 405, "method not allowed");
}

namespace {

int AclBitOf(const std::string& name) {
    if(name == "view") return kAclView;
    if(name == "upload") return kAclUpload;
    if(name == "delete") return kAclDelete;
    if(name == "download") return kAclDownload;
    if(name == "share") return kAclShare;
    return 0;
}

int AclMaskOf(const cJSON* arr) {
    int mask = 0;
    if(!cJSON_IsArray(arr))
        return mask;
    const cJSON* item = nullptr;
    cJSON_ArrayForEach(item, arr) {
        if(cJSON_IsString(item) && item->valuestring != nullptr)
            mask |= AclBitOf(item->valuestring);
    }
    return mask & kAclAll;
}

void AclMaskToArray(cJSON* arr, int mask) {
    static const struct { int bit; const char* name; } names[] = {
        {kAclView, "view"}, {kAclUpload, "upload"}, {kAclDelete, "delete"},
        {kAclDownload, "download"}, {kAclShare, "share"},
    };
    for(const auto& n : names) {
        if(mask & n.bit)
            cJSON_AddItemToArray(arr, cJSON_CreateString(n.name));
    }
}

} // namespace

void CApiServer::HandlePermissions(uvNetPlus::Http::CHttpMsg& msg,
                                   const std::string& path, const std::string& query,
                                   uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    (void)query;
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }
    if(path == "/api/acl/tree") {
        const std::string scope = UrlDecode(QueryValue(query, "scope"));
        const std::string resource = UrlDecode(QueryValue(query, "resource"));
        if(scope.empty() || resource.empty()) {
            SendError(response, 400, "scope/resource 不能为空");
            return;
        }
        if(msg.method == METHOD::GET) {
            CAuthManager::AclTreeState state;
            std::string error;
            if(!auth->GetAclState(scope, resource, state, error)) {
                SendError(response, 400, error.c_str());
                return;
            }
            // 尚未用新树保存过的资源：从现有读/写规则生成展示
            if(!state.configured) {
                const int readMask = kAclView | kAclDownload;
                const int writeMask = kAclAll;
                auto addBit = [&state](const std::string& type, const std::string& name,
                                       int mask) {
                    if(type == "group")
                        state.groups[name].allowMask |= mask;
                    else
                        state.users[name] |= mask;
                };
                if(scope == "share") {
                    for(const auto& share : ParseSharesFromConfig()) {
                        if(share.name != resource)
                            continue;
                        for(const auto& g : share.readGroups) addBit("group", g, readMask);
                        for(const auto& u : share.readUsers) addBit("user", u, readMask);
                        for(const auto& g : share.writeGroups) addBit("group", g, writeMask);
                        for(const auto& u : share.writeUsers) addBit("user", u, writeMask);
                        break;
                    }
                } else if(scope == "mount") {
                    auto* mounts = dynamic_cast<CMountManager*>(m_app->FindModule("mount"));
                    std::vector<MountAcl> acls;
                    if(mounts != nullptr
                       && mounts->ListAcls(std::atoi(resource.c_str()), acls)) {
                        for(const auto& a : acls)
                            addBit(a.type, a.name, a.canWrite ? writeMask : readMask);
                    }
                } else if(scope == "media") {
                    for(const auto& lib : m_store.ListMediaLibs()) {
                        if(std::to_string(lib.id) != resource)
                            continue;
                        for(const auto& g : lib.groups) addBit("group", g, readMask);
                        for(const auto& u : lib.users) addBit("user", u, readMask);
                        for(const auto& g : lib.writeGroups) addBit("group", g, writeMask);
                        for(const auto& u : lib.writeUsers) addBit("user", u, writeMask);
                        break;
                    }
                } else if(scope == "video" || scope == "music") {
                    const Acl legacy = auth->GetResourceAcl(scope, resource);
                    for(const auto& g : legacy.groups) addBit("group", g, readMask);
                    for(const auto& u : legacy.users) addBit("user", u, readMask);
                }
            }
            cJSON* root = cJSON_CreateObject();
            cJSON_AddBoolToObject(root, "configured", state.configured);
            cJSON_AddStringToObject(root, "scope", scope.c_str());
            cJSON_AddStringToObject(root, "resource", resource.c_str());
            const auto users = auth->ListUsers();
            cJSON* groups = cJSON_CreateArray();
            for(const auto& g : auth->ListGroups()) {
                cJSON* node = cJSON_CreateObject();
                cJSON_AddStringToObject(node, "name", g.name.c_str());
                cJSON_AddStringToObject(node, "description", g.description.c_str());
                cJSON* members = cJSON_CreateArray();
                for(const auto& u : users) {
                    if(u.role == g.name)
                        cJSON_AddItemToArray(members, cJSON_CreateString(u.name.c_str()));
                }
                cJSON_AddItemToObject(node, "members", members);
                const auto it = state.groups.find(g.name);
                const int allow = it == state.groups.end() ? 0 : it->second.allowMask;
                const int deny = it == state.groups.end() ? 0 : it->second.denyMask;
                cJSON* a = cJSON_CreateArray();
                AclMaskToArray(a, allow);
                cJSON_AddItemToObject(node, "allow", a);
                cJSON* d = cJSON_CreateArray();
                AclMaskToArray(d, deny);
                cJSON_AddItemToObject(node, "deny", d);
                cJSON_AddItemToArray(groups, node);
            }
            cJSON_AddItemToObject(root, "groups", groups);
            cJSON* userArr = cJSON_CreateArray();
            for(const auto& u : users) {
                cJSON* node = cJSON_CreateObject();
                cJSON_AddStringToObject(node, "name", u.name.c_str());
                cJSON_AddStringToObject(node, "role", u.role.c_str());
                const auto it = state.users.find(u.name);
                cJSON* a = cJSON_CreateArray();
                AclMaskToArray(a, it == state.users.end() ? 0 : it->second);
                cJSON_AddItemToObject(node, "allow", a);
                cJSON_AddItemToArray(userArr, node);
            }
            cJSON_AddItemToObject(root, "users", userArr);
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        if(msg.method != METHOD::POST) {
            SendError(response, 405, "method not allowed");
            return;
        }
        CAuthManager::AclTreeState state;
        state.configured = true;
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr) {
            SendError(response, 400, "invalid json");
            return;
        }
        const cJSON* groups = cJSON_GetObjectItemCaseSensitive(body, "groups");
        const cJSON* userArr = cJSON_GetObjectItemCaseSensitive(body, "users");
        const cJSON* item = nullptr;
        cJSON_ArrayForEach(item, groups) {
            const cJSON* name = cJSON_GetObjectItemCaseSensitive(item, "name");
            if(!cJSON_IsString(name) || name->valuestring == nullptr)
                continue;
            const int allow = AclMaskOf(cJSON_GetObjectItemCaseSensitive(item, "allow"));
            const int deny = AclMaskOf(cJSON_GetObjectItemCaseSensitive(item, "deny"));
            if(allow == 0 && deny == 0)
                continue;
            state.groups[name->valuestring].allowMask = allow & ~deny;
            state.groups[name->valuestring].denyMask = deny;
        }
        cJSON_ArrayForEach(item, userArr) {
            const cJSON* name = cJSON_GetObjectItemCaseSensitive(item, "name");
            if(!cJSON_IsString(name) || name->valuestring == nullptr)
                continue;
            const int allow = AclMaskOf(cJSON_GetObjectItemCaseSensitive(item, "allow"));
            if(allow != 0)
                state.users[name->valuestring] = allow;
        }
        cJSON_Delete(body);
        std::string error;
        if(!auth->SetAclState(scope, resource, state, error)) {
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("acl.update", scope + ":" + resource, true);
        SendOk(response, 200, "updated");
        return;
    }

    if(msg.method == METHOD::GET) {
        static const struct { const char* key; const char* label; } features[] = {
            {"video", "影视库"}, {"music", "音乐库"}, {"media", "相册"},
            {"files", "文件"}, {"shares", "共享"}, {"backup", "备份"},
            {"download", "离线下载"},
        };
        cJSON* root = cJSON_CreateObject();
        cJSON* arr = cJSON_CreateArray();
        for(const auto& f : features) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "key", f.key);
            cJSON_AddStringToObject(item, "label", f.label);
            cJSON_AddItemToObject(item, "acl", AclToJson(auth->GetFeatureAcl(f.key)));
            cJSON_AddItemToArray(arr, item);
        }
        cJSON_AddItemToObject(root, "features", arr);
        cJSON* resources = cJSON_CreateObject();
        for(const char* feature : {"video", "music"}) {
            cJSON* items = cJSON_CreateObject();
            for(const auto& kv : auth->ListResourceAcls(feature))
                cJSON_AddItemToObject(items, kv.first.c_str(), AclToJson(kv.second));
            cJSON_AddItemToObject(resources, feature, items);
        }
        cJSON_AddItemToObject(root, "resources", resources);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    if(msg.method != METHOD::POST) {
        SendError(response, 405, "method not allowed");
        return;
    }
    const std::string feature = JsonString(msg.content, "feature");
    const std::string resource = JsonString(msg.content, "resource");
    Acl acl;
    acl.groups = JsonStringList(msg.content, "groups");
    acl.users = JsonStringList(msg.content, "users");
    std::string error;
    if(path == "/api/permissions/resource") {
        if(!auth->SetResourceAcl(feature, resource, acl, error)) {
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("permissions.resource", feature + ":" + resource, true);
        SendOk(response, 200, "updated");
        return;
    }
    if(!auth->SetFeatureAcl(feature, acl, error)) {
        SendError(response, 400, error.c_str());
        return;
    }
    AuditAdmin("permissions.feature", feature, true);
    SendOk(response, 200, "updated");
}

} // namespace linas

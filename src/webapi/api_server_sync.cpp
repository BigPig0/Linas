/**
 * 同步 API（P4.0）：/api/sync/v1/ping、devices、folders、changes、manifest、download。
 *
 * 认证分两类：
 *   * 设备令牌（注册后由客户端保存）：其余全部接口；
 *   * 用户会话令牌：仅 POST /devices 注册与 GET/DELETE /devices 管理设备。
 * 设备接口通过 `CFsUserScope` 把设备所属用户注入文件服务，路径与权限与文件页一致。
 */
#include "api_server.h"
#include "api_server_util.h"

#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <string>

#include "application.h"
#include "auth_manager.h"
#include "config.h"
#include "fs_blocks.h"
#include "fs_path.h"
#include "fs_policy.h"
#include "fs_service.h"
#include "log.h"
#include "sync_ignore.h"
#include "sync_service.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

bool ParseId(const std::string& text, int64_t& out) {
    if(text.empty())
        return false;
    char* end = nullptr;
    const long long value = std::strtoll(text.c_str(), &end, 10);
    if(end == nullptr || *end != '\0' || value <= 0)
        return false;
    out = static_cast<int64_t>(value);
    return true;
}

/** 同步文件夹内路径 → 根内相对路径（拒绝越界与内部目录）。 */
bool JoinFolderPath(const std::string& folderRel, const std::string& rel,
                    std::string& out, std::string& error) {
    std::string part;
    if(!CFsPath::NormalizeRel(rel, part, error))
        return false;
    if(!part.empty() && CFsPath::IsInternal(part)) {
        error = "内部目录不可同步";
        return false;
    }
    std::string base;
    if(!CFsPath::NormalizeRel(folderRel, base, error))
        return false;
    if(base.empty())
        out = part;
    else if(part.empty())
        out = base;
    else
        out = base + "/" + part;
    if(!out.empty() && CFsPath::IsInternal(out)) {
        error = "内部目录不可同步";
        return false;
    }
    return true;
}

} // namespace

bool CApiServer::SyncDeviceAuth(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                                SyncDevice& device, User& user,
                                uvNetPlus::Http::CHttpResponse& response) {
    if(m_sync == nullptr) {
        SendError(response, 503, "sync service unavailable");
        return false;
    }
    const std::string token = ExtractToken(msg, query);
    std::string error;
    if(!m_sync->VerifyDeviceToken(token, device, error)) {
        SendError(response, 401, "invalid device token");
        return false;
    }
    user = User();
    user.name = device.user;
    user.role = "user";
    user.device = device.name;
    if(auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"))) {
        User stored;
        if(auth->GetUser(device.user, stored))
            user = stored;
        else {
            user.name = device.user;
            user.role = "user";
            user.device = device.name;
        }
    }
    return true;
}

void CApiServer::HandleSync(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                            const std::string& query,
                            uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    if(m_sync == nullptr) {
        SendError(response, 503, "sync service unavailable");
        return;
    }

    // ---- 设备注册/管理：用户会话鉴权 ----
    if(path == "/api/sync/v1/devices" || path.rfind("/api/sync/v1/devices/", 0) == 0) {
        User sessionUser;
        if(m_authRequired && !Authorize(msg, query, sessionUser)) {
            SendError(response, 401, "unauthorized");
            return;
        }
        m_currentUser = sessionUser.name.empty() ? "guest" : sessionUser.name;
        if(path == "/api/sync/v1/devices" && msg.method == METHOD::POST) {
            cJSON* body = cJSON_Parse(msg.content.empty() ? "{}" : msg.content.c_str());
            std::string name;
            std::string platform;
            if(body != nullptr) {
                const std::string n = JsonString(msg.content, "name");
                const std::string p = JsonString(msg.content, "platform");
                name = n;
                platform = p;
                cJSON_Delete(body);
            }
            if(platform.empty())
                platform = QueryValue(query, "platform");
            std::string token;
            SyncDevice device;
            std::string error;
            if(!m_sync->CreateDevice(sessionUser.name, name, platform, token, device,
                                     error)) {
                SendError(response, 400, error.empty() ? "create device failed"
                                                        : error.c_str());
                return;
            }
            AuditAdmin("sync.device.create", device.name, true,
                       "设备 " + std::to_string(device.id) + " / " + platform);
            cJSON* root = cJSON_CreateObject();
            cJSON_AddBoolToObject(root, "ok", true);
            cJSON_AddNumberToObject(root, "deviceId", static_cast<double>(device.id));
            cJSON_AddStringToObject(root, "token", token.c_str());
            cJSON_AddStringToObject(root, "user", device.user.c_str());
            cJSON_AddStringToObject(root, "name", device.name.c_str());
            cJSON_AddStringToObject(root, "platform", device.platform.c_str());
            SendJson(response, root, 201);
            cJSON_Delete(root);
            return;
        }
        if(path == "/api/sync/v1/devices" && msg.method == METHOD::GET) {
            std::vector<SyncDevice> devices;
            std::string error;
            const std::string all = QueryValue(query, "all");
            const bool listAll = (all == "1" || all == "true") && sessionUser.role == "admin";
            const bool ok = listAll ? m_sync->ListAllDevices(devices, error)
                                    : m_sync->ListDevices(sessionUser.name, devices, error);
            if(!ok) {
                SendError(response, 500, "list devices failed");
                return;
            }
            cJSON* root = cJSON_CreateArray();
            for(const auto& device : devices) {
                cJSON* node = cJSON_CreateObject();
                cJSON_AddNumberToObject(node, "id", static_cast<double>(device.id));
                cJSON_AddStringToObject(node, "user", device.user.c_str());
                cJSON_AddStringToObject(node, "name", device.name.c_str());
                cJSON_AddStringToObject(node, "platform", device.platform.c_str());
                cJSON_AddNumberToObject(node, "createdAt",
                                        static_cast<double>(device.createdAt));
                cJSON_AddNumberToObject(node, "lastSeen",
                                        static_cast<double>(device.lastSeen));
                cJSON_AddBoolToObject(node, "revoked", device.revoked);
                cJSON_AddItemToArray(root, node);
            }
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        if(path.rfind("/api/sync/v1/devices/", 0) == 0 && msg.method == METHOD::DEL) {
            int64_t id = 0;
            if(!ParseId(path.substr(21), id)) {
                SendError(response, 400, "invalid device id");
                return;
            }
            std::string error;
            if(!m_sync->RevokeDevice(sessionUser.name, id, error)) {
                SendError(response, 500, "revoke failed");
                return;
            }
            AuditAdmin("sync.device.revoke", std::to_string(id), true);
            SendOk(response, 200, "revoked");
            return;
        }
        SendError(response, 405, "method not allowed");
        return;
    }

    // ---- 其余接口：设备令牌（文件夹管理也可用用户会话，供 Web 管理页）----
    SyncDevice device;
    User user;
    bool sessionMode = false;
    const bool folderApi = path == "/api/sync/v1/folders"
                           || path.rfind("/api/sync/v1/folders/", 0) == 0;
    if(folderApi) {
        User sessionUser;
        if(Authorize(msg, query, sessionUser)) {
            user = sessionUser;
            sessionMode = true;
        }
    }
    if(!sessionMode && !SyncDeviceAuth(msg, query, device, user, response))
        return;
    m_currentUser = user.name.empty() ? "guest" : user.name;
    CFsUserScope fsScope(user);

    auto findFolder = [&](int64_t folderId, SyncFolder& folder) -> bool {
        std::string error;
        if(m_sync->GetFolder(user.name, device.id, folderId, folder, error))
            return true;
        SendError(response, 404, error.c_str());
        return false;
    };

    if(path == "/api/sync/v1/ping") {
        if(msg.method != METHOD::GET) {
            SendError(response, 405, "method not allowed");
            return;
        }
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "server", "linas");
        cJSON_AddStringToObject(root, "user", user.name.c_str());
        cJSON_AddNumberToObject(root, "time", static_cast<double>(std::time(nullptr)));
        cJSON* roots = cJSON_CreateArray();
        cJSON_AddItemToArray(roots, cJSON_CreateString("@private"));
        cJSON_AddStringToObject(root, "syncRoot", m_sync->Config().syncRoot.c_str());
        cJSON_AddItemToObject(root, "roots", roots);
        cJSON_AddNumberToObject(root, "chunkSize",
                                static_cast<double>(m_sync->Config().chunkSize));
        cJSON_AddNumberToObject(root, "maxFoldersPerUser",
                                m_sync->Config().maxFoldersPerUser);
        cJSON* caps = cJSON_CreateArray();
        for(const char* cap : {"changes", "manifest", "download", "versions", "ws-change",
                               "pause", "rescan", "delta", "blocks"})
            cJSON_AddItemToArray(caps, cJSON_CreateString(cap));
        cJSON_AddItemToObject(root, "capabilities", caps);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    // ---- 文件夹配对 ----
    if(path == "/api/sync/v1/folders" && msg.method == METHOD::GET) {
        std::vector<SyncFolder> folders;
        std::string error;
        if(!m_sync->ListFolders(user.name, device.id, folders, error)) {
            SendError(response, 500, "list folders failed");
            return;
        }
        cJSON* root = cJSON_CreateObject();
        cJSON* list = cJSON_CreateArray();
        for(const auto& folder : folders) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddNumberToObject(node, "id", static_cast<double>(folder.id));
            cJSON_AddStringToObject(node, "name", folder.name.c_str());
            cJSON_AddStringToObject(node, "root", folder.root.c_str());
            cJSON_AddStringToObject(node, "path", folder.relPath.c_str());
            cJSON_AddStringToObject(node, "direction", folder.direction.c_str());
            cJSON_AddStringToObject(node, "ignore", folder.ignoreJson.c_str());
            cJSON_AddNumberToObject(node, "cursor", static_cast<double>(folder.cursor));
            cJSON_AddBoolToObject(node, "paused", folder.paused);
            cJSON_AddBoolToObject(node, "ignoreDelete", folder.ignoreDelete);
            cJSON_AddBoolToObject(node, "canWrite", folder.canWrite);
            cJSON_AddItemToArray(list, node);
        }
        cJSON_AddItemToObject(root, "folders", list);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    if(path == "/api/sync/v1/folders" && msg.method == METHOD::POST) {
        cJSON* body = cJSON_Parse(msg.content.empty() ? "{}" : msg.content.c_str());
        std::string name;
        std::string rootKey;
        std::string relPath;
        std::string direction = "two-way";
        std::string ignore = "[]";
        if(body != nullptr) {
            name = JsonString(msg.content, "name");
            rootKey = JsonString(msg.content, "root");
            relPath = JsonString(msg.content, "path");
            const std::string d = JsonString(msg.content, "direction");
            if(!d.empty())
                direction = d;
            const cJSON* ignoreItem = cJSON_GetObjectItem(body, "ignore");
            if(ignoreItem != nullptr) {
                char* text = cJSON_PrintUnformatted(const_cast<cJSON*>(ignoreItem));
                if(text != nullptr) {
                    ignore = text;
                    cJSON_free(text);
                }
            }
            cJSON_Delete(body);
        }
        SyncFolder folder;
        std::string error;
        // 固定同步根目录引导（幂等；已存在则忽略）
        const std::string syncRoot = m_sync->Config().syncRoot;
        if(m_fs != nullptr) {
            CFsUserScope fsScope(user);
            std::string bootError;
            m_fs->Mkdir("@private", user.name, syncRoot, nullptr, bootError);
        }
        if(!m_sync->CreateFolder(user.name, name, rootKey, relPath, direction, ignore,
                                 folder, error)) {
            AuditAdmin("sync.folder.create", rootKey + ":" + relPath, false, error);
            SendError(response, 400, error.empty() ? "create folder failed"
                                                    : error.c_str());
            return;
        }
        AuditAdmin("sync.folder.create",
                   folder.root + ":" + folder.relPath, true,
                   "folder " + std::to_string(folder.id));
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddNumberToObject(root, "id", static_cast<double>(folder.id));
        cJSON_AddStringToObject(root, "name", folder.name.c_str());
        cJSON_AddStringToObject(root, "root", folder.root.c_str());
        cJSON_AddStringToObject(root, "path", folder.relPath.c_str());
        cJSON_AddStringToObject(root, "direction", folder.direction.c_str());
        cJSON_AddNumberToObject(root, "cursor", 0);
        SendJson(response, root, 201);
        cJSON_Delete(root);
        return;
    }
    // ---- 配对单项：PATCH /{id}、POST /{id}/rescan、DELETE /{id} ----
    if(path.rfind("/api/sync/v1/folders/", 0) == 0) {
        std::string rest = path.substr(21);   // len("/api/sync/v1/folders/")
        const size_t slash = rest.find('/');
        const std::string idText = slash == std::string::npos ? rest : rest.substr(0, slash);
        std::string sub;
        if(slash != std::string::npos) {
            const std::string tail = rest.substr(slash + 1);
            const size_t slash2 = tail.find('/');
            sub = slash2 == std::string::npos ? tail : tail.substr(0, slash2);
        }
        int64_t id = 0;
        if(!ParseId(idText, id)) {
            SendError(response, 400, "invalid folder id");
            return;
        }

        if(sub.empty() && msg.method == METHOD::DEL) {
            std::string error;
            if(!m_sync->DeleteFolder(user.name, id, error)) {
                SendError(response, 500, "delete folder failed");
                return;
            }
            AuditAdmin("sync.folder.delete", std::to_string(id), true);
            SendOk(response, 200, "deleted");
            return;
        }

        if(sub == "rescan" && msg.method == METHOD::POST) {
            SyncFolder folder;
            if(!findFolder(id, folder))
                return;
            if(folder.owner != user.name) {
                SendError(response, 403, "only owner can rescan");
                return;
            }
            const std::string owner = folder.root == "@private" ? folder.owner
                                                               : std::string();
            int64_t indexed = 0;
            std::string error;
            if(m_fs == nullptr
               || !m_fs->IndexTree(folder.root, owner, folder.relPath, &indexed, error)) {
                SendError(response, 500,
                          error.empty() ? "rescan failed" : error.c_str());
                return;
            }
            AuditAdmin("sync.folder.rescan", folder.root + ":" + folder.relPath, true,
                       "indexed " + std::to_string(indexed));
            cJSON* root = cJSON_CreateObject();
            cJSON_AddBoolToObject(root, "ok", true);
            cJSON_AddNumberToObject(root, "indexed", static_cast<double>(indexed));
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }

        if(sub == "validate-ignore" && msg.method == METHOD::POST) {
            std::string text;
            cJSON* body = cJSON_Parse(msg.content.empty() ? "{}" : msg.content.c_str());
            if(body != nullptr) {
                const cJSON* ignoreItem = cJSON_GetObjectItem(body, "ignore");
                if(cJSON_IsString(ignoreItem))
                    text = ignoreItem->valuestring;
                else if(ignoreItem != nullptr) {
                    char* ser = cJSON_PrintUnformatted(const_cast<cJSON*>(ignoreItem));
                    if(ser != nullptr) {
                        text = CSyncIgnore::ColumnToText(ser);
                        cJSON_free(ser);
                    }
                }
                cJSON_Delete(body);
            }
            CSyncIgnore ignore;
            ignore.Parse(text);
            cJSON* root = cJSON_CreateObject();
            cJSON_AddBoolToObject(root, "ok", true);
            cJSON* lines = cJSON_CreateArray();
            for(const auto& line : ignore.Lines()) {
                cJSON* node = cJSON_CreateObject();
                cJSON_AddStringToObject(node, "line", line.line.c_str());
                cJSON_AddBoolToObject(node, "ok", line.ok);
                if(!line.error.empty())
                    cJSON_AddStringToObject(node, "error", line.error.c_str());
                cJSON_AddBoolToObject(node, "negated", line.negated);
                cJSON_AddBoolToObject(node, "deletable", line.deletable);
                cJSON_AddBoolToObject(node, "foldCase", line.foldCase);
                cJSON_AddItemToArray(lines, node);
            }
            cJSON_AddItemToObject(root, "lines", lines);
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }

        if(sub.empty() && msg.method == METHOD::PATCH) {
            SyncFolderPatch patch;
            cJSON* body = cJSON_Parse(msg.content.empty() ? "{}" : msg.content.c_str());
            if(body != nullptr) {
                const cJSON* item = cJSON_GetObjectItem(body, "paused");
                if(cJSON_IsBool(item)) {
                    patch.hasPaused = true;
                    patch.paused = cJSON_IsTrue(item);
                }
                const std::string d = JsonString(msg.content, "direction");
                if(!d.empty())
                    patch.direction = d;
                const cJSON* ignoreItem = cJSON_GetObjectItem(body, "ignore");
                if(ignoreItem != nullptr) {
                    if(cJSON_IsString(ignoreItem))
                        patch.ignoreJson = ignoreItem->valuestring;   // .stignore 文本
                    else {
                        char* text =
                            cJSON_PrintUnformatted(const_cast<cJSON*>(ignoreItem));
                        if(text != nullptr) {
                            patch.ignoreJson = text;
                            cJSON_free(text);
                        }
                    }
                }
                cJSON_Delete(body);
            }
            SyncFolder folder;
            std::string error;
            if(!m_sync->UpdateFolder(user.name, id, patch, folder, error)) {
                SendError(response, 400, error.empty() ? "update folder failed"
                                                       : error.c_str());
                return;
            }
            AuditAdmin("sync.folder.update", std::to_string(id), true);
            cJSON* root = cJSON_CreateObject();
            cJSON_AddBoolToObject(root, "ok", true);
            cJSON_AddNumberToObject(root, "id", static_cast<double>(folder.id));
            cJSON_AddBoolToObject(root, "paused", folder.paused);
            cJSON_AddStringToObject(root, "direction", folder.direction.c_str());
            cJSON_AddBoolToObject(root, "canWrite", folder.canWrite);
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }

        SendError(response, 404, "not found");
        return;
    }

    // ---- 增量变更 ----
    if(path == "/api/sync/v1/changes" && msg.method == METHOD::GET) {
        int64_t folderId = 0;
        if(!ParseId(QueryValue(query, "folder"), folderId)) {
            SendError(response, 400, "folder required");
            return;
        }
        const int64_t cursor = std::strtoll(QueryValue(query, "cursor").c_str(),
                                           nullptr, 10);
        const int limit = std::atoi(QueryValue(query, "limit").c_str());
        std::vector<SyncChangeItem> changes;
        int64_t nextCursor = cursor;
        bool hasMore = false;
        bool reset = false;
        std::string error;
        if(!m_sync->Changes(device, folderId, cursor, limit, changes, nextCursor, hasMore,
                            reset, error)) {
            SendError(response, 400, error.empty() ? "changes failed" : error.c_str());
            return;
        }
        cJSON* root = cJSON_CreateObject();
        cJSON* list = cJSON_CreateArray();
        for(const auto& item : changes) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddNumberToObject(node, "seq", static_cast<double>(item.seq));
            cJSON_AddStringToObject(node, "op", item.op.c_str());
            cJSON_AddStringToObject(node, "path", item.relPath.c_str());
            if(!item.oldRelPath.empty())
                cJSON_AddStringToObject(node, "oldPath", item.oldRelPath.c_str());
            cJSON_AddNumberToObject(node, "version", static_cast<double>(item.version));
            cJSON_AddNumberToObject(node, "size", static_cast<double>(item.size));
            cJSON_AddNumberToObject(node, "mtime", static_cast<double>(item.mtime));
            cJSON_AddStringToObject(node, "hash", item.contentHash.c_str());
            cJSON_AddStringToObject(node, "source", item.source.c_str());
            if(!item.by.empty())
                cJSON_AddStringToObject(node, "by", item.by.c_str());
            cJSON_AddBoolToObject(node, "isDir", item.isDir);
            cJSON_AddItemToArray(list, node);
        }
        cJSON_AddItemToObject(root, "changes", list);
        cJSON_AddNumberToObject(root, "nextCursor", static_cast<double>(nextCursor));
        cJSON_AddBoolToObject(root, "hasMore", hasMore);
        cJSON_AddBoolToObject(root, "reset", reset);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    // ---- 初始清单 ----
    if(path == "/api/sync/v1/manifest" && msg.method == METHOD::GET) {
        int64_t folderId = 0;
        if(!ParseId(QueryValue(query, "folder"), folderId)) {
            SendError(response, 400, "folder required");
            return;
        }
        const std::string after = UrlDecode(QueryValue(query, "after"));
        const int limit = std::atoi(QueryValue(query, "limit").c_str());
        std::vector<SyncManifestItem> items;
        std::string nextAfter;
        bool hasMore = false;
        std::string error;
        if(!m_sync->Manifest(device, folderId, after, limit, items, nextAfter, hasMore,
                             error)) {
            SendError(response, 400, error.empty() ? "manifest failed" : error.c_str());
            return;
        }
        cJSON* root = cJSON_CreateObject();
        cJSON* list = cJSON_CreateArray();
        for(const auto& item : items) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "path", item.relPath.c_str());
            cJSON_AddNumberToObject(node, "version", static_cast<double>(item.version));
            cJSON_AddNumberToObject(node, "size", static_cast<double>(item.size));
            cJSON_AddNumberToObject(node, "mtime", static_cast<double>(item.mtime));
            cJSON_AddStringToObject(node, "hash", item.contentHash.c_str());
            if(!item.by.empty())
                cJSON_AddStringToObject(node, "by", item.by.c_str());
            cJSON_AddBoolToObject(node, "isDir", item.isDir);
            if(item.blockSize > 0)
                cJSON_AddNumberToObject(node, "blockSize",
                                        static_cast<double>(item.blockSize));
            cJSON_AddItemToArray(list, node);
        }
        cJSON_AddItemToObject(root, "entries", list);
        cJSON_AddStringToObject(root, "nextAfter", nextAfter.c_str());
        cJSON_AddBoolToObject(root, "hasMore", hasMore);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    // ---- 下载（当前内容或历史版本，支持 Range）----
    if(path == "/api/sync/v1/download" && msg.method == METHOD::GET) {
        int64_t folderId = 0;
        if(!ParseId(QueryValue(query, "folder"), folderId)) {
            SendError(response, 400, "folder required");
            return;
        }
        SyncFolder folder;
        if(!findFolder(folderId, folder))
            return;
        const std::string rel = UrlDecode(QueryValue(query, "path"));
        std::string targetRel;
        std::string error;
        if(!JoinFolderPath(folder.relPath, rel, targetRel, error)
           || targetRel.empty()) {
            SendError(response, 400, error.empty() ? "path required" : error.c_str());
            return;
        }
        const std::string owner = folder.root == "@private" ? folder.owner : std::string();
        const std::string versionText = QueryValue(query, "version");
        fs::path filePath;
        if(!versionText.empty()) {
            const int64_t version = std::strtoll(versionText.c_str(), nullptr, 10);
            FsVersion info;
            if(!m_fs->FindVersionFile(folder.root, owner, targetRel, version, filePath,
                                       info, error)) {
                SendError(response, 404, error.c_str());
                return;
            }
        } else {
            if(!m_fs->ResolvePath(folder.root, owner, targetRel, filePath, error, false)) {
                SendError(response, 403, error.c_str());
                return;
            }
            std::error_code ec;
            if(!fs::is_regular_file(filePath, ec)) {
                SendError(response, 404, "not a file");
                return;
            }
        }
        const std::string name = fs::path(targetRel).filename().string();
        ServeFileWithRange(msg, response, filePath.string(),
                           MimeType(filePath.string()),
                           "attachment; filename=\"" + name + "\"; filename*=UTF-8''"
                               + UrlEncode(name),
                           m_sync->Config().downloadLimit);
        return;
    }

    // ---- 块清单（S3 增量：客户端取 basis 块列表后只传缺失块）----
    if(path == "/api/sync/v1/blocks" && msg.method == METHOD::GET) {
        int64_t folderId = 0;
        if(!ParseId(QueryValue(query, "folder"), folderId)) {
            SendError(response, 400, "folder required");
            return;
        }
        SyncFolder folder;
        if(!findFolder(folderId, folder))
            return;
        const std::string rel = UrlDecode(QueryValue(query, "path"));
        std::string targetRel;
        std::string error;
        if(!JoinFolderPath(folder.relPath, rel, targetRel, error) || targetRel.empty()) {
            SendError(response, 400, error.empty() ? "path required" : error.c_str());
            return;
        }
        const std::string owner = folder.root == "@private" ? folder.owner : std::string();
        FsEntry entry;
        if(!m_fs->Stat(folder.root, owner, targetRel, entry, error)) {
            SendError(response, 404, error.empty() ? "not found" : error.c_str());
            return;
        }
        if(entry.kind != static_cast<int>(FsKind::File)) {
            SendError(response, 400, "not a file");
            return;
        }
        int blockSize = 0;
        std::vector<FsBlock> blocks;
        if(!m_fs->LoadBlocks(entry.id, blockSize, blocks, error)) {
            SendError(response, 500, "load blocks failed");
            return;
        }
        // 懒回填：尚无块索引的存量文件现算现存
        if(blockSize == 0 && entry.size > 0) {
            fs::path filePath;
            if(!m_fs->ResolvePath(folder.root, owner, targetRel, filePath, error, false)) {
                SendError(response, 500, error.c_str());
                return;
            }
            blockSize = BlockSizeFor(entry.size, 0);
            std::string wholeHash;
            if(!ComputeBlocks(filePath, blockSize, blocks, wholeHash, error)
               || !m_fs->StoreBlocks(entry.id, entry.contentHash, blockSize, blocks,
                                     error)) {
                SendError(response, 500, error.empty() ? "compute blocks failed"
                                                       : error.c_str());
                return;
            }
        }
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "path", rel.c_str());
        cJSON_AddNumberToObject(root, "version", static_cast<double>(entry.version));
        cJSON_AddNumberToObject(root, "size", static_cast<double>(entry.size));
        cJSON_AddNumberToObject(root, "blockSize", static_cast<double>(blockSize));
        cJSON* list = cJSON_CreateArray();
        for(const auto& block : blocks) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddNumberToObject(node, "idx", block.idx);
            cJSON_AddNumberToObject(node, "offset", static_cast<double>(block.offset));
            cJSON_AddNumberToObject(node, "size", block.size);
            cJSON_AddStringToObject(node, "hash", block.hash.c_str());
            cJSON_AddItemToArray(list, node);
        }
        cJSON_AddItemToObject(root, "blocks", list);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    // ---- 状态 ----
    if(path == "/api/sync/v1/status" && msg.method == METHOD::GET) {
        std::vector<SyncFolder> folders;
        std::string error;
        m_sync->ListFolders(user.name, device.id, folders, error);
        cJSON* root = cJSON_CreateObject();
        cJSON* dev = cJSON_CreateObject();
        cJSON_AddNumberToObject(dev, "id", static_cast<double>(device.id));
        cJSON_AddStringToObject(dev, "name", device.name.c_str());
        cJSON_AddStringToObject(dev, "platform", device.platform.c_str());
        cJSON_AddNumberToObject(dev, "lastSeen",
                                static_cast<double>(device.lastSeen));
        cJSON_AddItemToObject(root, "device", dev);
        cJSON* list = cJSON_CreateArray();
        for(const auto& folder : folders) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddNumberToObject(node, "id", static_cast<double>(folder.id));
            cJSON_AddStringToObject(node, "root", folder.root.c_str());
            cJSON_AddStringToObject(node, "path", folder.relPath.c_str());
            cJSON_AddStringToObject(node, "direction", folder.direction.c_str());
            cJSON_AddNumberToObject(node, "cursor", static_cast<double>(folder.cursor));
            cJSON_AddBoolToObject(node, "paused", folder.paused);
            // S5 状态：全局规模 / 未拉取变更
            CSyncService::SyncFolderStats stats;
            std::string statsError;
            if(m_sync->FolderStats(device, folder.id, stats, statsError)) {
                cJSON_AddNumberToObject(node, "globalFiles",
                                        static_cast<double>(stats.globalFiles));
                cJSON_AddNumberToObject(node, "globalBytes",
                                        static_cast<double>(stats.globalBytes));
                cJSON_AddNumberToObject(node, "pendingChanges",
                                        static_cast<double>(stats.pendingChanges));
            }
            cJSON_AddStringToObject(node, "state", folder.paused ? "paused" : "idle");
            cJSON_AddItemToArray(list, node);
        }
        cJSON_AddItemToObject(root, "folders", list);
        cJSON_AddNumberToObject(root, "chunkSize",
                                static_cast<double>(m_sync->Config().chunkSize));
        cJSON_AddNumberToObject(root, "uploadLimit",
                                static_cast<double>(m_sync->Config().uploadLimit));
        cJSON_AddNumberToObject(root, "downloadLimit",
                                static_cast<double>(m_sync->Config().downloadLimit));
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    SendError(response, 404, "not found");
}

} // namespace linas

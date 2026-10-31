#include "api_server.h"
#include "api_server_util.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>

#include "application.h"
#include "auth_manager.h"
#include "config.h"
#include "mount_manager.h"
#include "cJSON.h"
#include "log.h"
#include "random.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

cJSON* MountToJson(const MountInfo& m, bool admin) {
    cJSON* node = cJSON_CreateObject();
    cJSON_AddNumberToObject(node, "id", m.id);
    cJSON_AddStringToObject(node, "name", m.name.c_str());
    cJSON_AddStringToObject(node, "mountPath", m.mountPath.c_str());
    cJSON_AddStringToObject(node, "driver", m.driver.c_str());
    cJSON_AddBoolToObject(node, "readOnly", m.readOnly);
    cJSON_AddBoolToObject(node, "enabled", m.enabled);
    cJSON_AddNumberToObject(node, "sort", m.sort);
    if(admin)
        cJSON_AddStringToObject(node, "config", m.config.c_str());
    return node;
}

cJSON* EntryToJson(const MountEntry& e) {
    cJSON* item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "name", e.name.c_str());
    cJSON_AddBoolToObject(item, "isDir", e.isDir);
    cJSON_AddNumberToObject(item, "size", static_cast<double>(e.size));
    cJSON_AddNumberToObject(item, "mtime", static_cast<double>(e.mtime));
    return item;
}

struct DownloadPump {
    CMountManager*                        manager = nullptr;
    std::shared_ptr<IMountDriver>         driver;
    std::string                           path;
    uvNetPlus::Http::CHttpResponse*       response = nullptr;
    uint64_t                              offset = 0;
    uint64_t                              end = 0;
    bool                                  cancelled = false;
};

} // namespace

bool CApiServer::HandleMountUploadHeaders(uvNetPlus::Http::CHttpMsg& msg,
                                          uvNetPlus::Http::CHttpResponse& response) {
    if(msg.method != uvNetPlus::Http::METHOD::PUT)
        return true;
    std::string path = msg.path;
    std::string query;
    const size_t qpos = path.find('?');
    if(qpos != std::string::npos) {
        query = path.substr(qpos + 1);
        path = path.substr(0, qpos);
    }
    if(path != "/api/mounts/upload")
        return true;

    User user;
    if(m_authRequired && !Authorize(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return false;
    }
    if(user.scope == "read" || user.scope == "ai") {
        SendError(response, 403, "forbidden");
        return false;
    }
    auto* manager = dynamic_cast<CMountManager*>(m_app->FindModule("mount"));
    if(manager == nullptr) {
        SendError(response, 503, "mount module not available");
        return false;
    }
    const int mountId = std::atoi(QueryValue(query, "mount").c_str());
    const std::string relPath = UrlDecode(QueryValue(query, "path"));
    if(relPath.empty() || relPath.back() == '/') {
        SendError(response, 400, "path must be a file");
        return false;
    }
    MountInfo mount;
    std::string driverPath, error;
    if(!manager->Resolve(mountId, relPath, mount, driverPath, error)) {
        SendError(response, 404, error.c_str());
        return false;
    }
    if(mount.readOnly) {
        SendError(response, 403, "read-only mount");
        return false;
    }
    if(msg.contentLen > 512ull * 1024 * 1024) {
        SendError(response, 413, "文件超过 512MB，暂不支持");
        return false;
    }
    // 上传限速（与网盘一致）
    msg.uploadBytesPerSec = EffectiveUploadLimit(user.name);

    auto state = std::make_shared<MountUploadState>();
    state->mountId = mountId;
    state->path = driverPath;
    state->tmpPath = (fs::temp_directory_path()
                      / ("linas-mount-" + CryptoRandomHex(16))).string();
    auto out = std::make_shared<std::ofstream>(state->tmpPath,
                                               std::ios::binary | std::ios::trunc);
    if(!*out) {
        SendError(response, 500, "cannot write temp file");
        return false;
    }
    state->out = out;
    const void* key = &msg;
    m_mountUploads[key] = state;
    response.OnClose = [this, key, state](uvNetPlus::Http::CHttpResponse&) {
        if(state->out && state->out->is_open())
            state->out->close();
        std::error_code rmEc;
        fs::remove(state->tmpPath, rmEc);
        auto it = m_mountUploads.find(key);
        if(it != m_mountUploads.end() && it->second == state)
            m_mountUploads.erase(it);
    };
    msg.bodySink = [state](const char* data, size_t len) -> bool {
        state->out->write(data, static_cast<std::streamsize>(len));
        if(!state->out->good()) {
            state->failed = true;
            return false;
        }
        state->written += len;
        return true;
    };
    return true;
}

void CApiServer::HandleMounts(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                              const std::string& query,
                              uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    auto* manager = dynamic_cast<CMountManager*>(m_app->FindModule("mount"));
    if(manager == nullptr) {
        SendError(response, 503, "mount module not available");
        return;
    }
    User user;
    if(m_authRequired && !Authorize(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    const bool admin = (user.role == "admin");

    /*==================== 管理（仅管理员） ====================*/
    if(path == "/api/mounts" && msg.method == METHOD::GET) {
        cJSON* root = cJSON_CreateArray();
        for(const auto& mount : manager->ListMounts())
            cJSON_AddItemToArray(root, MountToJson(mount, admin));
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    if(path == "/api/mounts" && msg.method == METHOD::POST) {
        if(!admin) {
            SendError(response, 403, "forbidden");
            return;
        }
        MountInfo mount;
        mount.name = JsonString(msg.content, "name");
        mount.mountPath = JsonString(msg.content, "mountPath");
        mount.driver = JsonString(msg.content, "driver");
        mount.config = JsonString(msg.content, "config");
        mount.readOnly = JsonUint(msg.content, "readOnly") != 0;
        mount.enabled = JsonUint(msg.content, "enabled") != 0;
        mount.sort = static_cast<int>(JsonUint(msg.content, "sort"));
        std::string error;
        if(!manager->AddMount(mount, error)) {
            AuditAdmin("mount.create", mount.name, false, error);
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("mount.create", mount.name, true, mount.mountPath);
        SendOk(response, 201, "created");
        return;
    }
    if(path == "/api/mounts/update" && msg.method == METHOD::POST) {
        if(!admin) {
            SendError(response, 403, "forbidden");
            return;
        }
        MountInfo mount;
        mount.id = static_cast<int>(JsonUint(msg.content, "id"));
        mount.name = JsonString(msg.content, "name");
        mount.mountPath = JsonString(msg.content, "mountPath");
        mount.driver = JsonString(msg.content, "driver");
        mount.config = JsonString(msg.content, "config");
        mount.readOnly = JsonUint(msg.content, "readOnly") != 0;
        mount.enabled = JsonUint(msg.content, "enabled") != 0;
        mount.sort = static_cast<int>(JsonUint(msg.content, "sort"));
        std::string error;
        if(!manager->UpdateMount(mount, error)) {
            AuditAdmin("mount.update", mount.name, false, error);
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("mount.update", mount.name, true, mount.mountPath);
        SendOk(response, 200, "updated");
        return;
    }
    if(path == "/api/mounts" && msg.method == METHOD::DEL) {
        if(!admin) {
            SendError(response, 403, "forbidden");
            return;
        }
        const int id = std::atoi(QueryValue(query, "id").c_str());
        std::string error;
        if(!manager->RemoveMount(id, error)) {
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("mount.remove", std::to_string(id), true);
        SendOk(response, 200, "removed");
        return;
    }
    if(path == "/api/mounts/test" && msg.method == METHOD::POST) {
        if(!admin) {
            SendError(response, 403, "forbidden");
            return;
        }
        const int id = static_cast<int>(JsonUint(msg.content, "id"));
        response.async = true;
        manager->TestMount(id, [this, responsePtr = &response](bool ok,
                                                               const std::string& detail) {
            cJSON* root = cJSON_CreateObject();
            cJSON_AddBoolToObject(root, "ok", ok);
            cJSON_AddStringToObject(root, "detail", detail.c_str());
            SendJson(*responsePtr, root);
            cJSON_Delete(root);
        });
        return;
    }

    /*==================== 浏览 / 文件操作（任意登录用户） ====================*/
    if(path == "/api/mounts/list" && msg.method == METHOD::GET) {
        const int id = std::atoi(QueryValue(query, "mount").c_str());
        const std::string rel = UrlDecode(QueryValue(query, "path"));
        MountInfo mount;
        std::string driverPath, error;
        if(!manager->Resolve(id, rel.empty() ? "/" : rel, mount, driverPath, error)) {
            SendError(response, 404, error.c_str());
            return;
        }
        auto driver = manager->DriverFor(mount, error);
        if(driver == nullptr) {
            SendError(response, 502, error.c_str());
            return;
        }
        response.async = true;
        driver->List(driverPath, [responsePtr = &response, mount](bool ok,
                        const std::vector<MountEntry>& entries, const std::string& err) {
            if(!ok) {
                SendError(*responsePtr, 502, err.c_str());
                return;
            }
            cJSON* root = cJSON_CreateObject();
            cJSON_AddNumberToObject(root, "mount", mount.id);
            cJSON_AddStringToObject(root, "name", mount.name.c_str());
            cJSON_AddBoolToObject(root, "readOnly", mount.readOnly);
            cJSON* arr = cJSON_CreateArray();
            for(const auto& e : entries)
                cJSON_AddItemToArray(arr, EntryToJson(e));
            cJSON_AddItemToObject(root, "entries", arr);
            SendJson(*responsePtr, root);
            cJSON_Delete(root);
        });
        return;
    }
    if(path == "/api/mounts/stat" && msg.method == METHOD::GET) {
        const int id = std::atoi(QueryValue(query, "mount").c_str());
        const std::string rel = UrlDecode(QueryValue(query, "path"));
        MountInfo mount;
        std::string driverPath, error;
        if(!manager->Resolve(id, rel, mount, driverPath, error)) {
            SendError(response, 404, error.c_str());
            return;
        }
        auto driver = manager->DriverFor(mount, error);
        if(driver == nullptr) {
            SendError(response, 502, error.c_str());
            return;
        }
        response.async = true;
        driver->Stat(driverPath, [responsePtr = &response](bool ok, const MountEntry& e,
                                                           const std::string& err) {
            if(!ok) {
                SendError(*responsePtr, 404, err.c_str());
                return;
            }
            cJSON* root = EntryToJson(e);
            SendJson(*responsePtr, root);
            cJSON_Delete(root);
        });
        return;
    }
    if(path == "/api/mounts/download" && msg.method == METHOD::GET) {
        const int id = std::atoi(QueryValue(query, "mount").c_str());
        const std::string rel = UrlDecode(QueryValue(query, "path"));
        MountInfo mount;
        std::string driverPath, error;
        if(!manager->Resolve(id, rel, mount, driverPath, error)) {
            SendError(response, 404, error.c_str());
            return;
        }
        ServeMountFile(mount, driverPath, msg, response);
        return;
    }

    if(path == "/api/mounts/mkdir" && msg.method == METHOD::POST) {
        const int id = static_cast<int>(JsonUint(msg.content, "mount"));
        const std::string rel = JsonString(msg.content, "path");
        MountInfo mount;
        std::string driverPath, error;
        if(!manager->Resolve(id, rel, mount, driverPath, error)) {
            SendError(response, 404, error.c_str());
            return;
        }
        if(mount.readOnly) {
            SendError(response, 403, "read-only mount");
            return;
        }
        auto driver = manager->DriverFor(mount, error);
        if(driver == nullptr) {
            SendError(response, 502, error.c_str());
            return;
        }
        response.async = true;
        driver->Mkdir(driverPath, [responsePtr = &response](bool ok, const std::string& err) {
            if(ok)
                SendOk(*responsePtr, 201, "created");
            else
                SendError(*responsePtr, 400, err.c_str());
        });
        return;
    }
    if(path == "/api/mounts/rename" && msg.method == METHOD::POST) {
        const int id = static_cast<int>(JsonUint(msg.content, "mount"));
        const std::string rel = JsonString(msg.content, "path");
        const std::string newName = JsonString(msg.content, "newName");
        if(newName.empty() || newName.find('/') != std::string::npos
           || newName == "." || newName == "..") {
            SendError(response, 400, "invalid newName");
            return;
        }
        MountInfo mount;
        std::string driverPath, error;
        if(!manager->Resolve(id, rel, mount, driverPath, error)) {
            SendError(response, 404, error.c_str());
            return;
        }
        if(mount.readOnly) {
            SendError(response, 403, "read-only mount");
            return;
        }
        const size_t slash = driverPath.rfind('/');
        const std::string target = (slash == std::string::npos || slash == 0
                                        ? std::string("/") : driverPath.substr(0, slash + 1))
                                   + newName;
        auto driver = manager->DriverFor(mount, error);
        if(driver == nullptr) {
            SendError(response, 502, error.c_str());
            return;
        }
        response.async = true;
        driver->Rename(driverPath, target,
            [responsePtr = &response](bool ok, const std::string& err) {
            if(ok)
                SendOk(*responsePtr, 200, "renamed");
            else
                SendError(*responsePtr, 400, err.c_str());
        });
        return;
    }
    if(path == "/api/mounts/delete" && msg.method == METHOD::POST) {
        const int id = static_cast<int>(JsonUint(msg.content, "mount"));
        const std::string rel = JsonString(msg.content, "path");
        MountInfo mount;
        std::string driverPath, error;
        if(!manager->Resolve(id, rel, mount, driverPath, error)) {
            SendError(response, 404, error.c_str());
            return;
        }
        if(mount.readOnly) {
            SendError(response, 403, "read-only mount");
            return;
        }
        auto driver = manager->DriverFor(mount, error);
        if(driver == nullptr) {
            SendError(response, 502, error.c_str());
            return;
        }
        response.async = true;
        driver->Remove(driverPath, [responsePtr = &response](bool ok, const std::string& err) {
            if(ok)
                SendOk(*responsePtr, 200, "removed");
            else
                SendError(*responsePtr, 400, err.c_str());
        });
        return;
    }
    if(path == "/api/mounts/copy" && msg.method == METHOD::POST) {
        const int id = static_cast<int>(JsonUint(msg.content, "mount"));
        const int fromMount = static_cast<int>(JsonUint(msg.content, "fromMount"));
        const int toMount = static_cast<int>(JsonUint(msg.content, "toMount"));
        const std::string from = JsonString(msg.content, "from");
        const std::string to = JsonString(msg.content, "to");
        const bool move = JsonUint(msg.content, "move") != 0;
        response.async = true;
        manager->Transfer(fromMount > 0 ? fromMount : id, from,
                          toMount > 0 ? toMount : id, to, move,
            [responsePtr = &response, move](bool ok, const std::string& err) {
            if(ok)
                SendOk(*responsePtr, 201, move ? "moved" : "copied");
            else
                SendError(*responsePtr, 400, err.c_str());
        });
        return;
    }

    if(path == "/api/mounts/links" && msg.method == METHOD::POST) {
        MountLink link;
        link.mountId = static_cast<int>(JsonUint(msg.content, "mount"));
        link.path = JsonString(msg.content, "path");
        link.password = JsonString(msg.content, "password");
        const int expireSec = static_cast<int>(JsonUint(msg.content, "expireSec"));
        link.expireAt = expireSec > 0
                            ? static_cast<int64_t>(std::time(nullptr)) + expireSec : 0;
        link.maxDownloads = static_cast<int>(JsonUint(msg.content, "maxDownloads"));
        link.createdBy = m_currentUser;
        std::string error;
        if(!manager->CreateLink(link, error)) {
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("mount.share", link.path, true, link.token);
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "token", link.token.c_str());
        const std::string url = "/s/m/" + link.token;
        cJSON_AddStringToObject(root, "url", url.c_str());
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    if(path == "/api/mounts/links" && msg.method == METHOD::GET) {
        std::vector<MountLink> links;
        manager->ListLinks(m_currentUser, m_currentRole == "admin", links);
        cJSON* root = cJSON_CreateArray();
        for(const auto& link : links) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "token", link.token.c_str());
            cJSON_AddNumberToObject(item, "mount", link.mountId);
            cJSON_AddStringToObject(item, "path", link.path.c_str());
            cJSON_AddNumberToObject(item, "expireAt", static_cast<double>(link.expireAt));
            cJSON_AddNumberToObject(item, "maxDownloads", link.maxDownloads);
            cJSON_AddNumberToObject(item, "downloads", link.downloads);
            cJSON_AddStringToObject(item, "createdBy", link.createdBy.c_str());
            const std::string url = "/s/m/" + link.token;
            cJSON_AddStringToObject(item, "url", url.c_str());
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    if(path == "/api/mounts/links" && msg.method == METHOD::DEL) {
        const std::string token = UrlDecode(QueryValue(query, "token"));
        std::string error;
        if(!manager->RemoveLink(token, m_currentUser, m_currentRole == "admin", error)) {
            SendError(response, 403, error.c_str());
            return;
        }
        SendOk(response, 200, "removed");
        return;
    }

    if(path == "/api/mounts/tasks" && msg.method == METHOD::POST) {
        std::string error;
        if(!manager->AddTask(JsonString(msg.content, "url"),
                             static_cast<int>(JsonUint(msg.content, "mount")),
                             JsonString(msg.content, "path"), m_currentUser, error)) {
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("mount.task.add", JsonString(msg.content, "url"), true, "");
        SendOk(response, 201, "queued");
        return;
    }
    if(path == "/api/mounts/tasks" && msg.method == METHOD::GET) {
        std::vector<MountTask> tasks;
        manager->ListTasks(m_currentUser, m_currentRole == "admin", tasks);
        cJSON* root = cJSON_CreateArray();
        for(const auto& t : tasks) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddNumberToObject(item, "id", t.id);
            cJSON_AddStringToObject(item, "url", t.url.c_str());
            cJSON_AddNumberToObject(item, "mount", t.mountId);
            cJSON_AddStringToObject(item, "path", t.path.c_str());
            cJSON_AddStringToObject(item, "status", t.status.c_str());
            cJSON_AddNumberToObject(item, "downloaded", static_cast<double>(t.downloaded));
            cJSON_AddNumberToObject(item, "total", static_cast<double>(t.total));
            cJSON_AddStringToObject(item, "error", t.error.c_str());
            cJSON_AddStringToObject(item, "createdBy", t.createdBy.c_str());
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    if(path == "/api/mounts/tasks/cancel" && msg.method == METHOD::POST) {
        std::string error;
        if(!manager->CancelTask(static_cast<int>(JsonUint(msg.content, "id")),
                                m_currentUser, m_currentRole == "admin", error)) {
            SendError(response, 400, error.c_str());
            return;
        }
        SendOk(response, 200, "cancelled");
        return;
    }
    if(path == "/api/mounts/tasks" && msg.method == METHOD::DEL) {
        std::string error;
        if(!manager->RemoveTask(std::atoi(QueryValue(query, "id").c_str()),
                                m_currentUser, m_currentRole == "admin", error)) {
            SendError(response, 400, error.c_str());
            return;
        }
        SendOk(response, 200, "removed");
        return;
    }

    // 上传完成：请求体已写入临时文件
    if(path == "/api/mounts/upload" && msg.bodyStreamed) {
        auto it = m_mountUploads.find(&msg);
        if(it == m_mountUploads.end()) {
            SendError(response, 500, "upload state lost");
            return;
        }
        auto state = it->second;
        m_mountUploads.erase(it);
        if(state->out && state->out->is_open())
            state->out->close();          // 先落盘，再读取临时文件
        MountInfo mount;
        std::string error;
        auto* manager2 = manager;
        if(!manager2->GetMount(state->mountId, mount)) {
            std::error_code rmEc;
            fs::remove(state->tmpPath, rmEc);
            SendError(response, 500, "mount not found");
            return;
        }
        auto driver = manager2->DriverFor(mount, error);
        if(driver == nullptr) {
            std::error_code rmEc;
            fs::remove(state->tmpPath, rmEc);
            SendError(response, 502, error.c_str());
            return;
        }
        std::ifstream in(state->tmpPath, std::ios::binary);
        std::string data;
        if(in) {
            in.seekg(0, std::ios::end);
            const auto size = in.tellg();
            if(size > 0) {
                data.resize(static_cast<size_t>(size));
                in.seekg(0, std::ios::beg);
                in.read(&data[0], size);
                data.resize(static_cast<size_t>(in.gcount()));
            }
        }
        in.close();
        std::error_code rmEc;
        fs::remove(state->tmpPath, rmEc);
        if(state->failed || data.size() != state->written) {
            SendError(response, 500, "upload failed");
            return;
        }
        response.async = true;
        driver->Write(state->path, data,
            [responsePtr = &response](bool ok, const std::string& err) {
            if(ok)
                SendOk(*responsePtr, 201, "uploaded");
            else
                SendError(*responsePtr, 502, err.c_str());
        });
        return;
    }

    SendError(response, 404, "not found");
}


void CApiServer::ServeMountFile(const MountInfo& mount, const std::string& driverPath,
                                const uvNetPlus::Http::CHttpMsg& msg,
                                uvNetPlus::Http::CHttpResponse& response) {
    auto* manager = dynamic_cast<CMountManager*>(m_app->FindModule("mount"));
    if(manager == nullptr) {
        SendError(response, 503, "mount module not available");
        return;
    }
    std::string error;
    auto driver = manager->DriverFor(mount, error);
    if(driver == nullptr) {
        SendError(response, 502, error.c_str());
        return;
    }
    const std::string rangeHeader = GetHeader(msg, "Range");
    const std::string name = fs::path(driverPath).filename().string();
    response.async = true;
    auto pump = std::make_shared<DownloadPump>();
    pump->manager = manager;
    pump->driver = driver;
    pump->path = driverPath;
    pump->response = &response;
    driver->Stat(driverPath, [pump, rangeHeader, name, responsePtr = &response](
                                 bool ok, const MountEntry& st, const std::string& err) {
        if(!ok) {
            SendError(*responsePtr, 404, err.c_str());
            return;
        }
        if(st.isDir) {
            SendError(*responsePtr, 400, "is a directory");
            return;
        }
        uint64_t start = 0;
        uint64_t end = st.size > 0 ? st.size - 1 : 0;
        bool partial = false;
        if(!rangeHeader.empty() && rangeHeader.rfind("bytes=", 0) == 0
           && rangeHeader.find(',') == std::string::npos) {
            const std::string spec = rangeHeader.substr(6);
            const size_t dash = spec.find('-');
            if(dash != std::string::npos) {
                const std::string first = spec.substr(0, dash);
                const std::string last = spec.substr(dash + 1);
                if(first.empty()) {
                    const uint64_t suffix = std::strtoull(last.c_str(), nullptr, 10);
                    if(suffix > 0) {
                        start = suffix >= st.size ? 0 : st.size - suffix;
                        partial = true;
                    }
                } else {
                    start = std::strtoull(first.c_str(), nullptr, 10);
                    if(!last.empty()) {
                        end = std::strtoull(last.c_str(), nullptr, 10);
                        if(end >= st.size && st.size > 0)
                            end = st.size - 1;
                    }
                    partial = true;
                }
                if(st.size == 0 || start >= st.size || start > end) {
                    std::string head = "Content-Range: bytes */" + std::to_string(st.size)
                                       + "\r\nContent-Length: 0\r\n"
                                       + SecurityHeaders();
                    responsePtr->statusCode = 416;
                    responsePtr->WriteHead(416, "Range Not Satisfiable", head);
                    responsePtr->End();
                    return;
                }
            }
        }
        pump->offset = start;
        pump->end = end;
        const uint64_t length = st.size == 0 ? 0 : (end - start + 1);
        std::string head;
        head += "Content-Type: application/octet-stream\r\n";
        head += "Content-Length: " + std::to_string(length) + "\r\n";
        head += "Accept-Ranges: bytes\r\n";
        head += "Content-Disposition: attachment; filename=\"" + name + "\"\r\n";
        head += SecurityHeaders();
        if(partial)
            head += "Content-Range: bytes " + std::to_string(start) + "-"
                    + std::to_string(end) + "/" + std::to_string(st.size) + "\r\n";
        const int status = partial ? 206 : 200;
        responsePtr->statusCode = status;
        responsePtr->WriteHead(status, partial ? "Partial Content" : "", head);
        if(length == 0) {
            responsePtr->End();
            return;
        }
        responsePtr->OnClose = [pump](uvNetPlus::Http::CHttpResponse&) {
            pump->cancelled = true;
        };
        auto step = std::make_shared<std::function<void()>>();
        *step = [pump, step]() {
            if(pump->cancelled || pump->offset > pump->end) {
                if(!pump->cancelled)
                    pump->response->End();
                return;
            }
            const uint64_t chunk = std::min<uint64_t>(pump->end - pump->offset + 1,
                                                      1024 * 1024);
            pump->driver->ReadRange(pump->path, pump->offset, chunk,
                [pump, step](bool ok, const std::string& data, const std::string& err) {
                if(pump->cancelled)
                    return;
                if(!ok) {
                    LINAS_WARN("挂载下载失败: %s（%s）", pump->path.c_str(), err.c_str());
                    pump->response->End();
                    return;
                }
                if(!data.empty())
                    pump->response->Write(data);
                pump->offset += data.size();
                if(data.empty()) {
                    pump->response->End();
                    return;
                }
                (*step)();
            });
        };
        (*step)();
    });
}

void CApiServer::HandleMountPublicLink(const uvNetPlus::Http::CHttpMsg& msg,
                                       uvNetPlus::Http::CHttpResponse& response) {
    std::string raw = msg.path;
    std::string query;
    const size_t q = raw.find('?');
    if(q != std::string::npos) {
        query = raw.substr(q + 1);
        raw = raw.substr(0, q);
    }
    const std::string prefix = "/s/m/";
    if(raw.rfind(prefix, 0) != 0) {
        SendError(response, 404, "not found");
        return;
    }
    const std::string token = UrlDecode(raw.substr(prefix.size()));
    const std::string password = UrlDecode(QueryValue(query, "password"));
    auto* manager = dynamic_cast<CMountManager*>(m_app->FindModule("mount"));
    if(manager == nullptr) {
        SendError(response, 503, "mount module not available");
        return;
    }
    MountLink link;
    std::string error;
    if(!manager->ResolveLink(token, password, link, error)) {
        SendError(response, 403, error.c_str());
        return;
    }
    MountInfo mount;
    if(!manager->GetMount(link.mountId, mount)) {
        SendError(response, 404, "挂载不存在");
        return;
    }
    ServeMountFile(mount, link.path, msg, response);
}

} // namespace linas

#include "rdcore/linas_api.h"

#include <cctype>

#include <cJSON.h>

#include "rdcore/log.h"

namespace lrd {

namespace {

// 从 {"error": "..."} 或纯文本响应里提取可读错误
std::string ExtractError(const HttpResponse& resp, const std::string& fallback) {
    cJSON* body = cJSON_Parse(resp.body.c_str());
    if (body != nullptr) {
        cJSON* err = cJSON_GetObjectItemCaseSensitive(body, "error");
        std::string msg = (cJSON_IsString(err) && err->valuestring) ? err->valuestring : "";
        cJSON_Delete(body);
        if (!msg.empty()) return msg + "（HTTP " + std::to_string(resp.status) + "）";
    }
    if (!resp.error.empty()) return resp.error;
    // 网关/代理错误页（nginx 502/504 等）是 HTML，不做原文回显
    const bool looksHtml = resp.body.find('<') != std::string::npos &&
                           (resp.body.find("<html") != std::string::npos ||
                            resp.body.find("<head") != std::string::npos ||
                            resp.body.find("<center>") != std::string::npos);
    if (looksHtml || resp.status == 502 || resp.status == 504) {
        if (resp.status == 502) return "服务器网关错误（HTTP 502）：后端服务不可达";
        if (resp.status == 504) return "服务器网关超时（HTTP 504）";
        return fallback + "（HTTP " + std::to_string(resp.status) + "）";
    }
    if (!resp.body.empty() && resp.body.size() < 200) return resp.body;
    return fallback + "（HTTP " + std::to_string(resp.status) + "）";
}

std::string GetStr(const cJSON* obj, const char* key, const char* fb = "") {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return (cJSON_IsString(v) && v->valuestring) ? v->valuestring : fb;
}
long long GetInt(const cJSON* obj, const char* key, long long fb = 0) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsNumber(v) ? static_cast<long long>(v->valuedouble) : fb;
}
bool GetBool(const cJSON* obj, const char* key) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsBool(v) ? cJSON_IsTrue(v) : cJSON_IsNumber(v) && v->valuedouble != 0;
}

std::string FileQuery(const std::string& share, const std::string& rel) {
    auto enc = [](const std::string& s) {
        std::string o;
        char buf[8];
        for (unsigned char c : s) {
            if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || c == '/')
                o.push_back(static_cast<char>(c));
            else {
                std::snprintf(buf, sizeof(buf), "%%%02X", c);
                o += buf;
            }
        }
        return o;
    };
    return "?share=" + enc(share) + "&path=" + enc(rel);
}

std::string UrlEncValue(const std::string& s) {
    std::string o;
    char buf[8];
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
            o.push_back(static_cast<char>(c));
        else {
            std::snprintf(buf, sizeof(buf), "%%%02X", c);
            o += buf;
        }
    }
    return o;
}

} // namespace

LinasApi::LinasApi(std::string baseUrl) : m_baseUrl(baseUrl) {
    m_http = HttpClient(std::move(baseUrl));
}

void LinasApi::setBaseUrl(const std::string& baseUrl) {
    m_baseUrl = baseUrl;
    m_http = HttpClient(baseUrl);
}

LoginResult LinasApi::login(const std::string& username, const std::string& password) {
    LoginResult out;
    cJSON* body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "username", username.c_str());
    cJSON_AddStringToObject(body, "password", password.c_str());
    char* text = cJSON_PrintUnformatted(body);
    const std::string payload = text ? text : "{}";
    cJSON_free(text);
    cJSON_Delete(body);

    const HttpResponse resp = postJson("/api/login", payload);
    if (!resp.error.empty()) {
        out.error = resp.error;
        return out;
    }
    if (!resp.ok()) {
        out.error = resp.status == 401 ? "用户名或密码错误" : ExtractError(resp, "登录失败");
        return out;
    }
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) {
        out.error = "登录响应解析失败";
        return out;
    }
    cJSON* need2fa = cJSON_GetObjectItemCaseSensitive(root, "need2fa");
    if (cJSON_IsBool(need2fa) && cJSON_IsTrue(need2fa)) {
        out.need2fa = true;
        out.error = "暂不支持两步验证，请使用未开启 2FA 的账号";
        cJSON_Delete(root);
        return out;
    }
    cJSON* token = cJSON_GetObjectItemCaseSensitive(root, "token");
    cJSON* uname = cJSON_GetObjectItemCaseSensitive(root, "username");
    cJSON* role = cJSON_GetObjectItemCaseSensitive(root, "role");
    if (cJSON_IsString(token) && token->valuestring) {
        out.ok = true;
        out.token = token->valuestring;
        out.username = (cJSON_IsString(uname) && uname->valuestring) ? uname->valuestring : username;
        out.role = (cJSON_IsString(role) && role->valuestring) ? role->valuestring : "user";
    } else {
        out.error = "登录响应缺少 token";
    }
    cJSON_Delete(root);
    return out;
}

void LinasApi::logout() { postJson("/api/logout", "{}"); }

bool LinasApi::ticket(std::string& ticketOut) {
    const HttpResponse resp = postJson("/api/ticket", "{}");
    if (!resp.ok()) return false;
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) return false;
    cJSON* t = cJSON_GetObjectItemCaseSensitive(root, "ticket");
    const bool ok = cJSON_IsString(t) && t->valuestring;
    if (ok) ticketOut = t->valuestring;
    cJSON_Delete(root);
    return ok;
}

bool LinasApi::features(std::vector<FeatureInfo>& out) {
    const HttpResponse resp = get("/api/permissions");
    if (!resp.ok()) return false;
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) return false;
    cJSON* list = cJSON_GetObjectItemCaseSensitive(root, "features");
    if (cJSON_IsArray(list)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, list) {
            cJSON* key = cJSON_GetObjectItemCaseSensitive(item, "key");
            cJSON* label = cJSON_GetObjectItemCaseSensitive(item, "label");
            if (cJSON_IsString(key) && key->valuestring)
                out.push_back({key->valuestring,
                               (cJSON_IsString(label) && label->valuestring)
                                   ? label->valuestring : key->valuestring});
        }
    }
    cJSON_Delete(root);
    return true;
}

// ======== 模块化 API ========

bool LinasApi::fileRoots(std::vector<FileRoot>& out) {
    const HttpResponse resp = get("/api/files/roots");
    if (!resp.ok()) return false;
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr || !cJSON_IsArray(root)) {
        cJSON_Delete(root);
        return false;
    }
    cJSON* item = nullptr;
    cJSON_ArrayForEach(item, root) {
        FileRoot r;
        r.key = GetStr(item, "key");
        r.label = GetStr(item, "label", r.key.c_str());
        r.kind = GetStr(item, "kind");
        out.push_back(r);
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::fileList(const std::string& share, const std::string& rel,
                        std::vector<FileEntry>& out, bool& writable, std::string& err,
                        const std::string& sort) {
    writable = false;
    std::string sortKey = "name";
    std::string sortOrder = "asc";
    const size_t us = sort.rfind('_');
    if (us != std::string::npos) {
        sortKey = sort.substr(0, us);
        sortOrder = sort.substr(us + 1);
    }
    const std::string q = FileQuery(share, rel) + "&sort=" + UrlEncValue(sortKey) +
                          "&order=" + UrlEncValue(sortOrder) + "&limit=500&offset=0";
    const HttpResponse resp = get("/api/files" + q);
    if (!resp.ok()) {
        err = "HTTP " + std::to_string(resp.status) + (resp.error.empty() ? "" : " " + resp.error);
        return false;
    }
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) {
        err = "响应解析失败";
        return false;
    }
    writable = GetBool(root, "writable");
    cJSON* list = cJSON_GetObjectItemCaseSensitive(root, "entries");
    if (cJSON_IsArray(list)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, list) {
            FileEntry e;
            e.name = GetStr(item, "name");
            // 服务端 entries 只给 name（无 path）；按当前目录拼相对路径，
            // 否则子目录里再打开下级会丢父路径。
            std::string entryPath = GetStr(item, "path");
            if (entryPath.empty())
                entryPath = rel.empty() ? e.name : rel + "/" + e.name;
            e.path = entryPath;
            e.isDir = GetBool(item, "isDir");
            e.size = GetInt(item, "size");
            e.mtime = GetInt(item, "mtime");
            if (!e.name.empty()) out.push_back(e);
        }
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::fileMkdir(const std::string& share, const std::string& rel) {
    return postJson("/api/files/mkdir" + FileQuery(share, rel), "{}").ok();
}

bool LinasApi::fileRename(const std::string& share, const std::string& rel,
                          const std::string& newName) {
    std::string body = "{\"newName\":\"";
    for (char c : newName) {
        if (c == '"' || c == '\\') body.push_back('\\');
        body.push_back(c);
    }
    body += "\"}";
    return postJson("/api/files/rename" + FileQuery(share, rel), body).ok();
}

bool LinasApi::fileDelete(const std::string& share, const std::string& rel) {
    return request("DELETE", "/api/files" + FileQuery(share, rel)).ok();
}

bool LinasApi::fileDownload(const std::string& share, const std::string& rel,
                            const std::string& savePath, size_t* sizeOut, std::string& err,
                            FileProgress progress) {
    return m_http.downloadToFile("/api/files/download" + FileQuery(share, rel), savePath,
                                 nullptr, sizeOut, err,
                                 progress ? HttpClient::ProgressFn(progress) : nullptr);
}

bool LinasApi::fileUpload(const std::string& share, const std::string& rel,
                          const std::string& localPath, size_t* sizeOut, std::string& err,
                          FileProgress progress) {
    return m_http.putFile("/api/files/upload" + FileQuery(share, rel), localPath,
                          nullptr, sizeOut, err,
                          progress ? HttpClient::ProgressFn(progress) : nullptr);
}

bool LinasApi::fileZipDownload(const std::string& share, const std::string& rel,
                               const std::string& savePath, size_t* sizeOut,
                               std::string& err, FileProgress progress) {
    return m_http.downloadToFile("/api/files/zip" + FileQuery(share, rel), savePath,
                                 nullptr, sizeOut, err,
                                 progress ? HttpClient::ProgressFn(progress) : nullptr);
}

bool LinasApi::fileFavorites(std::vector<FileFavorite>& out, std::string& err,
                             const std::string& tag) {
    err.clear();
    std::string q;
    if (!tag.empty()) q = "?tag=" + UrlEncValue(tag);
    const HttpResponse resp = get("/api/files/favorites" + q);
    if (!resp.ok()) {
        err = ExtractError(resp, "读取文件收藏失败");
        return false;
    }
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) {
        err = "收藏响应解析失败";
        return false;
    }
    cJSON* list = cJSON_GetObjectItemCaseSensitive(root, "entries");
    if (cJSON_IsArray(list)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, list) {
            FileFavorite f;
            f.root = GetStr(item, "root");
            f.path = GetStr(item, "path");
            f.name = GetStr(item, "name");
            f.isDir = GetBool(item, "isDir");
            f.exists = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(item, "exists"));
            f.size = GetInt(item, "size");
            f.mtime = GetInt(item, "mtime");
            f.at = GetInt(item, "at");
            cJSON* tags = cJSON_GetObjectItemCaseSensitive(item, "tags");
            if (cJSON_IsArray(tags)) {
                cJSON* t = nullptr;
                cJSON_ArrayForEach(t, tags) {
                    if (cJSON_IsString(t) && t->valuestring)
                        f.tags.push_back(t->valuestring);
                }
            }
            if (!f.path.empty()) out.push_back(std::move(f));
        }
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::fileFavorite(const std::string& share, const std::string& rel,
                            bool favorite, const std::vector<std::string>& tags,
                            std::string& err) {
    err.clear();
    cJSON* body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "share", share.c_str());
    cJSON_AddStringToObject(body, "path", rel.c_str());
    cJSON_AddBoolToObject(body, "favorite", favorite);
    cJSON* arr = cJSON_CreateArray();
    for (const auto& t : tags)
        cJSON_AddItemToArray(arr, cJSON_CreateString(t.c_str()));
    cJSON_AddItemToObject(body, "tags", arr);
    char* text = cJSON_PrintUnformatted(body);
    const std::string payload = text ? text : "{}";
    cJSON_free(text);
    cJSON_Delete(body);
    const HttpResponse resp =
        postJson("/api/files/favorite" + FileQuery(share, rel), payload);
    if (!resp.ok()) {
        err = ExtractError(resp, favorite ? "收藏失败" : "取消收藏失败");
        return false;
    }
    return true;
}

bool LinasApi::fileDetail(const std::string& share, const std::string& rel,
                          FileDetail& out, std::string& err) {
    err.clear();
    const HttpResponse resp = get("/api/files/entry" + FileQuery(share, rel));
    if (!resp.ok()) {
        err = ExtractError(resp, "读取条目详情失败");
        return false;
    }
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) {
        err = "详情响应解析失败";
        return false;
    }
    out.name = GetStr(root, "name");
    out.path = GetStr(root, "path");
    out.root = GetStr(root, "root");
    out.share = GetStr(root, "share");
    out.owner = GetStr(root, "owner");
    out.hash = GetStr(root, "hash");
    out.isDir = GetBool(root, "isDir");
    out.favorite = GetBool(root, "favorite");
    out.size = GetInt(root, "size");
    out.mtime = GetInt(root, "mtime");
    out.version = GetInt(root, "version");
    out.versionCount = GetInt(root, "versionCount");
    out.id = GetInt(root, "id");
    cJSON_Delete(root);
    return true;
}

bool LinasApi::fsReindex(const std::string& share, std::string& err) {
    err.clear();
    const HttpResponse resp = postJson(
        "/api/fs/reindex?share=" + UrlEncValue(share), "{}");
    if (!resp.ok()) {
        err = ExtractError(resp, "重建索引失败");
        return false;
    }
    return true;
}

bool LinasApi::shares(std::vector<ShareInfo>& out) {
    const HttpResponse resp = get("/api/shares");
    if (!resp.ok()) return false;
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr || !cJSON_IsArray(root)) {
        cJSON_Delete(root);
        return false;
    }
    cJSON* item = nullptr;
    cJSON_ArrayForEach(item, root) {
        ShareInfo s;
        s.name = GetStr(item, "name");
        s.protocol = GetStr(item, "protocol");
        s.path = GetStr(item, "path");
        out.push_back(s);
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::shareCreate(const std::string& name, const std::string& protocol,
                           const std::string& path, std::string& err) {
    err.clear();
    cJSON* body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "name", name.c_str());
    cJSON_AddStringToObject(body, "protocol", protocol.c_str());
    cJSON_AddStringToObject(body, "path", path.c_str());
    cJSON_AddBoolToObject(body, "createDir", 1);
    char* text = cJSON_PrintUnformatted(body);
    const std::string payload = text ? text : "{}";
    cJSON_free(text);
    cJSON_Delete(body);
    const HttpResponse resp = postJson("/api/shares", payload);
    if (!resp.ok()) {
        err = ExtractError(resp, "创建共享失败");
        return false;
    }
    return true;
}

bool LinasApi::shareDelete(const std::string& name, std::string& err) {
    err.clear();
    const HttpResponse resp = request("DELETE", "/api/shares?name=" + UrlEncValue(name));
    if (!resp.ok()) {
        err = ExtractError(resp, "删除共享失败");
        return false;
    }
    return true;
}

bool LinasApi::disks(std::vector<DiskInfo>& out) {
    const HttpResponse resp = get("/api/disks");
    if (!resp.ok()) return false;
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr || !cJSON_IsArray(root)) {
        cJSON_Delete(root);
        return false;
    }
    cJSON* item = nullptr;
    cJSON_ArrayForEach(item, root) {
        DiskInfo d;
        d.name = GetStr(item, "name");
        d.mountPoint = GetStr(item, "mountPoint");
        d.fsType = GetStr(item, "fsType");
        d.total = GetInt(item, "total");
        d.free = GetInt(item, "free");
        if (d.total > 0) out.push_back(d);
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::health(std::string& status, std::vector<std::string>& issues) {
    const HttpResponse resp = get("/api/health");
    if (!resp.ok()) return false;
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) return false;
    status = GetStr(root, "status", "-");
    cJSON* list = cJSON_GetObjectItemCaseSensitive(root, "issues");
    if (cJSON_IsArray(list)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, list) {
            if (cJSON_IsString(item) && item->valuestring)
                issues.push_back(item->valuestring);
        }
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::systemJson(std::string& raw) {
    const HttpResponse resp = get("/api/system");
    if (!resp.ok()) return false;
    raw = resp.body;
    return true;
}

bool LinasApi::downloads(std::vector<DownloadTask>& out) {
    const HttpResponse resp = get("/api/downloads");
    if (!resp.ok()) return false;
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) return false;
    cJSON* list = cJSON_GetObjectItemCaseSensitive(root, "tasks");
    if (cJSON_IsArray(list)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, list) {
            DownloadTask t;
            cJSON* idv = cJSON_GetObjectItemCaseSensitive(item, "id");
            t.id = cJSON_IsNumber(idv) ? std::to_string(static_cast<long long>(idv->valuedouble))
                                       : GetStr(item, "id");
            t.status = GetStr(item, "status");
            t.name = GetStr(item, "name");
            t.kind = GetStr(item, "kind");
            t.error = GetStr(item, "error");
            if (t.name.empty()) t.name = GetStr(item, "source");
            if (t.name.empty()) t.name = GetStr(item, "url");
            cJSON* prog = cJSON_GetObjectItemCaseSensitive(item, "progress");
            if (cJSON_IsNumber(prog)) t.progress = prog->valuedouble;
            t.totalBytes = GetInt(item, "totalBytes");
            t.downloadedBytes = GetInt(item, "downloadedBytes");
            t.downloadRate = GetInt(item, "downloadRate");
            t.uploadRate = GetInt(item, "uploadRate");
            t.etaSeconds = GetInt(item, "etaSeconds", -1);
            t.destRoot = GetStr(item, "destRoot");
            t.destPath = GetStr(item, "destPath");
            t.finalPath = GetStr(item, "finalPath");
            t.ratio = GetInt(item, "ratio");
            t.createdAt = GetInt(item, "createdAt");
            t.updatedAt = GetInt(item, "updatedAt");
            if (!t.id.empty()) out.push_back(t);
        }
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::downloadTask(const std::string& id, DownloadTask& out,
                            std::vector<DownloadFile>& files, std::string& err) {
    err.clear();
    const std::string path = "/api/downloads/" + UrlEncValue(id);
    const HttpResponse resp = get(path);
    if (!resp.ok()) {
        err = ExtractError(resp, "读取任务详情失败");
        return false;
    }
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) {
        err = "任务详情解析失败";
        return false;
    }
    cJSON* idv = cJSON_GetObjectItemCaseSensitive(root, "id");
    out.id = cJSON_IsNumber(idv) ? std::to_string(static_cast<long long>(idv->valuedouble))
                                : GetStr(root, "id");
    out.status = GetStr(root, "status");
    out.name = GetStr(root, "name");
    out.kind = GetStr(root, "kind");
    out.error = GetStr(root, "error");
    cJSON* prog = cJSON_GetObjectItemCaseSensitive(root, "progress");
    if (cJSON_IsNumber(prog)) out.progress = prog->valuedouble;
    out.totalBytes = GetInt(root, "totalBytes");
    out.downloadedBytes = GetInt(root, "downloadedBytes");
    out.downloadRate = GetInt(root, "downloadRate");
    out.uploadRate = GetInt(root, "uploadRate");
    out.etaSeconds = GetInt(root, "etaSeconds", -1);
    out.destRoot = GetStr(root, "destRoot");
    out.destPath = GetStr(root, "destPath");
    out.source = GetStr(root, "source");
    out.finalPath = GetStr(root, "finalPath");
    out.stagingPath = GetStr(root, "stagingPath");
    out.infoHash = GetStr(root, "infoHash");
    out.btState = GetStr(root, "btState");
    out.userAgent = GetStr(root, "userAgent");
    out.referer = GetStr(root, "referer");
    out.sha256 = GetStr(root, "sha256");
    out.seeding = GetBool(root, "seeding");
    out.ratio = GetInt(root, "ratio");
    out.downloadLimit = GetInt(root, "downloadLimit");
    out.uploadLimit = GetInt(root, "uploadLimit");
    out.createdAt = GetInt(root, "createdAt");
    out.startedAt = GetInt(root, "startedAt");
    out.finishedAt = GetInt(root, "finishedAt");
    out.updatedAt = GetInt(root, "updatedAt");
    if (cJSON* tr = cJSON_GetObjectItemCaseSensitive(root, "trackers")) {
        if (cJSON_IsArray(tr)) {
            cJSON* it = nullptr;
            cJSON_ArrayForEach(it, tr)
                if (cJSON_IsString(it) && it->valuestring)
                    out.trackers.emplace_back(it->valuestring);
        }
    }
    if (cJSON* ps = cJSON_GetObjectItemCaseSensitive(root, "peers")) {
        if (cJSON_IsArray(ps)) {
            cJSON* it = nullptr;
            cJSON_ArrayForEach(it, ps) {
                DownloadPeer p;
                p.address = GetStr(it, "address");
                p.client = GetStr(it, "client");
                p.downloadRate = GetInt(it, "downloadRate");
                p.uploadRate = GetInt(it, "uploadRate");
                p.downloaded = GetInt(it, "downloaded");
                p.uploaded = GetInt(it, "uploaded");
                p.progress = GetInt(it, "progress");
                p.seed = GetBool(it, "seed");
                out.peers.push_back(p);
            }
            out.peersCount = static_cast<int>(out.peers.size());
        }
    }
    cJSON* list = cJSON_GetObjectItemCaseSensitive(root, "files");
    if (cJSON_IsArray(list)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, list) {
            DownloadFile f;
            f.index = static_cast<int>(GetInt(item, "index"));
            f.path = GetStr(item, "path");
            f.size = GetInt(item, "size");
            f.downloaded = GetInt(item, "downloaded");
            f.selected = GetBool(item, "selected");
            files.push_back(std::move(f));
        }
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::downloadSelectFiles(const std::string& id, const std::vector<int>& indexes,
                                   std::string& err) {
    err.clear();
    cJSON* body = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    for (int idx : indexes) cJSON_AddItemToArray(arr, cJSON_CreateNumber(idx));
    cJSON_AddItemToObject(body, "selected", arr);
    char* text = cJSON_PrintUnformatted(body);
    const std::string payload = text ? text : "{}";
    cJSON_free(text);
    cJSON_Delete(body);
    const HttpResponse resp =
        postJson("/api/downloads/" + UrlEncValue(id) + "/files", payload);
    if (!resp.ok()) {
        err = ExtractError(resp, "应用文件选择失败");
        return false;
    }
    return true;
}

bool LinasApi::downloadRoots(std::vector<DownloadRoot>& out, bool* btAvailable,
                             std::string& err, bool* enabled, bool* engineReady) {
    err.clear();
    if (btAvailable) *btAvailable = false;
    if (enabled) *enabled = false;
    if (engineReady) *engineReady = false;
    const HttpResponse resp = get("/api/downloads/roots");
    if (!resp.ok()) {
        err = ExtractError(resp, "读取下载位置失败");
        return false;
    }
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) {
        err = "下载位置响应解析失败";
        return false;
    }
    if (btAvailable) *btAvailable = GetBool(root, "bt");
    if (enabled) *enabled = GetBool(root, "enabled");
    if (engineReady) *engineReady = GetBool(root, "engineReady");
    cJSON* list = cJSON_GetObjectItemCaseSensitive(root, "roots");
    if (cJSON_IsArray(list)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, list) {
            DownloadRoot r;
            r.key = GetStr(item, "key");
            r.label = GetStr(item, "label", r.key.c_str());
            r.writable = GetBool(item, "writable");
            r.freeBytes = GetInt(item, "freeBytes");
            if (!r.key.empty()) out.push_back(r);
        }
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::downloadCreate(const std::string& kind, const std::string& source,
                              const std::string& destRoot, const std::string& destPath,
                              std::string& err) {
    err.clear();
    cJSON* body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "kind", kind.c_str());
    cJSON_AddStringToObject(body, "source", source.c_str());
    cJSON* dest = cJSON_CreateObject();
    cJSON_AddStringToObject(dest, "root", destRoot.c_str());
    cJSON_AddStringToObject(dest, "path", destPath.c_str());
    cJSON_AddItemToObject(body, "dest", dest);
    char* text = cJSON_PrintUnformatted(body);
    const std::string payload = text ? text : "{}";
    cJSON_free(text);
    cJSON_Delete(body);

    const HttpResponse resp = postJson("/api/downloads", payload);
    if (!resp.error.empty()) {
        err = resp.error;
        return false;
    }
    if (!resp.ok()) {
        err = ExtractError(resp, "创建下载任务失败");
        return false;
    }
    return true;
}

bool LinasApi::downloadAction(const std::string& id, const char* action) {
    return postJson(std::string("/api/downloads/") + id + "/" + action, "{}").ok();
}

bool LinasApi::downloadDelete(const std::string& id, bool deleteData) {
    return request("DELETE", "/api/downloads/" + id + (deleteData ? "?deleteData=1" : "")).ok();
}

bool LinasApi::downloadActionErr(const std::string& id, const char* action,
                                 std::string& err) {
    err.clear();
    const HttpResponse resp = postJson(std::string("/api/downloads/") + id + "/" + action, "{}");
    if (!resp.ok()) {
        err = ExtractError(resp, "下载操作失败");
        return false;
    }
    return true;
}

bool LinasApi::downloadSetLimits(const std::string& id, long long downloadLimit,
                                 long long uploadLimit, std::string& err) {
    err.clear();
    cJSON* body = cJSON_CreateObject();
    cJSON_AddNumberToObject(body, "downloadLimit", static_cast<double>(downloadLimit));
    cJSON_AddNumberToObject(body, "uploadLimit", static_cast<double>(uploadLimit));
    char* text = cJSON_PrintUnformatted(body);
    const std::string payload = text ? text : "{}";
    cJSON_free(text);
    cJSON_Delete(body);
    const HttpResponse resp = postJson("/api/downloads/" + id + "/limits", payload);
    if (!resp.ok()) {
        err = ExtractError(resp, "保存限速失败");
        return false;
    }
    return true;
}

bool LinasApi::downloadPost(const std::string& path, const std::string& payload,
                            std::string& outBody, std::string& err) {
    err.clear();
    const HttpResponse resp = postJson(path, payload.empty() ? "{}" : payload);
    if (!resp.ok()) {
        err = ExtractError(resp, "请求失败");
        return false;
    }
    outBody = resp.body;
    return true;
}

bool LinasApi::mediaLibs(std::vector<std::pair<int, std::string>>& out) {
    const HttpResponse resp = get("/api/media/libs");
    if (!resp.ok()) return false;
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr || !cJSON_IsArray(root)) {
        cJSON_Delete(root);
        return false;
    }
    cJSON* item = nullptr;
    cJSON_ArrayForEach(item, root) {
        const long long id = GetInt(item, "id");
        const std::string name = GetStr(item, "name");
        if (id != 0) out.push_back({static_cast<int>(id), name});
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::videos(const std::string& kind, int limit,
                      std::vector<std::pair<long long, std::string>>& out, int& total) {
    total = 0;
    const HttpResponse resp = get("/api/videos?kind=" + kind + "&limit=" +
                                  std::to_string(limit) + "&offset=0&sort=name_asc");
    if (!resp.ok()) return false;
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) return false;
    total = static_cast<int>(GetInt(root, "total"));
    cJSON* list = cJSON_GetObjectItemCaseSensitive(root, "items");
    if (cJSON_IsArray(list)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, list) {
            const long long id = GetInt(item, "id");
            const std::string title = GetStr(item, "title");
            out.push_back({id, title});
        }
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::auditExport(const std::string& savePath, size_t* sizeOut, std::string& err) {
    return m_http.downloadToFile("/api/audit/export", savePath, nullptr, sizeOut, err);
}

bool LinasApi::auditStats(int days, std::vector<std::pair<std::string, long long>>& daily,
                          long long& total, long long& okCount, long long& failCount) {
    total = okCount = failCount = 0;
    const HttpResponse resp = get("/api/audit/stats?days=" + std::to_string(days));
    if (!resp.ok()) return false;
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) return false;
    total = GetInt(root, "total");
    okCount = GetInt(root, "ok");
    failCount = GetInt(root, "fail");
    cJSON* list = cJSON_GetObjectItemCaseSensitive(root, "daily");
    if (cJSON_IsArray(list)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, list)
            daily.emplace_back(GetStr(item, "date"), GetInt(item, "total"));
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::userCreate(const std::string& name, const std::string& password,
                          const std::string& role, std::string& err) {
    err.clear();
    cJSON* body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "username", name.c_str());
    cJSON_AddStringToObject(body, "password", password.c_str());
    cJSON_AddStringToObject(body, "role", role.c_str());
    char* text = cJSON_PrintUnformatted(body);
    const std::string payload = text ? text : "{}";
    cJSON_free(text);
    cJSON_Delete(body);
    const HttpResponse resp = postJson("/api/users", payload);
    if (!resp.ok()) {
        err = ExtractError(resp, "创建用户失败");
        return false;
    }
    return true;
}

bool LinasApi::userDelete(const std::string& name, std::string& err) {
    err.clear();
    const HttpResponse resp = request("DELETE", "/api/users?name=" + UrlEncValue(name));
    if (!resp.ok()) {
        err = ExtractError(resp, "删除用户失败");
        return false;
    }
    return true;
}

bool LinasApi::userSetQuota(const std::string& name, long long quotaBytes, std::string& err) {
    err.clear();
    cJSON* body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "username", name.c_str());
    cJSON_AddNumberToObject(body, "quota", static_cast<double>(quotaBytes));
    char* text = cJSON_PrintUnformatted(body);
    const std::string payload = text ? text : "{}";
    cJSON_free(text);
    cJSON_Delete(body);
    const HttpResponse resp = postJson("/api/users/quota", payload);
    if (!resp.ok()) {
        err = ExtractError(resp, "设置配额失败");
        return false;
    }
    return true;
}

bool LinasApi::userSetLimits(const std::string& name, int uploadKbps, int downloadKbps,
                             std::string& err) {
    err.clear();
    cJSON* body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "username", name.c_str());
    cJSON_AddNumberToObject(body, "uploadKbps", uploadKbps);
    cJSON_AddNumberToObject(body, "downloadKbps", downloadKbps);
    char* text = cJSON_PrintUnformatted(body);
    const std::string payload = text ? text : "{}";
    cJSON_free(text);
    cJSON_Delete(body);
    const HttpResponse resp = postJson("/api/users/limits", payload);
    if (!resp.ok()) {
        err = ExtractError(resp, "设置限速失败");
        return false;
    }
    return true;
}

bool LinasApi::userSetRole(const std::string& name, const std::string& role, std::string& err) {
    err.clear();
    cJSON* body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "username", name.c_str());
    cJSON_AddStringToObject(body, "role", role.c_str());
    char* text = cJSON_PrintUnformatted(body);
    const std::string payload = text ? text : "{}";
    cJSON_free(text);
    cJSON_Delete(body);
    const HttpResponse resp = postJson("/api/users/role", payload);
    if (!resp.ok()) {
        err = ExtractError(resp, "修改角色失败");
        return false;
    }
    return true;
}

bool LinasApi::mountsList(std::vector<MountInfo>& out) {
    const HttpResponse resp = get("/api/mounts");
    if (!resp.ok()) return false;
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) return false;
    cJSON* list = cJSON_IsArray(root) ? root
                                      : cJSON_GetObjectItemCaseSensitive(root, "mounts");
    if (cJSON_IsArray(list)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, list) {
            MountInfo m;
            m.id = GetInt(item, "id");
            m.name = GetStr(item, "name");
            m.driver = GetStr(item, "driver");
            m.path = GetStr(item, "mountPath");
            m.readOnly = GetBool(item, "readOnly");
            m.enabled = GetBool(item, "enabled");
            if (m.id != 0) out.push_back(std::move(m));
        }
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::mountDirList(long long id, const std::string& rel,
                            std::vector<FileEntry>& out, bool& readOnly,
                            std::string& err) {
    err.clear();
    readOnly = false;
    const std::string q = "?mount=" + std::to_string(id) + "&path=" + UrlEncValue(rel);
    const HttpResponse resp = get("/api/mounts/list" + q);
    if (!resp.ok()) {
        err = ExtractError(resp, "读取挂载目录失败");
        return false;
    }
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) {
        err = "挂载目录响应解析失败";
        return false;
    }
    readOnly = GetBool(root, "readOnly");
    cJSON* list = cJSON_GetObjectItemCaseSensitive(root, "entries");
    if (cJSON_IsArray(list)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, list) {
            FileEntry e;
            e.name = GetStr(item, "name");
            e.path = rel.empty() ? e.name : rel + "/" + e.name;
            e.isDir = GetBool(item, "isDir");
            e.size = GetInt(item, "size");
            e.mtime = GetInt(item, "mtime");
            if (!e.name.empty()) out.push_back(std::move(e));
        }
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::mountDownload(long long id, const std::string& rel,
                             const std::string& savePath, size_t* sizeOut,
                             std::string& err, FileProgress progress) {
    const std::string q = "?mount=" + std::to_string(id) + "&path=" + UrlEncValue(rel);
    return m_http.downloadToFile("/api/mounts/download" + q, savePath, nullptr, sizeOut,
                                 err, progress ? HttpClient::ProgressFn(progress) : nullptr);
}

bool LinasApi::videosList(const std::string& pathQuery,
                          std::vector<VideoCardInfo>& out, std::string& err) {
    err.clear();
    const HttpResponse resp = get(pathQuery);
    if (!resp.ok()) {
        err = ExtractError(resp, "读取影视条目失败");
        return false;
    }
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) {
        err = "影视响应解析失败";
        return false;
    }
    cJSON* list = cJSON_IsArray(root) ? root
                                      : cJSON_GetObjectItemCaseSensitive(root, "items");
    if (cJSON_IsArray(list)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, list) {
            VideoCardInfo v;
            v.id = GetInt(item, "id");
            v.kind = GetStr(item, "kind");
            v.title = GetStr(item, "title");
            v.seriesName = GetStr(item, "seriesName");
            v.episodeLabel = GetStr(item, "episodeLabel");
            v.plot = GetStr(item, "plot");
            v.year = GetInt(item, "year");
            cJSON* rt = cJSON_GetObjectItemCaseSensitive(item, "rating");
            if (cJSON_IsNumber(rt)) v.rating = rt->valuedouble;
            v.hasPoster = GetBool(item, "hasPoster");
            v.watched = GetBool(item, "watched");
            v.durationMs = GetInt(item, "durationMs");
            v.positionMs = GetInt(item, "positionMs");
            v.size = GetInt(item, "size");
            out.push_back(std::move(v));
        }
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::videoStatus(long long& movies, long long& episodes, bool& scanning,
                           long long& roots) {
    movies = episodes = roots = 0;
    scanning = false;
    const HttpResponse resp = get("/api/videos/status");
    if (!resp.ok()) return false;
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) return false;
    movies = GetInt(root, "movies");
    episodes = GetInt(root, "episodes");
    roots = GetInt(root, "roots");
    scanning = GetBool(root, "scanning");
    cJSON_Delete(root);
    return true;
}

bool LinasApi::videoFacets(const std::string& kind, std::vector<std::string>& genres,
                           std::vector<long long>& years) {
    const HttpResponse resp = get("/api/videos/facets?kind=" + kind);
    if (!resp.ok()) return false;
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) return false;
    cJSON* g = cJSON_GetObjectItemCaseSensitive(root, "genres");
    if (cJSON_IsArray(g)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, g)
            if (cJSON_IsString(item) && item->valuestring) genres.emplace_back(item->valuestring);
    }
    cJSON* y = cJSON_GetObjectItemCaseSensitive(root, "years");
    if (cJSON_IsArray(y)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, y)
            if (cJSON_IsNumber(item)) years.push_back(static_cast<long long>(item->valuedouble));
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::videoPoster(long long id, const std::string& ticket, std::string& bytesOut,
                           std::string& err) {
    err.clear();
    const HttpResponse resp = get("/api/videos/poster?id=" + std::to_string(id) +
                                  "&ticket=" + UrlEncValue(ticket));
    if (!resp.ok()) {
        err = ExtractError(resp, "读取海报失败");
        return false;
    }
    bytesOut = std::move(resp.body);
    return true;
}

bool LinasApi::videoItem(long long id, VideoDetail& out, std::string& err) {
    err.clear();
    const HttpResponse resp = get("/api/videos/item?id=" + std::to_string(id));
    if (!resp.ok()) {
        err = ExtractError(resp, "读取影视详情失败");
        return false;
    }
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) {
        err = "影视详情响应解析失败";
        return false;
    }
    out = VideoDetail{};
    out.id = GetInt(root, "id", id);
    out.kind = GetStr(root, "kind");
    out.title = GetStr(root, "title");
    out.seriesName = GetStr(root, "seriesName");
    out.seriesKey = GetStr(root, "seriesKey");
    out.episodeLabel = GetStr(root, "episodeLabel");
    out.plot = GetStr(root, "plot");
    out.genres = GetStr(root, "genres");
    out.season = GetInt(root, "season");
    out.episode = GetInt(root, "episode");
    out.year = GetInt(root, "year");
    out.durationMs = GetInt(root, "durationMs");
    out.positionMs = GetInt(root, "positionMs");
    out.watched = GetBool(root, "watched");
    out.nextEpisodeId = GetInt(root, "nextEpisodeId");
    out.nextEpisodeLabel = GetStr(root, "nextEpisodeLabel");
    out.watchlisted = GetBool(root, "watchlisted");
    out.audioUnsupported = GetBool(root, "audioUnsupported");
    cJSON* rt = cJSON_GetObjectItemCaseSensitive(root, "rating");
    if (cJSON_IsNumber(rt)) out.rating = rt->valuedouble;
    const long long sec = GetInt(root, "durationSec");
    if (out.durationMs <= 0 && sec > 0) out.durationMs = sec * 1000;
    cJSON* subs = cJSON_GetObjectItemCaseSensitive(root, "subtitles");
    if (cJSON_IsArray(subs)) {
        cJSON* s = nullptr;
        cJSON_ArrayForEach(s, subs) {
            VideoDetail::Subtitle sub;
            sub.kind = GetStr(s, "kind");
            sub.name = GetStr(s, "name");
            sub.format = GetStr(s, "format");
            sub.url = GetStr(s, "url");
            sub.index = static_cast<int>(GetInt(s, "index"));
            sub.track = static_cast<int>(GetInt(s, "track", -1));
            sub.webPlayable = GetBool(s, "webPlayable");
            if (!sub.url.empty()) out.subtitles.push_back(std::move(sub));
        }
    }
    cJSON* tracks = cJSON_GetObjectItemCaseSensitive(root, "audioTracks");
    if (cJSON_IsArray(tracks)) {
        cJSON* t = nullptr;
        cJSON_ArrayForEach(t, tracks) {
            VideoDetail::AudioTrack track;
            track.streamIndex = static_cast<int>(GetInt(t, "streamIndex", -1));
            track.codec = GetStr(t, "codec");
            track.language = GetStr(t, "language");
            track.title = GetStr(t, "title");
            track.channels = static_cast<int>(GetInt(t, "channels"));
            track.browserSupported = GetBool(t, "browserSupported");
            if (track.streamIndex >= 0) out.audioTracks.push_back(std::move(track));
        }
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::videoSeries(const std::string& key, SeriesDetail& out, std::string& err) {
    err.clear();
    const HttpResponse resp = get("/api/videos/series/" + UrlEncValue(key));
    if (!resp.ok()) {
        err = ExtractError(resp, "读取剧集失败");
        return false;
    }
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) {
        err = "剧集响应解析失败";
        return false;
    }
    out = SeriesDetail{};
    out.key = GetStr(root, "key", key.c_str());
    out.name = GetStr(root, "name");
    out.plot = GetStr(root, "plot");
    out.genres = GetStr(root, "genres");
    out.year = GetInt(root, "year");
    out.nextEpisodeId = GetInt(root, "nextEpisodeId");
    out.watchlisted = GetBool(root, "watchlisted");
    cJSON* rt = cJSON_GetObjectItemCaseSensitive(root, "rating");
    if (cJSON_IsNumber(rt)) out.rating = rt->valuedouble;
    cJSON* eps = cJSON_GetObjectItemCaseSensitive(root, "episodes");
    if (cJSON_IsArray(eps)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, eps) {
            VideoCardInfo v;
            v.id = GetInt(item, "id");
            v.kind = GetStr(item, "kind");
            v.title = GetStr(item, "title");
            v.seriesName = GetStr(item, "seriesName");
            v.episodeLabel = GetStr(item, "episodeLabel");
            v.plot = GetStr(item, "plot");
            v.year = GetInt(item, "year");
            cJSON* r2 = cJSON_GetObjectItemCaseSensitive(item, "rating");
            if (cJSON_IsNumber(r2)) v.rating = r2->valuedouble;
            v.hasPoster = GetBool(item, "hasPoster");
            v.watched = GetBool(item, "watched");
            v.durationMs = GetInt(item, "durationMs");
            v.positionMs = GetInt(item, "positionMs");
            v.size = GetInt(item, "size");
            out.episodes.push_back(std::move(v));
        }
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::videoProgress(long long id, long long positionMs, long long durationMs,
                             bool watched, std::string& err, const std::string& kind) {
    err.clear();
    cJSON* body = cJSON_CreateObject();
    cJSON_AddNumberToObject(body, "id", static_cast<double>(id));
    cJSON_AddStringToObject(body, "kind", kind.c_str());
    cJSON_AddNumberToObject(body, "positionMs", static_cast<double>(positionMs));
    cJSON_AddNumberToObject(body, "durationMs", static_cast<double>(durationMs));
    cJSON_AddBoolToObject(body, "watched", watched);
    char* text = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (text == nullptr) return false;
    const std::string payload(text);
    cJSON_free(text);
    const HttpResponse resp = postJson("/api/videos/progress", payload);
    if (!resp.ok()) {
        err = ExtractError(resp, "保存播放进度失败");
        return false;
    }
    return true;
}

bool LinasApi::videoSubtitle(long long id, const std::string& querySuffix, std::string& vtt,
                             std::string& err) {
    err.clear();
    const HttpResponse resp =
        get("/api/videos/subtitle?id=" + std::to_string(id) + querySuffix);
    if (!resp.ok()) {
        err = ExtractError(resp, "读取字幕失败");
        return false;
    }
    vtt = std::move(resp.body);
    return true;
}

bool LinasApi::scrapeSearch(long long itemId, const std::string& query, long long year,
                            std::vector<ScrapeCandidate>& out, std::string& err) {
    err.clear();
    std::string url = "/api/videos/scrape/search?id=" + std::to_string(itemId);
    if (!query.empty()) url += "&q=" + UrlEncValue(query);
    if (year > 0) url += "&year=" + std::to_string(year);
    const HttpResponse resp = get(url);
    if (!resp.ok()) {
        err = ExtractError(resp, "搜索元数据失败");
        return false;
    }
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) {
        err = "搜索响应解析失败";
        return false;
    }
    cJSON* list = cJSON_GetObjectItemCaseSensitive(root, "results");
    if (!cJSON_IsArray(list)) list = root;
    if (cJSON_IsArray(list)) {
        cJSON* node = nullptr;
        cJSON_ArrayForEach(node, list) {
            ScrapeCandidate candidate;
            candidate.providerId = GetInt(node, "id");
            candidate.title = GetStr(node, "title");
            candidate.originalTitle = GetStr(node, "originalTitle");
            candidate.overview = GetStr(node, "overview");
            candidate.year = GetInt(node, "year");
            cJSON* rating = cJSON_GetObjectItemCaseSensitive(node, "rating");
            if (cJSON_IsNumber(rating)) candidate.rating = rating->valuedouble;
            if (candidate.providerId > 0) out.push_back(std::move(candidate));
        }
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::scrapeApply(long long itemId, long long providerId, std::string& err) {
    err.clear();
    cJSON* body = cJSON_CreateObject();
    cJSON_AddNumberToObject(body, "id", static_cast<double>(itemId));
    cJSON_AddNumberToObject(body, "tmdbId", static_cast<double>(providerId));
    char* text = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (text == nullptr) return false;
    const std::string payload(text);
    cJSON_free(text);
    const HttpResponse resp = postJson("/api/videos/scrape/apply", payload);
    if (!resp.ok()) {
        err = ExtractError(resp, "应用匹配失败");
        return false;
    }
    return true;
}

bool LinasApi::scrapeItem(long long itemId, std::string& err) {
    err.clear();
    cJSON* body = cJSON_CreateObject();
    cJSON_AddNumberToObject(body, "id", static_cast<double>(itemId));
    char* text = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (text == nullptr) return false;
    const std::string payload(text);
    cJSON_free(text);
    const HttpResponse resp = postJson("/api/videos/scrape/item", payload);
    if (!resp.ok()) {
        err = ExtractError(resp, "刷新元数据失败");
        return false;
    }
    return true;
}

bool LinasApi::watchlistSet(long long itemId, const std::string& seriesKey, bool add,
                            std::string& err) {
    err.clear();
    cJSON* body = cJSON_CreateObject();
    if (!seriesKey.empty())
        cJSON_AddStringToObject(body, "seriesKey", seriesKey.c_str());
    else
        cJSON_AddNumberToObject(body, "id", static_cast<double>(itemId));
    cJSON_AddNumberToObject(body, "add", add ? 1 : 0);
    char* text = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (text == nullptr) return false;
    const std::string payload(text);
    cJSON_free(text);
    const HttpResponse resp = postJson("/api/videos/watchlist", payload);
    if (!resp.ok()) {
        err = ExtractError(resp, "片单操作失败");
        return false;
    }
    return true;
}

bool LinasApi::videoDiscover(long long itemId, DiscoverInfo& out, std::string& err) {
    err.clear();
    const HttpResponse resp = get("/api/videos/discover?id=" + std::to_string(itemId));
    if (!resp.ok()) {
        err = ExtractError(resp, "读取推荐失败");
        return false;
    }
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) return false;
    cJSON* cast = cJSON_GetObjectItemCaseSensitive(root, "cast");
    if (cJSON_IsArray(cast)) {
        cJSON* node = nullptr;
        cJSON_ArrayForEach(node, cast) {
            DiscoverInfo::Person person;
            person.name = GetStr(node, "name");
            person.role = GetStr(node, "role");
            if (!person.name.empty()) out.cast.push_back(std::move(person));
        }
    }
    cJSON* trailer = cJSON_GetObjectItemCaseSensitive(root, "trailer");
    if (cJSON_IsObject(trailer)) {
        out.trailerName = GetStr(trailer, "name");
        out.trailerUrl = GetStr(trailer, "url");
    }
    cJSON* similar = cJSON_GetObjectItemCaseSensitive(root, "similar");
    if (cJSON_IsArray(similar)) {
        cJSON* node = nullptr;
        cJSON_ArrayForEach(node, similar) {
            DiscoverInfo::Similar item;
            item.title = GetStr(node, "title");
            item.year = GetInt(node, "year");
            cJSON* rating = cJSON_GetObjectItemCaseSensitive(node, "rating");
            if (cJSON_IsNumber(rating)) item.rating = rating->valuedouble;
            if (!item.title.empty()) out.similar.push_back(std::move(item));
        }
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::audioList(const std::string& query, std::vector<AudioItem>& out,
                         std::string& err) {
    err.clear();
    std::string full = query;
    if (full.find("kind=audio") == std::string::npos) {
        full += full.empty() ? "?" : "&";
        full += "kind=audio";
    }
    const HttpResponse resp = get("/api/videos?" + full);
    if (!resp.ok()) {
        err = ExtractError(resp, "读取音乐失败");
        return false;
    }
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) {
        err = "音乐响应解析失败";
        return false;
    }
    cJSON* list = cJSON_IsArray(root) ? root
                                      : cJSON_GetObjectItemCaseSensitive(root, "items");
    if (cJSON_IsArray(list)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, list) {
            AudioItem track;
            track.id = GetInt(item, "id");
            track.title = GetStr(item, "title");
            track.artist = GetStr(item, "artist");
            track.album = GetStr(item, "album");
            track.trackNo = GetInt(item, "trackNo");
            track.durationMs = GetInt(item, "durationMs");
            track.size = GetInt(item, "size");
            track.hasPoster = GetBool(item, "hasPoster");
            track.watched = GetBool(item, "watched");
            track.positionMs = GetInt(item, "positionMs");
            if (track.id > 0) out.push_back(std::move(track));
        }
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::audioPaths(std::vector<AudioPath>& out, std::string& err) {
    err.clear();
    const HttpResponse resp = get("/api/videos/paths?kind=audio");
    if (!resp.ok()) {
        err = ExtractError(resp, "读取音乐路径失败");
        return false;
    }
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr || !cJSON_IsArray(root)) {
        cJSON_Delete(root);
        return true;
    }
    cJSON* node = nullptr;
    cJSON_ArrayForEach(node, root) {
        AudioPath p;
        p.path = GetStr(node, "path");
        p.count = GetInt(node, "count");
        if (!p.path.empty()) out.push_back(std::move(p));
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::audioAlbums(const std::string& by, const std::string& root,
                           std::vector<AudioAlbum>& out, std::string& err) {
    err.clear();
    std::string url = "/api/videos/albums?by=" + UrlEncValue(by);
    if (!root.empty()) url += "&root=" + UrlEncValue(root);
    const HttpResponse resp = get(url);
    if (!resp.ok()) {
        err = ExtractError(resp, "读取专辑/歌手失败");
        return false;
    }
    cJSON* array = cJSON_Parse(resp.body.c_str());
    if (array == nullptr || !cJSON_IsArray(array)) {
        cJSON_Delete(array);
        return true;
    }
    cJSON* node = nullptr;
    cJSON_ArrayForEach(node, array) {
        AudioAlbum album;
        album.key = GetStr(node, "key");
        album.name = GetStr(node, "name");
        album.artist = GetStr(node, "artist");
        album.trackCount = GetInt(node, "trackCount");
        album.coverId = GetInt(node, "coverId");
        if (!album.key.empty()) out.push_back(std::move(album));
    }
    cJSON_Delete(array);
    return true;
}

bool LinasApi::audioPoster(long long id, const std::string& ticket, std::string& bytesOut,
                           std::string& err) {
    err.clear();
    const HttpResponse resp = get("/api/videos/poster?kind=audio&id=" + std::to_string(id) +
                                  "&ticket=" + UrlEncValue(ticket));
    if (!resp.ok()) {
        err = ExtractError(resp, "读取封面失败");
        return false;
    }
    bytesOut = std::move(resp.body);
    return true;
}

bool LinasApi::audioLyrics(long long id, std::string& lyrics, std::string& source,
                           std::string& err) {
    err.clear();
    const HttpResponse resp = get("/api/videos/lyrics?id=" + std::to_string(id));
    if (!resp.ok()) {
        err = ExtractError(resp, "读取歌词失败");
        return false;
    }
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) return true;
    lyrics = GetStr(root, "lyrics");
    source = GetStr(root, "source");
    cJSON_Delete(root);
    return true;
}

bool LinasApi::lyricsScrape(long long id, LyricsScrape& out, std::string& err) {
    err.clear();
    cJSON* body = cJSON_CreateObject();
    cJSON_AddNumberToObject(body, "id", static_cast<double>(id));
    char* text = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (text == nullptr) return false;
    const std::string payload(text);
    cJSON_free(text);
    const HttpResponse resp = postJson("/api/videos/lyrics/scrape", payload);
    if (!resp.ok()) {
        err = ExtractError(resp, "刮削歌词失败");
        return false;
    }
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) return true;
    out.lyrics = GetStr(root, "lyrics");
    out.source = GetStr(root, "source");
    cJSON* matched = cJSON_GetObjectItemCaseSensitive(root, "matched");
    if (cJSON_IsObject(matched)) {
        out.matchedTitle = GetStr(matched, "title");
        out.matchedArtist = GetStr(matched, "artist");
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::videoRescan(std::string& err) {
    err.clear();
    const HttpResponse resp = postJson("/api/videos/rescan", "{}");
    if (!resp.ok()) {
        err = ExtractError(resp, "触发扫描失败");
        return false;
    }
    return true;
}

bool LinasApi::mediaLibsEx(std::vector<MediaLibEx>& out) {
    const HttpResponse resp = get("/api/media/libs");
    if (!resp.ok()) return false;
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr || !cJSON_IsArray(root)) {
        cJSON_Delete(root);
        return false;
    }
    cJSON* item = nullptr;
    cJSON_ArrayForEach(item, root) {
        MediaLibEx lib;
        lib.id = GetInt(item, "id");
        lib.name = GetStr(item, "name");
        lib.count = GetInt(item, "count");
        if (lib.id != 0) out.push_back(std::move(lib));
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::mediaList(long long libId, const std::string& kind, int limit, int offset,
                         std::vector<MediaItem>& out, std::string& err) {
    err.clear();
    std::string q = "?kind=" + kind + "&limit=" + std::to_string(limit) +
                    "&offset=" + std::to_string(offset);
    if (libId > 0) q += "&lib=" + std::to_string(libId);
    const HttpResponse resp = get("/api/media" + q);
    if (!resp.ok()) {
        err = ExtractError(resp, "读取媒体失败");
        return false;
    }
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) {
        err = "媒体响应解析失败";
        return false;
    }
    if (cJSON_IsArray(root)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, root) {
            MediaItem m;
            m.path = GetStr(item, "path");
            m.name = GetStr(item, "name");
            m.format = GetStr(item, "format");
            m.kind = GetStr(item, "kind");
            m.thumb = GetStr(item, "thumb");
            m.size = GetInt(item, "size");
            m.mtime = GetInt(item, "mtime");
            m.taken = GetInt(item, "taken");
            m.durationMs = GetInt(item, "duration");
            m.favorite = GetBool(item, "favorite");
            if (!m.path.empty()) out.push_back(std::move(m));
        }
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::mediaAlbums(const std::string& by, const std::string& lib,
                           std::vector<MediaAlbum>& out, std::string& err) {
    err.clear();
    std::string q = "?by=" + UrlEncValue(by.empty() ? std::string("date") : by);
    if (!lib.empty()) q += "&lib=" + UrlEncValue(lib);
    const HttpResponse resp = get("/api/media/albums" + q);
    if (!resp.ok()) {
        err = ExtractError(resp, "读取相册失败");
        return false;
    }
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr || !cJSON_IsArray(root)) {
        cJSON_Delete(root);
        err = "相册响应解析失败";
        return false;
    }
    cJSON* item = nullptr;
    cJSON_ArrayForEach(item, root) {
        MediaAlbum a;
        a.key = GetStr(item, "key");
        a.label = GetStr(item, "label");
        a.count = GetInt(item, "count");
        a.from = GetInt(item, "from");
        a.to = GetInt(item, "to");
        a.cover = GetStr(item, "cover");
        a.coverThumb = GetStr(item, "coverThumb");
        if (!a.key.empty()) out.push_back(std::move(a));
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::mediaQuery(const MediaQuery& q, std::vector<MediaItem>& out, int& total,
                          std::string& err) {
    err.clear();
    total = 0;
    std::string query = "?limit=" + std::to_string(q.limit > 0 ? q.limit : 120) +
                        "&offset=" + std::to_string(q.offset > 0 ? q.offset : 0);
    auto add = [&query](const char* key, const std::string& value) {
        if (!value.empty()) query += std::string("&") + key + "=" + UrlEncValue(value);
    };
    add("kind", q.kind);
    add("album", q.album);
    add("place", q.place);
    add("city", q.city);
    add("format", q.format);
    add("dir", q.dir);
    add("q", q.q);
    add("order", q.order);
    add("ai", q.ai);
    add("tag", q.tag);
    add("lib", q.lib);
    if (q.person > 0) query += "&person=" + std::to_string(q.person);
    const HttpResponse resp = get("/api/media" + query);
    if (!resp.ok()) {
        err = ExtractError(resp, "读取媒体失败");
        return false;
    }
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) {
        err = "媒体响应解析失败";
        return false;
    }
    if (cJSON_IsArray(root)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, root) {
            MediaItem m;
            m.path = GetStr(item, "path");
            m.name = GetStr(item, "name");
            m.format = GetStr(item, "format");
            m.kind = GetStr(item, "kind");
            m.thumb = GetStr(item, "thumb");
            m.size = GetInt(item, "size");
            m.mtime = GetInt(item, "mtime");
            m.taken = GetInt(item, "taken");
            m.durationMs = GetInt(item, "duration");
            m.favorite = GetBool(item, "favorite");
            if (!m.path.empty()) out.push_back(std::move(m));
        }
    }
    cJSON_Delete(root);
    total = static_cast<int>(out.size());
    return true;
}

bool LinasApi::mediaFavorites(std::vector<MediaItem>& out, std::string& err) {
    err.clear();
    const HttpResponse resp = get("/api/media/favorites");
    if (!resp.ok()) {
        err = ExtractError(resp, "读取收藏失败");
        return false;
    }
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) {
        err = "收藏响应解析失败";
        return false;
    }
    cJSON* entries = cJSON_GetObjectItemCaseSensitive(root, "entries");
    if (cJSON_IsArray(entries)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, entries) {
            MediaItem m;
            m.path = GetStr(item, "path");
            m.name = GetStr(item, "name");
            m.format = GetStr(item, "format");
            m.kind = "image";
            m.thumb = GetStr(item, "thumb");
            m.size = GetInt(item, "size");
            m.mtime = GetInt(item, "mtime");
            m.taken = GetInt(item, "taken");
            m.favorite = true;
            cJSON* tags = cJSON_GetObjectItemCaseSensitive(item, "tags");
            if (cJSON_IsArray(tags)) {
                cJSON* t = nullptr;
                cJSON_ArrayForEach(t, tags) {
                    if (cJSON_IsString(t) && t->valuestring)
                        m.tags.push_back(t->valuestring);
                }
            }
            if (!m.path.empty()) out.push_back(std::move(m));
        }
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::mediaFavorite(const std::string& path, bool favorite,
                             const std::vector<std::string>& tags, std::string& err) {
    err.clear();
    cJSON* body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "path", path.c_str());
    cJSON_AddBoolToObject(body, "favorite", favorite);
    cJSON* arr = cJSON_CreateArray();
    for (const auto& t : tags)
        cJSON_AddItemToArray(arr, cJSON_CreateString(t.c_str()));
    cJSON_AddItemToObject(body, "tags", arr);
    char* text = cJSON_PrintUnformatted(body);
    const std::string payload = text ? text : "{}";
    cJSON_free(text);
    cJSON_Delete(body);
    const HttpResponse resp = postJson("/api/media/favorite", payload);
    if (!resp.ok()) {
        err = ExtractError(resp, "收藏操作失败");
        return false;
    }
    return true;
}

bool LinasApi::mediaFile(const std::string& path, const std::string& ticket,
                         std::string& bytesOut, std::string& err) {
    err.clear();
    const std::string q = "?path=" + UrlEncValue(path) + "&ticket=" +
                          UrlEncValue(ticket);
    const HttpResponse resp = get("/api/media/file" + q);
    if (!resp.ok()) {
        err = ExtractError(resp, "读取原文件失败");
        return false;
    }
    bytesOut = std::move(resp.body);
    return true;
}

bool LinasApi::mediaThumb(const std::string& thumbPath, const std::string& ticket,
                          std::string& bytesOut, std::string& err) {
    err.clear();
    const std::string q = "?path=" + UrlEncValue(thumbPath) + "&ticket=" +
                          UrlEncValue(ticket);
    const HttpResponse resp = get("/api/media/thumb" + q);
    if (!resp.ok()) {
        err = ExtractError(resp, "读取缩略图失败");
        return false;
    }
    bytesOut = std::move(resp.body);
    return true;
}

bool LinasApi::videosEx(const std::string& kind, int limit, int offset,
                        std::vector<VideoItem>& out, int& total) {
    total = 0;
    const HttpResponse resp = get("/api/videos?kind=" + kind + "&limit=" +
                                  std::to_string(limit) + "&offset=" +
                                  std::to_string(offset) + "&sort=name_asc");
    if (!resp.ok()) return false;
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) return false;
    total = static_cast<int>(GetInt(root, "total"));
    cJSON* list = cJSON_GetObjectItemCaseSensitive(root, "items");
    if (cJSON_IsArray(list)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, list) {
            VideoItem v;
            v.id = GetInt(item, "id");
            v.kind = GetStr(item, "kind");
            v.title = GetStr(item, "title");
            v.artist = GetStr(item, "artist");
            v.album = GetStr(item, "album");
            v.durationMs = GetInt(item, "durationMs");
            v.size = GetInt(item, "size");
            v.watched = GetBool(item, "watched");
            out.push_back(std::move(v));
        }
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::rdeskPeersJson(std::string& raw) {
    const HttpResponse resp = get("/api/rdesk/peers");
    if (!resp.ok()) return false;
    raw = resp.body;
    return true;
}

bool LinasApi::rdeskCredentials(std::map<std::string, std::string>& out) {
    const HttpResponse resp = get("/api/rdesk/credentials");
    if (!resp.ok()) return false;
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) return false;
    cJSON* creds = cJSON_GetObjectItemCaseSensitive(root, "credentials");
    if (creds != nullptr) {
        cJSON* it = nullptr;
        cJSON_ArrayForEach(it, creds) {
            if (cJSON_IsString(it) && it->valuestring && it->string)
                out[it->string] = it->valuestring;
        }
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::jsonRows(const std::string& path, const std::string& containerKey,
                        std::vector<std::map<std::string, std::string>>& out) {
    const HttpResponse resp = get(path);
    if (!resp.ok()) return false;
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) return false;

    cJSON* list = nullptr;
    if (cJSON_IsArray(root)) {
        list = root;
    } else if (!containerKey.empty()) {
        list = cJSON_GetObjectItemCaseSensitive(root, containerKey.c_str());
    } else {
        // 自动探测：对象成员里第一个对象数组
        cJSON* it = nullptr;
        cJSON_ArrayForEach(it, root) {
            if (cJSON_IsArray(it)) { list = it; break; }
        }
    }
    if (cJSON_IsArray(list)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, list) {
            if (!cJSON_IsObject(item)) continue;
            std::map<std::string, std::string> row;
            cJSON* f = nullptr;
            cJSON_ArrayForEach(f, item) {
                if (f->string == nullptr) continue;
                char* txt = cJSON_IsString(f) && f->valuestring
                                ? nullptr
                                : cJSON_PrintUnformatted(f);
                if (cJSON_IsString(f) && f->valuestring) row[f->string] = f->valuestring;
                else if (cJSON_IsBool(f)) row[f->string] = cJSON_IsTrue(f) ? "true" : "false";
                else if (cJSON_IsNumber(f)) row[f->string] = std::to_string(f->valuedouble);
                else if (txt != nullptr) row[f->string] = txt;
                if (txt != nullptr) cJSON_free(txt);
            }
            out.push_back(std::move(row));
        }
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::fileSearch(const std::string& q,
                          std::vector<std::map<std::string, std::string>>& out) {
    std::string qq;
    for (char c : q) {
        if (c == ' ') qq += "%20";
        else if (c == '&') qq += "%26";
        else qq.push_back(c);
    }
    return jsonRows("/api/files/search?q=" + qq + "&limit=200", "entries", out);
}

bool LinasApi::trashRows(std::vector<std::map<std::string, std::string>>& out, bool& enabled) {
    out.clear();
    enabled = true;
    const HttpResponse resp = get("/api/trash/all");
    if (!resp.ok()) return false;
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) return false;
    enabled = GetBool(root, "enabled");
    // 复用通用行提取：把 entries 数组从根里提出来再走 jsonRows 逻辑
    // （简化：直接遍历 entries）
    cJSON* list = cJSON_GetObjectItemCaseSensitive(root, "entries");
    if (cJSON_IsArray(list)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, list) {
            if (!cJSON_IsObject(item)) continue;
            std::map<std::string, std::string> row;
            cJSON* f = nullptr;
            cJSON_ArrayForEach(f, item) {
                if (f->string == nullptr) continue;
                if (cJSON_IsString(f) && f->valuestring) row[f->string] = f->valuestring;
                else if (cJSON_IsBool(f)) row[f->string] = cJSON_IsTrue(f) ? "true" : "false";
                else if (cJSON_IsNumber(f)) row[f->string] = std::to_string(f->valuedouble);
            }
            if (!row.empty()) out.push_back(std::move(row));
        }
    }
    cJSON_Delete(root);
    return true;
}

bool LinasApi::trashPurge(const std::string& share) {
    const std::string q = share.empty() ? "/api/trash/purge" : "/api/trash/purge?share=" + share;
    return postJson(q, "{}").ok();
}

bool LinasApi::trashRestore(const std::string& share, const std::string& id,
                            std::string& err) {
    err.clear();
    cJSON* body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "id", id.c_str());
    char* text = cJSON_PrintUnformatted(body);
    const std::string payload = text ? text : "{}";
    cJSON_free(text);
    cJSON_Delete(body);
    const HttpResponse resp = postJson("/api/trash/restore" + FileQuery(share, ""), payload);
    if (!resp.ok()) {
        err = ExtractError(resp, "还原失败");
        return false;
    }
    return true;
}

bool LinasApi::trashPurgeOne(const std::string& share, const std::string& id,
                             std::string& err) {
    err.clear();
    cJSON* body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "id", id.c_str());
    char* text = cJSON_PrintUnformatted(body);
    const std::string payload = text ? text : "{}";
    cJSON_free(text);
    cJSON_Delete(body);
    const HttpResponse resp = postJson("/api/trash/purge" + FileQuery(share, ""), payload);
    if (!resp.ok()) {
        err = ExtractError(resp, "删除失败");
        return false;
    }
    return true;
}

bool LinasApi::logsTail(int lines, std::vector<std::string>& out) {
    const HttpResponse resp = get("/api/logs?lines=" + std::to_string(lines));
    if (!resp.ok()) return false;
    cJSON* root = cJSON_Parse(resp.body.c_str());
    if (root == nullptr) return false;
    cJSON* list = cJSON_GetObjectItemCaseSensitive(root, "lines");
    if (cJSON_IsArray(list)) {
        cJSON* item = nullptr;
        cJSON_ArrayForEach(item, list) {
            if (cJSON_IsString(item) && item->valuestring)
                out.push_back(item->valuestring);
        }
    }
    cJSON_Delete(root);
    return true;
}

} // namespace lrd

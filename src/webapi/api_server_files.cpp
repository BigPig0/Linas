#include "api_server.h"
#include "api_server_util.h"
#include "acl_provider.h"

#include "sync_service.h"

#include "api_server.h"
#include "module_registry.h"
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <algorithm>
#include <chrono>
#include "application.h"
#include "auth_manager.h"
#include "config.h"
#include "config_writer.h"
#include "fs_path.h"
#include "fs_policy.h"
#include "fs_service.h"
#include "schema.h"
#include "share_access.h"
#include "share_path.h"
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

namespace linas {

namespace {

/** HTML 转义 */
std::string HtmlEscape(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for(char c : in) {
        switch(c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&#39;"; break;
        default: out.push_back(c);
        }
    }
    return out;
}

/** 解析 Cookie 中的某个键 */
std::string CookieValue(const uvNetPlus::Http::CHttpMsg& msg, const std::string& name) {
    for(const auto& kv : msg.headers) {
        if(kv.first.size() != 6)
            continue;
        std::string key = kv.first;
        for(auto& c : key)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if(key != "cookie")
            continue;
        const std::string& raw = kv.second;
        size_t pos = 0;
        while(pos < raw.size()) {
            const size_t semi = raw.find(';', pos);
            std::string item = raw.substr(pos, semi == std::string::npos ? std::string::npos
                                                                         : semi - pos);
            const size_t eq = item.find('=');
            if(eq != std::string::npos) {
                std::string key2 = item.substr(0, eq);
                while(!key2.empty() && key2.front() == ' ')
                    key2.erase(0, 1);
                if(key2 == name)
                    return item.substr(eq + 1);
            }
            if(semi == std::string::npos)
                break;
            pos = semi + 1;
        }
    }
    return std::string();
}

std::string HumanSize(uint64_t bytes) {
    static const char* kUnits[] = {"B", "KB", "MB", "GB", "TB"};
    double value = static_cast<double>(bytes);
    int unit = 0;
    while(value >= 1024.0 && unit < 4) {
        value /= 1024.0;
        ++unit;
    }
    char buf[32] = {0};
    std::snprintf(buf, sizeof(buf), unit == 0 ? "%.0f %s" : "%.1f %s", value, kUnits[unit]);
    return buf;
}

/** 发送 HTML 应答（显式带 Content-Length：长连接下必须，否则客户端等待连接关闭） */
void SendHtml(uvNetPlus::Http::CHttpResponse& response, int status, const std::string& html,
              const std::string& extraHeaders = "") {
    std::string head = "Content-Type: text/html; charset=utf-8\r\n"
                       "Content-Length: " + std::to_string(html.size()) + "\r\n"
                       + extraHeaders + SecurityHeaders();
    response.statusCode = status;
    response.WriteHead(status, "", head);
    response.End(html);
}

const char* kPageHead =
    "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
    "<title>Linas 分享</title><style>"
    "body{font-family:system-ui,-apple-system,'Segoe UI',sans-serif;margin:0;background:#f6f7f9;color:#222}"
    ".wrap{max-width:900px;margin:0 auto;padding:24px 16px}"
    "h1{font-size:18px;margin:0 0 4px}.meta{color:#666;font-size:13px;margin-bottom:16px}"
    "table{width:100%;border-collapse:collapse;background:#fff;border-radius:8px;overflow:hidden;"
    "box-shadow:0 1px 3px rgba(0,0,0,.08)}"
    "th,td{padding:10px 12px;text-align:left;border-bottom:1px solid #eee;font-size:14px}"
    "th{background:#fafafa;color:#666;font-weight:500}a{color:#2563eb;text-decoration:none}"
    "a:hover{text-decoration:underline}.box{background:#fff;border-radius:8px;padding:20px;"
    "box-shadow:0 1px 3px rgba(0,0,0,.08);text-align:center}"
    "img,video{max-width:100%;max-height:70vh;border-radius:6px}"
    "audio{width:100%}.btn{display:inline-block;margin-top:14px;padding:8px 16px;background:#2563eb;"
    "color:#fff;border-radius:6px}.err{color:#b91c1c;font-size:14px;margin-bottom:12px}"
    "input[type=password]{padding:8px 10px;border:1px solid #ccc;border-radius:6px;width:220px}"
    "button{padding:8px 14px;border-radius:6px;border:1px solid #2563eb;background:#2563eb;color:#fff}"
    "</style></head><body><div class=\"wrap\">";

} // namespace


/** "share" 参数 → 文件服务根键/owner。空串/@files = 当前用户网盘；@lib 已移除。 */
bool CApiServer::MapShareToFsRoot(const User& user, const std::string& shareName,
                                  std::string& rootKey, std::string& owner) {
    owner.clear();
    if(shareName.empty() || shareName == "@files" || shareName == "@private") {
        rootKey = "@private";
        owner = user.name;
        return true;
    }
    if(shareName.rfind("@lib:", 0) == 0)
        return false;
    rootKey = "share:" + shareName;
    return true;
}

/** 文件服务错误 → HTTP 状态码。 */
int FsErrorStatus(const std::string& error) {
    if(error.find("已存在") != std::string::npos)
        return 409;
    if(error.find("无权") != std::string::npos || error.find("越界") != std::string::npos
       || error.find("内部") != std::string::npos || error.find("非法") != std::string::npos)
        return 403;
    if(error.find("不存在") != std::string::npos || error.find("未知的根") != std::string::npos)
        return 404;
    return 500;
}

bool CApiServer::ResolveSharePath(const User& user, const std::string& shareName,
                                  const std::string& relPath, bool write, ShareDef& share,
                                  std::string& fsPath,
                                  uvNetPlus::Http::CHttpResponse& response,
                                  int permission) {
    CConfig::Reload();                          // 以磁盘配置为准（在线编辑后即时生效）
    bool found = false;
    if(shareName.empty() || shareName == "@files" || shareName == "@private") {
        // 网盘：<网盘根>/.users/<用户名>（根路径下自动生成），只有本人能访问
        bool safe = !user.name.empty() && user.name != "." && user.name != "..";
        for(char c : user.name) {
            const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
                            || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
            if(!ok) {
                safe = false;
                break;
            }
        }
        if(!safe) {
            SendError(response, 403, "网盘不可用（用户名含非法字符）");
            return false;
        }
        share.name = "@private";
        share.path = (fs::path(FilesRoot()) / ".users" / user.name).string();
        share.protocol = "webdav";
        share.readUsers.push_back(user.name);
        share.writeUsers.push_back(user.name);      // 网盘恒可写
        std::error_code mkEc;
        fs::create_directories(share.path, mkEc);
        found = true;
    }
    if(!found) {
        // 文件 API/公开链接走 WebDAV；跨协议同名时优先 WebDAV 共享
        for(const auto& item : ListShares()) {
            if(item.name == shareName && item.protocol == "webdav") {
                share = item;
                found = true;
                break;
            }
        }
        if(!found) {
            for(const auto& item : ListShares()) {
                if(item.name == shareName) {
                    share = item;
                    found = true;
                    break;
                }
            }
        }
    }
    if(!found) {
        SendError(response, 404, "share not found");
        return false;
    }
    const int perm = permission != 0 ? permission
                                     : (write ? kAclUpload : kAclView);
    if(!ShareAllowsPerm(user, share, "webdav", perm)) {
        SendError(response, 403, "forbidden");
        return false;
    }
    // 回收站目录只由回收站 API 管理：文件管理器不得写入/改动
    if(write && CShareTrash::IsTrashRelPath(relPath)) {
        SendError(response, 403, "forbidden");
        return false;
    }

    // 相对路径归一化：拒绝 .. 越界
    std::string rel = relPath;
    while(!rel.empty() && rel.front() == '/')
        rel.erase(rel.begin());
    // 内部目录（.users、.linas-*）不经文件 API 访问
    if(IsInternalVPath(rel)) {
        SendError(response, 403, "forbidden");
        return false;
    }
    std::error_code ec;
    const fs::path root = fs::weakly_canonical(fs::path(share.path), ec);
    if(ec) {
        SendError(response, 404, "share path invalid");
        return false;
    }
    fs::path target = rel.empty() ? root : fs::weakly_canonical(root / rel, ec);
    if(ec) {
        target = (root / rel).lexically_normal();
    }
    const std::string rootStr = root.string();
    const std::string targetStr = target.string();
    if(!PathIsUnder(rootStr, targetStr)) {
        SendError(response, 403, "path escapes share");
        return false;
    }
    fsPath = targetStr;
    return true;
}

void CApiServer::HandleFiles(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                             const std::string& query, uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    User user;
    SyncDevice device;
    if(m_authRequired && !AuthorizeUserOrDevice(msg, query, user, &device)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    const std::string shareName = UrlDecode(QueryValue(query, "share"));
    const std::string relPath = UrlDecode(QueryValue(query, "path"));

    if(msg.method == METHOD::GET) {
        ShareDef share;
        std::string fsPath;
        if(!ResolveSharePath(user, shareName, relPath, false, share, fsPath, response))
            return;
        std::error_code ec;
        if(!fs::is_directory(fsPath, ec)) {
            SendError(response, 404, "not a directory");
            return;
        }
        struct Row {
            std::string name;
            bool        isDir = false;
            uint64_t    size = 0;
            int64_t     mtime = 0;
        };
        std::vector<Row> rows;
        for(const auto& entry : fs::directory_iterator(
                fsPath, fs::directory_options::skip_permission_denied, ec)) {
            if(ec)
                break;
            std::error_code itemEc;
            const bool isDir = entry.is_directory(itemEc);
            if(!isDir && !entry.is_regular_file(itemEc))
                continue;                              // 跳过符号链接/设备等
            const std::string entryName = entry.path().filename().string();
            if(entryName == CShareTrash::TrashDirName())
                continue;                              // 隐藏回收站目录
            if(IsInternalVPath(entryName))
                continue;                              // .users / .linas-* 内部项不可见
            Row row;
            row.name = entryName;
            row.isDir = isDir;
            if(!isDir)
                row.size = entry.file_size(itemEc);
            const auto ft = fs::last_write_time(entry.path(), itemEc);
            if(!itemEc) {
                const auto sys = std::chrono::system_clock::now()
                                 + (ft - fs::file_time_type::clock::now());
                row.mtime = static_cast<int64_t>(std::chrono::system_clock::to_time_t(sys));
            }
            rows.push_back(std::move(row));
        }

        // 排序：默认目录在前 + 名称升序；sort=name|mtime|size，order=asc|desc
        const std::string sort = UrlDecode(QueryValue(query, "sort"));
        std::string order = UrlDecode(QueryValue(query, "order"));
        const bool desc = (order == "desc" || order == "descending");
        std::stable_sort(rows.begin(), rows.end(), [&](const Row& a, const Row& b) {
            if(sort.empty() || sort == "name") {
                if(a.isDir != b.isDir)
                    return a.isDir;
                const int cmp = a.name.compare(b.name);
                return desc ? cmp > 0 : cmp < 0;
            }
            if(sort == "mtime" && a.mtime != b.mtime)
                return desc ? a.mtime > b.mtime : a.mtime < b.mtime;
            if(sort == "size" && a.size != b.size)
                return desc ? a.size > b.size : a.size < b.size;
            return a.name < b.name;
        });

        int limit = std::atoi(QueryValue(query, "limit").c_str());
        int offset = std::atoi(QueryValue(query, "offset").c_str());
        if(limit < 0)
            limit = 0;
        if(limit > 1000)
            limit = 1000;
        if(offset < 0)
            offset = 0;
        const int64_t total = static_cast<int64_t>(rows.size());
        size_t begin = std::min<size_t>(static_cast<size_t>(offset), rows.size());
        size_t endIndex = rows.size();
        if(limit > 0)
            endIndex = std::min<size_t>(begin + static_cast<size_t>(limit), rows.size());

        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "share", share.name.c_str());
        cJSON_AddStringToObject(root, "path", relPath.c_str());
        cJSON_AddBoolToObject(root, "writable", ShareAllowsWrite(user, share, "webdav"));
        cJSON_AddNumberToObject(root, "total", static_cast<double>(total));
        cJSON_AddNumberToObject(root, "offset", static_cast<double>(begin));
        cJSON_AddNumberToObject(root, "limit", limit);
        cJSON* entries = cJSON_CreateArray();
        for(size_t i = begin; i < endIndex; ++i) {
            const Row& row = rows[i];
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "name", row.name.c_str());
            cJSON_AddBoolToObject(item, "isDir", row.isDir);
            cJSON_AddNumberToObject(item, "size", static_cast<double>(row.size));
            cJSON_AddNumberToObject(item, "mtime", static_cast<double>(row.mtime));
            cJSON_AddItemToArray(entries, item);
        }
        cJSON_AddItemToObject(root, "entries", entries);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(msg.method == METHOD::POST) {
        if(path == "/api/files/mkdir") {
            ShareDef share;
            std::string fsPath;
            if(!ResolveSharePath(user, shareName, relPath, true, share, fsPath, response, kAclUpload))
                return;
            std::string rootKey;
            std::string owner;
            if(m_fs == nullptr || !MapShareToFsRoot(user, shareName, rootKey, owner)) {
                SendError(response, 503, "file service unavailable");
                return;
            }
            if(!SyncWriteGate(device, rootKey, relPath, response))
                return;
            std::string error;
            if(!m_fs->Mkdir(rootKey, owner, relPath, nullptr, error)) {
                AuditAdmin("files.mkdir", shareName + ":" + relPath, false, error);
                SendError(response, FsErrorStatus(error), error.c_str());
                return;
            }
            AuditAdmin("files.mkdir", shareName + ":" + relPath, true);
            SendOk(response, 201, "created");
            return;
        }
        if(path == "/api/files/rename") {
            const std::string newName = JsonString(msg.content, "newName");
            if(newName.empty() || newName.find('/') != std::string::npos
               || newName == "." || newName == "..") {
                SendError(response, 400, "invalid newName");
                return;
            }
            ShareDef share;
            std::string fsPath;
            if(!ResolveSharePath(user, shareName, relPath, true, share, fsPath, response, kAclDelete))
                return;
            if(relPath.empty()) {
                SendError(response, 400, "cannot rename share root");
                return;
            }
            std::string rootKey;
            std::string owner;
            if(m_fs == nullptr || !MapShareToFsRoot(user, shareName, rootKey, owner)) {
                SendError(response, 503, "file service unavailable");
                return;
            }
            const std::string parent = CFsPath::ParentOf(relPath);
            const std::string toRel = parent.empty() ? newName : parent + "/" + newName;
            if(!SyncWriteGate(device, rootKey, relPath, response)
               || !SyncWriteGate(device, rootKey, toRel, response))
                return;
            const int64_t baseVersion = static_cast<int64_t>(
                std::strtoll(UrlDecode(QueryValue(query, "baseVersion")).c_str(), nullptr,
                             10));
            if(baseVersion > 0) {
                FsEntry current;
                std::string statError;
                if(m_fs->Stat(rootKey, owner, relPath, current, statError)
                   && current.version != baseVersion) {
                    cJSON* conflict = cJSON_CreateObject();
                    cJSON_AddBoolToObject(conflict, "ok", false);
                    cJSON_AddStringToObject(conflict, "error", "version conflict");
                    cJSON_AddNumberToObject(conflict, "version",
                                            static_cast<double>(current.version));
                    SendJson(response, conflict, 409);
                    cJSON_Delete(conflict);
                    return;
                }
            }
            std::string error;
            if(!m_fs->Rename(rootKey, owner, relPath, toRel, false, nullptr, error)) {
                AuditAdmin("files.rename", shareName + ":" + relPath + " -> " + newName,
                           false, error);
                SendError(response, FsErrorStatus(error), error.c_str());
                return;
            }
            AuditAdmin("files.rename", shareName + ":" + relPath + " -> " + newName, true);
            SendOk(response, 200, "renamed");
            return;
        }
        if(path == "/api/files/move") {
            std::string fromPath = JsonString(msg.content, "from");
            const std::string toPath = JsonString(msg.content, "to");
            if(fromPath.empty())
                fromPath = relPath;
            if(fromPath.empty() || toPath.empty()) {
                SendError(response, 400, "from/to required");
                return;
            }
            ShareDef share;
            std::string fsPath;
            if(!ResolveSharePath(user, shareName, fromPath, true, share, fsPath, response, kAclDelete))
                return;
            std::string toFsPath;
            if(!ResolveSharePath(user, shareName, toPath, true, share, toFsPath, response, kAclUpload))
                return;
            std::string rootKey;
            std::string owner;
            if(m_fs == nullptr || !MapShareToFsRoot(user, shareName, rootKey, owner)) {
                SendError(response, 503, "file service unavailable");
                return;
            }
            if(!SyncWriteGate(device, rootKey, fromPath, response)
               || !SyncWriteGate(device, rootKey, toPath, response))
                return;
            const int64_t baseVersion = static_cast<int64_t>(
                std::strtoll(UrlDecode(QueryValue(query, "baseVersion")).c_str(), nullptr,
                             10));
            if(baseVersion > 0) {
                FsEntry current;
                std::string statError;
                if(m_fs->Stat(rootKey, owner, fromPath, current, statError)
                   && current.version != baseVersion) {
                    cJSON* conflict = cJSON_CreateObject();
                    cJSON_AddBoolToObject(conflict, "ok", false);
                    cJSON_AddStringToObject(conflict, "error", "version conflict");
                    cJSON_AddNumberToObject(conflict, "version",
                                            static_cast<double>(current.version));
                    SendJson(response, conflict, 409);
                    cJSON_Delete(conflict);
                    return;
                }
            }
            std::string error;
            if(!m_fs->Rename(rootKey, owner, fromPath, toPath, false, nullptr, error)) {
                AuditAdmin("files.move", shareName + ":" + fromPath + " -> " + toPath,
                           false, error);
                SendError(response, FsErrorStatus(error), error.c_str());
                return;
            }
            AuditAdmin("files.move", shareName + ":" + fromPath + " -> " + toPath, true);
            SendOk(response, 200, "moved");
            return;
        }
        SendError(response, 404, "not found");
        return;
    }

    if(msg.method == METHOD::DEL) {
        ShareDef share;
        std::string fsPath;
        if(!ResolveSharePath(user, shareName, relPath, true, share, fsPath, response, kAclDelete))
            return;
        if(relPath.empty()) {
            SendError(response, 400, "cannot delete share root");
            return;
        }
        std::string rootKey;
        std::string owner;
        if(m_fs == nullptr || !MapShareToFsRoot(user, shareName, rootKey, owner)) {
            SendError(response, 503, "file service unavailable");
            return;
        }
        if(!SyncWriteGate(device, rootKey, relPath, response))
            return;
        const int64_t baseVersion = static_cast<int64_t>(
            std::strtoll(UrlDecode(QueryValue(query, "baseVersion")).c_str(), nullptr, 10));
        if(baseVersion > 0) {
            FsEntry current;
            std::string statError;
            if(m_fs->Stat(rootKey, owner, relPath, current, statError)
               && current.version != baseVersion) {
                cJSON* conflict = cJSON_CreateObject();
                cJSON_AddBoolToObject(conflict, "ok", false);
                cJSON_AddStringToObject(conflict, "error", "version conflict");
                cJSON_AddNumberToObject(conflict, "version",
                                        static_cast<double>(current.version));
                SendJson(response, conflict, 409);
                cJSON_Delete(conflict);
                return;
            }
        }
        // 启用回收站时删除 = 移入回收站（可还原）；否则永久删除（先留版本）
        const bool permanent = !CShareTrash::Enabled();
        std::string error;
        if(!m_fs->Delete(rootKey, owner, relPath, permanent, error)) {
            AuditAdmin("files.delete", shareName + ":" + relPath, false, error);
            SendError(response, FsErrorStatus(error), error.c_str());
            return;
        }
        AuditAdmin("files.delete", shareName + ":" + relPath, true,
                   permanent ? "永久删除" : "移入回收站");
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddStringToObject(root, "result", permanent ? "deleted" : "trashed");
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    SendError(response, 405, "method not allowed");
}

void CApiServer::HandleFilesZip(const uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                                uvNetPlus::Http::CHttpResponse& response) {
    User user;
    if(m_authRequired && !const_cast<CApiServer*>(this)->Authorize(
            const_cast<uvNetPlus::Http::CHttpMsg&>(msg), query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    const std::string shareName = UrlDecode(QueryValue(query, "share"));
    const std::string relPath = UrlDecode(QueryValue(query, "path"));
    ShareDef share;
    std::string fsPath;
    if(!ResolveSharePath(user, shareName, relPath, false, share, fsPath, response, kAclDownload))
        return;
    std::error_code ec;
    if(!fs::is_directory(fsPath, ec)) {
        SendError(response, 400, "path 必须是目录");
        return;
    }

    const std::string baseName = fs::path(fsPath).filename().string();
    auto zip = std::make_shared<CZipStream>(*m_app, response,
                                            (baseName.empty() ? std::string("files")
                                                              : baseName) + ".zip");
    size_t added = 0;
    const std::string trashName = CShareTrash::TrashDirName();
    for(const auto& entry : fs::recursive_directory_iterator(
            fsPath, fs::directory_options::skip_permission_denied, ec)) {
        if(ec)
            break;
        if(!entry.is_regular_file(ec))
            continue;
        const std::string name = entry.path().filename().string();
        if(name.rfind(".linas-backup-index", 0) == 0
           || CShareTrash::IsTrashPath(entry.path().string()))
            continue;                              // 内部清单与回收站不进归档
        const fs::path relative = fs::relative(entry.path(), fsPath, ec);
        if(ec)
            break;
        if(IsInternalVPath(relative.generic_string()))
            continue;                              // .linas-* / .users 内部目录不进归档
        if(zip->AddFile(entry.path().string(), relative.string()))
            added++;
    }
    if(added == 0) {
        // 空目录：仍返回一个合法的空 zip
        zip->Start();
        return;
    }
    AuditAdmin("files.zip", shareName + ":" + relPath, true,
               std::to_string(added) + " 个文件");
    zip->Start();
}

uint64_t CApiServer::EffectiveDownloadLimit(const std::string& username) const {
    const uint64_t global = static_cast<uint64_t>(
        std::max(0, CConfig::GetInt("Web", "downloadMaxBytesPerSec", 0)));
    uint64_t userLimit = 0;
    if(auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"))) {
        const int kbps = auth->UserDownloadKbps(username);
        if(kbps > 0)
            userLimit = static_cast<uint64_t>(kbps) * 1024;
    }
    if(userLimit == 0)
        return global;
    if(global == 0)
        return userLimit;
    return std::min(global, userLimit);
}

uint64_t CApiServer::EffectiveUploadLimit(const std::string& username) const {
    const uint64_t global = static_cast<uint64_t>(
        std::max(0, CConfig::GetInt("Web", "uploadMaxBytesPerSec", 0)));
    uint64_t userLimit = 0;
    if(auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"))) {
        int upKbps = 0, downKbps = 0;
        auth->UserLimits(username, upKbps, downKbps);
        if(upKbps > 0)
            userLimit = static_cast<uint64_t>(upKbps) * 1024;
    }
    if(userLimit == 0)
        return global;
    if(global == 0)
        return userLimit;
    return std::min(global, userLimit);
}

void CApiServer::HandleFileDownload(const uvNetPlus::Http::CHttpMsg& msg,
                                    const std::string& query,
                                    uvNetPlus::Http::CHttpResponse& response) {
    User user;
    if(m_authRequired && !const_cast<CApiServer*>(this)->Authorize(
            const_cast<uvNetPlus::Http::CHttpMsg&>(msg), query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    const std::string shareName = UrlDecode(QueryValue(query, "share"));
    const std::string relPath = UrlDecode(QueryValue(query, "path"));
    ShareDef share;
    std::string fsPath;
    if(!ResolveSharePath(user, shareName, relPath, false, share, fsPath, response, kAclDownload))
        return;
    std::error_code ec;
    if(!fs::is_regular_file(fsPath, ec)) {
        SendError(response, 404, "not found");
        return;
    }
    const std::string name = fs::path(fsPath).filename().string();
    ServeFileWithRange(msg, response, fsPath, MimeType(fsPath),
                       "attachment; filename=\"" + name + "\"; filename*=UTF-8''"
                       + UrlEncode(name),
                       EffectiveDownloadLimit(user.name));
}

bool CApiServer::HandleUploadHeaders(uvNetPlus::Http::CHttpMsg& msg,
                                     uvNetPlus::Http::CHttpResponse& response) {
    if(msg.method == uvNetPlus::Http::METHOD::PATCH) {
        // 分块上传（/api/files/upload/{id}?offset=）：不是该路径时返回 true
        return HandleChunkUploadHeaders(msg, response);
    }
    if(msg.method != uvNetPlus::Http::METHOD::PUT)
        return true;
    std::string path = msg.path;
    std::string query;
    const size_t qpos = path.find('?');
    if(qpos != std::string::npos) {
        query = path.substr(qpos + 1);
        path = path.substr(0, qpos);
    }
    if(path != "/api/files/upload")
        return true;

    User user;
    if(m_authRequired && !AuthorizeUserOrDevice(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return false;
    }
    // 只读 Token 不得写文件（在接收请求体之前拒绝，避免白写临时文件）
    if(user.scope == "read" || user.scope == "ai") {
        SendError(response, 403, "forbidden");
        return false;
    }
    const std::string shareName = UrlDecode(QueryValue(query, "share"));
    const std::string relPath = UrlDecode(QueryValue(query, "path"));
    if(relPath.empty() || relPath.back() == '/') {
        SendError(response, 400, "path must be a file");
        return false;
    }

    // 用户级配额（按 Content-Length 预检；超限 → 507，不接收请求体）
    {
        auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
        if(auth != nullptr) {
            std::string quotaError;
            if(!auth->CheckUserQuota(user.name, msg.contentLen, quotaError)) {
                SendError(response, 507, quotaError.c_str());
                return false;
            }
        }
    }
    // 上传限速：交给 uvnetplus 在请求体阶段强制（暂停读取 + 定时恢复）
    msg.uploadBytesPerSec = EffectiveUploadLimit(user.name);
    ShareDef share;
    std::string fsPath;
    if(!ResolveSharePath(user, shareName, relPath, true, share, fsPath, response, kAclUpload))
        return false;

    std::error_code ec;
    if(fs::is_directory(fsPath, ec)) {
        SendError(response, 409, "target is a directory");
        return false;
    }

    if(fs::path(fsPath).has_parent_path())
        fs::create_directories(fs::path(fsPath).parent_path(), ec);

    std::string rootKey;
    std::string owner;
    if(m_fs == nullptr || !MapShareToFsRoot(user, shareName, rootKey, owner)) {
        SendError(response, 503, "file service unavailable");
        return false;
    }
    std::string rootAbs;
    std::string rootError;
    if(!m_fs->ResolveRoot(rootKey, owner, rootAbs, rootError)) {
        SendError(response, 503, rootError.c_str());
        return false;
    }
    const fs::path tempDir = fs::path(rootAbs) / ".linas-tmp";
    fs::create_directories(tempDir, ec);
    if(ec) {
        SendError(response, 500, "cannot create temp dir");
        return false;
    }

    auto state = std::make_shared<UploadState>();
    state->fsPath = fsPath;
    state->share = shareName;
    state->relPath = relPath;
    state->rootKey = rootKey;
    state->owner = owner;
    state->tmpPath = (tempDir / ("up-" + CryptoRandomHex(16))).string();
    state->out = std::make_shared<std::ofstream>(state->tmpPath,
                                                 std::ios::binary | std::ios::trunc);
    if(!*state->out) {
        SendError(response, 500, "cannot write file");
        return false;
    }
    const void* key = &msg;
    m_uploads[key] = state;
    // 客户端中断上传：关闭并删除临时文件（避免残留 .linas-upload）
    response.OnClose = [this, key, state](uvNetPlus::Http::CHttpResponse&) {
        if(state->out)
            state->out->close();
        std::error_code rmEc;
        fs::remove(state->tmpPath, rmEc);
        auto it = m_uploads.find(key);
        if(it != m_uploads.end() && it->second == state)
            m_uploads.erase(it);
        LINAS_WARN("上传中断，已清理临时文件: %s", state->tmpPath.c_str());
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
    return true;                                  // 接管请求体
}

void CApiServer::ServeFileWithRange(const uvNetPlus::Http::CHttpMsg& msg,
                                    uvNetPlus::Http::CHttpResponse& response,
                                    const std::string& fsPath, const std::string& contentType,
                                    const std::string& disposition, uint64_t bytesPerSec) {
    std::error_code ec;
    const uint64_t total = static_cast<uint64_t>(fs::file_size(fsPath, ec));
    if(ec) {
        SendError(response, 404, "not found");
        return;
    }

    // ---- 解析 Range（仅支持单区间）----
    uint64_t start = 0;
    uint64_t end = total > 0 ? total - 1 : 0;
    bool partial = false;
    const std::string range = GetHeader(msg, "Range");
    if(!range.empty() && range.rfind("bytes=", 0) == 0 && range.find(',') == std::string::npos) {
        const std::string spec = range.substr(6);
        const size_t dash = spec.find('-');
        if(dash == std::string::npos) {
            SendError(response, 400, "bad range");
            return;
        }
        const std::string first = spec.substr(0, dash);
        const std::string last = spec.substr(dash + 1);
        if(first.empty()) {                       // bytes=-N → 末尾 N 字节
            const uint64_t suffix = std::strtoull(last.c_str(), nullptr, 10);
            if(suffix > 0) {
                start = suffix >= total ? 0 : total - suffix;
                partial = true;
            }
        } else {
            start = std::strtoull(first.c_str(), nullptr, 10);
            if(!last.empty()) {
                end = std::strtoull(last.c_str(), nullptr, 10);
                if(end >= total && total > 0)
                    end = total - 1;
            }
            partial = true;
        }
        if(total == 0 || start >= total || start > end) {
            std::string head = "Content-Range: bytes */" + std::to_string(total)
                               + "\r\nContent-Length: 0\r\nAccept-Ranges: bytes\r\n"
                               + SecurityHeaders();
            response.statusCode = 416;
            response.WriteHead(416, "Range Not Satisfiable", head);
            response.End();
            return;
        }
    }

    const uint64_t length = total == 0 ? 0 : (end - start + 1);
    std::string head;
    head += "Content-Type: " + contentType + "\r\n";
    head += "Content-Length: " + std::to_string(length) + "\r\n";
    head += "Accept-Ranges: bytes\r\n";
    head += "Cache-Control: private, max-age=60\r\n";
    head += SecurityHeaders();
    if(!disposition.empty())
        head += "Content-Disposition: " + disposition + "\r\n";
    if(partial)
        head += "Content-Range: bytes " + std::to_string(start) + "-" + std::to_string(end)
                + "/" + std::to_string(total) + "\r\n";

    const int status = partial ? 206 : 200;
    response.async = true;                        // 回调返回后继续发送
    response.statusCode = status;
    response.WriteHead(status, partial ? "Partial Content" : "", head);

    if(length == 0) {
        response.End();
        return;
    }

    struct Stream {
        std::shared_ptr<std::ifstream> in;
        uint64_t remaining = 0;
        uint64_t timer = 0;
        bool     cancelled = false;
    };
    auto st = std::make_shared<Stream>();
    st->in = std::make_shared<std::ifstream>(fsPath, std::ios::binary);
    st->in->seekg(static_cast<std::streamoff>(start), std::ios::beg);
    if(!*st->in) {
        response.End();
        return;
    }
    st->remaining = length;

    response.OnClose = [this, st](uvNetPlus::Http::CHttpResponse&) {
        st->cancelled = true;
        if(st->timer != 0) {
            m_app->Scheduler().Cancel(st->timer);
            st->timer = 0;
        }
    };

    // 背压：发送队列积压低于阈值才继续读下一块。
    // 限速（bytesPerSec>0）通过调整块大小与泵间隔实现，避免在事件循环里 sleep。
    size_t kChunk = 256 * 1024;
    const size_t kHighWater = 2 * 1024 * 1024;
    uint64_t pumpIntervalMs = 1;
    if(bytesPerSec > 0) {
        kChunk = static_cast<size_t>(std::max<uint64_t>(16 * 1024, bytesPerSec / 4));
        kChunk = std::min<size_t>(kChunk, 256 * 1024);
        pumpIntervalMs = std::max<uint64_t>(1, static_cast<uint64_t>(kChunk) * 1000
                                                  / bytesPerSec);
    }
    // 限速时每个 tick 只发一块（配合间隔实现速率）；不限速时按队列水位尽量发满
    const size_t tickBudget = bytesPerSec > 0 ? kChunk : kHighWater;
    auto pump = [this, &response, st, kChunk, kHighWater, tickBudget, pumpIntervalMs]() {
        auto& res = response;
        if(st->cancelled) {
            m_app->Scheduler().Cancel(st->timer);
            st->timer = 0;
            return;
        }
        size_t sentThisTick = 0;
        while(st->remaining > 0 && res.PendingBytes() < kHighWater
              && sentThisTick < tickBudget) {
            const size_t want = static_cast<size_t>(
                std::min<uint64_t>(kChunk, st->remaining));
            std::vector<char> buf(want);
            st->in->read(buf.data(), static_cast<std::streamsize>(want));
            const std::streamsize got = st->in->gcount();
            if(got <= 0) {                        // 文件被截断：按已发送长度结束
                st->remaining = 0;
                break;
            }
            res.Write(std::string_view(buf.data(), static_cast<size_t>(got)));
            st->remaining -= static_cast<uint64_t>(got);
            sentThisTick += static_cast<size_t>(got);
        }
        if(st->remaining == 0) {
            m_app->Scheduler().Cancel(st->timer);
            st->timer = 0;
            res.End();
        }
    };
    // 注意：Scheduler::Every 的首次触发延迟为 0，会立刻执行一次，
    // 因此这里不要再手动调用 pump()（否则会在同一 tick 多发一块，破坏限速节奏）。
    st->timer = m_app->Scheduler().Every(pumpIntervalMs, pump);
}

void CApiServer::HandleTrash(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                             const std::string& query, uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    User user;
    if(m_authRequired && !AuthorizeUserOrDevice(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    const std::string shareName = UrlDecode(QueryValue(query, "share"));

    // 回收站保留期：立即清理所有根的过期条目（管理员）
    if(path == "/api/trash/prune") {
        if(msg.method != METHOD::POST) {
            SendError(response, 405, "method not allowed");
            return;
        }
        const int removed = PruneTrashes(true);
        AuditAdmin("trash.prune", "all", true, std::to_string(removed) + " 个条目");
        const std::string message = "pruned " + std::to_string(removed);
        SendOk(response, 200, message.c_str());
        return;
    }

    // 跨根回收站（网盘 + 私人空间 + 可读共享）
    if(path == "/api/trash/all" && msg.method == METHOD::GET) {
        struct Row {
            TrashEntry item;
            std::string shareKey;
            bool writable = false;
        };
        std::vector<Row> rows;
        auto append = [&](const ShareDef& share, const std::string& key, bool writable) {
            for(const auto& item : CShareTrash::List(share))
                rows.push_back({item, key, writable});
        };

        ShareDef netdisk;
        netdisk.name = "@private";
        netdisk.path = (fs::path(FilesRoot()) / ".users"
                        / (user.name.empty() ? "admin" : user.name)).string();
        netdisk.protocol = "webdav";
        if(!user.name.empty()) {
            netdisk.readUsers.push_back(user.name);
            netdisk.writeUsers.push_back(user.name);   // 网盘恒可写
            append(netdisk, "@private", true);
        }
        for(const auto& share : ListShares()) {
            if(share.name.empty() || !ShareAllows(user, share, "webdav"))
                continue;
            append(share, share.name, ShareAllowsWrite(user, share, "webdav"));
        }
        std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
            return a.item.ts > b.item.ts;
        });
        if(rows.size() > 1000)
            rows.resize(1000);

        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "enabled", CShareTrash::Enabled());
        cJSON* entries = cJSON_CreateArray();
        for(const auto& row : rows) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "id", row.item.id.c_str());
            cJSON_AddStringToObject(node, "path", row.item.relPath.c_str());
            cJSON_AddStringToObject(node, "share", row.shareKey.c_str());
            cJSON_AddBoolToObject(node, "isDir", row.item.isDir);
            cJSON_AddNumberToObject(node, "size", static_cast<double>(row.item.size));
            cJSON_AddNumberToObject(node, "ts", static_cast<double>(row.item.ts));
            cJSON_AddBoolToObject(node, "writable", row.writable);
            cJSON_AddItemToArray(entries, node);
        }
        cJSON_AddItemToObject(root, "entries", entries);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/trash" && msg.method == METHOD::GET) {
        ShareDef share;
        std::string fsPath;
        if(!ResolveSharePath(user, shareName, "", false, share, fsPath, response))
            return;
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "share", share.name.c_str());
        cJSON_AddBoolToObject(root, "enabled", CShareTrash::Enabled());
        cJSON_AddBoolToObject(root, "writable", ShareAllowsWrite(user, share, "webdav"));
        cJSON* entries = cJSON_CreateArray();
        for(const auto& item : CShareTrash::List(share)) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "id", item.id.c_str());
            cJSON_AddStringToObject(node, "path", item.relPath.c_str());
            cJSON_AddBoolToObject(node, "isDir", item.isDir);
            cJSON_AddNumberToObject(node, "size", static_cast<double>(item.size));
            cJSON_AddNumberToObject(node, "ts", static_cast<double>(item.ts));
            cJSON_AddItemToArray(entries, node);
        }
        cJSON_AddItemToObject(root, "entries", entries);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(msg.method == METHOD::POST
       && (path == "/api/trash/restore" || path == "/api/trash/purge")) {
        ShareDef share;
        std::string fsPath;
        if(!ResolveSharePath(user, shareName, "", true, share, fsPath, response, kAclDelete))
            return;
        const std::string id = JsonString(msg.content, "id");
        std::string error;
        if(path == "/api/trash/restore") {
            if(!CShareTrash::Restore(share, id, error)) {
                AuditAdmin("trash.restore", shareName + ":" + id, false, error);
                SendError(response, 400, error.c_str());
                return;
            }
            AuditAdmin("trash.restore", shareName + ":" + id, true);
            SendOk(response, 200, "restored");
            return;
        }
        if(!CShareTrash::Purge(share, id, error)) {
            AuditAdmin("trash.purge", shareName + ":" + id, false, error);
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("trash.purge", shareName + ":" + (id.empty() ? "(全部)" : id), true);
        SendOk(response, 200, "purged");
        return;
    }

    SendError(response, 405, "method not allowed");
}

void CApiServer::HandlePublicLink(uvNetPlus::Http::CHttpMsg& msg,
                                  uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    std::string path = msg.path;
    std::string query;
    const size_t qpos = path.find('?');
    if(qpos != std::string::npos) {
        query = path.substr(qpos + 1);
        path = path.substr(0, qpos);
    }
    if(path.rfind("/s/", 0) != 0) {
        SendError(response, 404, "not found");
        return;
    }
    const std::string rest = path.substr(3);
    bool download = false;
    const size_t slash = rest.find('/');
    const std::string token = slash == std::string::npos ? rest : rest.substr(0, slash);
    if(slash != std::string::npos) {
        if(rest.substr(slash) != "/download") {
            SendError(response, 404, "not found");
            return;
        }
        download = true;
    }

    auto pageError = [&response](const std::string& message) {
        SendHtml(response, 404, std::string(kPageHead) + "<p class=\"err\">"
                 + HtmlEscape(message) + "</p></div></body></html>");
    };

    CShareLinks::Link link;
    std::string error;
    if(!m_links.Resolve(token, link, error)) {
        pageError("链接不可用：" + error);
        return;
    }
    ShareDef share;
    bool found = false;
    if(link.shareId > 0 && m_share != nullptr) {
        if(const ShareDef* s = m_share->FindShare(link.shareId)) {
            share = *s;
            found = true;
        }
    }
    if(!found && !FindShareByName(link.share, share)) {
        pageError("共享已被删除");
        return;
    }

    // ---- 口令（Cookie 会话 / query 的 pw / POST 表单）----
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    bool authed = !link.hasPassword;
    const std::string pw = UrlDecode(QueryValue(query, "pw"));
    if(!authed) {
        const std::string cookie = CookieValue(msg, "linas_sl_" + token);
        auto it = m_linkSessions.find(token);
        if(it != m_linkSessions.end() && !cookie.empty() && it->second.first == cookie
           && it->second.second > now)
            authed = true;
    }
    // 口令失败限速（公开接口此前可无限次试口令）
    auto linkFailState = [&](const std::string& tk) -> std::pair<int, int64_t>& {
        return m_linkFailures[tk];
    };
    if(!authed) {
        auto& st = linkFailState(token);
        const int64_t nowMs = static_cast<int64_t>(std::chrono::duration_cast<
            std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
        if(st.second != 0 && nowMs - st.second > 5 * 60 * 1000) {
            st.first = 0;                 // 窗口过期
            st.second = 0;
        }
        if(st.first >= 8) {
            pageError("口令错误次数过多，请稍后再试");
            return;
        }
    }
    if(!authed && msg.method == METHOD::POST) {
        const std::string key = "password=";
        const size_t pos = msg.content.find(key);
        std::string bodyPw;
        if(pos != std::string::npos) {
            const size_t end = msg.content.find('&', pos);
            bodyPw = UrlDecode(msg.content.substr(pos + key.size(),
                                                 end == std::string::npos
                                                     ? std::string::npos
                                                     : end - pos - key.size()));
        }
        if(m_links.CheckPassword(link, bodyPw)) {
            m_linkFailures.erase(token);
            // 会话值用 CSPRNG（此前用 std::rand()，可预测）
            const std::string value = std::to_string(now) + "-" + CryptoRandomHex(16);
            m_linkSessions[token] = {value, now + 12 * 3600};
            SendHtml(response, 200, RenderPublicPage(link, share, link.path, token, "", ""),
                     "Set-Cookie: linas_sl_" + token + "=" + value + "; Path=/s/" + token
                     + "; HttpOnly; SameSite=Lax" + (m_tls ? "; Secure" : "") + "\r\n");
            return;
        }
        {
            auto& st = linkFailState(token);
            st.first++;
            if(st.second == 0)
                st.second = static_cast<int64_t>(std::chrono::duration_cast<
                    std::chrono::milliseconds>(std::chrono::steady_clock::now()
                        .time_since_epoch()).count());
        }
        SendHtml(response, 200, RenderPublicPage(link, share, link.path, token, "", "口令错误"));
        return;
    }
    if(!authed && !pw.empty() && m_links.CheckPassword(link, pw)) {
        m_linkFailures.erase(token);
        const std::string value = std::to_string(now) + "-" + CryptoRandomHex(16);
        m_linkSessions[token] = {value, now + 12 * 3600};
        authed = true;
    }
    if(!authed) {
        const std::string form = std::string(kPageHead)
            + "<div class=\"box\"><h1>" + HtmlEscape(share.name) + "</h1>"
            + "<p class=\"meta\">该分享需要口令</p>"
            + "<form method=\"post\" action=\"/s/" + token + "\">"
            + "<input type=\"password\" name=\"password\" placeholder=\"请输入访问口令\"> "
            + "<button type=\"submit\">进入</button></form></div></body></html>";
        SendHtml(response, 200, form);
        return;
    }

    // ---- 路径解析：限制在共享内，且（链接指向子目录时）限制在链接子树内 ----
    const std::string reqPath = UrlDecode(QueryValue(query, "path"));
    std::string full;
    if(link.path.empty())
        full = reqPath;
    else
        full = reqPath.empty() ? link.path : (link.path + "/" + reqPath);

    std::error_code ec;
    const fs::path root = fs::weakly_canonical(fs::path(share.path), ec);
    const fs::path target = full.empty() ? root : fs::weakly_canonical(root / full, ec);
    const std::string rootStr = root.string();
    const std::string targetStr = target.string();
    if(ec || targetStr.size() < rootStr.size()
       || targetStr.compare(0, rootStr.size(), rootStr) != 0
       || (targetStr.size() > rootStr.size() && targetStr[rootStr.size()] != '/')) {
        SendError(response, 403, "forbidden");
        return;
    }
    if(!link.path.empty()) {
        const fs::path linkRoot = fs::weakly_canonical(root / link.path, ec);
        const std::string linkStr = linkRoot.string();
        if(ec || targetStr.size() < linkStr.size()
           || targetStr.compare(0, linkStr.size(), linkStr) != 0) {
            SendError(response, 403, "forbidden");
            return;
        }
    }

    if(download) {
        if(!fs::is_regular_file(targetStr, ec)) {
            SendError(response, 404, "not found");
            return;
        }
        m_links.CountDownload(link.id);
        const std::string name = fs::path(targetStr).filename().string();
        ServeFileWithRange(msg, response, targetStr, MimeType(targetStr),
                           "attachment; filename=\"" + name + "\"; filename*=UTF-8''"
                           + UrlEncode(name));
        return;
    }

    SendHtml(response, 200, RenderPublicPage(link, share, full, token,
                                            link.hasPassword ? pw : std::string(), ""));
}

std::string CApiServer::RenderPublicPage(const CShareLinks::Link& link, const ShareDef& share,
                                         const std::string& relPath, const std::string& token,
                                         const std::string& pwQuery,
                                         const std::string& message) {
    std::string html = kPageHead;
    const std::string base = "/s/" + token;
    const std::string quote = pwQuery.empty() ? std::string() : ("&pw=" + pwQuery);
    html += "<h1>" + HtmlEscape(share.name + (relPath.empty() ? "" : (" / " + relPath))) + "</h1>";
    if(!message.empty())
        html += "<p class=\"err\">" + HtmlEscape(message) + "</p>";

    if(!relPath.empty())
        html += "<p class=\"meta\"><a href=\"" + base + "?path="
                + UrlEncode([&] {
                      const size_t slash = relPath.find_last_of('/');
                      return slash == std::string::npos ? std::string() : relPath.substr(0, slash);
                  }()) + quote + "\">← 上一级</a></p>";

    const std::string fsPath = (fs::path(share.path) / relPath).lexically_normal().string();
    std::error_code ec;
    if(fs::is_directory(fsPath, ec)) {
        html += "<table><thead><tr><th>名称</th><th>大小</th><th></th></tr></thead><tbody>";
        std::vector<fs::directory_entry> items;
        for(const auto& entry : fs::directory_iterator(
                fsPath, fs::directory_options::skip_permission_denied, ec)) {
            if(ec)
                break;
            if(entry.path().filename().string() == CShareTrash::TrashDirName())
                continue;
            if(IsInternalVPath(entry.path().filename().string()))
                continue;
            items.push_back(entry);
        }
        std::sort(items.begin(), items.end(), [](const fs::directory_entry& a,
                                                 const fs::directory_entry& b) {
            std::error_code e1, e2;
            const bool da = a.is_directory(e1);
            const bool db = b.is_directory(e2);
            if(da != db)
                return da;
            return a.path().filename().string() < b.path().filename().string();
        });
        for(const auto& entry : items) {
            std::error_code itemEc;
            const std::string name = entry.path().filename().string();
            const bool isDir = entry.is_directory(itemEc);
            const std::string rel = relPath.empty() ? name : (relPath + "/" + name);
            if(isDir) {
                html += "<tr><td>📁 <a href=\"" + base + "?path=" + UrlEncode(rel) + quote
                        + "\">" + HtmlEscape(name) + "</a></td><td>-</td><td></td></tr>";
            } else if(entry.is_regular_file(itemEc)) {
                html += "<tr><td>📄 " + HtmlEscape(name) + "</td><td>"
                        + HumanSize(static_cast<uint64_t>(entry.file_size(itemEc)))
                        + "</td><td><a href=\"" + base + "/download?path=" + UrlEncode(rel)
                        + quote + "\">下载</a></td></tr>";
            }
        }
        html += "</tbody></table>";
    } else if(fs::is_regular_file(fsPath, ec)) {
        const std::string name = fs::path(fsPath).filename().string();
        const std::string lower = [&] {
            std::string out = name;
            for(auto& c : out)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return out;
        }();
        const std::string url = base + "/download?path=" + UrlEncode(relPath) + quote;
        html += "<div class=\"box\">";
        if(lower.size() > 4 && (lower.rfind(".jpg") != std::string::npos
                                || lower.rfind(".jpeg") != std::string::npos
                                || lower.rfind(".png") != std::string::npos
                                || lower.rfind(".gif") != std::string::npos
                                || lower.rfind(".webp") != std::string::npos
                                || lower.rfind(".bmp") != std::string::npos))
            html += "<img src=\"" + url + "\" alt=\"\">";
        else if(lower.rfind(".mp4") != std::string::npos || lower.rfind(".webm") != std::string::npos
                || lower.rfind(".mkv") != std::string::npos)
            html += "<video src=\"" + url + "\" controls></video>";
        else if(lower.rfind(".mp3") != std::string::npos || lower.rfind(".flac") != std::string::npos
                || lower.rfind(".wav") != std::string::npos
                || lower.rfind(".m4a") != std::string::npos)
            html += "<audio src=\"" + url + "\" controls></audio>";
        html += "<p>" + HtmlEscape(name) + "（"
                + HumanSize(static_cast<uint64_t>(fs::file_size(fsPath, ec))) + "）</p>"
                + "<a class=\"btn\" href=\"" + url + "\">下载</a></div>";
    } else {
        html += "<p class=\"err\">内容不存在或已被移除</p>";
    }

    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    if(link.expiresAt > 0)
        html += "<p class=\"meta\">该链接将在 " + std::to_string((link.expiresAt - now) / 3600)
                + " 小时后过期</p>";
    html += "</div></body></html>";
    return html;
}

bool CApiServer::FindShareByName(const std::string& name, ShareDef& out) {
    // 公开链接走 WebDAV；跨协议同名时优先 WebDAV 共享
    if(const ShareDef* share = ::linas::FindShareByName(name, "webdav")) {
        out = *share;
        return true;
    }
    for(const auto& share : ListShares()) {
        if(share.name == name) {
            out = share;
            return true;
        }
    }
    return false;
}

void CApiServer::HandleShareLinks(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                                 uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    User user;
    if(m_authRequired && !Authorize(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    const std::string path = msg.path.substr(0, msg.path.find('?'));

    if(path == "/api/share-links" && msg.method == METHOD::GET) {
        cJSON* root = cJSON_CreateArray();
        for(const auto& link : m_links.List(user.role == "admin" ? "" : user.name)) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddNumberToObject(item, "id", static_cast<double>(link.id));
            cJSON_AddStringToObject(item, "token", link.token.c_str());
            cJSON_AddStringToObject(item, "url", ("/s/" + link.token).c_str());
            cJSON_AddStringToObject(item, "share", link.share.c_str());
            cJSON_AddStringToObject(item, "path", link.path.c_str());
            cJSON_AddBoolToObject(item, "hasPassword", link.hasPassword);
            cJSON_AddNumberToObject(item, "expiresAt", static_cast<double>(link.expiresAt));
            cJSON_AddStringToObject(item, "createdBy", link.createdBy.c_str());
            cJSON_AddNumberToObject(item, "createdAt", static_cast<double>(link.createdAt));
            cJSON_AddNumberToObject(item, "downloads", static_cast<double>(link.downloads));
            cJSON_AddBoolToObject(item, "enabled", link.enabled);
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/share-links" && msg.method == METHOD::POST) {
        const std::string shareName = JsonString(msg.content, "share");
        const std::string relPath = JsonString(msg.content, "path");
        const std::string password = JsonString(msg.content, "password");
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
        if(expiresSec < 0 || expiresSec > 365LL * 86400)
            expiresSec = 0;
        ShareDef share;
        std::string fsPath;
        if(!ResolveSharePath(user, shareName, relPath, false, share, fsPath, response, kAclShare))
            return;
        std::error_code ec;
        if(!fs::exists(fsPath, ec)) {
            SendError(response, 404, "path not found");
            return;
        }
        CShareLinks::Link link;
        std::string error;
        const int64_t expiresAt = expiresSec > 0
                                      ? static_cast<int64_t>(std::time(nullptr)) + expiresSec
                                      : 0;
        if(!m_links.Create(share.id, share.name, relPath, password, expiresAt, user.name, link, error)) {
            SendError(response, 500, error.c_str());
            return;
        }
        AuditAdmin("sharelink.create", share.name + ":" + (relPath.empty() ? "/" : relPath),
                   true, link.hasPassword ? "有口令" : "无口令");
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddStringToObject(root, "token", link.token.c_str());
        cJSON_AddStringToObject(root, "url", ("/s/" + link.token).c_str());
        cJSON_AddNumberToObject(root, "expiresAt", static_cast<double>(link.expiresAt));
        cJSON_AddBoolToObject(root, "hasPassword", link.hasPassword);
        SendJson(response, root, 201);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/share-links" && msg.method == METHOD::DEL) {
        const int64_t id = std::strtoll(UrlDecode(QueryValue(query, "id")).c_str(), nullptr, 10);
        std::string error;
        if(!m_links.Remove(id, user.name, user.role == "admin", error)) {
            AuditAdmin("sharelink.remove", std::to_string(id), false, error);
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("sharelink.remove", std::to_string(id), true);
        SendOk(response, 200, "removed");
        return;
    }

    SendError(response, 405, "method not allowed");
}


void CApiServer::HandleBootstrap(uvNetPlus::Http::CHttpMsg& msg,
                                 uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }

    if(msg.method == METHOD::GET) {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "needed", !auth->HasUsers());
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(msg.method != METHOD::POST) {
        SendError(response, 405, "method not allowed");
        return;
    }
    if(auth->HasUsers()) {
        SendError(response, 409, "已初始化，引导已关闭");
        return;
    }
    // 安装口令：配置 [Web] bootstrapToken 后，引导必须带上它
    // （否则首次启动窗口内，任何能访问端口的人都能创建管理员）
    const std::string bootstrapToken = CConfig::Get("Web", "bootstrapToken", "");
    if(!bootstrapToken.empty()) {
        const std::string given = JsonString(msg.content, "token");
        if(given != bootstrapToken) {
            AuditAdmin("system.bootstrap", "", false, "安装口令不正确");
            SendError(response, 403, "forbidden");
            return;
        }
    }
    const std::string username = JsonString(msg.content, "username");
    const std::string password = JsonString(msg.content, "password");
    // 用户名收敛：长度上限 + 禁控制字符（登录失败会把用户名写进审计）
    if(username.size() > 64) {
        SendError(response, 400, "invalid username");
        return;
    }
    for(char c : username) {
        const unsigned char u = static_cast<unsigned char>(c);
        if(u < 0x20 || u == 0x7f) {
            SendError(response, 400, "invalid username");
            return;
        }
    }
    if(username.empty() || password.empty()) {
        SendError(response, 400, "username/password required");
        return;
    }
    std::string error;
    if(!auth->CreateUser(username, password, "admin", true, error)) {
        SendError(response, 400, error.empty() ? "创建失败" : error.c_str());
        return;
    }
    auth->Audit(username, "bootstrap", "admin", true, "首次启动创建管理员", ClientIpOf(msg));
    LINAS_INFO("首次启动引导完成：已创建管理员 %s", username.c_str());
    SendOk(response, 201, "created");
}

void CApiServer::HandleFilesVersions(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                                     const std::string& query,
                                     uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    User user;
    if(m_authRequired && !AuthorizeUserOrDevice(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    if(m_fs == nullptr) {
        SendError(response, 503, "file service unavailable");
        return;
    }

    const std::string shareName = UrlDecode(QueryValue(query, "share"));
    const std::string relPath = UrlDecode(QueryValue(query, "path"));
    if(relPath.empty()) {
        SendError(response, 400, "path required");
        return;
    }

    // ---- 列表 ----
    if(path == "/api/files/versions") {
        if(msg.method != METHOD::GET) {
            SendError(response, 405, "method not allowed");
            return;
        }
        ShareDef share;
        std::string fsPath;
        if(!ResolveSharePath(user, shareName, relPath, false, share, fsPath, response))
            return;
        std::string rootKey;
        std::string owner;
        if(!MapShareToFsRoot(user, shareName, rootKey, owner)) {
            // 本地库只读：允许查看版本（若曾写入过），跳过写权限映射
            SendError(response, 403, "read-only share");
            return;
        }

        std::vector<FsVersion> versions;
        std::string error;
        if(!m_fs->ListVersions(rootKey, owner, relPath, versions, error)) {
            SendError(response, 404, error.empty() ? "not found" : error.c_str());
            return;
        }
        FsEntry current;
        if(m_fs->Stat(rootKey, owner, relPath, current, error)) {
            // 仅用于展示当前版本号
        }

        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "share", share.name.c_str());
        cJSON_AddStringToObject(root, "path", relPath.c_str());
        cJSON_AddNumberToObject(root, "currentVersion",
                                static_cast<double>(current.version));
        cJSON* list = cJSON_CreateArray();
        for(const auto& item : versions) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddNumberToObject(node, "version", static_cast<double>(item.version));
            cJSON_AddNumberToObject(node, "size", static_cast<double>(item.size));
            cJSON_AddNumberToObject(node, "createdAt",
                                    static_cast<double>(item.createdAt));
            cJSON_AddStringToObject(node, "hash", item.contentHash.c_str());
            cJSON_AddStringToObject(node, "reason", item.reason.c_str());
            cJSON_AddStringToObject(node, "createdBy", item.createdBy.c_str());
            cJSON_AddItemToArray(list, node);
        }
        cJSON_AddItemToObject(root, "versions", list);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    // ---- 下载指定版本（带 Range）----
    if(path == "/api/files/versions/download") {
        if(msg.method != METHOD::GET) {
            SendError(response, 405, "method not allowed");
            return;
        }
        ShareDef share;
        std::string fsPath;
        if(!ResolveSharePath(user, shareName, relPath, false, share, fsPath, response, kAclDownload))
            return;
        std::string rootKey;
        std::string owner;
        if(!MapShareToFsRoot(user, shareName, rootKey, owner)) {
            SendError(response, 403, "read-only share");
            return;
        }
        const std::string versionText = QueryValue(query, "version");
        const int64_t version = std::strtoll(versionText.c_str(), nullptr, 10);
        if(version <= 0) {
            SendError(response, 400, "version required");
            return;
        }
        fs::path versionPath;
        FsVersion info;
        std::string error;
        if(!m_fs->FindVersionFile(rootKey, owner, relPath, version, versionPath, info,
                                  error)) {
            SendError(response, 404, error.empty() ? "version not found" : error.c_str());
            return;
        }
        const fs::path rel(relPath);
        std::string name = rel.filename().string();
        const std::string ext = rel.extension().string();
        const std::string stem = ext.empty()
                                     ? name
                                     : name.substr(0, name.size() - ext.size());
        const std::string outName =
            stem + " (v" + std::to_string(version) + ")" + ext;
        ServeFileWithRange(msg, response, versionPath.string(), MimeType(versionPath.string()),
                           "attachment; filename=\"" + name + "\"; filename*=UTF-8''"
                           + UrlEncode(outName),
                           EffectiveDownloadLimit(user.name));
        return;
    }

    // ---- 恢复指定版本 ----
    if(path == "/api/files/versions/restore") {
        if(msg.method != METHOD::POST) {
            SendError(response, 405, "method not allowed");
            return;
        }
        ShareDef share;
        std::string fsPath;
        if(!ResolveSharePath(user, shareName, relPath, true, share, fsPath, response, kAclDelete))
            return;
        std::string rootKey;
        std::string owner;
        if(!MapShareToFsRoot(user, shareName, rootKey, owner)) {
            SendError(response, 403, "read-only share");
            return;
        }
        int64_t version = 0;
        if(!msg.content.empty())
            version = static_cast<int64_t>(JsonUint(msg.content, "version"));
        if(version <= 0)
            version = std::strtoll(UrlDecode(QueryValue(query, "version")).c_str(), nullptr, 10);
        if(version <= 0) {
            SendError(response, 400, "version required");
            return;
        }
        FsEntry entry;
        std::string error;
        if(!m_fs->RestoreVersion(rootKey, owner, relPath, version, &entry, error)) {
            AuditAdmin("files.version.restore", shareName + ":" + relPath, false, error);
            SendError(response, FsErrorStatus(error), error.empty() ? "restore failed"
                                                                     : error.c_str());
            return;
        }
        AuditAdmin("files.version.restore",
                   shareName + ":" + relPath + " v" + std::to_string(version), true,
                   "恢复为版本 " + std::to_string(version));
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddNumberToObject(root, "version", static_cast<double>(entry.version));
        cJSON_AddNumberToObject(root, "size", static_cast<double>(entry.size));
        cJSON_AddStringToObject(root, "hash", entry.contentHash.c_str());
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    SendError(response, 404, "not found");
}

void CApiServer::HandleFilesSearch(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                                   uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    User user;
    if(m_authRequired && !AuthorizeUserOrDevice(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    if(msg.method != METHOD::GET) {
        SendError(response, 405, "method not allowed");
        return;
    }
    if(m_fs == nullptr) {
        SendError(response, 503, "file service unavailable");
        return;
    }

    const std::string keyword = UrlDecode(QueryValue(query, "q"));
    if(keyword.empty()) {
        SendError(response, 400, "q required");
        return;
    }
    const std::string shareName = UrlDecode(QueryValue(query, "share"));
    const std::string pathPrefix = UrlDecode(QueryValue(query, "path"));
    const std::string type = UrlDecode(QueryValue(query, "type"));
    int limit = std::atoi(QueryValue(query, "limit").c_str());
    int offset = std::atoi(QueryValue(query, "offset").c_str());
    if(limit <= 0)
        limit = 100;
    if(limit > 200)
        limit = 200;
    if(offset < 0)
        offset = 0;

    int kind = 0;
    if(type == "dir")
        kind = static_cast<int>(FsKind::Dir);
    else if(type == "file" || type == "image" || type == "video" || type == "audio"
            || type == "doc" || type == "archive")
        kind = static_cast<int>(FsKind::File);

    // 扩展名子集（仅在 type 为媒体/文档时使用；按小写比较）
    auto extensionOf = [](const std::string& name) {
        const size_t dot = name.find_last_of('.');
        if(dot == std::string::npos || dot + 1 >= name.size())
            return std::string();
        std::string ext = name.substr(dot + 1);
        for(char& c : ext)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return ext;
    };
    auto typeMatches = [&](const FsEntry& entry) {
        if(type.empty() || type == "file" || type == "dir")
            return true;
        if(entry.kind != static_cast<int>(FsKind::File))
            return false;
        const std::string ext = extensionOf(entry.name);
        if(ext.empty())
            return false;
        static const std::set<std::string> images = {"jpg", "jpeg", "png", "gif", "webp",
                                                     "bmp", "tif", "tiff", "heic", "avif",
                                                     "svg"};
        static const std::set<std::string> videos = {"mp4", "mkv", "mov", "avi", "wmv",
                                                     "flv", "webm", "m4v", "ts", "mpg",
                                                     "mpeg", "rmvb", "3gp"};
        static const std::set<std::string> audios = {"mp3", "flac", "wav", "aac", "ogg",
                                                     "m4a", "wma", "ape", "opus"};
        static const std::set<std::string> docs = {"txt", "md", "pdf", "doc", "docx",
                                                   "xls", "xlsx", "ppt", "pptx", "odt",
                                                   "ods", "odp", "rtf", "csv", "epub"};
        static const std::set<std::string> archives = {"zip", "rar", "7z", "tar", "gz",
                                                       "bz2", "xz", "zst", "iso"};
        if(type == "image")
            return images.count(ext) != 0;
        if(type == "video")
            return videos.count(ext) != 0;
        if(type == "audio")
            return audios.count(ext) != 0;
        if(type == "doc")
            return docs.count(ext) != 0;
        if(type == "archive")
            return archives.count(ext) != 0;
        return true;
    };

    // 目标根：指定 share 时只搜它，否则搜本人网盘 + 可读共享
    std::vector<std::pair<std::string, std::string>> roots;
    if(!shareName.empty()) {
        ShareDef share;
        std::string fsPath;
        if(!ResolveSharePath(user, shareName, "", false, share, fsPath, response))
            return;
        std::string rootKey;
        std::string owner;
        if(!MapShareToFsRoot(user, shareName, rootKey, owner)) {
            SendError(response, 403, "read-only share");
            return;
        }
        roots.emplace_back(rootKey, owner);
    } else {
        if(!user.name.empty())
            roots.emplace_back("@private", user.name);
        for(const auto& share : ListShares()) {
            if(share.name.empty() || !ShareAllows(user, share, "webdav"))
                continue;
            roots.emplace_back("share:" + share.name, "");
        }
    }

    struct Hit {
        FsEntry entry;
        std::string rootKey;
    };
    std::vector<Hit> hits;
    int64_t total = 0;
    const int perRoot = std::min(200, offset + limit);
    std::string error;
    for(const auto& root : roots) {
        std::vector<FsEntry> found;
        int64_t matched = 0;
        if(!m_fs->Search(root.first, root.second, keyword, pathPrefix, kind, perRoot, 0,
                         found, matched, error))
            continue;                    // 权限不足/根不可用：跳过
        total += matched;
        for(auto& entry : found) {
            if(!typeMatches(entry))
                continue;
            hits.push_back({std::move(entry), root.first});
        }
    }

    std::stable_sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) {
        std::string an = a.entry.name;
        std::string bn = b.entry.name;
        for(char& c : an)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        for(char& c : bn)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if(an != bn)
            return an < bn;
        if(a.rootKey != b.rootKey)
            return a.rootKey < b.rootKey;
        return a.entry.relPath < b.entry.relPath;
    });

    auto displayShare = [](const std::string& rootKey) -> std::string {
        if(rootKey == "@private")
            return "@private";
        if(rootKey.rfind("share:", 0) == 0)
            return rootKey.substr(6);
        return rootKey;
    };

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "query", keyword.c_str());
    cJSON_AddNumberToObject(root, "total", static_cast<double>(total));
    cJSON_AddNumberToObject(root, "offset", offset);
    cJSON_AddNumberToObject(root, "limit", limit);
    cJSON* list = cJSON_CreateArray();
    size_t skipped = 0;
    int emitted = 0;
    for(const auto& hit : hits) {
        if(skipped < static_cast<size_t>(offset)) {
            ++skipped;
            continue;
        }
        if(emitted >= limit)
            break;
        cJSON* node = cJSON_CreateObject();
        cJSON_AddStringToObject(node, "name", hit.entry.name.c_str());
        cJSON_AddStringToObject(node, "path", hit.entry.relPath.c_str());
        cJSON_AddStringToObject(node, "root", hit.rootKey.c_str());
        cJSON_AddStringToObject(node, "share", displayShare(hit.rootKey).c_str());
        cJSON_AddBoolToObject(node, "isDir",
                              hit.entry.kind == static_cast<int>(FsKind::Dir));
        cJSON_AddNumberToObject(node, "size", static_cast<double>(hit.entry.size));
        cJSON_AddNumberToObject(node, "mtime", static_cast<double>(hit.entry.mtime));
        cJSON_AddItemToArray(list, node);
        ++emitted;
    }
    cJSON_AddItemToObject(root, "entries", list);
    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::HandleFilesUserData(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                                     const std::string& query,
                                     uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    User user;
    if(m_authRequired && !AuthorizeUserOrDevice(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    if(m_fs == nullptr) {
        SendError(response, 503, "file service unavailable");
        return;
    }

    const std::string shareName = UrlDecode(QueryValue(query, "share"));
    const std::string relPath = UrlDecode(QueryValue(query, "path"));

    auto displayShare = [](const std::string& rootKey) -> std::string {
        if(rootKey == "@private")
            return "@private";
        if(rootKey.rfind("share:", 0) == 0)
            return rootKey.substr(6);
        return rootKey;
    };

    // ---- 收藏 / 取消 ----
    if(path == "/api/files/favorite") {
        if(msg.method != METHOD::POST) {
            SendError(response, 405, "method not allowed");
            return;
        }
        std::string rootKey;
        std::string owner;
        if(shareName.rfind("mount:", 0) == 0) {
            // 本地文件夹收藏：不走 WebDAV 共享解析，按挂载 ACL 校验读权限
            const std::string idText = shareName.substr(6);
            if(idText.empty() || idText.find_first_not_of("0123456789") != std::string::npos) {
                SendError(response, 400, "本地文件夹 id 非法");
                return;
            }
            auto* mounts = dynamic_cast<CMountManager*>(m_app->FindModule("mount"));
            if(mounts == nullptr) {
                SendError(response, 503, "mount module not available");
                return;
            }
            const int id = std::atoi(idText.c_str());
            const bool admin = (user.role == "admin");
            if(!mounts->CanAccess(id, user.name, user.role, admin, false)) {
                SendError(response, 403, "forbidden");
                return;
            }
            rootKey = "mount:" + std::to_string(id);
        } else {
            ShareDef share;
            std::string fsPath;
            if(!ResolveSharePath(user, shareName, relPath, false, share, fsPath, response))
                return;
            if(!MapShareToFsRoot(user, shareName, rootKey, owner)) {
                SendError(response, 403, "read-only share");
                return;
            }
        }
        bool favorite = true;
        std::vector<std::string> tags;
        if(!msg.content.empty()) {
            cJSON* body = cJSON_Parse(msg.content.c_str());
            if(body != nullptr) {
                const cJSON* item = cJSON_GetObjectItem(body, "favorite");
                if(item != nullptr)
                    favorite = cJSON_IsBool(item) ? cJSON_IsTrue(item)
                                                   : item->valuedouble != 0;
                const cJSON* tagsArr = cJSON_GetObjectItem(body, "tags");
                if(cJSON_IsArray(tagsArr)) {
                    const int count = cJSON_GetArraySize(tagsArr);
                    for(int i = 0; i < count && static_cast<int>(tags.size()) < 32; ++i) {
                        const cJSON* t = cJSON_GetArrayItem(tagsArr, i);
                        if(cJSON_IsString(t) && t->valuestring[0] != '\0'
                           && std::string(t->valuestring).find(',') == std::string::npos)
                            tags.push_back(t->valuestring);
                    }
                }
                cJSON_Delete(body);
            }
        }
        // 收藏条目必须仍存在且可读
        FsEntry statEntry;
        std::string statError;
        if(!m_fs->Stat(rootKey, owner, relPath, statEntry, statError)) {
            SendError(response, 404, statError.empty() ? "not found" : statError.c_str());
            return;
        }
        const std::string key = CMetadataStore::FavoriteKey("file", rootKey, owner, relPath, "");
        if(favorite) {
            if(!m_store.SetFavorite(user.name, "file", key, rootKey, owner, relPath, "", tags)) {
                SendError(response, 500, "收藏失败");
                return;
            }
        } else if(!m_store.RemoveFavorite(user.name, "file", key)) {
            SendError(response, 500, "取消收藏失败");
            return;
        }
        AuditAdmin(favorite ? "files.favorite" : "files.unfavorite", shareName + ":" + relPath, true,
                   favorite ? "收藏（" + std::to_string(tags.size()) + " 个标签）" : "取消收藏");
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddBoolToObject(root, "favorite", favorite);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    // ---- 收藏列表（统一收藏；tag=标签名 / "-" 仅默认；条目按当前状态解析） ----
    if(path == "/api/files/favorites") {
        if(msg.method != METHOD::GET) {
            SendError(response, 405, "method not allowed");
            return;
        }
        const std::string tag = UrlDecode(QueryValue(query, "tag"));
        const auto items = m_store.ListFavorites(user.name, "file", tag, 200);
        cJSON* root = cJSON_CreateObject();
        cJSON* list = cJSON_CreateArray();
        for(const auto& item : items) {
            const bool readable = !m_fsPolicy
                || m_fsPolicy->CanRead(item.root, item.owner, item.relPath);
            if(!readable)
                continue;                       // 权限已收回的收藏不再展示
            FsEntry entry;
            std::string statError;
            const bool found = m_fs->Stat(item.root, item.owner, item.relPath, entry, statError);
            const std::string name = CFsPath::NameOf(item.relPath);
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "root", item.root.c_str());
            cJSON_AddStringToObject(node, "path", item.relPath.c_str());
            cJSON_AddStringToObject(node, "name", found ? entry.name.c_str() : name.c_str());
            cJSON_AddBoolToObject(node, "isDir", found && entry.kind == static_cast<int>(FsKind::Dir));
            cJSON_AddNumberToObject(node, "size", found ? static_cast<double>(entry.size) : 0);
            cJSON_AddNumberToObject(node, "mtime", found ? static_cast<double>(entry.mtime) : 0);
            cJSON_AddNumberToObject(node, "at", static_cast<double>(item.createdAt));
            cJSON* tags = cJSON_CreateArray();
            for(const auto& t : item.tags)
                cJSON_AddItemToArray(tags, cJSON_CreateString(t.c_str()));
            cJSON_AddItemToObject(node, "tags", tags);
            cJSON_AddBoolToObject(node, "exists", found);
            cJSON_AddItemToArray(list, node);
        }
        cJSON_AddItemToObject(root, "entries", list);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    // ---- 单条目详情 ----
    if(path == "/api/files/entry") {
        if(msg.method != METHOD::GET) {
            SendError(response, 405, "method not allowed");
            return;
        }
        ShareDef share;
        std::string fsPath;
        if(!ResolveSharePath(user, shareName, relPath, false, share, fsPath, response))
            return;
        std::string rootKey;
        std::string owner;
        if(!MapShareToFsRoot(user, shareName, rootKey, owner)) {
            SendError(response, 403, "read-only share");
            return;
        }
        FsEntry entry;
        std::string error;
        if(!m_fs->Stat(rootKey, owner, relPath, entry, error)) {
            SendError(response, FsErrorStatus(error), error.empty() ? "not found"
                                                                    : error.c_str());
            return;
        }
        std::vector<FsVersion> versions;
        m_fs->ListVersions(rootKey, owner, relPath, versions, error);
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "name", entry.name.c_str());
        cJSON_AddStringToObject(root, "path", entry.relPath.c_str());
        cJSON_AddStringToObject(root, "root", rootKey.c_str());
        cJSON_AddStringToObject(root, "share", displayShare(rootKey).c_str());
        cJSON_AddStringToObject(root, "owner", entry.owner.c_str());
        cJSON_AddBoolToObject(root, "isDir",
                              entry.kind == static_cast<int>(FsKind::Dir));
        cJSON_AddNumberToObject(root, "size", static_cast<double>(entry.size));
        cJSON_AddNumberToObject(root, "mtime", static_cast<double>(entry.mtime));
        cJSON_AddNumberToObject(root, "version", static_cast<double>(entry.version));
        cJSON_AddStringToObject(root, "hash", entry.contentHash.c_str());
        cJSON_AddBoolToObject(root, "favorite",
                              m_store.IsFavorite(user.name, "file",
                                 CMetadataStore::FavoriteKey("file", rootKey, owner,
                                                             relPath, "")));
        cJSON_AddNumberToObject(root, "versionCount",
                                static_cast<double>(versions.size()));
        cJSON_AddNumberToObject(root, "id", static_cast<double>(entry.id));
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    // ---- 活动 ----
    if(path == "/api/files/activity") {
        if(msg.method != METHOD::GET) {
            SendError(response, 405, "method not allowed");
            return;
        }
        ShareDef share;
        std::string fsPath;
        if(!ResolveSharePath(user, shareName, relPath, false, share, fsPath, response))
            return;
        std::string rootKey;
        std::string owner;
        if(!MapShareToFsRoot(user, shareName, rootKey, owner)) {
            SendError(response, 403, "read-only share");
            return;
        }
        const int limit = std::atoi(QueryValue(query, "limit").c_str());
        std::vector<FsChange> changes;
        std::string error;
        if(!m_fs->Activity(rootKey, owner, relPath, limit, changes, error)) {
            SendError(response, FsErrorStatus(error), error.empty() ? "activity failed"
                                                                     : error.c_str());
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
            cJSON_AddStringToObject(node, "source", item.source.c_str());
            cJSON_AddNumberToObject(node, "version", static_cast<double>(item.version));
            cJSON_AddNumberToObject(node, "size", static_cast<double>(item.size));
            cJSON_AddNumberToObject(node, "ts", static_cast<double>(item.ts));
            cJSON_AddStringToObject(node, "deviceId", item.deviceId.c_str());
            cJSON_AddItemToArray(list, node);
        }
        cJSON_AddItemToObject(root, "changes", list);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    // ---- 统计 ----
    if(path == "/api/files/stats") {
        if(msg.method != METHOD::GET) {
            SendError(response, 405, "method not allowed");
            return;
        }
        ShareDef share;
        std::string fsPath;
        if(!ResolveSharePath(user, shareName, relPath, false, share, fsPath, response))
            return;
        std::string rootKey;
        std::string owner;
        if(!MapShareToFsRoot(user, shareName, rootKey, owner)) {
            SendError(response, 403, "read-only share");
            return;
        }
        int64_t files = 0;
        int64_t dirs = 0;
        int64_t bytes = 0;
        if(!m_fs->Stats(rootKey, owner, files, dirs, bytes)) {
            SendError(response, 500, "stats failed");
            return;
        }
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "share", shareName.c_str());
        cJSON_AddNumberToObject(root, "files", static_cast<double>(files));
        cJSON_AddNumberToObject(root, "dirs", static_cast<double>(dirs));
        cJSON_AddNumberToObject(root, "bytes", static_cast<double>(bytes));
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    SendError(response, 404, "not found");
}

/** GET /api/fs/browse?path= —— 服务器目录浏览（管理员；前端路径选择弹窗用）。
 *  只列子目录，不暴露文件；path 为空 = 起始视图：
 *  Windows = 「此电脑」（盘符列表，需 WINDOWS_IMPL），Linux/其它 = 用户 home。 */
void CApiServer::HandleFsBrowse(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                                uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    User user;
    if(m_authRequired && !Authorize(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    if(msg.method != METHOD::GET) {
        SendError(response, 405, "method not allowed");
        return;
    }
    if(user.role != "admin") {
        SendError(response, 403, "admin only");
        return;
    }

#if defined(WINDOWS_IMPL)
    const bool kWindows = true;
#else
    const bool kWindows = false;
#endif
    std::string home;
    if(const char* h = std::getenv("HOME"); h != nullptr && *h != '\0')
        home = h;
#if defined(WINDOWS_IMPL)
    if(home.empty()) {
        if(const char* up = std::getenv("USERPROFILE"); up != nullptr && *up != '\0')
            home = up;
    }
#endif

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "platform", kWindows ? "windows" : "linux");
    cJSON_AddStringToObject(root, "home", home.c_str());

    std::string raw = UrlDecode(QueryValue(query, "path"));
    if(!kWindows && raw.empty())
        raw = home;                     // Linux：从 home 开始
    // Windows：空路径 = 「此电脑」视图，列盘符
    if(kWindows && raw.empty()) {
        cJSON_AddStringToObject(root, "path", "");
        cJSON_AddStringToObject(root, "name", "此电脑");
        cJSON_AddStringToObject(root, "parent", "");
        cJSON* drives = cJSON_CreateArray();
#if defined(WINDOWS_IMPL)
        char buf[1024];
        if(GetLogicalDriveStringsA(sizeof(buf) - 1, buf) > 0) {
            for(const char* p = buf; *p != '\0'; p += std::strlen(p) + 1) {
                const std::string drive = p;         // 形如 "C:\"
                const UINT type = GetDriveTypeA(drive.c_str());
                if(type == DRIVE_UNKNOWN || type == DRIVE_NO_ROOT_DIR)
                    continue;
                cJSON* node = cJSON_CreateObject();
                cJSON_AddStringToObject(node, "path", drive.c_str());
                std::string label = type == DRIVE_REMOVABLE ? "可移动磁盘 ("
                                    : type == DRIVE_CDROM ? "光驱 (" : "本地磁盘 (";
                label += drive.substr(0, drive.size() - (drive.back() == '\\'?1:0)) + ")";
                cJSON_AddStringToObject(node, "name", label.c_str());
                cJSON_AddItemToArray(drives, node);
            }
        }
#endif
        cJSON_AddItemToObject(root, "drives", drives);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    std::error_code ec;
    const fs::path cur = fs::weakly_canonical(fs::path(raw), ec);
    const std::string curStr = ec
        ? fs::absolute(fs::path(raw)).lexically_normal().string()
        : cur.string();
    if(!fs::is_directory(cur, ec)) {
        SendError(response, 404, "目录不存在");
        cJSON_Delete(root);
        return;
    }
    cJSON_AddStringToObject(root, "path", curStr.c_str());
    std::string name = cur.filename().string();
    if(name.empty())
        name = curStr;                  // 根目录（"/" 或 "C:\"）没有文件名段
    cJSON_AddStringToObject(root, "name", name.c_str());
    // 上级目录；已在根（parent == cur）时留空，前端据此隐藏「上级」
    const fs::path parent = cur.parent_path();
    std::string parentStr;
    if(!parent.empty() && parent != cur)
        parentStr = parent.string();
    cJSON_AddStringToObject(root, "parent", parentStr.c_str());

    // 只收集子目录（跳过无权限项），大小写不敏感排序；上限 500 防止巨型目录拖垮页面
    std::vector<std::pair<std::string, std::string>> found;   // (原始名, 小写名)
    int entries = 0;
    bool truncated = false;
    fs::directory_iterator it(cur, fs::directory_options::skip_permission_denied, ec);
    if(!ec) {
        for(fs::directory_iterator end; it != end && entries < 5000; it.increment(ec)) {
            if(ec)
                break;
            std::error_code dec;
            if(!it->is_directory(dec) || dec)
                continue;
            const std::string n = it->path().filename().string();
            if(n.empty() || n == "." || n == "..")
                continue;
            entries++;
            if(found.size() >= 500) {
                truncated = true;
                continue;
            }
            std::string lower = n;
            for(char& c : lower)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            found.emplace_back(n, lower);
        }
    }
    std::sort(found.begin(), found.end(),
              [](const auto& a, const auto& b) { return a.second < b.second; });
    cJSON* dirs = cJSON_CreateArray();
    for(const auto& [n, lower] : found) {
        (void)lower;
        cJSON_AddItemToArray(dirs, cJSON_CreateString(n.c_str()));
    }
    cJSON_AddItemToObject(root, "dirs", dirs);
    cJSON_AddBoolToObject(root, "truncated", truncated);
    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::HandleFsReindex(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                                 uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    User user;
    if(m_authRequired && !Authorize(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    if(msg.method != METHOD::POST) {
        SendError(response, 405, "method not allowed");
        return;
    }
    if(user.role != "admin") {
        SendError(response, 403, "admin only");
        return;
    }
    if(m_fs == nullptr) {
        SendError(response, 503, "file service unavailable");
        return;
    }
    const std::string shareName = UrlDecode(QueryValue(query, "share"));
    ShareDef share;
    std::string fsPath;
    if(!ResolveSharePath(user, shareName, "", false, share, fsPath, response))
        return;
    std::string rootKey;
    std::string owner;
    if(!MapShareToFsRoot(user, shareName, rootKey, owner)) {
        SendError(response, 400, "read-only share");
        return;
    }

    std::string error;
    std::string rootAbs;
    if(!m_fs->ResolveRoot(rootKey, owner, rootAbs, error)) {
        SendError(response, 400, error.c_str());
        return;
    }
    int64_t indexed = 0;
    std::error_code ec;
    int64_t touched = 0;
    for(const auto& entry : fs::directory_iterator(
            rootAbs, fs::directory_options::skip_permission_denied, ec)) {
        if(ec)
            break;
        const std::string name = entry.path().filename().string();
        if(name == CShareTrash::TrashDirName() || IsInternalVPath(name))
            continue;
        int64_t count = 0;
        if(!m_fs->IndexTree(rootKey, owner, name, &count, error, true))
            LINAS_WARN("重建索引跳过 %s：%s", name.c_str(), error.c_str());
        indexed += count;
        ++touched;
    }
    AuditAdmin("fs.reindex", shareName, true,
               std::to_string(touched) + " 个顶层项 / " + std::to_string(indexed) + " 条");
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "share", shareName.c_str());
    cJSON_AddNumberToObject(root, "indexed", static_cast<double>(indexed));
    cJSON_AddNumberToObject(root, "roots", static_cast<double>(touched));
    SendJson(response, root);
    cJSON_Delete(root);
}

} // namespace linas

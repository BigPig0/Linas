#include "api_server.h"
#include "api_server_util.h"

#include "api_server.h"
#include "module_registry.h"
#include <cctype>
#include <cstdlib>
#include <map>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <chrono>
#include "application.h"
#include "auth_manager.h"
#include <cmath>
#include <algorithm>
#include "config.h"
#include "settings_store.h"
#include "config_writer.h"
#include "fs_policy.h"
#include "fs_service.h"
#include "schema.h"
#include "rdesk_server.h"
#include "share_access.h"
#include "sync_service.h"
#include "trash.h"
#include "share_config.h"
#include "priv_client.h"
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

void CApiServer::AuditAdmin(const std::string& action, const std::string& target, bool ok,
                            const std::string& detail) {
    if(auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth")))
        auth->Audit(m_currentUser, action, target, ok, detail, m_clientIp);
}

void CApiServer::ScheduleShareServiceSync(const std::vector<std::string>& services,
                                          bool restartAfterSync) {
    auto* share = dynamic_cast<CShareManager*>(m_app->FindModule("share"));
    if(share == nullptr) {
        LINAS_WARN("共享服务同步失败：share 模块未加载");
        return;
    }
    auto* priv = dynamic_cast<CPrivClient*>(m_app->FindModule("priv"));
    if(priv == nullptr || !priv->Enabled()) {
        LINAS_WARN("共享服务同步失败：权限服务未启用（无法控制 systemd）");
        return;
    }
    for(const auto& service : services) {
        const bool desired = share->ServiceDesired(service);
        if(!desired) {
            priv->Service(service, "disable",
                [service](bool ok, const std::string& error, const std::string& data) {
                    if(ok)
                        LINAS_INFO("共享服务 %s 已禁用并停止：%.*s", service.c_str(),
                                   static_cast<int>(data.size()), data.data());
                    else
                        LINAS_WARN("共享服务 %s 禁用失败：%s", service.c_str(), error.c_str());
                });
            continue;
        }

        // disabled 的 unit 不受 try-restart 影响：先 enable --now，配置变更时再 restart。
        priv->Service(service, "enable",
            [priv, share, service, restartAfterSync](bool ok, const std::string& error,
                                                     const std::string& data) {
                if(!ok) {
                    LINAS_WARN("共享服务 %s enable 失败：%s", service.c_str(), error.c_str());
                    return;
                }
                LINAS_INFO("共享服务 %s enable 已执行：%.*s", service.c_str(),
                           static_cast<int>(data.size()), data.data());
                if(restartAfterSync) {
                    priv->Service(service, "restart",
                        [service](bool restartOk, const std::string& restartError,
                                  const std::string& restartData) {
                            if(restartOk)
                                LINAS_INFO("共享服务 %s 重启完成：%.*s", service.c_str(),
                                           static_cast<int>(restartData.size()),
                                           restartData.data());
                            else
                                LINAS_WARN("共享服务 %s 重启失败：%s", service.c_str(),
                                           restartError.c_str());
                        });
                } else {
                    share->NotifyServiceRestart(service, nullptr);
                }
            });
    }
}
bool CApiServer::Authorize(uvNetPlus::Http::CHttpMsg& msg, const std::string& query, User& out) {
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        // 未注册认证模块时不做限制（便于单独运行 webapi），视为管理员
        out.role = "admin";
        return true;
    }

    std::string token = ExtractToken(msg, query);
    m_currentToken = token;
    if(!token.empty() && auth->Validate(token, out))
        return true;
    // 媒体票据：短时凭据，仅允许 GET（用于缩略图/播放/下载等 URL 场景，
    // 避免把长期令牌放进 URL —— URL 会进访问日志、Referer 与浏览器历史）
    const std::string ticket = QueryValue(query, "ticket");
    if(!ticket.empty() && msg.method == uvNetPlus::Http::METHOD::GET
       && AuthorizeTicket(ticket, out))
        return true;
    return false;
}

bool CApiServer::AuthorizeUserOrDevice(uvNetPlus::Http::CHttpMsg& msg,
                                       const std::string& query, User& out,
                                       SyncDevice* deviceOut) {
    if(Authorize(msg, query, out))
        return true;
    if(m_sync == nullptr)
        return false;
    SyncDevice device;
    std::string error;
    if(!m_sync->VerifyDeviceToken(ExtractToken(msg, query), device, error))
        return false;
    if(deviceOut != nullptr)
        *deviceOut = device;
    out = User();
    out.name = device.user;
    out.role = "user";
    out.device = device.name;
    if(auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"))) {
        User stored;
        if(auth->GetUser(device.user, stored))
            out = stored;
        else
            out.name = device.user;
    }
    return true;
}

bool CApiServer::AuthorizeTicket(const std::string& ticket, User& out) {
    auto it = m_tickets.find(ticket);
    if(it == m_tickets.end())
        return false;
    if(it->second.expiresAt <= static_cast<int64_t>(std::time(nullptr))) {
        m_tickets.erase(it);                 // 过期即清理
        return false;
    }
    out.name = it->second.user;
    out.role = it->second.role;
    out.scope = "ticket";                   // 票据：仅 GET（HasAccess 按方法拦截写操作）
    return true;
}

bool CApiServer::SyncWriteGate(const SyncDevice& device, const std::string& rootKey,
                               const std::string& relPath,
                               uvNetPlus::Http::CHttpResponse& response) {
    // 会话登录（无设备令牌）不受同步方向约束
    if(device.id <= 0 || m_sync == nullptr)
        return true;
    std::vector<SyncFolder> folders;
    std::string error;
    m_sync->ListFolders(device.user, device.id, folders, error);
    for(const auto& folder : folders) {
        if(folder.direction != "down" && folder.canWrite)
            continue;                          // 可写配对不拦
        if(folder.root != rootKey)
            continue;
        // @private 每用户一个命名空间：只匹配本人拥有的配对
        if(folder.root == "@private" && folder.owner != device.user)
            continue;
        // 目标路径须位于配对范围内（配对根 = relPath 本身或其前缀）
        const bool inside = folder.relPath.empty() || relPath == folder.relPath
                            || relPath.rfind(folder.relPath + "/", 0) == 0;
        if(!inside)
            continue;
        SendError(response, 403, "sync folder is receive-only");
        return false;
    }
    return true;
}

void CApiServer::Broadcast(const std::string& topic, const std::string& payload) {
    LINAS_DEBUG("广播事件 %s -> %zu 客户端", topic.c_str(), m_wsClients.size());
    if(m_wsClients.empty())
        return;
    std::string message = "{\"topic\":\"" + topic + "\",\"data\":"
        + (payload.empty() ? "{}" : payload) + "}";

    std::vector<uvNetPlus::WebSocket::CWebSocket*> clients = m_wsClients;
    for(auto* ws : clients) {
        if(ws != nullptr && ws->isConnected)
            ws->SendText(message);
    }
}

void CApiServer::CountRequest(const std::string& method, const std::string& path, int status,
                               int64_t durationMs) {
    if(path == "/metrics")
        return;                              // 抓取本身不计入
    const std::string key = method + "|" + path + "|" + std::to_string(status);
    m_reqCounts[key]++;
    // 耗时直方图（桶：5/10/25/50/100/250/500/1000/2500/5000 ms）
    static const int64_t kBuckets[] = {5, 10, 25, 50, 100, 250, 500, 1000, 2500, 5000};
    const std::string durKey = method + "|" + path;
    auto& buckets = m_reqDurations[durKey];
    if(buckets.empty())
        buckets.assign(sizeof(kBuckets) / sizeof(kBuckets[0]) + 1, 0);   // 末位为 +Inf/总和
    size_t idx = 0;
    while(idx < sizeof(kBuckets) / sizeof(kBuckets[0]) && durationMs > kBuckets[idx])
        ++idx;
    buckets[idx]++;
    buckets.back() += static_cast<uint64_t>(durationMs);   // 末位累加总耗时
}

namespace {
/** 把 API 路径映射到功能 ACL；混合内容（影视/音乐列表）返回空由处理器逐项判定。 */
std::string FeatureForRequest(const std::string& path, const std::string& query) {
    if(path.rfind("/api/media", 0) == 0)
        return "media";
    if(path.rfind("/api/files", 0) == 0 || path.rfind("/api/trash", 0) == 0)
        return "files";
    if(path.rfind("/api/downloads", 0) == 0)
        return "download";
    if(path.rfind("/api/shares", 0) == 0)
        return "shares";
    if(path.rfind("/api/backup", 0) == 0)
        return "backup";
    if(path == "/api/videos/albums")
        return "music";
    if(path == "/api/videos") {
        const std::string kind = QueryValue(query, "kind");
        if(kind == "audio")
            return "music";
        if(!kind.empty())
            return "video";
    }
    if(path.rfind("/api/videos/series", 0) == 0)
        return "video";
    return std::string();
}
} // namespace

void CApiServer::Handle(uvNetPlus::Http::CHttpMsg& msg,
                        uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;

    std::string path = msg.path;
    std::string query;
    size_t qpos = path.find('?');
    if(qpos != std::string::npos) {
        query = path.substr(qpos + 1);
        path = path.substr(0, qpos);
    }

    // ---- 嵌入式 WebDAV（Basic 认证，路径前缀 /dav 或 /webdav）----
    if(IsDavPath(path)) {
        HandleDav(msg, response);
        return;
    }

    // ---- 公开接口 ----
    if(path == "/api/health") {
        auto uptime = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - m_started).count();
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "app", m_app->Name().c_str());
        cJSON_AddStringToObject(root, "version", Version());
        cJSON_AddNumberToObject(root, "uptime", static_cast<double>(uptime));

        cJSON* modules = cJSON_CreateArray();
        for(const auto& name : m_app->ModuleNames())
            cJSON_AddItemToArray(modules, cJSON_CreateString(name.c_str()));
        cJSON_AddItemToObject(root, "modules", modules);
        cJSON_AddNumberToObject(root, "media", static_cast<double>(m_store.CountMedia()));

        HealthSummary(root);                 // status + 组件摘要（磁盘/备份/SMART）

        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    // ---- 首次启动引导（公开；仅在没有任何用户时可用）----
    if(path == "/api/login/2fa") {
        HandleLogin2FA(msg, response);
        return;
    }
    if(path == "/api/bootstrap") {
        HandleBootstrap(msg, response);
        return;
    }
    if(path == "/api/login") {
        m_clientIp = ClientIpOf(msg);
        HandleLogin(msg, response);
        return;
    }
    if(path == "/api/logout") {
        HandleLogout(msg, query, response);
        return;
    }
    if(path == "/api/refresh") {
        HandleRefresh(msg, query, response);
        return;
    }

    // ---- Prometheus 指标（/metrics；凭据 = 会话令牌或 [Web] metricsToken）----
    if(path == "/metrics") {
        const std::string token = ExtractToken(msg, query);
        bool allowed = false;
        if(!m_metricsToken.empty() && token == m_metricsToken) {
            allowed = true;
        } else if(m_app != nullptr) {
            if(auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"))) {
                User user;
                allowed = auth->Validate(token, user) && user.role == "admin";
            }
        }
        if(!allowed && m_authRequired) {
            SendError(response, 401, "unauthorized");
            return;
        }
        HandleMetrics(response);
        return;
    }

    // ---- 公开挂载分享链接：/s/m/<token> ----
    if(path.rfind("/s/m/", 0) == 0) {
        HandleMountPublicLink(msg, response);
        return;
    }

    // ---- 公开分享链接（无需登录）：/s/<token>[/download] ----
    if(path.rfind("/s/", 0) == 0) {
        HandlePublicLink(msg, response);
        return;
    }

    // ---- 静态前端资源（公开；页面本身再调用受保护的 API）----
    if(path.compare(0, 4, "/api") != 0) {
        ServeStatic(path, msg, response);
        return;
    }

    // ---- 同步 API（设备令牌鉴权；/api/sync/v1）----
    if(path.rfind("/api/sync/v1", 0) == 0) {
        HandleSync(msg, path, query, response);
        return;
    }

    // ---- 索引重建（管理员；后台任务会阻塞，限制为手动触发）----
    if(path == "/api/fs/reindex") {
        HandleFsReindex(msg, query, response);
        return;
    }

    // ---- 服务器路径浏览（管理员；前端路径选择弹窗用）----
    if(path == "/api/fs/browse") {
        HandleFsBrowse(msg, query, response);
        return;
    }

    // ---- 鉴权 + 授权中间件 ----
    // 同步设备令牌只放行文件/回收站接口（同步 API 已在上方单独处理）
    const bool deviceCapable = path.rfind("/api/files", 0) == 0
                               || path.rfind("/api/trash", 0) == 0;
    User user;
    if(m_authRequired) {
        const bool authorized = deviceCapable ? AuthorizeUserOrDevice(msg, query, user)
                                              : Authorize(msg, query, user);
        if(!authorized) {
            SendError(response, 401, "unauthorized");
            return;
        }
        if(!HasAccess(user, path, msg.method)) {
            AuditAdmin("access", path, false, "权限不足（" + user.name + "）");
            SendError(response, 403, "forbidden");
            return;
        }
    }
    m_currentUser = user.name.empty() ? "guest" : user.name;
    m_currentRole = user.role;
    m_clientIp = ClientIpOf(msg);
    m_currentAdmin = (user.role == "admin");
    CFsUserScope fsScope(user);           // 文件服务根策略的请求级用户上下文
    m_currentLibs = m_store.LibsForUser(m_currentUser, m_currentAdmin);
    if(!m_currentAdmin) {
        auto* authMod = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
        const std::string feature = FeatureForRequest(path, query);
        if(authMod != nullptr && !feature.empty()
           && !authMod->FeatureAllowed(feature, m_currentUser, m_currentRole)) {
            SendError(response, 403, "无权访问该功能");
            return;
        }
    }

    // ---- 远程桌面（RustDesk）设备列表 + 客户端配置提示 ----
    if(path == "/api/rdesk/peers") {
        HandleRdeskPeers(response);
        return;
    }
    // 当前用户的官方地址簿（客户端同步到 rdesk_ab，管理页「地址簿」标签）
    if(path == "/api/rdesk/addressbook") {
        HandleRdeskAddressBook(response);
        return;
    }
    // 免密凭据（登录用户私有：网页端自动保存/取用设备密码 hash）
    if(path == "/api/rdesk/credentials") {
        HandleRdeskCredentials(msg, response);
        return;
    }
    // 设备归属绑定（仅管理员）
    if(path == "/api/rdesk/owner" && msg.method == METHOD::POST) {
        HandleRdeskOwner(msg, response);
        return;
    }
    // 设备别名编辑（地址簿等价能力：owner 本人或管理员）
    if(path == "/api/rdesk/alias" && msg.method == METHOD::POST) {
        HandleRdeskAlias(msg, response);
        return;
    }
    // 卡片菜单「删除」：注册表设备移除（发现/可访问的设备标签，owner 本人或管理员）
    if(path == "/api/rdesk/peers/delete" && msg.method == METHOD::POST) {
        HandleRdeskPeersDelete(msg, response);
        return;
    }
    // 卡片菜单「删除」：当前用户地址簿移除设备（地址簿标签）
    if(path == "/api/rdesk/addressbook/delete" && msg.method == METHOD::POST) {
        HandleRdeskAddressBookDelete(msg, response);
        return;
    }
    // 服务设置（端口）与服务器密钥重生成
    if(path == "/api/rdesk/config") {
        HandleRdeskConfig(msg, response);
        return;
    }
    if(path == "/api/rdesk/regen-key" && msg.method == METHOD::POST) {
        HandleRdeskRegenKey(msg, response);
        return;
    }

    // ---- RAID 阵列（只读状态）----
    if(path == "/api/storage/raid" && msg.method == METHOD::GET) {
        auto* storage = dynamic_cast<CStorageManager*>(m_app->FindModule("storage"));
        if(storage == nullptr) {
            SendError(response, 503, "storage module not available");
            return;
        }
        std::string error;
        const auto arrays = storage->ListRaid(error);
        cJSON* root = cJSON_CreateObject();
        cJSON_AddNumberToObject(root, "count", static_cast<double>(arrays.size()));
        if(!error.empty())
            cJSON_AddStringToObject(root, "note", error.c_str());
        cJSON* list = cJSON_CreateArray();
        for(const auto& array : arrays) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "name", array.name.c_str());
            cJSON_AddStringToObject(node, "level", array.level.c_str());
            cJSON_AddStringToObject(node, "status", array.status.c_str());
            cJSON_AddNumberToObject(node, "totalDevices", array.totalDevices);
            cJSON_AddNumberToObject(node, "activeDevices", array.activeDevices);
            if(!array.detail.empty())
                cJSON_AddStringToObject(node, "detail", array.detail.c_str());
            cJSON_AddItemToArray(list, node);
        }
        cJSON_AddItemToObject(root, "arrays", list);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    // ---- 存储健康（SMART / 健康汇总）----
    if(path.rfind("/api/storage/", 0) == 0) {
        HandleStorage(msg, path, query, response);
        return;
    }

    // ---- 远程存储挂载（OpenList 式；浏览/文件操作 + 管理员管理）----
    if(path.rfind("/api/mounts", 0) == 0) {
        HandleMounts(msg, path, query, response);
        return;
    }

    // ---- 用户管理（仅管理员）----
    if(path.rfind("/api/users", 0) == 0) {
        HandleUsers(msg, path, query, response);
        return;
    }

    // ---- 组 / 功能与资源权限（仅管理员）----
    if(path.rfind("/api/groups", 0) == 0) {
        HandleGroups(msg, path, query, response);
        return;
    }
    if(path.rfind("/api/permissions", 0) == 0
       || path.rfind("/api/acl", 0) == 0) {
        HandlePermissions(msg, path, query, response);
        return;
    }

    // ---- 文件上传完成（请求体已流式写入临时文件）----
    if(msg.bodyStreamed) {
        auto it = m_uploads.find(&msg);
        if(it != m_uploads.end()) {
            auto state = it->second;
            m_uploads.erase(it);
            state->out->close();
            if(state->kind == UploadState::Kind::Chunk) {
                HandleChunkUploadComplete(*state, response);
                return;
            }
            std::error_code ec;
            if(state->failed || !state->out->good()) {
                fs::remove(state->tmpPath, ec);
                AuditAdmin("files.upload", state->share + ":" + state->relPath, false,
                           "写入失败");
                SendError(response, 500, "write failed");
                return;
            }
            std::string commitError;
            if(m_fs == nullptr
               || !m_fs->CommitFile(state->rootKey, state->owner, state->relPath,
                                    state->tmpPath, "", nullptr, commitError)) {
                fs::remove(state->tmpPath, ec);
                AuditAdmin("files.upload", state->share + ":" + state->relPath, false,
                           commitError.empty() ? "落位失败" : commitError);
                SendError(response, 500, "write failed");
                return;
            }
            AuditAdmin("files.upload", state->share + ":" + state->relPath, true,
                       std::to_string(state->written) + " 字节");
            cJSON* root = cJSON_CreateObject();
            cJSON_AddBoolToObject(root, "ok", true);
            cJSON_AddNumberToObject(root, "size", static_cast<double>(state->written));
            SendJson(response, root, 201);
            cJSON_Delete(root);
            return;
        }
        // 其它流式请求（挂载上传等）继续由各自处理器完成
    }

    // ---- 分块上传：init / complete / cancel ----
    if(path.rfind("/api/files/upload/", 0) == 0) {
        HandleUploadSession(msg, path, query, response);
        return;
    }

    // ---- 媒体库：手动触发扫描（前端走 WebSocket；脚本/e2e 用这里）----
    if(path == "/api/media/scan") {
        if(msg.method != METHOD::POST) {
            SendError(response, 405, "method not allowed");
            return;
        }
        auto* media = dynamic_cast<CMediaLibrary*>(m_app->FindModule("media"));
        if(media == nullptr) {
            SendError(response, 503, "media module not available");
            return;
        }
        media->ScanNow();
        SendOk(response, 202, "started");
        return;
    }

    // ---- 外部图库（列表/新建/删除/授权）----
    if(path.rfind("/api/media/libs", 0) == 0) {
        HandleMediaLibs(msg, path, query, response);
        return;
    }

    // ---- 影视库（电影/剧集/进度）----
    if(path.rfind("/api/videos", 0) == 0) {
        HandleVideos(msg, path, query, response);
        return;
    }

    // ---- AI 识别结果（外部 AI 通过 API 回写）----
    if(path.rfind("/api/ai/", 0) == 0) {
        HandleAi(msg, path, query, response);
        return;
    }
    // ---- 人物（改名/合并）----
    if(path.rfind("/api/media/people", 0) == 0) {
        HandlePeople(msg, path, query, response);
        return;
    }

    // ---- 媒体转封装（POST）----
    if(path == "/api/media/remux") {
        HandleRemux(msg, query, response);
        return;
    }

    // ---- 重复文件检测（GET 状态 / POST 扫描与删除）----
    if(path.rfind("/api/media/dedup", 0) == 0) {
        HandleDedup(msg, path, query, response);
        return;
    }

    // ---- 统一收藏：媒体收藏列表 / 标签清单（GET，登录用户）----
    if(path == "/api/media/favorites" && msg.method == METHOD::GET) {
        User favUser;
        if(m_authRequired && !AuthorizeUserOrDevice(msg, query, favUser)) {
            SendError(response, 401, "unauthorized");
            return;
        }
        const std::string tag = UrlDecode(QueryValue(query, "tag"));
        const auto items = m_store.ListFavorites(favUser.name, "media", tag, 500);
        cJSON* root = cJSON_CreateObject();
        cJSON* list = cJSON_CreateArray();
        for(const auto& item : items) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "path", item.mediaPath.c_str());
            cJSON_AddStringToObject(node, "name", item.name.c_str());
            cJSON_AddStringToObject(node, "format", item.format.c_str());
            cJSON_AddNumberToObject(node, "size", static_cast<double>(item.size));
            cJSON_AddNumberToObject(node, "mtime", static_cast<double>(item.mtime));
            cJSON_AddNumberToObject(node, "taken", static_cast<double>(item.taken));
            if(!item.thumb.empty())
                cJSON_AddStringToObject(node, "thumb", item.thumb.c_str());
            cJSON_AddNumberToObject(node, "at", static_cast<double>(item.createdAt));
            cJSON* tags = cJSON_CreateArray();
            for(const auto& t : item.tags)
                cJSON_AddItemToArray(tags, cJSON_CreateString(t.c_str()));
            cJSON_AddItemToObject(node, "tags", tags);
            cJSON_AddItemToArray(list, node);
        }
        cJSON_AddItemToObject(root, "entries", list);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    if(path == "/api/favorites/tags" && msg.method == METHOD::GET) {
        User favUser;
        if(m_authRequired && !AuthorizeUserOrDevice(msg, query, favUser)) {
            SendError(response, 401, "unauthorized");
            return;
        }
        const std::string kind = UrlDecode(QueryValue(query, "kind"));
        cJSON* root = cJSON_CreateArray();
        for(const auto& kv : m_store.FavoriteTags(favUser.name, kind)) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "tag", kv.first.c_str());
            cJSON_AddNumberToObject(item, "count", static_cast<double>(kv.second));
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path.rfind("/api/media/favorite", 0) == 0 || path == "/api/media/batch") {
        HandleMediaMeta(msg, path, query, response);
        return;
    }

    // ---- 分享链接（GET/POST/DELETE，登录用户）----
    if(path.rfind("/api/share-links", 0) == 0) {
        HandleShareLinks(msg, query, response);
        return;
    }

    // ---- 认证增强：会话 / API Token / 2FA ----
    if(path == "/api/sessions") {
        HandleSessions(msg, query, response);
        return;
    }
    if(path == "/api/ticket") {
        // 签发短时票据：前端用于媒体 URL（缩略图/播放/下载），避免长期令牌进 URL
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
        const int ttl = std::max(60, std::min(3600, QueryInt(query, "ttl", 1800)));
        const int64_t expiresAt = static_cast<int64_t>(std::time(nullptr)) + ttl;
        // 清理过期票据
        const int64_t now = static_cast<int64_t>(std::time(nullptr));
        for(auto it = m_tickets.begin(); it != m_tickets.end();) {
            if(it->second.expiresAt <= now)
                it = m_tickets.erase(it);
            else
                ++it;
        }
        const std::string ticket = CryptoRandomHex(16);
        m_tickets[ticket] = MediaTicket{user.name, user.role, expiresAt};
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "ticket", ticket.c_str());
        cJSON_AddNumberToObject(root, "expiresAt", static_cast<double>(expiresAt));
        cJSON_AddNumberToObject(root, "ttl", ttl);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/api-tokens") {
        HandleApiTokens(msg, query, response);
        return;
    }
    if(path.rfind("/api/2fa/", 0) == 0) {
        HandleTwoFactor(msg, path, response);
        return;
    }

    // ---- 备份浏览/下载/恢复 ----
    if(path == "/api/backup/browse") {
        HandleBackupBrowse(query, response);
        return;
    }
    if(path == "/api/backup/download") {
        HandleBackupDownload(msg, query, response);
        return;
    }
    if(path == "/api/backup/restore") {
        HandleBackupRestore(msg, query, response);
        return;
    }

    // ---- 回收站（GET/POST，按共享权限）----
    if(path.rfind("/api/trash", 0) == 0) {
        HandleTrash(msg, path, query, response);
        return;
    }

    // ---- 当前用户的界面偏好（主题/强调色/聚合分组顺序，跟随账号）----
    if(path == "/api/profile/preferences") {
        auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
        if(auth == nullptr) {
            SendError(response, 503, "auth module not available");
            return;
        }
        if(msg.method == METHOD::GET) {
            const auto prefs = auth->UserPrefs(m_currentUser);
            const auto valueOf = [&prefs](const char* key) {
                const auto it = prefs.find(key);
                return it == prefs.end() ? std::string() : it->second;
            };
            cJSON* root = cJSON_CreateObject();
            cJSON_AddStringToObject(root, "theme", valueOf("theme").c_str());
            cJSON_AddStringToObject(root, "accent", valueOf("accent").c_str());
            cJSON* groups = cJSON_Parse(valueOf("mountGroups").c_str());
            if(!cJSON_IsArray(groups)) {
                cJSON_Delete(groups);
                groups = cJSON_CreateArray();
            }
            cJSON_AddItemToObject(root, "mountGroups", groups);
            cJSON_AddBoolToObject(root, "configured", !prefs.empty());
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        if(msg.method == METHOD::PUT || msg.method == METHOD::POST) {
            cJSON* body = cJSON_Parse(msg.content.c_str());
            if(body == nullptr) {
                SendError(response, 400, "请求体不是合法 JSON");
                return;
            }
            const auto validToken = [](const std::string& value, size_t maxLen) {
                if(value.size() > maxLen)
                    return false;
                for(char c : value) {
                    if(!(std::isalnum(static_cast<unsigned char>(c)) || c == '-'
                         || c == '_'))
                        return false;
                }
                return true;
            };
            std::map<std::string, std::string> prefs;
            bool invalid = false;

            cJSON* theme = cJSON_GetObjectItemCaseSensitive(body, "theme");
            if(theme != nullptr) {
                if(!cJSON_IsString(theme) || !validToken(theme->valuestring, 32))
                    invalid = true;
                else
                    prefs["theme"] = theme->valuestring;
            }
            cJSON* accent = cJSON_GetObjectItemCaseSensitive(body, "accent");
            if(accent != nullptr) {
                if(!cJSON_IsString(accent)) {
                    invalid = true;
                } else {
                    const std::string value = accent->valuestring;
                    bool ok = value.empty();
                    if(!ok && value.size() == 7 && value[0] == '#') {
                        ok = true;
                        for(size_t i = 1; i < value.size(); ++i) {
                            if(!std::isxdigit(static_cast<unsigned char>(value[i])))
                                ok = false;
                        }
                    }
                    if(!ok)
                        invalid = true;
                    else
                        prefs["accent"] = value;
                }
            }
            cJSON* groups = cJSON_GetObjectItemCaseSensitive(body, "mountGroups");
            if(groups != nullptr) {
                if(!cJSON_IsArray(groups)) {
                    invalid = true;
                } else {
                    int count = 0;
                    cJSON* item = nullptr;
                    cJSON_ArrayForEach(item, groups) {
                        if(!cJSON_IsString(item) || !validToken(item->valuestring, 32)
                           || ++count > 64) {
                            invalid = true;
                            break;
                        }
                    }
                    if(!invalid) {
                        char* printed = cJSON_PrintUnformatted(groups);
                        if(printed == nullptr) {
                            invalid = true;
                        } else {
                            prefs["mountGroups"] = printed;
                            cJSON_free(printed);
                        }
                    }
                }
            }
            cJSON_Delete(body);

            if(invalid) {
                SendError(response, 400, "偏好格式错误");
                return;
            }
            if(prefs.empty()) {
                SendError(response, 400, "没有可保存的偏好");
                return;
            }
            std::string error;
            if(!auth->SetUserPrefs(m_currentUser, prefs, error)) {
                SendError(response, 400, error.empty() ? "保存失败" : error.c_str());
                return;
            }
            SendOk(response, 200, "updated");
            return;
        }
        SendError(response, 405, "method not allowed");
        return;
    }

    // ---- 个人资料 / 自助改密（任意登录用户）----
    if(path == "/api/profile" || path == "/api/password") {
        auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
        if(auth == nullptr) {
            SendError(response, 503, "auth module not available");
            return;
        }
        if(path == "/api/profile" && msg.method == METHOD::GET) {
            cJSON* root = cJSON_CreateObject();
            cJSON_AddStringToObject(root, "username", m_currentUser.c_str());
            cJSON_AddStringToObject(root, "role", user.role.c_str());
            cJSON_AddNumberToObject(root, "sessionTtl", m_sessionTtl);
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        if(path == "/api/password" && msg.method == METHOD::POST) {
            const std::string oldPassword = JsonString(msg.content, "oldPassword");
            const std::string newPassword = JsonString(msg.content, "newPassword");
            if(newPassword.empty()) {
                SendError(response, 400, "缺少新口令");
                return;
            }
            if(!auth->Verify(m_currentUser, oldPassword)) {
                AuditAdmin("user.password", m_currentUser, false, "原口令错误");
                SendError(response, 400, "原口令错误");
                return;
            }
            std::string error;
            if(!auth->SetPassword(m_currentUser, newPassword, error)) {
                AuditAdmin("user.password", m_currentUser, false,
                           error.empty() ? "修改失败" : error);
                SendError(response, 400, error.empty() ? "修改失败" : error.c_str());
                return;
            }
            // 改密后吊销该用户的其它会话（当前会话保留）
            const int revoked = auth->RevokeUserSessions(m_currentUser, m_currentToken);
            AuditAdmin("user.password", m_currentUser, true,
                       "自助修改（吊销其它会话 " + std::to_string(revoked) + " 个）");
            SendOk(response, 200, "password changed");
            return;
        }
        SendError(response, 405, "method not allowed");
        return;
    }

    // ---- 文件管理器（GET/DELETE/POST，按共享权限）----
    if(path.rfind("/api/files", 0) == 0) {
        if(path.rfind("/api/files/versions", 0) == 0) {
            HandleFilesVersions(msg, path, query, response);
            return;
        }
        if(path == "/api/files/search") {
            HandleFilesSearch(msg, query, response);
            return;
        }
        if(path == "/api/files/favorite" || path == "/api/files/favorites"
           || path == "/api/files/entry"
           || path == "/api/files/activity" || path == "/api/files/stats") {
            HandleFilesUserData(msg, path, query, response);
            return;
        }
        if(path == "/api/files/download") {
            HandleFileDownload(msg, query, response);
            return;
        }
        if(path == "/api/files/roots") {
            cJSON* root = cJSON_CreateArray();
            auto addCapabilities = [](cJSON* item, bool netdisk, bool writable) {
                cJSON* caps = cJSON_CreateObject();
                cJSON_AddBoolToObject(caps, "versions", netdisk);
                cJSON_AddBoolToObject(caps, "trash", netdisk);
                cJSON_AddBoolToObject(caps, "favorites", netdisk);
                cJSON_AddBoolToObject(caps, "index", netdisk);
                cJSON_AddBoolToObject(caps, "quota", netdisk);
                cJSON_AddBoolToObject(caps, "shareLink", true);
                cJSON_AddBoolToObject(caps, "offlineDownload", writable);
                cJSON_AddItemToObject(item, "capabilities", caps);
            };
            if(!user.name.empty()) {
                // 网盘：<网盘根>/.users/<用户名>（只有本人的空间）
                cJSON* item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "key", "@private");
                cJSON_AddStringToObject(item, "label", "我的网盘");
                cJSON_AddStringToObject(item, "kind", "private");
                const bool writable = true;      // 网盘恒可写
                cJSON_AddBoolToObject(item, "writable", writable);
                addCapabilities(item, true, writable);
                cJSON_AddItemToArray(root, item);
            }
            // 本地文件夹（管理员登记的本地目录，按用户授权过滤）
            if(auto* mounts = dynamic_cast<CMountManager*>(m_app->FindModule("mount"))) {
                const bool admin = (user.role == "admin");
                for(const auto& mount : mounts->ListMounts()) {
                    if(!mount.enabled || mount.driver != "local")
                        continue;
                    if(!mounts->CanAccess(mount.id, user.name, user.role, admin, false))
                        continue;
                    const bool writable =
                        !mount.readOnly
                        && mounts->CanAccess(mount.id, user.name, user.role, admin, true);
                    cJSON* item = cJSON_CreateObject();
                    const std::string key = "mount:" + std::to_string(mount.id);
                    cJSON_AddStringToObject(item, "key", key.c_str());
                    cJSON_AddStringToObject(item, "label", mount.name.c_str());
                    cJSON_AddStringToObject(item, "kind", "mount");
                    cJSON_AddNumberToObject(item, "mountId", mount.id);
                    cJSON_AddBoolToObject(item, "writable", writable);
                    cJSON_AddBoolToObject(item, "readOnly", mount.readOnly);
                    if(admin) {
                        std::string localRoot;
                        std::string error;
                        if(mounts->LocalRootPath(mount.id, localRoot, error))
                            cJSON_AddStringToObject(item, "path", localRoot.c_str());
                    }
                    addCapabilities(item, false, writable);
                    cJSON_AddItemToArray(root, item);
                }
            }
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        if(path == "/api/files/zip") {
            HandleFilesZip(msg, query, response);
            return;
        }
        HandleFiles(msg, path, query, response);
        return;
    }

    // ---- 离线下载（BT / HTTP）----
    if(path.rfind("/api/downloads", 0) == 0) {
        HandleDownloads(msg, path, query, response);
        return;
    }

    // ---- 运行时设置（GET/POST，仅管理员）----
    if(path == "/api/settings") {
        HandleSettings(msg, query, response);
        return;
    }

    // ---- 需重启项的优雅重启（POST，仅管理员）----
    if(path == "/api/settings/restart" && msg.method == METHOD::POST) {
        HandleRestart(msg, response);
        return;
    }

    // ---- 数据库诊断/维护（GET/POST，仅管理员）----
    if(path == "/api/system/db" || path == "/api/system/db/maintain") {
        HandleSystemDb(msg, query, response);
        return;
    }

    // ---- 审计导出/清理（GET/POST，仅管理员；须在 405 守卫之前）----
    if(path == "/api/audit/export" && msg.method == METHOD::GET) {
        HandleAuditExport(query, response);
        return;
    }
    if(path == "/api/audit/prune" && msg.method == METHOD::POST) {
        HandleAuditPrune(response);
        return;
    }

    // ---- 备份任务（支持 GET/POST/DELETE，仅管理员）----
    if(path.rfind("/api/backup", 0) == 0) {
        HandleBackup(msg, path, query, response);
        return;
    }

    // 新建共享时文件夹选择器的默认起点：优先 [Share] defaultRoot，
    // 否则用网盘根的上一级（数据目录），避免落到程序工作目录 ./share。
    if(path == "/api/shares/defaults" && msg.method == METHOD::GET) {
        std::string root = CConfig::Get("Share", "defaultRoot", "");
        if(root.empty()) {
            const std::string filesRoot = CConfig::Get("Files", "root", "./files");
            if(!filesRoot.empty() && filesRoot.front() == '/')
                root = fs::path(filesRoot).parent_path().string();
        }
        if(root.empty())
            root = "./share";
        cJSON* obj = cJSON_CreateObject();
        cJSON_AddStringToObject(obj, "root", root.c_str());
        SendJson(response, obj);
        cJSON_Delete(obj);
        return;
    }

    // ---- 共享（GET 列表 + 增删改：写回 linas.conf 并热重载，仅管理员）----
    if(path.rfind("/api/shares", 0) == 0) {
        if(msg.method == METHOD::GET) {
            HandleShares(response);
            return;
        }
        if(m_share == nullptr) {
            SendError(response, 503, "share module not available");
            return;
        }
        auto parseDef = [&msg]() {
            ShareDef def;
            def.id = static_cast<int>(JsonUint(msg.content, "id"));
            def.name = JsonString(msg.content, "name");
            def.path = JsonString(msg.content, "path");
            def.protocol = JsonString(msg.content, "protocol");
            for(char& c : def.protocol)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            def.readUsers = JsonStringList(msg.content, "readUsers");
            def.writeUsers = JsonStringList(msg.content, "writeUsers");
            def.readGroups = JsonStringList(msg.content, "readGroups");
            def.writeGroups = JsonStringList(msg.content, "writeGroups");
            def.smbEncrypt = JsonBool(msg.content, "smbEncrypt");
            def.guestOk = JsonBool(msg.content, "guestOk");
            def.guestWrite = JsonBool(msg.content, "guestWrite");
            return def;
        };
        const bool createDir = JsonBool(msg.content, "createDir");

        if(path == "/api/shares" && msg.method == METHOD::POST) {
            ShareDef def = parseDef();
            std::string error;
            if(!m_share->AddShare(def, createDir, error)) {
                SendError(response, 400, error.c_str());
                return;
            }
            AuditAdmin("share.create", def.name, true, def.path);
            ScheduleShareServiceSync({def.protocol});
            cJSON* root = cJSON_CreateObject();
            cJSON_AddBoolToObject(root, "ok", true);
            cJSON_AddNumberToObject(root, "id", def.id);
            SendJson(response, root, 201);
            cJSON_Delete(root);
            return;
        }
        if(path == "/api/shares/update" && msg.method == METHOD::POST) {
            ShareDef def = parseDef();
            std::string oldName;
            std::string oldProtocol;
            if(def.id <= 0) {
                // 兼容旧前端：按 oldName/name 找 id
                std::string legacyName = JsonString(msg.content, "oldName");
                if(legacyName.empty())
                    legacyName = def.name;
                if(auto* old = m_share->FindShare(legacyName))
                    def.id = old->id;
            }
            if(def.id > 0) {
                if(auto* old = m_share->FindShare(def.id)) {
                    oldName = old->name;
                    oldProtocol = old->protocol;
                    // 编辑表单未提交访客字段：保留原值
                    if(msg.content.find("\"guestOk\"") == std::string::npos)
                        def.guestOk = old->guestOk;
                    if(msg.content.find("\"guestWrite\"") == std::string::npos)
                        def.guestWrite = old->guestWrite;
                }
            }
            std::string error;
            if(!m_share->UpdateShare(def, createDir, error)) {
                SendError(response, 400, error.c_str());
                return;
            }
            if(!oldName.empty() && oldName != def.name)
                m_links.UpdateShareName(def.id, def.name);
            AuditAdmin("share.update", def.name, true, def.path);
            if(oldProtocol.empty() || oldProtocol == def.protocol)
                ScheduleShareServiceSync({def.protocol});
            else
                ScheduleShareServiceSync({oldProtocol, def.protocol});
            SendOk(response, 200, "updated");
            return;
        }
        if(path == "/api/shares" && msg.method == METHOD::DEL) {
            int id = QueryInt(query, "id", 0);
            if(id <= 0) {
                const std::string name = UrlDecode(QueryValue(query, "name"));
                if(auto* share = m_share->FindShare(name))
                    id = share->id;
            }
            std::string error;
            std::string oldProtocol;
            if(auto* old = m_share->FindShare(id))
                oldProtocol = old->protocol;
            if(id <= 0 || !m_share->RemoveShare(id, error)) {
                SendError(response, 404, error.empty() ? "共享不存在" : error.c_str());
                return;
            }
            AuditAdmin("share.remove", std::to_string(id), true, "仅移除定义，目录保留");
            if(!oldProtocol.empty())
                ScheduleShareServiceSync({oldProtocol});
            SendOk(response, 200, "removed");
            return;
        }
        SendError(response, 404, "not found");
        return;
    }

    if(msg.method != METHOD::GET) {
        SendError(response, 405, "method not allowed");
        return;
    }

    // ---- 受保护接口 ----
    if(path == "/api/media/file") {
        ServeMediaFile(msg, query, response);
        return;
    }
    if(path == "/api/media/thumb") {
        ServeThumb(query, response);
        return;
    }
    if(path == "/api/media/preview") {
        ServePreview(query, response);
        return;
    }
    if(path == "/api/media/preview-meta") {
        ServePreviewMeta(query, response);
        return;
    }

    if(path == "/api/disks") {
        cJSON* root = cJSON_CreateArray();
        auto* disks = dynamic_cast<CStorageManager*>(m_app->FindModule("storage"));
        if(disks != nullptr) {
            for(const auto& disk : disks->Disks()) {
                cJSON* item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "name", disk.name.c_str());
                cJSON_AddStringToObject(item, "mountPoint", disk.mountPoint.c_str());
                cJSON_AddStringToObject(item, "fsType", disk.fsType.c_str());
                cJSON_AddNumberToObject(item, "total", static_cast<double>(disk.totalBytes));
                cJSON_AddNumberToObject(item, "free", static_cast<double>(disk.freeBytes));
                cJSON_AddBoolToObject(item, "removable", disk.removable);
                cJSON_AddItemToArray(root, item);
            }
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/audit") {
        HandleAudit(query, response);
        return;
    }

    if(path == "/api/audit/stats") {
        HandleAuditStats(query, response);
        return;
    }

    if(path == "/api/notify/history" && msg.method == METHOD::GET) {
        // 通知历史（长期存储；默认保留 30 天）
        const int limit = std::max(1, std::min(500, QueryInt(query, "limit", 100)));
        const int offset = std::max(0, QueryInt(query, "offset", 0));
        cJSON* root = cJSON_CreateArray();
        for(const auto& e : CNotifier::Instance().History(limit, offset)) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddNumberToObject(item, "id", static_cast<double>(e.id));
            cJSON_AddNumberToObject(item, "ts", static_cast<double>(e.ts));
            cJSON_AddStringToObject(item, "level", e.level.c_str());
            cJSON_AddStringToObject(item, "title", e.title.c_str());
            cJSON_AddStringToObject(item, "body", e.body.c_str());
            cJSON_AddBoolToObject(item, "ok", e.ok);
            cJSON_AddStringToObject(item, "error", e.error.c_str());
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/metrics/export" && msg.method == METHOD::GET) {
        // 指标样本导出（CSV）：ts,media_files,media_bytes,disk_used,disk_total
        const int64_t fromTs = static_cast<int64_t>(QueryInt(query, "from", 0));
        const int64_t toTs = static_cast<int64_t>(QueryInt(query, "to", 0));
        const int limit = std::max(1, std::min(100000, QueryInt(query, "limit", 10000)));
        std::string csv = "ts,media_files,media_bytes,disk_used,disk_total\n";
        for(const auto& s : m_store.RawMetricSamples(fromTs, toTs, limit)) {
            csv += std::to_string(s.ts) + "," + std::to_string(s.mediaFiles) + ","
                 + std::to_string(s.mediaBytes) + "," + std::to_string(s.diskUsed) + ","
                 + std::to_string(s.diskTotal) + "\n";
        }
        response.SetHeader("Content-Type", "text/csv; charset=utf-8");
        response.SetHeader("Content-Disposition",
                           "attachment; filename=linas-metrics.csv");
        response.End(csv);
        return;
    }

    if(path == "/api/metrics/history") {
        HandleMetricHistory(query, response);
        return;
    }

    if(path == "/api/system") {
        HandleSystem(response);
        return;
    }

    if(path == "/api/logs") {
        HandleLogs(query, response);
        return;
    }

    if(path == "/api/media/config") {
        const std::string scanDir = CConfig::Get("Media", "scanDir", "./photos");
        const std::string inboxDir = CConfig::Get("Media", "inboxDir", "./inbox");
        std::string inboxShare;
        if(!inboxDir.empty()) {
            std::error_code ec;
            const std::string inboxAbs = fs::weakly_canonical(fs::path(inboxDir), ec).string();
            for(const auto& share : ListShares()) {
                const std::string shareAbs = fs::weakly_canonical(fs::path(share.path), ec)
                                                 .string();
                if(!ec && shareAbs == inboxAbs) {
                    inboxShare = share.name;
                    break;
                }
            }
        }
        cJSON* root = cJSON_CreateObject();
        // 服务器绝对路径只对管理员可见（普通用户只需知道收件箱共享名）
        if(user.role == "admin") {
            cJSON_AddStringToObject(root, "scanDir", scanDir.c_str());
            cJSON_AddStringToObject(root, "inboxDir", inboxDir.c_str());
        }
        cJSON_AddStringToObject(root, "inboxShare", inboxShare.c_str());
        cJSON_AddBoolToObject(root, "autoOrganize", !inboxDir.empty());
        if(user.role == "admin")
            cJSON_AddStringToObject(root, "filesRoot",
                                    CConfig::Get("Files", "root", "./files").c_str());
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/media/albums") {
        // 相册分组：by=date|day|place|type|format|person|object|scene|label
        std::string by = QueryValue(query, "by");
        if(by.empty())
            by = "date";
        const int limit = QueryInt(query, "limit", 200);
        const int minItems = QueryInt(query, "minItems", 1);

        // AI 相册：数据来自外部 AI 回写的标注/人物
        if(by == "person" || by == "object" || by == "scene" || by == "label") {
            const std::string kind = (by == "label") ? "object" : by;
            cJSON* root = cJSON_CreateArray();
            int emitted = 0;
            for(const auto& album : m_store.ListAiAlbums(kind)) {
                if(album.count < minItems || emitted >= limit)
                    continue;
                cJSON* item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "key", album.key.c_str());
                cJSON_AddStringToObject(item, "label", album.label.c_str());
                cJSON_AddNumberToObject(item, "count", static_cast<double>(album.count));
                cJSON_AddNumberToObject(item, "from", 0);
                cJSON_AddNumberToObject(item, "to", 0);
                if(!album.cover.empty())
                    cJSON_AddStringToObject(item, "cover", album.cover.c_str());
                if(!album.coverThumb.empty())
                    cJSON_AddStringToObject(item, "coverThumb", album.coverThumb.c_str());
                cJSON_AddItemToArray(root, item);
                emitted++;
            }
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }

        cJSON* root = cJSON_CreateArray();
        // 显式 ?lib=<id> 时按该图库过滤（含 0 = 网盘相册）；否则管理员看全部、
        // 普通用户看自己有权限的图库
        const std::string albumLibStr = QueryValue(query, "lib");
        std::vector<int64_t> albumLibs;
        if(!albumLibStr.empty())
            albumLibs.push_back(std::strtoll(albumLibStr.c_str(), nullptr, 10));
        else
            albumLibs = m_currentAdmin ? std::vector<int64_t>() : m_currentLibs;
        if(by == "place" && m_geo.Loaded()) {
            // 按城市分组：每个 ~1km 网格 → GPS 反查最近地点名（城市），同名合并。
            // 地点表未覆盖的网格保持原样（key=坐标，回退为按位置浏览）。
            struct CityAlbum {
                std::string key;
                std::string label;
                long long   count = 0;
                int64_t     from = 0;
                int64_t     to = 0;
                std::string cover;
                std::string coverThumb;
                std::string coverPick;   // 选封面用的排序键（取最大相册）
            };
            std::map<std::string, CityAlbum> cities;
            std::vector<cJSON*> others;      // 地点表未覆盖：保持网格相册
            const auto raw = m_store.ListAlbums("place", 500, 1, albumLibs);
            for(const auto& album : raw) {
                const size_t comma = album.key.find(',');
                const double lat = comma == std::string::npos
                                       ? 0.0 : std::strtod(album.key.c_str(), nullptr);
                const double lon = comma == std::string::npos
                                       ? 0.0 : std::strtod(album.key.c_str() + comma + 1, nullptr);
                const std::string name = comma == std::string::npos
                                             ? std::string()
                                             : m_geo.Nearest(lat, lon, m_geoRadiusKm);
                if(comma == std::string::npos || name.empty()) {
                    cJSON* item = cJSON_CreateObject();
                    cJSON_AddStringToObject(item, "key", album.key.c_str());
                    const std::string label = album.label.empty() ? album.key : album.label;
                    cJSON_AddStringToObject(item, "label", label.c_str());
                    cJSON_AddNumberToObject(item, "count", static_cast<double>(album.count));
                    cJSON_AddNumberToObject(item, "from", static_cast<double>(album.from));
                    cJSON_AddNumberToObject(item, "to", static_cast<double>(album.to));
                    if(!album.cover.empty())
                        cJSON_AddStringToObject(item, "cover", album.cover.c_str());
                    if(!album.coverThumb.empty())
                        cJSON_AddStringToObject(item, "coverThumb", album.coverThumb.c_str());
                    others.push_back(item);
                    continue;
                }
                CityAlbum& city = cities[name];
                if(city.key.empty()) {
                    city.key = name;
                    city.label = name;
                }
                city.count += album.count;
                if(city.from == 0 || (album.from > 0 && album.from < city.from))
                    city.from = album.from;
                if(album.to > city.to)
                    city.to = album.to;
                // 封面取子相册条数最多的那个（通常最具代表性）
                const std::string pickKey = std::to_string(album.count) + "|" + album.key;
                if(city.coverPick.empty() || pickKey > city.coverPick) {
                    city.coverPick = pickKey;
                    city.cover = album.cover;
                    city.coverThumb = album.coverThumb;
                }
            }
            std::vector<CityAlbum> merged;
            merged.reserve(cities.size());
            for(auto& kv : cities)
                merged.push_back(std::move(kv.second));
            std::sort(merged.begin(), merged.end(), [](const CityAlbum& a, const CityAlbum& b) {
                return a.count != b.count ? a.count > b.count : a.key < b.key;
            });
            for(const auto& city : merged) {
                cJSON* item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "key", city.key.c_str());
                cJSON_AddStringToObject(item, "label", city.label.c_str());
                cJSON_AddNumberToObject(item, "count", static_cast<double>(city.count));
                cJSON_AddNumberToObject(item, "from", static_cast<double>(city.from));
                cJSON_AddNumberToObject(item, "to", static_cast<double>(city.to));
                if(!city.cover.empty())
                    cJSON_AddStringToObject(item, "cover", city.cover.c_str());
                if(!city.coverThumb.empty())
                    cJSON_AddStringToObject(item, "coverThumb", city.coverThumb.c_str());
                cJSON_AddItemToArray(root, item);
            }
            for(cJSON* item : others)
                cJSON_AddItemToArray(root, item);
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        for(const auto& album : m_store.ListAlbums(by, limit, minItems, albumLibs)) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "key", album.key.c_str());
            cJSON_AddStringToObject(item, "label", album.label.c_str());
            cJSON_AddNumberToObject(item, "count", static_cast<double>(album.count));
            cJSON_AddNumberToObject(item, "from", static_cast<double>(album.from));
            cJSON_AddNumberToObject(item, "to", static_cast<double>(album.to));
            if(!album.cover.empty())
                cJSON_AddStringToObject(item, "cover", album.cover.c_str());
            if(!album.coverThumb.empty())
                cJSON_AddStringToObject(item, "coverThumb", album.coverThumb.c_str());
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/media") {
        int limit = QueryInt(query, "limit", 100);
        if(limit <= 0 || limit > 500)
            limit = 100;
        int offset = QueryInt(query, "offset", 0);
        if(offset < 0)
            offset = 0;

        // 过滤查询（相册点开后按同一组键过滤）
        CMetadataStore::Query filter;
        filter.nameLike = QueryValue(query, "q");
        filter.format = QueryValue(query, "format");
        // 图库过滤：默认 = 我可访问的全部；?lib=<id> = 只看该库（需有权限）
        // 管理员能看全部图库 → 不加 lib_id 过滤（否则 lib_id IN (...) 会让排序退化成
        // 「扫索引 + 临时 B 树排序」，大库下每次翻页都要全量排序）。
        filter.libs = m_currentAdmin ? std::vector<int64_t>() : m_currentLibs;
        filter.user = m_currentUser;              // 收藏/标签按用户隔离
        const std::string onlyLib = QueryValue(query, "lib");
        if(!onlyLib.empty()) {
            const int64_t libId = std::strtoll(onlyLib.c_str(), nullptr, 10);
            if(!CanAccessLib(libId)) {
                SendError(response, 403, "forbidden");
                return;
            }
            filter.libs.assign(1, libId);
        }
        const std::string kind = QueryValue(query, "kind");
        if(kind == "image")      filter.kind = MediaKindToInt(MediaKind::Image);
        else if(kind == "video") filter.kind = MediaKindToInt(MediaKind::Video);
        else if(kind == "audio") filter.kind = MediaKindToInt(MediaKind::Audio);
        filter.timeFrom = QueryInt(query, "from", 0);
        filter.timeTo   = QueryInt(query, "to", 0);
        const std::string geo = QueryValue(query, "geo");
        if(geo == "1")      filter.hasGeo = 1;
        else if(geo == "0") filter.hasGeo = 0;
        const std::string order = QueryValue(query, "order");
        if(!order.empty())
            filter.orderBy = order;
        filter.dir = UrlDecode(QueryValue(query, "dir"));
        // 人物相册：?person=<id>；AI 标注：?ai=<kind>[:<label>]（label 可省略）
        filter.personId = QueryInt(query, "person", 0);
        const std::string ai = UrlDecode(QueryValue(query, "ai"));
        if(!ai.empty()) {
            const size_t colon = ai.find(':');
            filter.aiKind = colon == std::string::npos ? ai : ai.substr(0, colon);
            if(colon != std::string::npos)
                filter.aiLabel = ai.substr(colon + 1);
        }

        // album=2026-10（月）/ 2026-10-18（日）→ 时间区间
        const std::string album = QueryValue(query, "album");
        if(album.size() == 7) {          // YYYY-MM
            std::tm tm{};
            tm.tm_year = std::atoi(album.substr(0, 4).c_str()) - 1900;
            tm.tm_mon = std::atoi(album.substr(5, 2).c_str()) - 1;
            tm.tm_mday = 1;
            tm.tm_isdst = -1;
            const int64_t from = static_cast<int64_t>(std::mktime(&tm));
            tm.tm_mon += 1;              // 下月 1 日（mktime 归一化）
            filter.timeFrom = from;
            filter.timeTo = static_cast<int64_t>(std::mktime(&tm)) - 1;
        } else if(album.size() == 10) {  // YYYY-MM-DD
            std::tm tm{};
            tm.tm_year = std::atoi(album.substr(0, 4).c_str()) - 1900;
            tm.tm_mon = std::atoi(album.substr(5, 2).c_str()) - 1;
            tm.tm_mday = std::atoi(album.substr(8, 2).c_str());
            tm.tm_isdst = -1;
            filter.timeFrom = static_cast<int64_t>(std::mktime(&tm));
            filter.timeTo = filter.timeFrom + 24 * 3600 - 1;
        }

        // place=31.23,121.47 → ~1km 网格（与 ListAlbums 口径一致）
        const std::string place = QueryValue(query, "place");
        if(!place.empty()) {
            const size_t comma = place.find(',');
            if(comma != std::string::npos) {
                const double lat = std::atof(place.substr(0, comma).c_str());
                const double lon = std::atof(place.substr(comma + 1).c_str());
                filter.hasBox = true;
                filter.latMin = lat - 0.005; filter.latMax = lat + 0.005;
                filter.lonMin = lon - 0.005; filter.lonMax = lon + 0.005;
            }
        }
        // city=城市名 → GPS 反查最近地点，按该城市的全部网格键过滤（需配置地点表）
        const std::string city = UrlDecode(QueryValue(query, "city"));
        if(!city.empty()) {
            if(!m_geo.Loaded()) {
                SendError(response, 503, "未配置地点表（[Media] geoDbPath），无法按城市检索");
                return;
            }
            const auto placeAlbums = m_store.ListAlbums("place", 500, 1, filter.libs);
            for(const auto& pa : placeAlbums) {
                const size_t comma = pa.key.find(',');
                if(comma == std::string::npos)
                    continue;
                const double lat = std::strtod(pa.key.c_str(), nullptr);
                const double lon = std::strtod(pa.key.c_str() + comma + 1, nullptr);
                if(m_geo.Nearest(lat, lon, m_geoRadiusKm) == city)
                    filter.placeKeys.push_back(pa.key);
            }
            if(filter.placeKeys.empty()) {
                // 该城市没有匹配的照片：直接返回空结果
                cJSON* root = cJSON_CreateArray();
                SendJson(response, root);
                cJSON_Delete(root);
                return;
            }
        }

        const long long total = m_store.CountMedia(filter);
        const auto records = m_store.QueryMedia(filter, limit, offset);
        std::vector<std::string> paths;
        paths.reserve(records.size());
        for(const auto& record : records)
            paths.push_back(record.path);
        // 只查当前页的收藏状态/AI 标注（收藏含标签，不再有独立媒体标签）
        const auto favKeys = m_store.FavoriteKeysOf(m_currentUser, "media", paths);
        const auto aiLabels = m_store.AiLabelsFor(paths);

        cJSON* root = cJSON_CreateArray();
        const int previewSize = CConfig::GetInt("Media", "previewSize", 2560);
        for(const auto& record : records) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "path", record.path.c_str());
            cJSON_AddStringToObject(item, "name", record.name.c_str());
            cJSON_AddStringToObject(item, "format", record.format.c_str());
            cJSON_AddStringToObject(item, "kind", MediaKindName(record.kind));
            cJSON_AddNumberToObject(item, "size", static_cast<double>(record.size));
            cJSON_AddNumberToObject(item, "mtime", static_cast<double>(record.mtime));
            cJSON_AddNumberToObject(item, "taken", static_cast<double>(record.taken));
            if(record.width > 0 && record.height > 0) {
                cJSON_AddNumberToObject(item, "width", record.width);
                cJSON_AddNumberToObject(item, "height", record.height);
                // 预览图实际显示尺寸（灯箱首帧按铺满比例缩放用，免去逐张查询尺寸）：
                // GIF/小文件预览直通原图；其余按长边 ≤ previewSize 缩放
                int pw = record.width, ph = record.height;
                const bool passthrough = record.format == "gif" || record.size <= 200 * 1024;
                if(!passthrough && previewSize > 0) {
                    const int longSide = std::max(record.width, record.height);
                    if(longSide > previewSize) {
                        const double sc = static_cast<double>(previewSize) / longSide;
                        pw = std::max(1, static_cast<int>(std::lround(record.width * sc)));
                        ph = std::max(1, static_cast<int>(std::lround(record.height * sc)));
                    }
                }
                cJSON_AddNumberToObject(item, "previewWidth", pw);
                cJSON_AddNumberToObject(item, "previewHeight", ph);
            }
            if(record.durationMs > 0)
                cJSON_AddNumberToObject(item, "duration", static_cast<double>(record.durationMs));
            if(record.latitude != 0 || record.longitude != 0) {
                cJSON_AddNumberToObject(item, "latitude", record.latitude);
                cJSON_AddNumberToObject(item, "longitude", record.longitude);
            }
            if(!record.thumb.empty())
                cJSON_AddStringToObject(item, "thumb", record.thumb.c_str());
            cJSON_AddBoolToObject(item, "favorite", favKeys.count(record.path) != 0);
            auto aiIt = aiLabels.find(record.path);
            if(aiIt != aiLabels.end()) {
                cJSON* arr = cJSON_CreateArray();
                for(const auto& label : aiIt->second)
                    cJSON_AddItemToArray(arr, cJSON_CreateString(label.c_str()));
                cJSON_AddItemToObject(item, "ai", arr);
            }
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root, 200,
                 "X-Total-Count: " + std::to_string(total) + "\r\n");
        cJSON_Delete(root);
        return;
    }

    SendError(response, 404, "not found");
}

void CApiServer::HandleLogin(uvNetPlus::Http::CHttpMsg& msg,
                             uvNetPlus::Http::CHttpResponse& response) {
    if(msg.method != uvNetPlus::Http::METHOD::POST) {
        SendError(response, 405, "method not allowed");
        return;
    }

    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }

    cJSON* body = cJSON_Parse(msg.content.c_str());
    if(body == nullptr) {
        SendError(response, 400, "invalid json");
        return;
    }
    cJSON* userItem = cJSON_GetObjectItemCaseSensitive(body, "username");
    cJSON* pwdItem = cJSON_GetObjectItemCaseSensitive(body, "password");
    std::string username = cJSON_IsString(userItem) ? userItem->valuestring : "";
    std::string password = cJSON_IsString(pwdItem) ? pwdItem->valuestring : "";
    cJSON_Delete(body);

    std::string reason;
    std::string token = auth->Login(username, password, m_sessionTtl, &reason,
                                   ClientIpOf(msg));
    if(token.empty() && reason.rfind("2fa:", 0) == 0) {
        // 已启用 2FA：返回 challenge，客户端再提交一次验证码
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "need2fa", true);
        cJSON_AddStringToObject(root, "challenge", reason.substr(4).c_str());
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    if(token.empty()) {
        // 限速触发时用 429（附带剩余等待秒数说明）
        const int status = reason.find("频繁") != std::string::npos
                               || reason.find("锁定") != std::string::npos ? 429 : 401;
        SendError(response, status, reason.empty() ? "invalid credentials" : reason.c_str());
        return;
    }
    User user;
    auth->GetUser(username, user);

    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "token", token.c_str());
    cJSON_AddNumberToObject(root, "expiresIn", m_sessionTtl);
    cJSON_AddStringToObject(root, "username", username.c_str());
    cJSON_AddStringToObject(root, "role", user.role.c_str());
    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::HandleLogout(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                              uvNetPlus::Http::CHttpResponse& response) {
    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth != nullptr)
        auth->Logout(ExtractToken(msg, query));

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    SendJson(response, root);
    cJSON_Delete(root);
}

void CApiServer::HandleRefresh(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                               uvNetPlus::Http::CHttpResponse& response) {
    if(msg.method != uvNetPlus::Http::METHOD::POST) {
        SendError(response, 405, "method not allowed");
        return;
    }

    auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
    if(auth == nullptr) {
        SendError(response, 503, "auth module not available");
        return;
    }

    int64_t expireAt = auth->Refresh(ExtractToken(msg, query), m_sessionTtl);
    if(expireAt == 0) {
        SendError(response, 401, "invalid token");
        return;
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "expiresIn", m_sessionTtl);
    cJSON_AddNumberToObject(root, "expireAt", static_cast<double>(expireAt));
    SendJson(response, root);
    cJSON_Delete(root);
}

bool CApiServer::HasAccess(const User& user, const std::string& path,
                           uvNetPlus::Http::METHOD method) {
    const bool admin = (user.role == "admin");
    // 会话 / 完整权限 Token 才能做写操作（read/ai/ticket 均只读语义）
    const bool writable = user.scope.empty() || user.scope == "full";
    // AI 专用 Token：只能读媒体（取图/取清单）与读写 AI 结果，别的一律拒绝
    if(user.scope == "ai") {
        if(path.rfind("/api/ai/", 0) == 0)
            return true;
        return method == uvNetPlus::Http::METHOD::GET
               && path.rfind("/api/media", 0) == 0;
    }
    // 只读 API Token：除登录/自助查询外一律只允许 GET
    if(user.scope == "read" && method != uvNetPlus::Http::METHOD::GET)
        return false;
    // 媒体票据：只允许 GET
    if(user.scope == "ticket" && method != uvNetPlus::Http::METHOD::GET)
        return false;

    // 用户/组/权限管理：仅管理员
    if(path.rfind("/api/users", 0) == 0 || path.rfind("/api/groups", 0) == 0
       || path.rfind("/api/permissions", 0) == 0
       || path.rfind("/api/acl", 0) == 0)
        return admin;

    // 通知历史 / 指标导出：仅管理员
    if(path == "/api/notify/history" || path == "/api/metrics/export")
        return admin;

    // 存储：查询任意登录用户；增删仅管理员
    if(path.rfind("/api/storage/", 0) == 0)
        return method == uvNetPlus::Http::METHOD::GET || admin;

    // 网盘集成（挂载）：列表/浏览任意登录用户；添加 = 登录用户（自己的网盘，
    // driver=local 仅管理员）；改/删/测试 = 管理员或该挂载的所有者（handler 内判断）
    if(path.rfind("/api/mounts", 0) == 0) {
        if(path == "/api/mounts" && method != uvNetPlus::Http::METHOD::GET)
            return admin || writable;
        if(path == "/api/mounts/update" || path == "/api/mounts/test")
            return admin || method == uvNetPlus::Http::METHOD::GET;
        return true;
    }

    // 去重扫描/删除会作用于磁盘文件：仅管理员
    if(path.rfind("/api/media/dedup", 0) == 0)
        return admin;

    // 只读资源：任意登录用户
    if(path == "/api/disks" || path.rfind("/api/media", 0) == 0)
        return true;
    if(path.rfind("/api/media/libs", 0) == 0)
        return true;
    // 影视库：任意登录用户（进度按用户隔离）
    if(path.rfind("/api/videos", 0) == 0)
        return true;

    // 分享链接与回收站：任意登录用户（逐共享判定）
    if(path.rfind("/api/share-links", 0) == 0)
        return true;
    if(path == "/api/trash/prune")
        return admin;                        // 全量清理仅管理员
    if(path.rfind("/api/trash", 0) == 0)
        return true;

    // 个人资料与自助改密 / 会话 / API Token / 2FA：任意登录用户
    if(path == "/api/profile" || path.rfind("/api/profile/", 0) == 0
       || path == "/api/password" || path == "/api/sessions"
       || path == "/api/api-tokens" || path.rfind("/api/2fa/", 0) == 0)
        return true;

    // 媒体票据：任意可写会话都能为自己签发（票据 scope=ticket，仅允许 GET，
    // 用于 <img>/<video> 这类不能带 Authorization 头的 URL 场景）
    if(path == "/api/ticket")
        return method == uvNetPlus::Http::METHOD::GET || writable;

    // 共享列表：任意登录用户（只读视图；path/授权字段对普通用户裁剪在 handler 内）
    if(path.rfind("/api/shares", 0) == 0)
        return method == uvNetPlus::Http::METHOD::GET || admin;

    // 系统信息：GET 任意登录用户（普通用户只拿到基本信息子集，handler 内裁剪）；
    // /api/system/db 维护类仍走默认（仅管理员）
    if(path == "/api/system")
        return method == uvNetPlus::Http::METHOD::GET || admin;

    // 远程桌面：列表/地址簿/凭据任意登录用户；归属/配置/密钥在 handler 内要求管理员，
    // 别名与删除要求 owner 或管理员
    if(path.rfind("/api/rdesk/", 0) == 0)
        return true;

    // 备份：查看/执行/校验/浏览/恢复任意登录用户（写操作需可写会话）；
    // 任务新建/修改/删除与系统级导入/导出仅管理员
    if(path.rfind("/api/backup", 0) == 0) {
        if(path == "/api/backup/tasks/update" || path == "/api/backup/system/export"
           || path == "/api/backup/system/import")
            return admin;
        if(path == "/api/backup/tasks")
            return method == uvNetPlus::Http::METHOD::GET || admin;
        if(method != uvNetPlus::Http::METHOD::GET)
            return admin || writable;
        return true;
    }

    // 文件管理器：任意登录用户（按共享的 roles/users/writable 逐请求判定）
    if(path.rfind("/api/files", 0) == 0)
        return true;

    // 离线下载：任意登录用户（owner 与目标位置逐请求判定）
    if(path.rfind("/api/downloads", 0) == 0)
        return true;

    // 默认仅管理员
    return admin;
}

void CApiServer::HealthSummary(cJSON* root) {
    // 状态判定：任一规则命中即 degraded。阈值与开关可配（[Notify]）：
    //   diskFreePercent=10  磁盘可用低于该百分比
    //   smartFail=true      SMART 判定为 FAILED
    //   smartWarn=true      SMART 触发告警阈值（温度/重映射/待映射）
    //   backupFail=true     已启用的备份任务上次失败
    bool degraded = false;
    std::vector<std::string> reasons;
    const int diskFreePercent = CConfig::GetInt("Notify", "diskFreePercent", 10);
    const bool smartFailRule = CConfig::GetBool("Notify", "smartFail", true);
    const bool smartWarnRule = CConfig::GetBool("Notify", "smartWarn", true);
    const bool backupFailRule = CConfig::GetBool("Notify", "backupFail", true);

    if(auto* storage = dynamic_cast<CStorageManager*>(m_app->FindModule("storage"))) {
        for(const auto& disk : storage->Disks()) {
            if(diskFreePercent > 0 && disk.totalBytes > 0
               && disk.freeBytes * 100
                      < static_cast<uint64_t>(disk.totalBytes)
                            * static_cast<uint64_t>(diskFreePercent)) {
                degraded = true;
                reasons.push_back("磁盘空间不足: " + disk.mountPoint + "（可用低于 "
                                  + std::to_string(diskFreePercent) + "%）");
            }
            const SmartInfo smart = storage->CachedSmart(disk.name);
            if(smartFailRule && smart.available && smart.health == "FAILED") {
                degraded = true;
                reasons.push_back("磁盘 SMART 失败: " + disk.name);
            } else if(smartWarnRule && smart.available && smart.health == "WARN") {
                degraded = true;                       // 触发阈值（温度/重映射/待映射）
                reasons.push_back("磁盘 SMART 告警: " + disk.name + "（" + smart.detail + "）");
            }
        }
    }
    if(backupFailRule) {
        if(auto* backup = dynamic_cast<CBackupManager*>(m_app->FindModule("backup"))) {
            for(const auto& t : backup->ListTasks()) {
                if(t.enabled && !t.lastError.empty() && !IsBackupCancelled(t.lastError)) {
                    degraded = true;
                    reasons.push_back("备份任务失败: " + t.name);
                }
            }
        }
    }

    if(m_dbHealth.checkedAt > 0 && !m_dbHealth.ok) {
        degraded = true;
        reasons.push_back("数据库完整性检查失败: " + m_dbHealth.quickCheck);
    }

    cJSON_AddStringToObject(root, "status", degraded ? "degraded" : "ok");
    cJSON* issues = cJSON_CreateArray();
    for(const auto& r : reasons)
        cJSON_AddItemToArray(issues, cJSON_CreateString(r.c_str()));
    cJSON_AddItemToObject(root, "issues", issues);

    // 警告：可修复但不改变 ok/degraded 的问题（目前只有缩略图缺失）
    cJSON* warnings = cJSON_CreateArray();
    if(m_dbHealth.missingThumbs > 0)
        cJSON_AddItemToArray(warnings, cJSON_CreateString(
            ("缩略图缺失 " + std::to_string(m_dbHealth.missingThumbs) + " 个").c_str()));
    cJSON_AddItemToObject(root, "warnings", warnings);

    cJSON* db = cJSON_CreateObject();
    cJSON_AddBoolToObject(db, "ok", m_dbHealth.ok);
    cJSON_AddStringToObject(db, "quickCheck", m_dbHealth.quickCheck.c_str());
    cJSON_AddNumberToObject(db, "checkedAt", static_cast<double>(m_dbHealth.checkedAt));
    cJSON_AddNumberToObject(db, "missingThumbs",
                            static_cast<double>(m_dbHealth.missingThumbs));
    cJSON_AddNumberToObject(db, "thumbsChecked",
                            static_cast<double>(m_dbHealth.thumbsChecked));
    cJSON_AddNumberToObject(db, "thumbsCheckedAt",
                            static_cast<double>(m_dbHealth.thumbsCheckedAt));
    cJSON_AddItemToObject(root, "db", db);
}

bool CApiServer::Init(CApplication& app) {
    m_app = &app;
    // 云盘内核：注入根解析/ACL 策略（fs 模块不反向依赖 webapi/share）
    m_fs = dynamic_cast<CFileService*>(app.FindModule("fs"));
    if(m_fs != nullptr) {
        m_fsPolicy = std::make_unique<CWebFsPolicy>(&app);
        m_fs->SetRootPolicy(m_fsPolicy.get());
        // 最近写入方（同步 modifiedBy）：设备令牌请求 → 设备名
        m_fs->SetActorProvider([]() -> std::string {
            const User* user = CWebFsPolicy::CurrentUser();
            return user != nullptr ? user->device : std::string();
        });
        LINAS_INFO("文件服务已接入（@private/share:* 写路径统一走 CFileService）");
    } else {
        LINAS_WARN("未加载 fs 模块，文件写接口退化为直接文件系统操作");
    }
    m_sync = dynamic_cast<CSyncService*>(app.FindModule("sync"));
    if(m_sync != nullptr)
        LINAS_INFO("同步 API 已接入（/api/sync/v1）");
    // 嵌入式 WebDAV：复用共享模块的配置/认证，但不启动 linas-share 的监听。
    m_share = dynamic_cast<CShareManager*>(app.FindModule("share"));
    if(m_share != nullptr) {
        m_share->SetEmbedded(true);
        m_davShare = std::make_unique<CWebDavShare>(*m_share);
        LINAS_INFO("WebDAV 已挂载到 Web 端口：/dav（嵌入式，不启动独立监听）");
    } else {
        LINAS_WARN("未加载 share 模块，/dav WebDAV 不可用");
    }
    m_host = CConfig::Get("Web", "host", "0.0.0.0");
    m_port = CConfig::GetInt("Web", "port", 8080);
    m_authRequired = CConfig::GetBool("Web", "authRequired", true);
    m_sessionTtl = CConfig::GetInt("Web", "sessionTtl", 86400);
    m_metricsToken = CConfig::Get("Web", "metricsToken", "");
    m_staticDir = CConfig::Get("Web", "staticDir", "./www");
    // 大静态文件（rdesk-web 的 wasm/main.dart.js 等）分块流式发送，
    // 避免整读进内存（受限设备上这是 arena 膨胀的主要推手）。
    m_staticStreamMin = static_cast<uint64_t>(
        CConfig::GetInt("Web", "staticStreamMinBytes", 1024 * 1024));
    m_thumbDir = CConfig::Get("Media", "thumbDir", "./data/thumbs");
    m_metricInterval = static_cast<unsigned>(CConfig::GetInt("Web", "metricSampleInterval", 300));
    // 离线反向地理编码（地点表由 [Media] geoDbPath 提供）
    m_geoRadiusKm = CConfig::GetInt("Media", "geoRadiusKm", 50);
    const std::string geoDb = CConfig::Get("Media", "geoDbPath", "");
    if(!geoDb.empty()) {
        std::string geoError;
        if(m_geo.Load(geoDb, geoError))
            LINAS_INFO("反向地理编码：已加载 %zu 个地点（半径 %.0f km）", m_geo.Size(),
                       m_geoRadiusKm);
        else
            LINAS_WARN("反向地理编码未启用：%s", geoError.c_str());
    }
    m_metricRetentionDays = CConfig::GetInt("Web", "metricRetentionDays", 7);

    const DbConfig dbConfig = CApplication::DatabaseConfig();   // L2：后端可切换
    m_store.Open(dbConfig);
    if(!m_links.Open(dbConfig))
        LINAS_WARN("分享链接数据库初始化失败（该功能不可用）");
    return true;
}

bool CApiServer::IsDavPath(const std::string& path) const {
    std::string p = path.substr(0, path.find_first_of("?#"));
    return p == "/dav" || p.rfind("/dav/", 0) == 0
        || p == "/webdav" || p.rfind("/webdav/", 0) == 0;
}

std::string CApiServer::DavPrefix(const std::string& path) const {
    std::string p = path.substr(0, path.find_first_of("?#"));
    return (p == "/webdav" || p.rfind("/webdav/", 0) == 0) ? "/webdav" : "/dav";
}

std::string CApiServer::DavRelativePath(const std::string& path) const {
    std::string p = path.substr(0, path.find_first_of("?#"));
    const std::string prefix = DavPrefix(p);
    if(p == prefix)
        p = "/";
    else if(p.size() > prefix.size() && p.compare(0, prefix.size(), prefix) == 0
            && p[prefix.size()] == '/')
        p = p.substr(prefix.size());
    else
        p = "/";
    return UrlDecode(p);
}

bool CApiServer::DavAuthorize(const uvNetPlus::Http::CHttpMsg& msg,
                              uvNetPlus::Http::CHttpResponse& response) {
    if(m_share == nullptr || m_davShare == nullptr) {
        SendError(response, 503, "WebDAV 未启用（share 模块未加载）");
        return false;
    }
    User user;
    if(!m_share->RequireAuth()) {
        user.name = "guest";
        user.role = "admin";
    } else if(!m_share->AuthenticateBasic(msg, user, "webdav")) {
        response.WriteHead(401, "Unauthorized",
            "WWW-Authenticate: Basic realm=\"Linas\"\r\nContent-Length: 0\r\n"
            + SecurityHeaders());
        response.End();
        return false;
    }

    const std::string vpath = DavRelativePath(msg.path);
    const ShareDef* share = nullptr;
    std::string rest;
    if(!m_share->Resolve(user, vpath, share, rest, "webdav")) {
        response.WriteHead(404, "Not Found",
                           "Content-Length: 0\r\n" + SecurityHeaders());
        response.End();
        return false;
    }
    const bool write = (msg.method == uvNetPlus::Http::METHOD::PUT
                        || msg.method == uvNetPlus::Http::METHOD::DEL
                        || msg.method == uvNetPlus::Http::METHOD::MKCOL
                        || msg.method == uvNetPlus::Http::METHOD::COPY
                        || msg.method == uvNetPlus::Http::METHOD::MOVE
                        || msg.method == uvNetPlus::Http::METHOD::PROPPATCH
                        || msg.method == uvNetPlus::Http::METHOD::LOCK
                        || msg.method == uvNetPlus::Http::METHOD::UNLOCK);
    if(write && (share == nullptr || !m_share->CanWrite(user, *share, "webdav"))) {
        response.WriteHead(403, "Forbidden",
                           "Content-Length: 0\r\n" + SecurityHeaders());
        response.End();
        return false;
    }
    // 每用户传输限速：上传由 uvnetplus 请求体阶段强制，下载由应答队列强制
    if(msg.method == uvNetPlus::Http::METHOD::PUT)
        const_cast<uvNetPlus::Http::CHttpMsg&>(msg).uploadBytesPerSec
            = EffectiveUploadLimit(user.name);
    if(msg.method == uvNetPlus::Http::METHOD::GET)
        response.SetSendRate(EffectiveDownloadLimit(user.name));
    m_davShare->SetUser(user);
    return true;
}

void CApiServer::HandleDav(uvNetPlus::Http::CHttpMsg& msg,
                           uvNetPlus::Http::CHttpResponse& response) {
    if(m_share == nullptr || m_davShare == nullptr) {
        SendError(response, 503, "WebDAV 未启用（share 模块未加载）");
        return;
    }
    const std::string prefix = DavPrefix(msg.path);
    uvNetPlus::WebDav::CDavServer::Handle(msg, response, *m_davShare,
        [this](const uvNetPlus::Http::CHttpMsg& m, uvNetPlus::Http::CHttpResponse& r) {
            return DavAuthorize(m, r);
        }, prefix);
}

bool CApiServer::HandleDavPutHeaders(uvNetPlus::Http::CHttpMsg& msg,
                                     uvNetPlus::Http::CHttpResponse& response) {
    if(m_share == nullptr || m_davShare == nullptr) {
        SendError(response, 503, "WebDAV 未启用（share 模块未加载）");
        return false;
    }
    const std::string prefix = DavPrefix(msg.path);
    return uvNetPlus::WebDav::CDavServer::HandlePutHeaders(msg, response, *m_davShare,
        [this](const uvNetPlus::Http::CHttpMsg& m, uvNetPlus::Http::CHttpResponse& r) {
            return DavAuthorize(m, r);
        }, prefix);
}

std::string CApiServer::NormalizePath(const std::string& rawPath) {
    std::string path = rawPath;
    const size_t q = path.find_first_of("?#");
    if(q != std::string::npos)
        path = path.substr(0, q);
    // 已知端点保持原样；其余归并到前缀，避免指标基数爆炸
    static const char* kKnown[] = {
        "/api/health", "/api/login", "/api/logout", "/api/refresh", "/api/system",
        "/api/system/db", "/api/system/db/maintain",
        "/api/logs", "/api/audit", "/api/audit/export", "/api/audit/prune",
        "/api/audit/stats", "/api/disks",
        "/api/metrics/history", "/api/media", "/api/media/file", "/api/media/albums",
        "/api/media/thumb", "/api/media/preview", "/api/media/preview-meta",
        "/api/media/batch", "/api/shares", "/api/shares/update", "/api/users",
        "/api/backup/tasks", "/api/backup/tasks/update", "/api/backup/run",
        "/api/backup/cancel",
        "/api/backup/history", "/api/backup/browse", "/api/backup/download",
        "/api/backup/restore", "/api/backup/verify", "/api/backup/verify/history",
        "/api/files", "/api/files/download", "/api/files/upload",
        "/api/files/mkdir", "/api/files/rename", "/api/share-links", "/s",
        "/api/downloads", "/api/downloads/roots",
        "/dav", "/webdav",
        "/api/videos", "/api/videos/status", "/api/videos/roots", "/api/videos/rescan", "/api/videos/item",
        "/api/videos/scrape", "/api/videos/scrape/status", "/api/videos/transcode",
        "/api/videos/albums", "/api/videos/played",
        "/api/videos/series", "/api/videos/recent", "/api/videos/continue",
        "/api/videos/poster", "/api/videos/stream", "/api/videos/subtitle",
        "/api/videos/progress",
        "/api/ai/models", "/api/ai/media", "/api/ai/results", "/api/ai/stats",
        "/api/media/people", "/api/media/libs", "/api/media/scan",
        "/api/sessions", "/api/api-tokens", "/api/2fa/status", "/api/2fa/setup",
        "/api/2fa/enable", "/api/2fa/disable", "/api/login/2fa",
        "/api/storage/raid", "/api/storage/smart", "/api/storage/health", "/metrics",
    };
    for(const char* known : kKnown) {
        if(path == known)
            return path;
    }
    if(path.rfind("/api/", 0) == 0)
        return "/api/other";
    return "/static";
}

void CApiServer::OnWebSocket(uvNetPlus::WebSocket::CWebSocket& ws,
                             uvNetPlus::WebSocket::CWebSocketMsg& msg) {
    // 同步客户端：/ws/sync?token=<device-token>（不走用户会话鉴权）
    {
        std::string wsPath = msg.path;
        std::string wsQuery;
        const size_t qpos = wsPath.find('?');
        if(qpos != std::string::npos) {
            wsQuery = wsPath.substr(qpos + 1);
            wsPath.resize(qpos);
        }
        if(wsPath == "/ws/sync") {
            std::string token = QueryValue(wsQuery, "token");
            if(token.empty()) {
                for(const auto& kv : msg.headers) {
                    std::string key = kv.first;
                    for(char& c : key)
                        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    if(key == "authorization" && kv.second.rfind("Bearer ", 0) == 0) {
                        token = kv.second.substr(7);
                        break;
                    }
                }
            }
            SyncDevice device;
            std::string error;
            if(m_sync == nullptr || !m_sync->VerifyDeviceToken(token, device, error)) {
                LINAS_WARN("同步 WebSocket 鉴权失败");
                ws.Close(1008, "unauthorized");
                return;
            }
            m_syncClients.push_back({&ws, device.user, device.id});
            ws.OnClose = [this](uvNetPlus::WebSocket::CWebSocket& self) {
                RemoveSyncClient(&self);
            };
            ws.OnMessage = [](uvNetPlus::WebSocket::CWebSocket&,
                              std::string_view, uvNetPlus::WebSocket::WS_OPCODE) {};
            ws.SendText("{\"topic\":\"sync.ready\",\"data\":{\"deviceId\":"
                        + std::to_string(device.id) + "}}");
            LINAS_INFO("同步 WebSocket 已连接：device=%lld user=%s",
                       static_cast<long long>(device.id), device.user.c_str());
            return;
        }
    }

    if(m_authRequired) {
        std::string token;
        std::string ticket;
        size_t q = msg.path.find('?');
        if(q != std::string::npos) {
            const std::string queryPart = msg.path.substr(q + 1);
            token = QueryValue(queryPart, "token");
            ticket = QueryValue(queryPart, "ticket");
        }
        if(token.empty()) {
            for(const auto& kv : msg.headers) {
                std::string key = kv.first;
                for(char& c : key)
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if(key == "authorization" && kv.second.rfind("Bearer ", 0) == 0)
                    token = kv.second.substr(7);
            }
        }

        auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
        User user;
        bool ok = false;
        if(auth != nullptr && !token.empty())
            ok = auth->Validate(token, user);
        if(!ok && !ticket.empty())
            ok = AuthorizeTicket(ticket, user);
        if(!ok) {
            LINAS_WARN("WebSocket 鉴权失败");
            ws.Close(1008, "unauthorized");
            return;
        }
    }

    m_wsClients.push_back(&ws);
    ws.OnClose = [this](uvNetPlus::WebSocket::CWebSocket& self) { RemoveWsClient(&self); };
    ws.OnMessage = [this](uvNetPlus::WebSocket::CWebSocket&, std::string_view data,
                          uvNetPlus::WebSocket::WS_OPCODE) {
        LINAS_DEBUG("WebSocket 收到消息: %.*s", static_cast<int>(data.size()), data.data());
        // 支持客户端触发一次媒体扫描：{"action":"scan"}
        if(data.find("\"scan\"") != std::string_view::npos) {
            auto* media = dynamic_cast<CMediaLibrary*>(m_app->FindModule("media"));
            if(media != nullptr)
                media->ScanNow();
        }
    };
    ws.SendText("{\"topic\":\"hello\",\"data\":{\"app\":\"" + m_app->Name() + "\"}}");
    LINAS_INFO("WebSocket 客户端已连接 (%zu)", m_wsClients.size());
}

void CApiServer::RemoveWsClient(uvNetPlus::WebSocket::CWebSocket* ws) {
    m_wsClients.erase(std::remove(m_wsClients.begin(), m_wsClients.end(), ws),
                      m_wsClients.end());
}

void CApiServer::RemoveSyncClient(uvNetPlus::WebSocket::CWebSocket* ws) {
    m_syncClients.erase(
        std::remove_if(m_syncClients.begin(), m_syncClients.end(),
                       [ws](const SyncWsClient& client) { return client.ws == ws; }),
        m_syncClients.end());
}

void CApiServer::PushSyncChange(const std::string& payload) {
    if(m_syncClients.empty() || payload.empty())
        return;
    std::string root;
    std::string owner;
    cJSON* obj = cJSON_Parse(payload.c_str());
    if(obj != nullptr) {
        const cJSON* item = cJSON_GetObjectItem(obj, "root");
        if(cJSON_IsString(item))
            root = item->valuestring;
        item = cJSON_GetObjectItem(obj, "owner");
        if(cJSON_IsString(item))
            owner = item->valuestring;
        cJSON_Delete(obj);
    }
    const std::string message = "{\"topic\":\"sync.change\",\"data\":" + payload + "}";
    for(auto& client : m_syncClients) {
        if(client.ws == nullptr || !client.ws->isConnected)
            continue;
        if(root == "@private" && owner != client.user)
            continue;                       // 私人空间只推给所属用户
        client.ws->SendText(message);
    }
}

void CApiServer::RestartWebServer() {
    CConfig::Reload();                     // 端口等变更以磁盘配置为准
    m_host = CConfig::Get("Web", "host", m_host);
    m_port = CConfig::GetInt("Web", "port", m_port);
    m_staticStreamMin = static_cast<uint64_t>(
        CConfig::GetInt("Web", "staticStreamMinBytes",
                        static_cast<int>(m_staticStreamMin)));
    for(auto* ws : m_wsClients) {
        if(ws != nullptr)
            ws->Close();
    }
    m_wsClients.clear();
    for(auto& client : m_syncClients) {
        if(client.ws != nullptr)
            client.ws->Close();
    }
    m_syncClients.clear();
    if(m_restartTimer != 0) {
        m_app->Scheduler().Cancel(m_restartTimer);
        m_restartTimer = 0;
    }
    if(m_server) {
        m_server->Close();
        m_server.reset();
    }
    if(m_redirectServer) {
        m_redirectServer->Close();
        m_redirectServer.reset();
    }
    StartWebServer();

    // 旧监听可能尚未完全释放（同端口快速重建）：延迟校验 Listening()，
    // 未就绪则重建（最多 10 次，每次 300ms）
    m_restartRetry = 0;
    m_restartTimer = m_app->Scheduler().Every(300, [this]() {
        if(m_server && m_server->Listening()) {
            m_app->Scheduler().Cancel(m_restartTimer);
            m_restartTimer = 0;
            LINAS_INFO("Web 监听已重启：%s:%d", m_host.c_str(), m_port);
            return;
        }
        if(++m_restartRetry > 10) {
            m_app->Scheduler().Cancel(m_restartTimer);
            m_restartTimer = 0;
            LINAS_ERROR("Web 监听重建失败：%s:%d", m_host.c_str(), m_port);
            return;
        }
        if(m_server) {
            m_server->Close();
            m_server.reset();
        }
        StartWebServer();
    });
}

void CApiServer::ServeStatic(const std::string& path,
                             const uvNetPlus::Http::CHttpMsg& msg,
                             uvNetPlus::Http::CHttpResponse& response) {
    std::string rel = path;
    if(rel.empty() || rel == "/")
        rel = "/index.html";

    fs::path fp = fs::path(m_staticDir) / rel.substr(1);
    std::error_code ec;
    if(fs::is_directory(fp, ec))
        fp /= "index.html";

    if(!fs::exists(fp, ec) || !IsUnderDir(m_staticDir, fp.string())) {
        SendError(response, 404, "not found");
        return;
    }

    const bool webClient = rel.rfind("/rdesk-web/", 0) == 0 || rel == "/rdesk.html";
    std::string extra;
    std::string file = fp.string();

    // /rdesk-web/ 的大文件（CanvasKit/FFmpeg wasm、main.dart.js、vendor.js）
    // 预压缩为 .gz 直出；远程入口带宽有限，未压缩时首屏会非常慢。
    if(webClient) {
        std::string accept = GetHeader(msg, "Accept-Encoding");
        for(char& c : accept)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if(accept.find("gzip") != std::string::npos) {
            std::error_code gzEc;
            const std::string gz = file + ".gz";
            if(fs::exists(gz, gzEc)) {
                file = gz;
                extra += "Content-Encoding: gzip\r\nVary: Accept-Encoding\r\n";
            }
        }
        const std::string name = fp.filename().string();
        if(name == "index.html" || name == "control.js" || name == "rdesk.html")
            extra += "Cache-Control: no-cache\r\n";
        else
            extra += "Cache-Control: public, max-age=3600\r\n";
    }

    std::string body;
    // 大文件走分块流式（背压泵复用文件下载模式），不再整读进内存。
    // 注意：file 可能已被切换为 .gz 变体，尺寸必须取自实际发送的文件——
    // 否则 Content-Length 与 gz 字节数不符，浏览器报 ERR_CONTENT_LENGTH_MISMATCH。
    std::error_code szEc;
    const uint64_t fsize = fs::file_size(fs::path(file), szEc);
    if(!szEc && fsize > m_staticStreamMin) {
        ServeStaticStream(file, fsize, MimeType(fp.string()), extra, webClient, response);
        return;
    }
    if(!ReadFile(file, body)) {
        SendError(response, 500, "read error");
        return;
    }
    SendBinary(response, 200, MimeType(fp.string()), body, extra, webClient);
}

void CApiServer::ServeStaticStream(const std::string& file, uint64_t size,
                                   const std::string& contentType, const std::string& extra,
                                   bool webClient, uvNetPlus::Http::CHttpResponse& response) {
    std::string head = "Content-Type: " + contentType + "\r\n"
        + "Content-Length: " + std::to_string(size) + "\r\n" + extra
        + SecurityHeaders(webClient);
    response.async = true;                        // 回调返回后继续发送
    response.statusCode = 200;
    response.WriteHead(200, "", head);

    if(size == 0) {
        response.End();
        return;
    }

    struct StaticStream {
        std::shared_ptr<std::ifstream> in;
        uint64_t remaining = 0;
        uint64_t timer = 0;
        bool     cancelled = false;
    };
    auto st = std::make_shared<StaticStream>();
    st->in = std::make_shared<std::ifstream>(file, std::ios::binary);
    if(!*st->in) {
        response.End();
        return;
    }
    st->remaining = size;

    response.OnClose = [this, st](uvNetPlus::Http::CHttpResponse&) {
        st->cancelled = true;
        if(st->timer != 0) {
            m_app->Scheduler().Cancel(st->timer);
            st->timer = 0;
        }
    };

    // 背压：发送队列积压低于高水位才读下一块（复用文件下载泵的参数）
    constexpr size_t kChunk = 256 * 1024;
    constexpr size_t kHighWater = 2 * 1024 * 1024;
    auto pump = [this, &response, st, kChunk, kHighWater]() {
        auto& res = response;
        if(st->cancelled) {
            m_app->Scheduler().Cancel(st->timer);
            st->timer = 0;
            return;
        }
        while(st->remaining > 0 && res.PendingBytes() < kHighWater) {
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
        }
        if(st->remaining == 0) {
            m_app->Scheduler().Cancel(st->timer);
            st->timer = 0;
            res.End();
        }
    };
    // Scheduler::Every 首次触发延迟为 0 会立刻执行一次，无需手动 pump
    st->timer = m_app->Scheduler().Every(1, pump);
}

void CApiServer::Start() {
    m_started = std::chrono::steady_clock::now();

    StartWebServer();
    StartRdeskApi();

    // 订阅事件总线，把进度事件转发给 WebSocket 客户端
    CEventBus::Instance().Subscribe([this](const std::string& topic, const std::string& payload) {
        Broadcast(topic, payload);
    });
    // 文件变更 → 同步客户端 WS 推送（/ws/sync 订阅者）
    CEventBus::Instance().Subscribe([this](const std::string& topic, const std::string& payload) {
        if(topic == "fs.change")
            PushSyncChange(payload);
    });
    // 容量/索引趋势采样（趋势图数据源）
    if(m_metricInterval > 0) {
        SampleMetrics();
        m_metricTimer = m_app->Scheduler().Every(
            static_cast<uint64_t>(m_metricInterval) * 1000, [this]() { SampleMetrics(); });
        LINAS_INFO("趋势采样已启动：每 %u 秒，保留 %d 天", m_metricInterval, m_metricRetentionDays);
    }

    // 数据库每日维护（首次延迟 5 分钟）：PRAGMA optimize + quick_check + 缩略图缺失统计
    m_dbMaintTimer = m_app->Scheduler().Every(24ULL * 3600 * 1000,
        [this]() { RunDbMaintenance(true); }, 5ULL * 60 * 1000);
    LINAS_INFO("数据库维护已调度：每 24 小时（首次 5 分钟后）");
}

void CApiServer::StartWebServer() {
    m_server = m_app->Net()->CreateHttpServer();
    m_server->OnRequest = [this](uvNetPlus::Http::CHttpServer&,
                                 uvNetPlus::Http::CHttpMsg& msg,
                                 uvNetPlus::Http::CHttpResponse& response) {
        const int64_t startMs = static_cast<int64_t>(std::chrono::duration_cast<
            std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
        SetSecurityHeaders(response, msg.path.rfind("/rdesk-web/", 0) == 0);
        try {
            Handle(msg, response);
        } catch(const std::exception& e) {
            // 单个请求处理异常（如路径编码非法）不应拖垮整个服务：
            // 尽量回 500，未写响应时补一个 JSON 错误。
            LINAS_ERROR("请求处理异常 %s: %s", msg.path.c_str(), e.what());
            if(!response.Started())
                SendError(response, 500, "internal error");
            else if(!response.Finished())
                response.End();
        } catch(...) {
            LINAS_ERROR("请求处理异常（未知），path=%s", msg.path.c_str());
            if(!response.Started())
                SendError(response, 500, "internal error");
            else if(!response.Finished())
                response.End();
        }
        const int64_t costMs = static_cast<int64_t>(std::chrono::duration_cast<
            std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count()) - startMs;
        // 请求计数（Prometheus /metrics）：状态码由各处理器写入 response
        static const char* kMethods[] = {"OPTIONS", "HEAD", "GET", "POST", "PUT", "DELETE",
                                        "TRACE", "CONNECT", "PROPFIND", "PROPPATCH",
                                        "MKCOL", "COPY", "MOVE", "LOCK", "UNLOCK", "PATCH"};
        const int mi = static_cast<int>(msg.method);
        const std::string method = (mi >= 0 && mi < static_cast<int>(sizeof(kMethods) / sizeof(kMethods[0])))
                                       ? kMethods[mi] : "OTHER";
        CountRequest(method, NormalizePath(msg.path),
                     response.statusCode ? response.statusCode : 200, costMs);
    };
    // 文件上传：在请求头阶段接管请求体（流式写盘，不在内存里攒整个文件）
    m_server->OnRequestHeaders = [this](uvNetPlus::Http::CHttpServer&,
                                        uvNetPlus::Http::CHttpMsg& msg,
                                        uvNetPlus::Http::CHttpResponse& response) -> bool {
        try {
            if(IsDavPath(msg.path))
                return HandleDavPutHeaders(msg, response);
            {
                std::string p = msg.path.substr(0, msg.path.find('?'));
                if(p == "/api/mounts/upload")
                    return HandleMountUploadHeaders(msg, response);
            }
            return HandleUploadHeaders(msg, response);
        } catch(const std::exception& e) {
            LINAS_ERROR("请求头处理异常 %s: %s", msg.path.c_str(), e.what());
            if(!response.Started())
                SendError(response, 500, "internal error");
            return false;
        }
    };

    // 连接空闲回收（秒；0 = 不回收）：大文件上传/长请求期间连接可能被视为空闲，
    // 默认不回收，避免长传输被切断（可按需在 [Web] keepAliveSec 配置）
    m_server->SetKeepAlive(static_cast<uint32_t>(CConfig::GetInt("Web", "keepAliveSec", 0)));
    m_server->OnWebSocket = [this](uvNetPlus::Http::CHttpServer&,
                                   uvNetPlus::WebSocket::CWebSocket& ws,
                                   uvNetPlus::WebSocket::CWebSocketMsg& msg) {
        // RustDesk 网页信令/中继挂进主 HTTP 端口：任何只转发 location / 的
        // nginx/直连形态都天然可用，不再依赖独立的 21118/21119 端口配置。
        std::string path = msg.path;
        std::string query;
        const size_t qpos = path.find('?');
        if (qpos != std::string::npos) {
            query = path.substr(qpos + 1);
            path.resize(qpos);
        }
        LINAS_DEBUG("WS upgrade 分派: path=%s", path.c_str());
        if (path == "/ws/id" || path == "/ws/relay") {
            // 鉴权模型：
            //   /ws/id —— 信令（punch/relay 指令会驱使被控机行动）：Linas 票据/令牌校验；
            //   /ws/relay —— 中继桥：不做票据校验。配对必须持有 /ws/id 签发的
            //   128bit 随机 uuid（capability，30s 配对超时），等价于一次性能力令牌；
            //   引擎把中继地址固化在页面启动时的配置里，此处若校验短时票据，
            //   用户点连接时必然过期（实测）。licence_key 仅约束原生 TCP 路径。
            if (path == "/ws/id" && m_authRequired) {
                std::string token = QueryValue(query, "token");
                const std::string ticket = QueryValue(query, "ticket");
                if (token.empty()) {
                    for (const auto& kv : msg.headers) {
                        std::string key = kv.first;
                        for (char& c : key)
                            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                        if (key == "authorization" && kv.second.rfind("Bearer ", 0) == 0)
                            token = kv.second.substr(7);
                    }
                }
                auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"));
                User user;
                bool ok = false;
                if (auth != nullptr && !token.empty())
                    ok = auth->Validate(token, user);
                if (!ok && !ticket.empty())
                    ok = AuthorizeTicket(ticket, user);
                if (!ok) {
                    LINAS_WARN("[rdesk/ws] 鉴权失败（%s）", path.c_str());
                    ws.Close(1008, "unauthorized");
                    return;
                }
            }
            if(auto* rdesk = dynamic_cast<rdesk::CRdeskServer*>(m_app->FindModule("rdesk"))) {
                if (path == "/ws/id") {
                    if (auto* sig = rdesk->WsSig()) sig->AttachHttp(ws, msg);
                } else if (auto* relay = rdesk->WsRelay()) {
                    relay->AttachHttp(ws, msg);
                }
            }
            return;
        }
        OnWebSocket(ws, msg);
    };

    m_server->OnListen = [](uvNetPlus::Http::CHttpServer&, std::string_view err) {
        if(err.empty())
            LINAS_INFO("HTTP API 服务已启动");
        else
            LINAS_ERROR("HTTP 监听失败: %.*s", static_cast<int>(err.size()), err.data());
    };

    // ---- HTTPS：管理面走 TLS（口令与令牌不再明文传输）----
    m_tls = CConfig::GetBool("Web", "tls", false);
    if(m_tls) {
        m_tlsCert = CConfig::Get("Web", "tlsCert", "");
        m_tlsKey = CConfig::Get("Web", "tlsKey", "");
        m_tlsCa = CConfig::Get("Web", "tlsCa", "");
        if(m_tlsCert.empty() || m_tlsKey.empty()) {
            LINAS_ERROR("[Web] tls=true 但缺少 tlsCert/tlsKey → 本次按 HTTP 启动");
            m_tls = false;
        } else {
#ifdef USE_TLS
            m_server->UseTls();
            m_server->SetCrtFile(m_tlsCert);
            m_server->SetKeyFile(m_tlsKey);
            if(!m_tlsCa.empty())
                m_server->SetCAFile(m_tlsCa);
            LINAS_INFO("Web TLS 已启用：证书 %s", m_tlsCert.c_str());
#else
            LINAS_ERROR("当前构建未启用 TLS（USE_TLS 未定义）→ 按 HTTP 启动");
            m_tls = false;
#endif
        }
    }

    if(m_server->Listen(m_host, static_cast<uint32_t>(m_port)))
        LINAS_INFO("%s API 监听 %s:%d (鉴权: %s)", Scheme().c_str(), m_host.c_str(), m_port,
                   m_authRequired ? "开" : "关");

    // ---- 可选的纯 HTTP 跳转端口：把 http 请求 301 到 HTTPS ----
    m_tlsRedirectPort = CConfig::GetInt("Web", "tlsRedirectPort", 0);
    if(m_tls && m_tlsRedirectPort > 0 && m_tlsRedirectPort != m_port) {
        m_redirectServer = m_app->Net()->CreateHttpServer();
        m_redirectServer->OnRequest = [this](uvNetPlus::Http::CHttpServer&,
                                             uvNetPlus::Http::CHttpMsg& msg,
                                             uvNetPlus::Http::CHttpResponse& response) {
            // 目标主机：优先用请求的 Host（去掉端口），否则用配置的主机
            std::string host = m_host;
            const std::string reqHost = GetHeader(msg, "Host");
            if(!reqHost.empty()) {
                const size_t colon = reqHost.find(':');
                host = colon == std::string::npos ? reqHost : reqHost.substr(0, colon);
            }
            std::string target = "https://" + host + ":" + std::to_string(m_port) + msg.path;
            const size_t qpos = msg.path.find('?');
            if(qpos != std::string::npos)
                target += msg.path.substr(qpos);
            response.statusCode = 301;
            const std::string head = "Location: " + target + "\r\n"
                                     "Content-Length: 0\r\n"
                                     "Connection: close\r\n" + SecurityHeaders();
            response.WriteHead(301, "Moved Permanently", head);
            response.End();
        };
        if(m_redirectServer->Listen(m_host, static_cast<uint32_t>(m_tlsRedirectPort)))
            LINAS_INFO("HTTP 跳转端口已启动：%s:%d → https://…:%d", m_host.c_str(),
                       m_tlsRedirectPort, m_port);
        else
            LINAS_ERROR("HTTP 跳转端口监听失败：%s:%d", m_host.c_str(), m_tlsRedirectPort);
    }
}

void CApiServer::Stop() {
    for(auto* ws : m_wsClients) {
        if(ws != nullptr)
            ws->Close();
    }
    m_wsClients.clear();
    for(auto& client : m_syncClients) {
        if(client.ws != nullptr)
            client.ws->Close();
    }
    m_syncClients.clear();

    if(m_server) {
        m_server->Close();
        m_server.reset();
    }
    if(m_rdeskServer) {
        m_rdeskServer->Close();
        m_rdeskServer.reset();
    }
    if(m_redirectServer) {
        m_redirectServer->Close();
        m_redirectServer.reset();
    }
    m_davShare.reset();
    m_rdeskDb.Close();
    m_store.Close();
    m_links.Close();
}

/* 模块自注册：webapi 模块（静态初始化期注册，供 AddModulesFromConfig 使用） */
LINAS_REGISTER_MODULE("webapi", CApiServer);

} // namespace linas

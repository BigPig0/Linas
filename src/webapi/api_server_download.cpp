/**
 * 离线下载 API（doc/download_design.md §8）。
 *
 * D1 阶段落地：目标位置、任务列表、任务详情、创建任务的参数校验与落库；
 * 传输引擎（HTTP / libtorrent）接入后由调度器接手 queued 任务。
 */
#include "api_server.h"
#include "api_server_util.h"

#include <cctype>
#include <cstring>
#include <filesystem>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netdb.h>
#endif

#include <cJSON.h>

#include "auth_manager.h"
#include "application.h"
#include "download_manager.h"
#include "log.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

const char* kDownloadsPrefix = "/api/downloads/";

bool IsDigits(const std::string& text) {
    if(text.empty())
        return false;
    for(char c : text) {
        if(!std::isdigit(static_cast<unsigned char>(c)))
            return false;
    }
    return true;
}

std::string ShortSource(const std::string& source) {
    if(source.size() <= 512)
        return source;
    return source.substr(0, 512) + "…";
}

cJSON* TaskToJson(const DownloadTask& task, bool admin, bool detailed) {
    cJSON* item = cJSON_CreateObject();
    cJSON_AddNumberToObject(item, "id", static_cast<double>(task.id));
    cJSON_AddStringToObject(item, "kind", task.kind.c_str());
    cJSON_AddStringToObject(item, "name", task.name.c_str());
    cJSON_AddStringToObject(item, "status", DownloadStatusName(task.status));
    cJSON_AddStringToObject(item, "destRoot", task.destRoot.c_str());
    cJSON_AddStringToObject(item, "destPath", task.destPath.c_str());
    cJSON_AddNumberToObject(item, "progress", task.progress);
    cJSON_AddNumberToObject(item, "totalBytes", static_cast<double>(task.totalBytes));
    cJSON_AddNumberToObject(item, "downloadedBytes",
                            static_cast<double>(task.downloadedBytes));
    cJSON_AddNumberToObject(item, "uploadedBytes", static_cast<double>(task.uploadedBytes));
    cJSON_AddNumberToObject(item, "downloadRate", static_cast<double>(task.downloadRate));
    cJSON_AddNumberToObject(item, "uploadRate", static_cast<double>(task.uploadRate));
    cJSON_AddNumberToObject(item, "etaSeconds", static_cast<double>(task.etaSeconds));
    cJSON_AddNumberToObject(item, "ratio", task.ratio);
    // 单任务选项（供前端回显；缺省值：限速 0 = 全局限速，做种上限 -1 = 全局）
    {
        double downloadLimit = 0, uploadLimit = 0;
        double seedRatioLimit = -1, seedTimeLimit = -1;
        cJSON* opts = task.optionsJson.empty()
                          ? nullptr : cJSON_Parse(task.optionsJson.c_str());
        if(opts != nullptr) {
            auto number = [opts](const char* key, double fallback) {
                cJSON* entry = cJSON_GetObjectItemCaseSensitive(opts, key);
                return cJSON_IsNumber(entry) ? entry->valuedouble : fallback;
            };
            downloadLimit = number("downloadLimit", 0);
            uploadLimit = number("uploadLimit", 0);
            seedRatioLimit = number("seedRatioLimit", -1);
            seedTimeLimit = number("seedTimeLimit", -1);
            if(detailed) {
                auto str = [opts](const char* key) {
                    cJSON* entry = cJSON_GetObjectItemCaseSensitive(opts, key);
                    return (cJSON_IsString(entry) && entry->valuestring)
                        ? std::string(entry->valuestring) : std::string();
                };
                const std::string userAgent = str("userAgent");
                const std::string referer = str("referer");
                const std::string sha256 = str("sha256");
                if(!userAgent.empty())
                    cJSON_AddStringToObject(item, "userAgent", userAgent.c_str());
                if(!referer.empty())
                    cJSON_AddStringToObject(item, "referer", referer.c_str());
                if(!sha256.empty())
                    cJSON_AddStringToObject(item, "sha256", sha256.c_str());
            }
            cJSON_Delete(opts);
        }
        cJSON_AddNumberToObject(item, "downloadLimit", downloadLimit);
        cJSON_AddNumberToObject(item, "uploadLimit", uploadLimit);
        cJSON_AddNumberToObject(item, "seedRatioLimit", seedRatioLimit);
        cJSON_AddNumberToObject(item, "seedTimeLimit", seedTimeLimit);
    }
    cJSON_AddNumberToObject(item, "createdAt", static_cast<double>(task.createdAt));
    cJSON_AddNumberToObject(item, "startedAt", static_cast<double>(task.startedAt));
    cJSON_AddNumberToObject(item, "finishedAt", static_cast<double>(task.finishedAt));
    cJSON_AddNumberToObject(item, "updatedAt", static_cast<double>(task.updatedAt));
    if(!task.error.empty())
        cJSON_AddStringToObject(item, "error", task.error.c_str());
    if(detailed)
        cJSON_AddStringToObject(item, "source", task.source.c_str());
    else
        cJSON_AddStringToObject(item, "source", ShortSource(task.source).c_str());
    if(!task.infoHash.empty())
        cJSON_AddStringToObject(item, "infoHash", task.infoHash.c_str());
    if(!task.finalPath.empty())
        cJSON_AddStringToObject(item, "finalPath", task.finalPath.c_str());
    if(admin)
        cJSON_AddStringToObject(item, "owner", task.owner.c_str());
    if(detailed) {
        cJSON_AddStringToObject(item, "stagingPath", task.stagingPath.c_str());
        cJSON* files = cJSON_CreateArray();
        for(const auto& file : task.files) {
            cJSON* entry = cJSON_CreateObject();
            cJSON_AddNumberToObject(entry, "index", file.fileIndex);
            cJSON_AddStringToObject(entry, "path", file.path.c_str());
            cJSON_AddNumberToObject(entry, "size", static_cast<double>(file.size));
            cJSON_AddNumberToObject(entry, "downloaded",
                                    static_cast<double>(file.downloaded));
            cJSON_AddBoolToObject(entry, "selected", file.selected);
            cJSON_AddItemToArray(files, entry);
        }
        cJSON_AddItemToObject(item, "files", files);
    }
    return item;
}

/** 解析 POST /api/downloads 的请求体。 */
/** 去掉首尾空白（配置/输入容错）。 */
std::string TrimAscii(const std::string& text) {
    const char* ws = " \t\r\n";
    const size_t begin = text.find_first_not_of(ws);
    if(begin == std::string::npos)
        return std::string();
    const size_t end = text.find_last_not_of(ws);
    return text.substr(begin, end - begin + 1);
}

std::string ToLowerAscii(const std::string& text) {
    std::string out = text;
    for(char& c : out)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

/** 本机的局域网 IPv4 列表（排除回环/链路本地）。 */
std::vector<std::string> LocalIpv4List() {
    std::vector<std::string> out;
#if defined(_WIN32)
    // Windows 没有 ifaddrs，用 GetAdaptersAddresses 枚举（iphlpapi 已在全局链接）
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST
                        | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG size = 16 * 1024;
    std::vector<BYTE> buf;
    PIP_ADAPTER_ADDRESSES addrs = nullptr;
    for(int attempt = 0; attempt < 3; ++attempt) {
        buf.resize(size);
        addrs = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data());
        const ULONG rc = GetAdaptersAddresses(AF_INET, flags, nullptr, addrs, &size);
        if(rc == ERROR_BUFFER_OVERFLOW)
            continue;                       // size 已被更新，重试
        if(rc != NO_ERROR)
            return out;
        break;
    }
    if(addrs == nullptr)
        return out;
    for(PIP_ADAPTER_ADDRESSES it = addrs; it != nullptr; it = it->Next) {
        if(it->OperStatus != IfOperStatusUp)
            continue;
        for(PIP_ADAPTER_UNICAST_ADDRESS ua = it->FirstUnicastAddress; ua != nullptr;
            ua = ua->Next) {
            if(ua->Address.lpSockaddr == nullptr
               || ua->Address.lpSockaddr->sa_family != AF_INET)
                continue;
            const auto* sin = reinterpret_cast<const sockaddr_in*>(ua->Address.lpSockaddr);
            const unsigned char* b = reinterpret_cast<const unsigned char*>(&sin->sin_addr);
            char ip[32] = {};
            std::snprintf(ip, sizeof(ip), "%u.%u.%u.%u",
                          static_cast<unsigned>(b[0]), static_cast<unsigned>(b[1]),
                          static_cast<unsigned>(b[2]), static_cast<unsigned>(b[3]));
            const std::string text = ip;
            if(text.rfind("127.", 0) == 0 || text.rfind("169.254.", 0) == 0)
                continue;
            out.push_back(text);
        }
    }
#else
    ifaddrs* ifs = nullptr;
    if(getifaddrs(&ifs) != 0)
        return out;
    for(ifaddrs* it = ifs; it != nullptr; it = it->ifa_next) {
        if(it->ifa_addr == nullptr || it->ifa_addr->sa_family != AF_INET)
            continue;
        char buf[NI_MAXHOST] = {};
        if(getnameinfo(it->ifa_addr, sizeof(sockaddr_in), buf, sizeof(buf),
                       nullptr, 0, NI_NUMERICHOST) != 0)
            continue;
        const std::string ip = buf;
        if(ip.rfind("127.", 0) == 0 || ip.rfind("169.254.", 0) == 0)
            continue;
        out.push_back(ip);
    }
    freeifaddrs(ifs);
#endif
    return out;
}

/** 运营商级 NAT（CGNAT）地址段：100.64/10、10/8、172.16/12、192.168/16。 */
bool IsPrivateOrCgnat(const std::string& ip) {
    auto octet = [&ip](int idx) -> int {
        int part = 0, cur = 0;
        for(int i = 0, seen = 0; i < static_cast<int>(ip.size()); ++i) {
            if(ip[i] == '.') {
                ++seen;
                if(seen == idx) { part = cur; break; }
                cur = 0;
            } else if(ip[i] >= '0' && ip[i] <= '9') {
                cur = cur * 10 + (ip[i] - '0');
            }
        }
        return part;
    };
    if(ip.rfind("10.", 0) == 0) return true;
    if(ip.rfind("192.168.", 0) == 0) return true;
    if(ip.rfind("172.", 0) == 0) {
        const int second = octet(1);
        return second >= 16 && second <= 31;
    }
    if(ip.rfind("100.", 0) == 0) {
        const int second = octet(1);
        return second >= 64 && second <= 127;
    }
    return false;
}

bool ParseCreateBody(const std::string& body, CDownloadManager::CreateRequest& request,
                     std::string& error) {    cJSON* root = cJSON_Parse(body.c_str());
    if(root == nullptr) {
        error = "请求体不是合法 JSON";
        return false;
    }
    auto text = [root](const char* key) {
        cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
        return (cJSON_IsString(item) && item->valuestring != nullptr)
                   ? std::string(item->valuestring)
                   : std::string();
    };
    auto number = [root](const char* key) -> int64_t {
        cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
        return cJSON_IsNumber(item) ? static_cast<int64_t>(item->valuedouble) : 0;
    };
    auto boolean = [root](const char* key) {
        cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
        return cJSON_IsTrue(item);
    };

    request.kind = text("kind");
    request.source = text("source");
    request.torrentBase64 = text("torrent");
    request.btDataDir = text("btDataDir");

    cJSON* dest = cJSON_GetObjectItemCaseSensitive(root, "dest");
    if(cJSON_IsObject(dest)) {
        cJSON* key = cJSON_GetObjectItemCaseSensitive(dest, "root");
        if(cJSON_IsString(key) && key->valuestring != nullptr)
            request.destRoot = key->valuestring;
        cJSON* path = cJSON_GetObjectItemCaseSensitive(dest, "path");
        if(cJSON_IsString(path) && path->valuestring != nullptr)
            request.destPath = path->valuestring;
    }
    if(request.destRoot.empty())
        request.destRoot = text("destRoot");
    if(request.destPath.empty())
        request.destPath = text("destPath");

    cJSON* options = cJSON_GetObjectItemCaseSensitive(root, "options");
    if(cJSON_IsObject(options)) {
        cJSON* paused = cJSON_GetObjectItemCaseSensitive(options, "paused");
        cJSON* sequential = cJSON_GetObjectItemCaseSensitive(options, "sequential");
        cJSON* downloadLimit = cJSON_GetObjectItemCaseSensitive(options, "downloadLimit");
        cJSON* uploadLimit = cJSON_GetObjectItemCaseSensitive(options, "uploadLimit");
        cJSON* seed = cJSON_GetObjectItemCaseSensitive(options, "seedAfterComplete");
        cJSON* seedRatio = cJSON_GetObjectItemCaseSensitive(options, "seedRatioLimit");
        cJSON* seedTime = cJSON_GetObjectItemCaseSensitive(options, "seedTimeLimit");
        if(cJSON_IsNumber(seedRatio))
            request.seedRatioLimit = seedRatio->valuedouble;
        if(cJSON_IsNumber(seedTime))
            request.seedTimeLimit = static_cast<int>(seedTime->valuedouble);
        request.paused = cJSON_IsTrue(paused);
        request.sequential = cJSON_IsTrue(sequential);
        request.downloadLimit = cJSON_IsNumber(downloadLimit)
                                    ? static_cast<int64_t>(downloadLimit->valuedouble) : 0;
        request.uploadLimit = cJSON_IsNumber(uploadLimit)
                                  ? static_cast<int64_t>(uploadLimit->valuedouble) : 0;
        request.seedAfterComplete = cJSON_IsTrue(seed);
        if(request.downloadLimit < 0 || request.uploadLimit < 0) {
            cJSON_Delete(root);
            error = "限速不能为负数";
            return false;
        }
        if((cJSON_IsNumber(seedRatio) && seedRatio->valuedouble < 0)
           || (cJSON_IsNumber(seedTime) && seedTime->valuedouble < 0)) {
            cJSON_Delete(root);
            error = "做种上限不能为负数";
            return false;
        }
    } else {
        request.paused = boolean("paused");
        request.sequential = boolean("sequential");
        request.downloadLimit = number("downloadLimit");
        request.uploadLimit = number("uploadLimit");
        request.seedAfterComplete = boolean("seedAfterComplete");
        cJSON* seedRatio = cJSON_GetObjectItemCaseSensitive(root, "seedRatioLimit");
        cJSON* seedTime = cJSON_GetObjectItemCaseSensitive(root, "seedTimeLimit");
        if(cJSON_IsNumber(seedRatio))
            request.seedRatioLimit = seedRatio->valuedouble;
        if(cJSON_IsNumber(seedTime))
            request.seedTimeLimit = static_cast<int>(seedTime->valuedouble);
        if((cJSON_IsNumber(seedRatio) && seedRatio->valuedouble < 0)
           || (cJSON_IsNumber(seedTime) && seedTime->valuedouble < 0)) {
            cJSON_Delete(root);
            error = "做种上限不能为负数";
            return false;
        }
    }

    // 可选 HTTP 高级项 + 完整性校验（BT 任务忽略 UA/Referer）
    cJSON* optSource = cJSON_IsObject(options) ? options : root;
    auto optionText = [optSource](const char* key) {
        cJSON* item = cJSON_GetObjectItemCaseSensitive(optSource, key);
        return (cJSON_IsString(item) && item->valuestring != nullptr)
                   ? std::string(item->valuestring) : std::string();
    };
    request.userAgent = optionText("userAgent");
    request.referer = optionText("referer");
    request.sha256 = ToLowerAscii(TrimAscii(optionText("sha256")));
    auto optionBool = [root, optSource](const char* key, bool fallback) -> bool {
        cJSON* item = cJSON_GetObjectItemCaseSensitive(optSource, key);
        if(!cJSON_IsBool(item) && optSource != root)
            item = cJSON_GetObjectItemCaseSensitive(root, key);
        if(!cJSON_IsBool(item))
            return fallback;
        return cJSON_IsTrue(item) != 0;
    };
    request.direct = optionBool("direct", false);
    request.createFolder = optionBool("createFolder", true);
    request.resumeExisting = optionBool("resume", true);

    auto hasHeaderBreak = [](const std::string& text) {
        return text.find('\r') != std::string::npos
               || text.find('\n') != std::string::npos;
    };
    if(hasHeaderBreak(request.userAgent) || hasHeaderBreak(request.referer)) {
        cJSON_Delete(root);
        error = "User-Agent / Referer 不能包含换行";
        return false;
    }
    if(request.userAgent.size() > 256 || request.referer.size() > 1024) {
        cJSON_Delete(root);
        error = "User-Agent（≤256）或 Referer（≤1024）过长";
        return false;
    }
    if(!request.sha256.empty()) {
        bool hex = request.sha256.size() == 64;
        for(char c : request.sha256)
            hex = hex && std::isxdigit(static_cast<unsigned char>(c)) != 0;
        if(!hex) {
            cJSON_Delete(root);
            error = "sha256 必须是 64 位十六进制";
            return false;
        }
    }

    cJSON_Delete(root);
    return true;
}

int StatusForCreate(CDownloadManager::CreateResult result) {
    switch(result) {
        case CDownloadManager::CreateResult::Ok:          return 201;
        case CDownloadManager::CreateResult::Invalid:     return 400;
        case CDownloadManager::CreateResult::Forbidden:   return 403;
        case CDownloadManager::CreateResult::Duplicate:   return 409;
        case CDownloadManager::CreateResult::Unavailable: return 503;
        case CDownloadManager::CreateResult::Quota:       return 507;
        case CDownloadManager::CreateResult::Error:       return 500;
    }
    return 500;
}

/** 查询串里的分页参数（非法/越界时回退）。 */
int ParsePageSize(const std::string& text, int fallback, int maxValue = 500) {
    if(text.empty())
        return fallback;
    char* end = nullptr;
    const long value = std::strtol(text.c_str(), &end, 10);
    if(end == text.c_str() || value < 0)
        return fallback;
    return static_cast<int>(std::min<long>(value, maxValue));
}

int StatusForAction(CDownloadManager::TaskAction action) {
    switch(action) {
        case CDownloadManager::TaskAction::Ok:          return 200;
        case CDownloadManager::TaskAction::NotFound:    return 404;
        case CDownloadManager::TaskAction::Denied:      return 403;
        case CDownloadManager::TaskAction::Conflict:    return 409;
        case CDownloadManager::TaskAction::Unavailable: return 503;
        case CDownloadManager::TaskAction::Error:       return 500;
    }
    return 500;
}

} // namespace

void CApiServer::HandleDownloads(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                                 const std::string& query,
                                 uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    auto* manager = dynamic_cast<CDownloadManager*>(m_app->FindModule("download"));
    if(manager == nullptr) {
        SendError(response, 503, "download module not available");
        return;
    }
    User user;
    if(m_authRequired && !Authorize(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    const bool admin = (user.role == "admin");
    const bool writable = user.scope != "read" && user.scope != "ai";

    if(path == "/api/downloads/roots" && msg.method == METHOD::GET) {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "enabled", manager->Enabled());
        cJSON_AddBoolToObject(root, "bt", manager->BtAvailable());
        cJSON_AddBoolToObject(root, "engineReady", manager->EngineReady());
        cJSON* roots = cJSON_CreateArray();
        for(const auto& item : manager->Roots(user)) {
            cJSON* entry = cJSON_CreateObject();
            cJSON_AddStringToObject(entry, "key", item.key.c_str());
            cJSON_AddStringToObject(entry, "label", item.label.c_str());
            cJSON_AddBoolToObject(entry, "writable", item.writable);
            std::error_code ec;
            const fs::space_info space = fs::space(item.path, ec);
            if(!ec) {
                cJSON_AddNumberToObject(entry, "freeBytes",
                                        static_cast<double>(space.available));
                cJSON_AddNumberToObject(entry, "capacityBytes",
                                        static_cast<double>(space.capacity));
            }
            if(admin)
                cJSON_AddStringToObject(entry, "path", item.path.c_str());
            cJSON_AddItemToArray(roots, entry);
        }
        cJSON_AddItemToObject(root, "roots", roots);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/downloads" && msg.method == METHOD::GET) {
        const std::string scope = QueryValue(query, "scope");
        // 下载任务是用户自己的业务数据：管理员也不再查看他人的任务（scope=all 不再生效）
        const bool all = false;
        (void)scope;
        const std::string sort = QueryValue(query, "sort");
        const std::string order = QueryValue(query, "order");
        const int limit = ParsePageSize(QueryValue(query, "limit"), 500);
        const int offset = ParsePageSize(QueryValue(query, "offset"), 0, 1000000);
        std::vector<DownloadTask> tasks;
        std::string error;
        int total = 0;
        if(!manager->ListTasks(user, all, UrlDecode(QueryValue(query, "status")), tasks,
                               error, sort, order, limit, offset, &total)) {
            const bool forbidden = (all && !admin);
            SendError(response, forbidden ? 403 : 400, error.c_str());
            return;
        }
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "enabled", manager->Enabled());
        cJSON_AddBoolToObject(root, "bt", manager->BtAvailable());
        cJSON_AddBoolToObject(root, "engineReady", manager->EngineReady());
        cJSON* arr = cJSON_CreateArray();
        int active = 0;
        for(const auto& task : tasks) {
            if(task.Active())
                ++active;
            cJSON_AddItemToArray(arr, TaskToJson(task, admin, false));
        }
        cJSON_AddNumberToObject(root, "active", active);
        cJSON_AddNumberToObject(root, "total", total);
        cJSON_AddNumberToObject(root, "limit", limit);
        cJSON_AddNumberToObject(root, "offset", offset);
        cJSON_AddItemToObject(root, "tasks", arr);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/downloads" && msg.method == METHOD::POST) {
        if(!writable) {
            SendError(response, 403, "只读令牌不能创建下载任务");
            return;
        }
        if(!manager->Enabled()) {
            SendError(response, 403, "离线下载未启用");
            return;
        }
        if(!manager->EngineReady()) {
            SendError(response, 503, "下载引擎未就绪");
            return;
        }
        CDownloadManager::CreateRequest request;
        std::string error;
        if(!ParseCreateBody(msg.content, request, error)) {
            SendError(response, 400, error.c_str());
            return;
        }
        // 指定本机数据目录属特权操作（读取任意本地路径），仅管理员
        if(!request.btDataDir.empty() && !admin) {
            SendError(response, 403, "仅管理员可指定已下载数据目录");
            return;
        }
        int64_t id = 0;
        const auto result = manager->CreateTask(user, request, id, error);
        if(result != CDownloadManager::CreateResult::Ok) {
            if(result == CDownloadManager::CreateResult::Error)
                LINAS_WARN("创建离线下载任务失败: %s", error.c_str());
            SendError(response, StatusForCreate(result), error.c_str());
            return;
        }
        cJSON* root = cJSON_CreateObject();
        cJSON_AddNumberToObject(root, "id", static_cast<double>(id));
        cJSON_AddStringToObject(root, "status",
                                request.paused ? "paused" : "queued");
        SendJson(response, root, 201);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/downloads/import/apps" && msg.method == METHOD::GET) {
        if(!admin) {
            SendError(response, 403, "仅管理员可导入下载任务");
            return;
        }
        cJSON* root = cJSON_CreateObject();
        cJSON* apps = cJSON_CreateArray();
        for(const auto& app : manager->DetectImportApps()) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "id", app.id.c_str());
            cJSON_AddStringToObject(node, "name", app.name.c_str());
            cJSON_AddStringToObject(node, "dir", app.dir.c_str());
            cJSON_AddStringToObject(node, "dataDir", app.dataDir.c_str());
            cJSON_AddBoolToObject(node, "available", !app.dir.empty());
            cJSON* dirs = cJSON_CreateArray();
            for(const auto& d : app.dirs)
                cJSON_AddItemToArray(dirs, cJSON_CreateString(d.c_str()));
            cJSON_AddItemToObject(node, "dirs", dirs);
            cJSON_AddItemToArray(apps, node);
        }
        cJSON_AddItemToObject(root, "apps", apps);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/downloads/import/scan" && msg.method == METHOD::POST) {
        if(!admin) {
            SendError(response, 403, "仅管理员可导入下载任务");
            return;
        }
        std::string dir, appId;
        {
            cJSON* root = cJSON_Parse(msg.content.c_str());
            if(root != nullptr) {
                auto str = [root](const char* key) {
                    cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
                    return (cJSON_IsString(item) && item->valuestring)
                        ? std::string(item->valuestring) : std::string();
                };
                dir = str("dir");
                appId = str("app");
                cJSON_Delete(root);
            }
        }
        std::string dataDir;
        if(!appId.empty()) {
            bool found = false;
            for(const auto& app : manager->DetectImportApps()) {
                if(app.id != appId) continue;
                found = true;
                if(app.dir.empty()) {
                    SendError(response, 404, "未找到该应用的下载目录");
                    return;
                }
                dir = app.dir;
                dataDir = app.dataDir;
                break;
            }
            if(!found) {
                SendError(response, 400, ("未知应用: " + appId).c_str());
                return;
            }
        }
        if(dir.empty()) {
            SendError(response, 400, "缺少目录或应用");
            return;
        }
        std::vector<CDownloadManager::QbScanItem> items;
        std::string error;
        if(!manager->ScanImportDir(dir, dataDir, items, error)) {
            SendError(response, 400, error.c_str());
            return;
        }
        cJSON* out = cJSON_CreateObject();
        cJSON_AddStringToObject(out, "dir", dir.c_str());
        cJSON_AddStringToObject(out, "dataDir", dataDir.c_str());
        cJSON* arr = cJSON_CreateArray();
        for(const auto& item : items) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "hash", item.hash.c_str());
            cJSON_AddStringToObject(node, "infoHash", item.infoHash.c_str());
            cJSON_AddStringToObject(node, "name", item.name.c_str());
            cJSON_AddNumberToObject(node, "totalBytes",
                                    static_cast<double>(item.totalBytes));
            cJSON_AddNumberToObject(node, "haveBytes",
                                    static_cast<double>(item.haveBytes));
            cJSON_AddStringToObject(node, "savePath", item.savePath.c_str());
            cJSON_AddNumberToObject(node, "fileCount", item.fileCount);
            cJSON_AddBoolToObject(node, "hasResume", item.hasResume);
            cJSON_AddStringToObject(node, "error", item.error.c_str());
            cJSON_AddItemToArray(arr, node);
        }
        cJSON_AddItemToObject(out, "items", arr);
        SendJson(response, out);
        cJSON_Delete(out);
        return;
    }

    if(path == "/api/downloads/import" && msg.method == METHOD::POST) {
        if(!admin) {
            SendError(response, 403, "仅管理员可导入下载任务");
            return;
        }
        std::string dir, dataDir, torrent, magnet, destRoot, destPath;
        std::vector<std::string> keys;
        {
            cJSON* root = cJSON_Parse(msg.content.c_str());
            if(root != nullptr) {
                auto str = [root](const char* key) {
                    cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
                    return (cJSON_IsString(item) && item->valuestring)
                        ? std::string(item->valuestring) : std::string();
                };
                dir = str("dir");
                dataDir = str("dataDir");
                torrent = str("torrent");
                magnet = str("source");
                destRoot = str("destRoot");
                destPath = str("destPath");
                const cJSON* arr = cJSON_GetObjectItemCaseSensitive(root, "hashes");
                if(cJSON_IsArray(arr)) {
                    const cJSON* item = nullptr;
                    cJSON_ArrayForEach(item, arr) {
                        if(cJSON_IsString(item) && item->valuestring)
                            keys.emplace_back(item->valuestring);
                    }
                }
                cJSON_Delete(root);
            }
        }
        if(keys.size() > 64) {
            SendError(response, 400, "一次最多导入 64 项");
            return;
        }
        if(dir.empty()) {
            SendError(response, 400, "缺少导入目录");
            return;
        }
        std::vector<CDownloadManager::QbImportResult> results;
        std::string error;
        if(!manager->ImportGeneric(user, dir, dataDir, keys, torrent, magnet,
                                   destRoot, destPath, results, error)) {
            SendError(response, 400, error.c_str());
            return;
        }
        cJSON* out = cJSON_CreateObject();
        cJSON* arr = cJSON_CreateArray();
        for(const auto& item : results) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "hash", item.hash.c_str());
            cJSON_AddBoolToObject(node, "ok", item.ok);
            cJSON_AddNumberToObject(node, "id", static_cast<double>(item.id));
            cJSON_AddStringToObject(node, "name", item.name.c_str());
            cJSON_AddStringToObject(node, "error", item.error.c_str());
            cJSON_AddItemToArray(arr, node);
        }
        cJSON_AddItemToObject(out, "results", arr);
        SendJson(response, out);
        cJSON_Delete(out);
        return;
    }

    if(path == "/api/downloads/qb/scan" && msg.method == METHOD::POST) {
        // 扫描 qBittorrent BT_backup 目录（管理员；读取任意本机路径属特权操作）
        if(!admin) {
            SendError(response, 403, "仅管理员可导入 qBittorrent 任务");
            return;
        }
        cJSON* root = cJSON_Parse(msg.content.c_str());
        const cJSON* dirItem =
            root ? cJSON_GetObjectItemCaseSensitive(root, "dir") : nullptr;
        const std::string dir = (cJSON_IsString(dirItem) && dirItem->valuestring)
            ? std::string(dirItem->valuestring) : std::string();
        cJSON_Delete(root);
        std::vector<CDownloadManager::QbScanItem> items;
        std::string error;
        if(!manager->ScanQbDir(dir, items, error)) {
            SendError(response, 400, error.c_str());
            return;
        }
        cJSON* out = cJSON_CreateObject();
        cJSON* arr = cJSON_CreateArray();
        for(const auto& item : items) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "hash", item.hash.c_str());
            cJSON_AddStringToObject(node, "name", item.name.c_str());
            cJSON_AddNumberToObject(node, "totalBytes",
                                    static_cast<double>(item.totalBytes));
            cJSON_AddNumberToObject(node, "haveBytes",
                                    static_cast<double>(item.haveBytes));
            cJSON_AddStringToObject(node, "savePath", item.savePath.c_str());
            cJSON_AddNumberToObject(node, "fileCount", item.fileCount);
            cJSON_AddStringToObject(node, "error", item.error.c_str());
            cJSON_AddItemToArray(arr, node);
        }
        cJSON_AddItemToObject(out, "items", arr);
        SendJson(response, out);
        cJSON_Delete(out);
        return;
    }

    if(path == "/api/downloads/qb/import" && msg.method == METHOD::POST) {
        if(!admin) {
            SendError(response, 403, "仅管理员可导入 qBittorrent 任务");
            return;
        }
        std::string dir, destRoot, destPath;
        bool keepInPlace = true;
        std::vector<std::string> hashes;
        {
            cJSON* root = cJSON_Parse(msg.content.c_str());
            if(root != nullptr) {
                auto str = [root](const char* key) {
                    cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
                    return (cJSON_IsString(item) && item->valuestring)
                        ? std::string(item->valuestring) : std::string();
                };
                dir = str("dir");
                destRoot = str("destRoot");
                destPath = str("destPath");
                const cJSON* kip =
                    cJSON_GetObjectItemCaseSensitive(root, "keepInPlace");
                if(cJSON_IsBool(kip))
                    keepInPlace = cJSON_IsTrue(kip);
                const cJSON* arr =
                    cJSON_GetObjectItemCaseSensitive(root, "hashes");
                if(cJSON_IsArray(arr)) {
                    const cJSON* item = nullptr;
                    cJSON_ArrayForEach(item, arr) {
                        if(cJSON_IsString(item) && item->valuestring)
                            hashes.emplace_back(item->valuestring);
                    }
                }
                cJSON_Delete(root);
            }
        }
        if(dir.empty() || hashes.empty()) {
            SendError(response, 400, "缺少 dir 或 hashes");
            return;
        }
        if(hashes.size() > 64) {
            SendError(response, 400, "一次最多导入 64 项");
            return;
        }
        std::vector<CDownloadManager::QbImportResult> results;
        std::string error;
        if(!manager->ImportQbTasks(user, dir, hashes, destRoot, destPath,
                                   keepInPlace, results, error)) {
            SendError(response, 400, error.c_str());
            return;
        }
        cJSON* out = cJSON_CreateObject();
        cJSON* arr = cJSON_CreateArray();
        for(const auto& item : results) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "hash", item.hash.c_str());
            cJSON_AddBoolToObject(node, "ok", item.ok);
            cJSON_AddNumberToObject(node, "id", static_cast<double>(item.id));
            cJSON_AddStringToObject(node, "name", item.name.c_str());
            cJSON_AddStringToObject(node, "error", item.error.c_str());
            cJSON_AddItemToArray(arr, node);
        }
        cJSON_AddItemToObject(out, "results", arr);
        SendJson(response, out);
        cJSON_Delete(out);
        return;
    }

    if(path == "/api/downloads/session/port-test" && msg.method == METHOD::POST) {
        if(!admin) {
            SendError(response, 403, "需要管理员权限");
            return;
        }
        if(!manager->BtAvailable()) {
            SendError(response, 503, "BT 未启用");
            return;
        }
        const CBtEngine::SessionInfo info = manager->BtSessionInfo();
        const std::vector<std::string> locals = LocalIpv4List();
        // NAT 判定：libtorrent 观测到的外部地址 == 本机某地址 → 有公网；
        // 是 CGNAT/私网段 → 运营商大内网（端口转发无效）；
        // 是其它公网地址 → 有公网出口但本机在路由器后（需要端口转发）；
        // 尚未观测到 → DHT 未连通或刚启动
        std::string natKind = "unknown";
        bool isLocal = false;
        for(const auto& ip : locals)
            if(ip == info.externalIp) { isLocal = true; break; }
        if(!info.externalIp.empty())
            natKind = isLocal ? "public"
                : (IsPrivateOrCgnat(info.externalIp) ? "cgnat" : "nat");
        // 可连接性结论：映射成功 / 有公网且已转发 → 可被动连接
        const bool upnpOk = info.natLog.rfind("UPnP/NAT-PMP 映射成功", 0) == 0;
        std::string advice;
        if(natKind == "public")
            advice = "本机直接持有公网地址；确认防火墙放行 " +
                     std::to_string(info.listenPort) + " 的 TCP/UDP 即完全可连接。";
        else if(natKind == "nat")
            advice = "路由器有公网出口：在路由器把外部 " +
                     std::to_string(info.listenPort) +
                     " 的 TCP+UDP 转发到本机 " +
                     (locals.empty() ? std::string("本机IP") : locals.front()) +
                     "，即可完全可连接（UPnP: " +
                     (info.natLog.empty() ? "尚无结果" : info.natLog) + "）。";
        else if(natKind == "cgnat")
            advice = "出口是运营商大内网（100.64/10 等私网段），端口转发无效；"
                     "只能靠 DHT/PEX 主动连接，建议改用 IPv6 或内网穿透。";
        else
            advice = "尚未观测到外部地址（刚启动或 DHT 未连通），稍后再试。";
        cJSON* root = cJSON_CreateObject();
        cJSON_AddNumberToObject(root, "listenPort",
                                static_cast<double>(info.listenPort));
        cJSON_AddStringToObject(root, "externalIp", info.externalIp.c_str());
        cJSON* lanArr = cJSON_CreateArray();
        for(const auto& ip : locals)
            cJSON_AddItemToArray(lanArr, cJSON_CreateString(ip.c_str()));
        cJSON_AddItemToObject(root, "lanIps", lanArr);
        cJSON_AddStringToObject(root, "nat", natKind.c_str());
        cJSON_AddStringToObject(root, "upnpLog", info.natLog.c_str());
        cJSON_AddNumberToObject(root, "dhtNodes",
                                static_cast<double>(info.dhtNodes));
        cJSON_AddBoolToObject(root, "dht", info.dht);
        cJSON_AddStringToObject(root, "advice", advice.c_str());
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/downloads/batch" && msg.method == METHOD::POST) {
        if(!writable) {
            SendError(response, 403, "只读令牌不能操作下载任务");
            return;
        }
        const std::string action = JsonString(msg.content, "action");
        const std::string status = JsonString(msg.content, "status");
        const bool deleteData = JsonBool(msg.content, "deleteData");
        std::vector<std::string> batchUrls;
        bool batchReplace = false;
        {
            cJSON* body = cJSON_Parse(msg.content.c_str());
            if(body != nullptr) {
                cJSON* list = cJSON_GetObjectItemCaseSensitive(body, "urls");
                if(cJSON_IsArray(list)) {
                    cJSON* item = nullptr;
                    cJSON_ArrayForEach(item, list) {
                        if(cJSON_IsString(item) && item->valuestring != nullptr &&
                           *item->valuestring)
                            batchUrls.emplace_back(item->valuestring);
                    }
                }
                batchReplace = cJSON_IsTrue(
                    cJSON_GetObjectItemCaseSensitive(body, "replace"));
                cJSON_Delete(body);
            }
        }
        int affected = 0;
        std::string error;
        const auto result = manager->BatchAction(user, action, status, deleteData,
                                                 affected, error, batchUrls,
                                                 batchReplace);
        if(result != CDownloadManager::TaskAction::Ok) {
            SendError(response, StatusForAction(result), error.c_str());
            return;
        }
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "action", action.c_str());
        cJSON_AddNumberToObject(root, "affected", affected);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/downloads/session") {
        if(!admin) {
            SendError(response, 403, "需要管理员权限");
            return;
        }
        if(msg.method == METHOD::GET) {
            const CBtEngine::SessionInfo info = manager->BtSessionInfo();
            cJSON* root = cJSON_CreateObject();
            cJSON_AddBoolToObject(root, "available", info.available);
            cJSON_AddStringToObject(root, "version", info.version.c_str());
            cJSON_AddNumberToObject(root, "listenPort", info.listenPort);
            cJSON_AddNumberToObject(root, "connections", info.connections);
            cJSON_AddNumberToObject(root, "torrents", info.torrents);
            cJSON_AddNumberToObject(root, "downloadRate",
                                    static_cast<double>(info.downloadRate));
            cJSON_AddNumberToObject(root, "uploadRate",
                                    static_cast<double>(info.uploadRate));
            cJSON_AddNumberToObject(root, "downloadLimit",
                                    static_cast<double>(info.downloadLimit));
            cJSON_AddNumberToObject(root, "uploadLimit",
                                    static_cast<double>(info.uploadLimit));
            cJSON_AddNumberToObject(root, "altDownloadLimit",
                                    static_cast<double>(info.altDownloadLimit));
            cJSON_AddNumberToObject(root, "altUploadLimit",
                                    static_cast<double>(info.altUploadLimit));
            cJSON_AddBoolToObject(root, "altSpeed", info.altSpeed);
            cJSON_AddBoolToObject(root, "dht", info.dht);
            cJSON_AddBoolToObject(root, "lsd", info.lsd);
            cJSON_AddBoolToObject(root, "upnp", info.upnp);
            cJSON_AddBoolToObject(root, "natpmp", info.natpmp);
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        if(msg.method == METHOD::POST) {
            if(!writable) {
                SendError(response, 403, "只读令牌不能修改 BT 设置");
                return;
            }
            const auto downloadLimit =
                static_cast<int64_t>(JsonUint(msg.content, "downloadLimit"));
            const auto uploadLimit =
                static_cast<int64_t>(JsonUint(msg.content, "uploadLimit"));
            const auto altDownloadLimit =
                static_cast<int64_t>(JsonUint(msg.content, "altDownloadLimit"));
            const auto altUploadLimit =
                static_cast<int64_t>(JsonUint(msg.content, "altUploadLimit"));
            std::string error;
            const auto result = manager->ApplyBtSessionConfig(
                user, downloadLimit, uploadLimit, altDownloadLimit, altUploadLimit,
                JsonBool(msg.content, "altSpeed"), JsonBool(msg.content, "dht"), error);
            if(result != CDownloadManager::TaskAction::Ok) {
                SendError(response, StatusForAction(result), error.c_str());
                return;
            }
            SendOk(response, 200, "updated");
            return;
        }
        SendError(response, 405, "method not allowed");
        return;
    }

    if(path.rfind(kDownloadsPrefix, 0) == 0) {
        std::string rest = path.substr(std::strlen(kDownloadsPrefix));
        while(!rest.empty() && rest.back() == '/')
            rest.pop_back();
        const size_t slash = rest.find('/');
        const std::string idText = slash == std::string::npos ? rest : rest.substr(0, slash);
        const std::string action = slash == std::string::npos ? std::string()
                                                              : rest.substr(slash + 1);
        if(!IsDigits(idText)) {
            SendError(response, 404, "not found");
            return;
        }
        const int64_t id = std::atoll(idText.c_str());

        if(action.empty() && msg.method == METHOD::GET) {
            DownloadTask task;
            std::string error;
            switch(manager->GetTask(user, id, task, error)) {
                case CDownloadManager::TaskAccess::Ok:
                    break;
                case CDownloadManager::TaskAccess::NotFound:
                    SendError(response, 404, error.c_str());
                    return;
                case CDownloadManager::TaskAccess::Denied:
                    SendError(response, 403, error.c_str());
                    return;
                case CDownloadManager::TaskAccess::Error:
                    SendError(response, 503, error.c_str());
                    return;
            }
            cJSON* root = TaskToJson(task, admin, true);
            if(task.kind == "bt") {
                CBtEngine::TorrentSnapshot snapshot;
                if(manager->GetTorrentSnapshot(id, snapshot)) {
                    cJSON_AddStringToObject(root, "btState", snapshot.state.c_str());
                    cJSON_AddBoolToObject(root, "seeding",
                                          snapshot.finished && !snapshot.seedDone);
                    cJSON* trackers = cJSON_CreateArray();
                    for(const auto& tracker : snapshot.trackers)
                        cJSON_AddItemToArray(trackers, cJSON_CreateString(tracker.c_str()));
                    cJSON_AddItemToObject(root, "trackers", trackers);
                    cJSON* peers = cJSON_CreateArray();
                    for(const auto& peer : snapshot.peers) {
                        cJSON* entry = cJSON_CreateObject();
                        cJSON_AddStringToObject(entry, "address", peer.address.c_str());
                        cJSON_AddStringToObject(entry, "client", peer.client.c_str());
                        cJSON_AddNumberToObject(entry, "downloadRate",
                                                static_cast<double>(peer.downloadRate));
                        cJSON_AddNumberToObject(entry, "uploadRate",
                                                static_cast<double>(peer.uploadRate));
                        cJSON_AddNumberToObject(entry, "downloaded",
                                                static_cast<double>(peer.downloaded));
                        cJSON_AddNumberToObject(entry, "uploaded",
                                                static_cast<double>(peer.uploaded));
                        cJSON_AddNumberToObject(entry, "progress", peer.progress);
                        cJSON_AddBoolToObject(entry, "seed", peer.seed);
                        cJSON_AddItemToArray(peers, entry);
                    }
                    cJSON_AddItemToObject(root, "peers", peers);
                }
            }
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }

        std::string error;
        CDownloadManager::TaskAction result = CDownloadManager::TaskAction::NotFound;
        if(action.empty() && msg.method == METHOD::DEL) {
            const std::string deleteData = QueryValue(query, "deleteData");
            const bool wipe = deleteData == "1" || deleteData == "true";
            result = manager->RemoveTask(user, id, wipe, error);
        } else if(action == "pause" && msg.method == METHOD::POST) {
            result = manager->PauseTask(user, id, error);
        } else if(action == "resume" && msg.method == METHOD::POST) {
            result = manager->ResumeTask(user, id, error);
        } else if(action == "retry" && msg.method == METHOD::POST) {
            result = manager->RetryTask(user, id, error);
        } else if(action == "cancel" && msg.method == METHOD::POST) {
            result = manager->CancelTask(user, id, error);
        } else if(action == "limits" && msg.method == METHOD::POST) {
            const auto downloadLimit = static_cast<int64_t>(JsonUint(msg.content, "downloadLimit"));
            const auto uploadLimit = static_cast<int64_t>(JsonUint(msg.content, "uploadLimit"));
            result = manager->SetTaskLimits(user, id, downloadLimit, uploadLimit, error);
        } else if(action == "files" && msg.method == METHOD::POST) {
            std::vector<int> selected;
            cJSON* body = cJSON_Parse(msg.content.c_str());
            cJSON* list = body != nullptr
                              ? cJSON_GetObjectItemCaseSensitive(body, "selected")
                              : nullptr;
            if(!cJSON_IsArray(list)) {
                cJSON_Delete(body);
                SendError(response, 400, "selected 必须是文件索引数组");
                return;
            }
            cJSON* item = nullptr;
            cJSON_ArrayForEach(item, list) {
                if(cJSON_IsNumber(item))
                    selected.push_back(static_cast<int>(item->valuedouble));
            }
            cJSON_Delete(body);
            result = manager->SetFileSelection(user, id, selected, error);
        } else if(action == "trackers" && msg.method == METHOD::POST) {
            std::vector<std::string> urls;
            bool replace = false;
            std::vector<std::string> merged;
            cJSON* body = cJSON_Parse(msg.content.c_str());
            cJSON* list = body != nullptr
                              ? cJSON_GetObjectItemCaseSensitive(body, "urls")
                              : nullptr;
            if(!cJSON_IsArray(list)) {
                cJSON_Delete(body);
                SendError(response, 400, "urls 必须是 tracker URL 数组");
                return;
            }
            cJSON* item = nullptr;
            cJSON_ArrayForEach(item, list) {
                if(cJSON_IsString(item) && item->valuestring != nullptr &&
                   *item->valuestring)
                    urls.emplace_back(item->valuestring);
            }
            if(body != nullptr) {
                const cJSON* rep =
                    cJSON_GetObjectItemCaseSensitive(body, "replace");
                replace = cJSON_IsTrue(rep);
                cJSON_Delete(body);
            }
            std::vector<std::string> mergedOut;
            result = manager->AddTaskTrackers(user, id, urls, replace, mergedOut,
                                              error);
            cJSON* out = cJSON_CreateObject();
            cJSON* outArr = cJSON_CreateArray();
            for(const auto& u : mergedOut)
                cJSON_AddItemToArray(outArr, cJSON_CreateString(u.c_str()));
            cJSON_AddItemToObject(out, "trackers", outArr);
            SendJson(response, out);
            cJSON_Delete(out);
            return;
        } else {
            SendError(response, 404, "not found");
            return;
        }

        if(result != CDownloadManager::TaskAction::Ok) {
            SendError(response, StatusForAction(result), error.c_str());
            return;
        }
        SendOk(response, 200, action.empty() ? "deleted" : action.c_str());
        return;
    }

    SendError(response, 404, "not found");
}

} // namespace linas

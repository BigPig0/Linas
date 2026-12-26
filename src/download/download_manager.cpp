#include "download_manager.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <ctime>
#include <fstream>
#include <sstream>

#include <cJSON.h>

#include "application.h"
#include "auth_manager.h"
#include "base64.h"
#include "config.h"
#include "download_store.h"
#include "event_bus.h"
#include "fs_service.h"
#include "http_engine.h"
#include "crypto/sha256.h"
#include "log.h"
#include "media_library.h"
#include "module_registry.h"
#include "mount_manager.h"
#include "notify.h"
#include "scheduler.h"
#include "share_manager.h"
#include "share_path.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

int64_t Now() {
    return static_cast<int64_t>(std::time(nullptr));
}

std::atomic<uint64_t> g_tempTorrentSeq{1};

int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string ToLower(std::string text) {
    for(char& c : text)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

std::string Trim(const std::string& text) {
    const size_t begin = text.find_first_not_of(" \t\r\n");
    if(begin == std::string::npos)
        return std::string();
    const size_t end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

bool StartsWithNoCase(const std::string& text, const std::string& prefix) {
    return text.size() >= prefix.size()
           && ToLower(text.substr(0, prefix.size())) == prefix;
}

/** 归一化目标根内的相对目录（去掉首尾 '/' 与 "."）。 */
std::string NormalizeRel(std::string rel) {
    while(!rel.empty() && rel.front() == '/')
        rel.erase(rel.begin());
    while(!rel.empty() && rel.back() == '/')
        rel.pop_back();
    if(rel == ".")
        return std::string();
    const fs::path normalized = fs::path(rel).lexically_normal();
    if(normalized == ".")
        return std::string();
    return normalized.string();
}

std::string PercentDecode(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for(size_t i = 0; i < text.size(); ++i) {
        if(text[i] == '%' && i + 2 < text.size()
           && std::isxdigit(static_cast<unsigned char>(text[i + 1]))
           && std::isxdigit(static_cast<unsigned char>(text[i + 2]))) {
            const std::string hex = text.substr(i + 1, 2);
            out.push_back(static_cast<char>(std::stoi(hex, nullptr, 16)));
            i += 2;
        } else {
            out.push_back(text[i]);
        }
    }
    return out;
}

/** HTTP URL 的末段作为默认文件名。 */
std::string NameFromUrl(const std::string& url) {
    std::string path = url;
    const size_t stop = path.find_first_of("?#");
    if(stop != std::string::npos)
        path = path.substr(0, stop);
    const size_t slash = path.find_last_of('/');
    std::string name = (slash == std::string::npos) ? path : path.substr(slash + 1);
    return PercentDecode(name);
}

bool LooksLikeBase64(const std::string& text) {
    if(text.empty())
        return false;
    for(char c : text) {
        const auto uc = static_cast<unsigned char>(c);
        const bool ok = (uc >= 'A' && uc <= 'Z') || (uc >= 'a' && uc <= 'z')
                        || (uc >= '0' && uc <= '9') || c == '+' || c == '/'
                        || c == '=' || c == '\r' || c == '\n';
        if(!ok)
            return false;
    }
    return true;
}

std::string BuildOptionsJson(const CDownloadManager::CreateRequest& request,
                             bool seedAfterComplete) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "sequential", request.sequential);
    cJSON_AddNumberToObject(root, "downloadLimit",
                            static_cast<double>(request.downloadLimit));
    cJSON_AddNumberToObject(root, "uploadLimit",
                            static_cast<double>(request.uploadLimit));
    cJSON_AddBoolToObject(root, "seedAfterComplete", seedAfterComplete);
    if(request.seedRatioLimit >= 0)
        cJSON_AddNumberToObject(root, "seedRatioLimit", request.seedRatioLimit);
    if(request.seedTimeLimit >= 0)
        cJSON_AddNumberToObject(root, "seedTimeLimit", request.seedTimeLimit);
    if(!request.userAgent.empty())
        cJSON_AddStringToObject(root, "userAgent", request.userAgent.c_str());
    if(!request.referer.empty())
        cJSON_AddStringToObject(root, "referer", request.referer.c_str());
    if(!request.sha256.empty())
        cJSON_AddStringToObject(root, "sha256", request.sha256.c_str());
    char* text = cJSON_PrintUnformatted(root);
    std::string out = text != nullptr ? text : "{}";
    if(text != nullptr)
        cJSON_free(text);
    cJSON_Delete(root);
    return out;
}

/** 单文件直链的 `.part`：<暂存目录>/<清洗后的任务名>.part */
std::string PartPathOf(const DownloadTask& task) {
    const std::string name = SanitizeName(task.name, task.id);
    return (fs::path(task.stagingPath) / (name + ".part")).string();
}

/** base64 解码（种子文件上传）；非法输入返回空串。 */
std::string DecodeBase64(const std::string& text) {
    size_t outLen = 0;
    const std::string data = crypto::Base64::Decode(text, outLen);
    if(data.size() != outLen)
        return std::string();
    return data;
}

/** options_json 里的布尔项（缺失/非法时返回 fallback）。 */
bool OptionBool(const std::string& json, const char* key, bool fallback) {
    if(json.empty())
        return fallback;
    cJSON* root = cJSON_Parse(json.c_str());
    if(root == nullptr)
        return fallback;
    cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
    const bool value = cJSON_IsBool(item) ? cJSON_IsTrue(item) : fallback;
    cJSON_Delete(root);
    return value;
}

/** options_json 里的字符串项（缺失/非字符串返回空串）。 */
std::string OptionText(const std::string& json, const char* key) {
    if(json.empty())
        return std::string();
    cJSON* root = cJSON_Parse(json.c_str());
    if(root == nullptr)
        return std::string();
    cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
    std::string value;
    if(cJSON_IsString(item) && item->valuestring != nullptr)
        value = item->valuestring;
    cJSON_Delete(root);
    return value;
}

/** options_json 里的数值项（缺失/非法时返回 fallback）。 */
double JsonNumber(const std::string& json, const char* key, double fallback) {
    if(json.empty())
        return fallback;
    cJSON* root = cJSON_Parse(json.c_str());
    if(root == nullptr)
        return fallback;
    cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
    const double value = cJSON_IsNumber(item) ? item->valuedouble : fallback;
    cJSON_Delete(root);
    return value;
}

/** 读 options_json 里的字符串数组（extraTrackers 用）。 */
std::vector<std::string> JsonStringArray(const std::string& json, const char* key) {
    std::vector<std::string> out;
    cJSON* root = cJSON_Parse(json.c_str());
    if(root == nullptr)
        return out;
    const cJSON* arr = cJSON_GetObjectItemCaseSensitive(root, key);
    if(cJSON_IsArray(arr)) {
        const cJSON* item = nullptr;
        cJSON_ArrayForEach(item, arr) {
            if(cJSON_IsString(item) && item->valuestring != nullptr)
                out.emplace_back(item->valuestring);
        }
    }
    cJSON_Delete(root);
    return out;
}

/** 递归统计目录内普通文件大小（不跟随符号链接）。 */
uint64_t TreeSize(const fs::path& path, std::error_code& ec) {
    uint64_t total = 0;
    if(fs::is_regular_file(path, ec))
        return fs::file_size(path, ec);
    if(!fs::is_directory(path, ec))
        return 0;
    for(fs::recursive_directory_iterator it(path, ec), end; it != end; it.increment(ec)) {
        if(ec)
            break;
        if(it->is_regular_file(ec))
            total += it->file_size(ec);
    }
    return total;
}

bool EqualsIgnoreCase(const std::string& a, const std::string& b) {
    if(a.size() != b.size())
        return false;
    for(size_t i = 0; i < a.size(); ++i) {
        if(std::tolower(static_cast<unsigned char>(a[i]))
           != std::tolower(static_cast<unsigned char>(b[i])))
            return false;
    }
    return true;
}

/** 同盘 rename；跨盘时复制后删除源（保留目录结构）。 */
bool MovePath(const fs::path& from, const fs::path& to, std::string& error) {
    std::error_code ec;
    fs::rename(from, to, ec);
    if(!ec)
        return true;
    ec.clear();
    if(fs::is_directory(from, ec)) {
        fs::copy(from, to, fs::copy_options::recursive | fs::copy_options::copy_symlinks,
                 ec);
        if(ec) {
            error = "复制目录失败: " + ec.message();
            return false;
        }
        fs::remove_all(from, ec);
        if(ec) {
            error = "清理源目录失败: " + ec.message();
            return false;
        }
        return true;
    }
    fs::copy_file(from, to, fs::copy_options::overwrite_existing, ec);
    if(ec) {
        error = "复制文件失败: " + ec.message();
        return false;
    }
    fs::remove(from, ec);
    if(ec) {
        error = "清理源文件失败: " + ec.message();
        return false;
    }
    return true;
}

/** 改写 options_json 中的限速字段（保留其它字段）。 */
/** 把 extraTrackers / trackersReplace 写进 options_json（保留其余键）。 */
std::string WithTrackers(const std::string& optionsJson,
                         const std::vector<std::string>& urls, bool replace) {
    cJSON* root = cJSON_Parse(optionsJson.c_str());
    if(root == nullptr || !cJSON_IsObject(root)) {
        if(root != nullptr)
            cJSON_Delete(root);
        root = cJSON_CreateObject();
    }
    cJSON_Delete(cJSON_DetachItemFromObjectCaseSensitive(root, "extraTrackers"));
    cJSON_Delete(cJSON_DetachItemFromObjectCaseSensitive(root, "trackersReplace"));
    cJSON* arr = cJSON_CreateArray();
    for(const auto& u : urls)
        cJSON_AddItemToArray(arr, cJSON_CreateString(u.c_str()));
    cJSON_AddItemToObject(root, "extraTrackers", arr);
    cJSON_AddBoolToObject(root, "trackersReplace", replace);
    char* printed = cJSON_PrintUnformatted(root);
    std::string out = printed != nullptr ? printed : "{}";
    cJSON_free(printed);
    cJSON_Delete(root);
    return out;
}

/** 在 options_json 里打 externalDataDir 标记（保留其余键）。 */
std::string WithExternalFlag(const std::string& optionsJson) {
    cJSON* root = cJSON_Parse(optionsJson.c_str());
    if(root == nullptr || !cJSON_IsObject(root)) {
        if(root != nullptr)
            cJSON_Delete(root);
        root = cJSON_CreateObject();
    }
    cJSON_Delete(cJSON_DetachItemFromObjectCaseSensitive(root, "externalDataDir"));
    cJSON_AddBoolToObject(root, "externalDataDir", true);
    char* printed = cJSON_PrintUnformatted(root);
    std::string out = printed != nullptr ? printed : "{}";
    cJSON_free(printed);
    cJSON_Delete(root);
    return out;
}

/** options_json 写入直下/子目录/续传选项（保留其余键）。 */
std::string WithDirectOptions(const std::string& optionsJson, bool createFolder,
                              bool resumeExisting) {
    cJSON* root = cJSON_Parse(optionsJson.c_str());
    if(root == nullptr || !cJSON_IsObject(root)) {
        if(root != nullptr)
            cJSON_Delete(root);
        root = cJSON_CreateObject();
    }
    cJSON_Delete(cJSON_DetachItemFromObjectCaseSensitive(root, "direct"));
    cJSON_Delete(cJSON_DetachItemFromObjectCaseSensitive(root, "createFolder"));
    cJSON_Delete(cJSON_DetachItemFromObjectCaseSensitive(root, "resume"));
    cJSON_AddBoolToObject(root, "direct", true);
    cJSON_AddBoolToObject(root, "createFolder", createFolder);
    cJSON_AddBoolToObject(root, "resume", resumeExisting);
    char* printed = cJSON_PrintUnformatted(root);
    std::string out = printed != nullptr ? printed : "{}";
    cJSON_free(printed);
    cJSON_Delete(root);
    return out;
}

std::string WithLimits(const std::string& optionsJson, int64_t downloadLimit,
                       int64_t uploadLimit) {
    cJSON* root = cJSON_Parse(optionsJson.empty() ? "{}" : optionsJson.c_str());
    if(root == nullptr)
        root = cJSON_CreateObject();
    cJSON_DeleteItemFromObjectCaseSensitive(root, "downloadLimit");
    cJSON_DeleteItemFromObjectCaseSensitive(root, "uploadLimit");
    cJSON_AddNumberToObject(root, "downloadLimit", static_cast<double>(downloadLimit));
    cJSON_AddNumberToObject(root, "uploadLimit", static_cast<double>(uploadLimit));
    char* text = cJSON_PrintUnformatted(root);
    std::string out = text != nullptr ? text : "{}";
    if(text != nullptr)
        cJSON_free(text);
    cJSON_Delete(root);
    return out;
}

} // namespace

CDownloadManager::CDownloadManager() = default;
CDownloadManager::~CDownloadManager() = default;

void CDownloadManager::ReloadConfig() {
    LoadSettings();
}

void CDownloadManager::LoadSettings() {
    m_settings.enabled = CConfig::GetBool("Download", "enable", false);
    m_settings.roots = ParseRootWhitelist(CConfig::Get("Download", "roots", ""));
    m_settings.maxActive =
        std::max(0, CConfig::GetInt("Download", "maxActive", 3));
    m_settings.maxActivePerUser =
        std::max(0, CConfig::GetInt("Download", "maxActivePerUser", 1));
    m_settings.listenPort = CConfig::GetInt("Download", "listenPort", 6881);
    m_settings.listenPortMax = CConfig::GetInt("Download", "listenPortMax", 6891);
    m_settings.dht = CConfig::GetBool("Download", "dht", true);
    m_settings.pex = CConfig::GetBool("Download", "pex", true);
    m_settings.lsd = CConfig::GetBool("Download", "lsd", true);
    m_settings.upnp = CConfig::GetBool("Download", "upnp", true);
    m_settings.natpmp = CConfig::GetBool("Download", "natpmp", true);
    m_settings.encryption = CConfig::Get("Download", "encryption", "preferred");
    m_settings.downloadLimit = CConfig::GetInt("Download", "downloadLimit", 0);
    m_settings.uploadLimit = CConfig::GetInt("Download", "uploadLimit", 0);
    m_settings.altDownloadLimit = CConfig::GetInt("Download", "altDownloadLimit", 0);
    m_settings.altUploadLimit = CConfig::GetInt("Download", "altUploadLimit", 0);
    m_settings.altSpeedEnabled = CConfig::GetBool("Download", "altSpeedEnabled", false);
    m_settings.seedAfterComplete = CConfig::GetBool("Download", "seedAfterComplete", false);
    m_settings.seedRatioLimit =
        std::atof(CConfig::Get("Download", "seedRatioLimit", "1.0").c_str());
    m_settings.seedTimeLimit = CConfig::GetInt("Download", "seedTimeLimit", 3600);
    m_settings.dataDir = CConfig::Get("Download", "dataDir", "./data/downloads");
    m_settings.defaultSequential =
        CConfig::GetBool("Download", "defaultSequential", false);
    m_settings.maxTorrentBytes =
        CConfig::GetInt("Download", "maxTorrentBytes", 10 * 1024 * 1024);
    m_settings.notify = CConfig::GetBool("Download", "notify", true);
    m_settings.autoIndexMedia =
        CConfig::GetBool("Download", "autoIndexMedia", true);
}

bool CDownloadManager::Open(const DbConfig& config) {
    if(!m_db.Open(config))
        return false;
    m_store = std::make_unique<CDownloadStore>(m_db);
    std::string error;
    if(!m_store->EnsureSchema(error)) {
        LINAS_ERROR("离线下载初始化失败：%s", error.c_str());
        m_store.reset();
        return false;
    }
    return true;
}

bool CDownloadManager::Init(CApplication& app) {
    m_app = &app;
    m_auth = dynamic_cast<CAuthManager*>(app.FindModule("auth"));
    m_shares = dynamic_cast<CShareManager*>(app.FindModule("share"));
    m_mounts = dynamic_cast<CMountManager*>(app.FindModule("mount"));
    m_media = dynamic_cast<CMediaLibrary*>(app.FindModule("media"));

    LoadSettings();
    if(!m_settings.enabled) {
        LINAS_INFO("离线下载未启用（[Download] enable=false）");
        return true;
    }
    if(m_settings.roots.empty()) {
        m_settings.enabled = false;
        LINAS_WARN("离线下载未启用：[Download] roots 为空");
        return true;
    }
    if(!Open(CApplication::DatabaseConfig()))
        return false;

    // 白名单里的共享必须存在，否则该位置被静默忽略（只在这里提示一次）
    for(const auto& key : m_settings.roots) {
        if(!StartsWithNoCase(key, "share:"))
            continue;
        const std::string name = Trim(key.substr(6));
        if(m_shares == nullptr || name.empty() || m_shares->FindShare(name) == nullptr)
            LINAS_WARN("离线下载白名单中的共享不存在（该位置不可用）: %s", name.c_str());
    }

    // 传输引擎：HTTP(S) 直链（D2）；BT（libtorrent，D3）
    m_http = std::make_unique<CHttpEngine>();
    if(m_http->Init(*app.Net())) {
        m_http->SetCallbacks({
            [this](int64_t id, uint64_t downloaded, uint64_t total) {
                OnHttpProgress(id, downloaded, total);
            },
            [this](int64_t id, const std::string& error) {
                OnHttpFinished(id, error);
            }});
        m_engineReady = true;
    } else {
        m_http.reset();
        LINAS_WARN("离线下载：HTTP 引擎初始化失败，新建任务将被拒绝");
    }

    m_bt = std::make_unique<CBtEngine>();
    std::string btError;
    m_btAvailable = m_bt->Init(BtConfig(), btError);
    if(!m_btAvailable) {
        m_bt.reset();
        LINAS_WARN("离线下载：BT 引擎未启用（%s）", btError.c_str());
    }

    LINAS_INFO("离线下载模块就绪：白名单 %zu 项，BT 引擎%s，HTTP 引擎%s",
               m_settings.roots.size(), m_btAvailable ? "可用" : "未启用",
               m_engineReady ? "可用" : "不可用");
    return true;
}

void CDownloadManager::Start() {
    if(!m_settings.enabled)
        return;
    std::error_code ec;
    fs::create_directories(m_settings.dataDir, ec);
    if(ec)
        LINAS_WARN("离线下载数据目录创建失败: %s（%s）", m_settings.dataDir.c_str(),
                   ec.message().c_str());
    fs::create_directories(fs::path(m_settings.dataDir) / "resume", ec);
    fs::create_directories(fs::path(m_settings.dataDir) / "torrents", ec);

    Recover();
    if(m_app != nullptr)
        m_tickId = m_app->Scheduler().Every(1000, [this]() { Tick(); });
}

void CDownloadManager::Stop() {
    if(m_app != nullptr && m_tickId != 0) {
        m_app->Scheduler().Cancel(m_tickId);
        m_tickId = 0;
    }
    if(m_http)
        m_http->Shutdown();
    m_http.reset();
    if(m_bt)
        m_bt->Shutdown();
    m_bt.reset();
    m_btAvailable = false;
    m_engineReady = false;
    m_runtime.clear();
    if(m_store)
        m_store.reset();
    m_db.Close();
}

std::vector<ShareRoot> CDownloadManager::CollectShareRoots(const User& user) const {
    std::vector<ShareRoot> out;
    if(m_shares == nullptr)
        return out;
    for(const auto& key : m_settings.roots) {
        if(!StartsWithNoCase(key, "share:"))
            continue;
        const std::string name = Trim(key.substr(6));
        const ShareDef* share = name.empty() ? nullptr : m_shares->FindShare(name);
        if(share == nullptr) {
            LINAS_WARN("离线下载白名单中的共享不存在: %s", name.c_str());
            continue;
        }
        ShareRoot root;
        root.name = share->name;
        root.path = share->path;
        root.writable = m_shares->CanWrite(user, *share);
        out.push_back(root);
    }
    return out;
}

std::vector<MountRoot> CDownloadManager::CollectMountRoots(const User& user) const {
    std::vector<MountRoot> out;
    if(m_mounts == nullptr)
        return out;
    bool want = false;
    for(const auto& key : m_settings.roots) {
        if(StartsWithNoCase(key, "mount:")) {
            want = true;
            break;
        }
    }
    if(!want)
        return out;
    const bool admin = (user.role == "admin");
    for(const auto& mount : m_mounts->ListMounts()) {
        if(!mount.enabled || mount.driver != "local")
            continue;
        if(!m_mounts->CanAccess(mount.id, user.name, user.role, admin, false))
            continue;
        std::string root;
        std::string error;
        if(!m_mounts->LocalRootPath(mount.id, root, error))
            continue;
        MountRoot item;
        item.id = mount.id;
        item.name = mount.name;
        item.path = root;
        item.writable = !mount.readOnly
                        && m_mounts->CanAccess(mount.id, user.name, user.role, admin, true);
        out.push_back(std::move(item));
    }
    return out;
}

std::vector<DownloadRoot> CDownloadManager::Roots(const User& user) const {
    if(!m_settings.enabled)
        return {};
    return BuildRoots(CConfig::Get("Files", "root", "./files"),
                      user.name, m_settings.roots, CollectShareRoots(user),
                      CollectMountRoots(user));
}

bool CDownloadManager::CheckDestAccess(const DownloadTask& task, std::string& error) const {
    error.clear();
    if(!StartsWithNoCase(task.destRoot, "mount:"))
        return true;                        // 网盘/共享沿用创建时的校验
    if(m_mounts == nullptr) {
        error = "本地文件夹模块未加载";
        return false;
    }
    const std::string idText = Trim(task.destRoot.substr(6));
    int id = 0;
    try {
        id = std::stoi(idText);
    } catch(...) {
        error = "目标位置非法";
        return false;
    }
    User owner;
    std::string role;
    bool admin = false;
    if(m_auth != nullptr && m_auth->GetUser(task.owner, owner)) {
        role = owner.role;
        admin = (role == "admin");
    }
    if(!m_mounts->CanAccess(id, task.owner, role, admin, true)) {
        error = "本地文件夹权限已变更，无法写入";
        return false;
    }
    std::string root;
    if(!m_mounts->LocalRootPath(id, root, error))
        return false;
    return true;
}

bool CDownloadManager::ListTasks(const User& user, bool all, const std::string& status,
                                 std::vector<DownloadTask>& out, std::string& error,
                                 const std::string& sort, const std::string& order,
                                 int limit, int offset, int* total) const {
    error.clear();
    out.clear();
    if(!m_store) {
        error = "离线下载未启用";
        return false;
    }
    if(all && user.role != "admin") {
        error = "无权查看全部任务";
        return false;
    }
    std::string normalizedStatus;
    if(!status.empty()) {
        DownloadStatus parsed = DownloadStatus::Queued;
        if(!ParseDownloadStatus(ToLower(status), parsed)) {
            error = "状态参数无效";
            return false;
        }
        normalizedStatus = DownloadStatusName(parsed);
    }
    const std::string owner = all ? std::string() : user.name;
    if(!m_store->ListFiltered(owner, normalizedStatus, sort, order, limit, offset, out,
                              total)) {
        error = "读取下载任务失败";
        return false;
    }
    // 列表与事件流同口径：BT 任务用 Runtime 里「选中文件」的汇总覆盖 DB 值
    // （大小/进度只统计选中的文件；选中的总大小为 0 时按 0 处理，绝不显示 100%）
    for(auto& task : out) {
        auto rit = m_runtime.find(task.id);
        if(rit == m_runtime.end() || !rit->second.fromBt)
            continue;
        const Runtime& rt = rit->second;
        uint64_t done = rt.downloaded;
        uint64_t totalBytes = rt.total;
        if(rt.selKnown && rt.selTotal == 0) {
            done = 0;
            totalBytes = 0;
        }
        task.downloadedBytes = static_cast<int64_t>(done);
        task.totalBytes = static_cast<int64_t>(totalBytes);
        task.progress = totalBytes > 0
                            ? static_cast<int>(std::min<uint64_t>(
                                  1000, done * 1000 / totalBytes))
                            : 0;
        task.downloadRate = rt.rate;
        task.uploadedBytes = static_cast<int64_t>(rt.uploaded);
        task.uploadRate = rt.uploadRate;
        task.ratio = rt.ratio;
        task.etaSeconds = (rt.rate > 0 && totalBytes > done)
                              ? static_cast<int64_t>((totalBytes - done) / rt.rate)
                              : -1;
    }
    return true;
}

CDownloadManager::TaskAccess CDownloadManager::GetTask(const User& user, int64_t id,
                                                       DownloadTask& out,
                                                       std::string& error) const {
    error.clear();
    if(!m_store) {
        error = "离线下载未启用";
        return TaskAccess::Error;
    }
    if(!m_store->Get(id, out)) {
        error = "任务不存在";
        return TaskAccess::NotFound;
    }
    if(user.role != "admin" && out.owner != user.name) {
        error = "无权访问该任务";
        return TaskAccess::Denied;
    }
    if(!m_store->ListFiles(id, out.files)) {
        error = "读取任务文件列表失败";
        return TaskAccess::Error;
    }
    return TaskAccess::Ok;
}

CDownloadManager::CreateResult CDownloadManager::CreateTask(const User& user,
                                                            const CreateRequest& request,
                                                            int64_t& id,
                                                            std::string& error) {
    id = 0;
    error.clear();
    if(!m_store || !m_settings.enabled) {
        error = "离线下载未启用";
        return CreateResult::Unavailable;
    }
    if(user.name.empty()) {
        error = "需要登录";
        return CreateResult::Forbidden;
    }

    const std::string kind = ToLower(Trim(request.kind));
    if(kind != "bt" && kind != "http") {
        error = "kind 必须是 bt 或 http";
        return CreateResult::Invalid;
    }
    if(kind == "bt" && !m_btAvailable) {
        error = "BT 引擎未启用（libtorrent 未编译进来）";
        return CreateResult::Unavailable;
    }

    const std::string source = Trim(request.source);
    const std::string torrent = Trim(request.torrentBase64);
    if(kind == "http") {
        if(!StartsWithNoCase(source, "http://")
           && !StartsWithNoCase(source, "https://")) {
            error = "仅支持 http:// 或 https:// 直链";
            return CreateResult::Invalid;
        }
        if(source.size() > 4096) {
            error = "URL 过长";
            return CreateResult::Invalid;
        }
    } else if(torrent.empty()) {
        if(!StartsWithNoCase(source, "magnet:?")) {
            error = "磁力链接格式不正确";
            return CreateResult::Invalid;
        }
        if(source.size() > 4096) {
            error = "磁力链接过长";
            return CreateResult::Invalid;
        }
        if(ToLower(source).find("xt=") == std::string::npos) {
            error = "磁力链接缺少 xt 参数";
            return CreateResult::Invalid;
        }
    } else {        const int64_t maxBase64 = (m_settings.maxTorrentBytes + 2) / 3 * 4 + 4;
        if(static_cast<int64_t>(torrent.size()) > maxBase64) {
            error = "种子文件超过大小限制";
            return CreateResult::Invalid;
        }
        if(!LooksLikeBase64(torrent)) {
            error = "种子数据不是有效的 base64";
            return CreateResult::Invalid;
        }
    }

    // ---- BT 磁力：用 libtorrent 解析（校验 xt/btih）并提前拿到 info-hash ----
    std::string tempTorrent;
    CBtEngine::TorrentMeta torrentMeta;
    bool hasTorrentMeta = false;
    bool hasMagnetMeta = false;
    if(kind == "bt" && torrent.empty()) {
        if(!m_bt->InspectMagnet(source, torrentMeta, error))
            return CreateResult::Invalid;
        hasMagnetMeta = true;
        int64_t duplicate = 0;
        if(!torrentMeta.infoHash.empty()
           && m_store->FindActiveByInfoHash(std::string(), torrentMeta.infoHash, duplicate)) {
            error = "该种子已在下载队列中";
            return CreateResult::Duplicate;
        }
    }

    // 目标位置：白名单 + 写权限 + 路径安全
    const std::string destRootKey = Trim(request.destRoot);
    const std::vector<DownloadRoot> roots = Roots(user);
    const DownloadRoot* root = nullptr;
    for(const auto& item : roots) {
        if(item.key == destRootKey) {
            root = &item;
            break;
        }
    }
    if(root == nullptr) {
        error = "目标位置不在白名单内";
        return CreateResult::Forbidden;
    }
    if(!root->writable) {
        error = "目标位置不可写";
        return CreateResult::Forbidden;
    }
    fs::path target;
    if(!ResolveRelative(*root, request.destPath, target, error))
        return CreateResult::Invalid;

    // ---- BT：先落临时种子并解析（校验/去重），再入库 ----
    const fs::path dataDir(m_settings.dataDir);
    if(kind == "bt" && !torrent.empty()) {
        const std::string binary = DecodeBase64(torrent);
        if(binary.empty()) {
            error = "种子数据不是有效的 base64";
            return CreateResult::Invalid;
        }
        if(static_cast<int64_t>(binary.size()) > m_settings.maxTorrentBytes) {
            error = "种子文件超过大小限制";
            return CreateResult::Invalid;
        }
        std::error_code ec;
        const fs::path torrentDir = dataDir / "torrents";
        fs::create_directories(torrentDir, ec);
        if(ec) {
            error = "创建种子目录失败: " + ec.message();
            return CreateResult::Error;
        }
        tempTorrent = (torrentDir
                       / (".upload-" + std::to_string(Now()) + "-"
                          + std::to_string(g_tempTorrentSeq.fetch_add(1)) + ".torrent"))
                          .string();
        {
            std::ofstream out(tempTorrent, std::ios::binary | std::ios::trunc);
            out.write(binary.data(), static_cast<std::streamsize>(binary.size()));
            if(!out) {
                error = "写入种子文件失败";
                fs::remove(tempTorrent, ec);
                return CreateResult::Error;
            }
        }
        if(!m_bt->InspectTorrent(tempTorrent, torrentMeta, error)) {
            fs::remove(tempTorrent, ec);
            return CreateResult::Invalid;
        }
        int64_t duplicate = 0;
        if(m_store->FindActiveByInfoHash(std::string(), torrentMeta.infoHash, duplicate)) {
            fs::remove(tempTorrent, ec);
            error = "该种子已在下载队列中";
            return CreateResult::Duplicate;
        }
        hasTorrentMeta = true;
    }

    // 配额 / 磁盘余量预检
    if(m_auth != nullptr && root->key == "@private") {
        std::string quotaError;
        if(!m_auth->CheckUserQuota(user.name, 0, quotaError)) {
            error = quotaError;
            return CreateResult::Quota;
        }
    }
    const bool hasBtMeta = hasTorrentMeta || hasMagnetMeta;
    const std::string btName = hasBtMeta ? torrentMeta.name : std::string();
    DownloadTask task;
    task.owner = user.name;
    task.kind = kind;
    task.source = source;
    task.destRoot = root->key;
    task.destPath = NormalizeRel(request.destPath);
    task.status = request.paused ? DownloadStatus::Paused : DownloadStatus::Queued;
    task.name = SanitizeName(
        kind == "http" ? NameFromUrl(source)
                       : (btName.empty() ? "download" : btName),
        0);
    task.infoHash = hasBtMeta ? torrentMeta.infoHash : std::string();
    task.totalBytes = hasTorrentMeta ? torrentMeta.totalBytes : 0;
    task.optionsJson = BuildOptionsJson(
        request, request.seedAfterComplete || m_settings.seedAfterComplete);
    if(kind == "bt" && request.direct)
        task.optionsJson = WithDirectOptions(task.optionsJson, request.createFolder,
                                             request.resumeExisting);
    if(kind == "bt" && (request.direct || !Trim(request.btDataDir).empty())) {
        // 外部数据目录标记：完成/删除不移动、不清理该目录（见 CleanupStaging）
        task.optionsJson = WithExternalFlag(task.optionsJson);
    }
    task.etaSeconds = -1;
    task.createdAt = Now();
    task.updatedAt = task.createdAt;

    id = m_store->Insert(task, error);
    if(id <= 0) {
        id = 0;
        if(!tempTorrent.empty()) {
            std::error_code ec;
            fs::remove(tempTorrent, ec);
        }
        return CreateResult::Error;
    }

    task.id = id;
    task.name = SanitizeName(
        kind == "http" ? NameFromUrl(source)
                       : (btName.empty() ? "download" : btName),
        id);
    // BT 直下模式：直接下载到所选目标目录（创建/续传都在该目录）
    if(kind == "bt" && request.direct) {
        std::error_code dirEc;
        fs::create_directories(target, dirEc);
        if(dirEc) {
            m_store->Remove(id);
            id = 0;
            error = "创建目标目录失败: " + dirEc.message();
            if(!tempTorrent.empty()) {
                std::error_code rmEc;
                fs::remove(tempTorrent, rmEc);
            }
            return CreateResult::Error;
        }
        task.stagingPath = target.string();
    }
    // BT + 指定数据目录（管理员）：直接在原目录校验/续传，不经过内部暂存
    std::string dataDirOption = Trim(request.btDataDir);
    if(kind == "bt" && request.direct) {
        // 已在上方设为直下目标目录
    } else if(kind == "bt" && !dataDirOption.empty()) {
        if(dataDirOption.rfind("~/", 0) == 0) {
            const char* home = getenv("HOME");
            if(home && *home) dataDirOption = std::string(home) + dataDirOption.substr(1);
        }
        std::error_code dirEc;
        const fs::path dirAbs = fs::weakly_canonical(fs::path(dataDirOption), dirEc);
        if(dirEc || !fs::is_directory(dirAbs, dirEc)) {
            m_store->Remove(id);
            id = 0;
            error = "已下载数据目录不存在: " + dataDirOption;
            if(!tempTorrent.empty()) {
                std::error_code rmEc;
                fs::remove(tempTorrent, rmEc);
            }
            return CreateResult::Invalid;
        }
        task.stagingPath = dirAbs.string();
    } else {
        task.stagingPath = StagingDir(root->path, id).string();
    }
    task.resumePath = (dataDir / "resume" / (std::to_string(id) + ".fastresume")).string();
    if(kind == "bt" && !torrent.empty())
        task.torrentPath = (dataDir / "torrents" / (std::to_string(id) + ".torrent")).string();
    if(!m_store->UpdatePaths(id, task.stagingPath, task.torrentPath, task.resumePath)
       || !m_store->UpdateMetadata(id, task.infoHash, task.name, task.totalBytes)) {
        m_store->Remove(id);
        id = 0;
        error = "写入下载任务失败";
        if(!tempTorrent.empty()) {
            std::error_code ec;
            fs::remove(tempTorrent, ec);
        }
        return CreateResult::Error;
    }
    if(!tempTorrent.empty()) {
        std::error_code ec;
        fs::rename(tempTorrent, task.torrentPath, ec);
        if(ec) {
            m_store->Remove(id);
            id = 0;
            error = "保存种子文件失败: " + ec.message();
            fs::remove(tempTorrent, ec);
            return CreateResult::Error;
        }
    }

    LINAS_INFO("离线下载任务已创建: id=%lld owner=%s kind=%s dest=%s/%s",
               static_cast<long long>(id), user.name.c_str(), kind.c_str(),
               task.destRoot.c_str(), task.destPath.c_str());
    return CreateResult::Ok;
}

/*==================== qBittorrent 任务导入（管理员） ====================*/

namespace {

std::string ExpandTildePath(std::string path) {
    if(path.rfind("~/", 0) == 0) {
        const char* home = getenv("HOME");
        if(home && *home) path = std::string(home) + path.substr(1);
    }
    return path;
}

std::string HomeDirPath() {
    const char* home = getenv("HOME");
    return (home && *home) ? std::string(home) : std::string();
}

bool ReadTextFileSmall(const fs::path& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if(!in) return false;
    out.assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return true;
}

/** 从 settings.json / core.conf 文本中取一个字符串值（"key": "value" 或 "key": value）。 */
std::string ExtractQuotedValue(const std::string& text, const std::string& key) {
    const std::string needle = "\"" + key + "\"";
    size_t pos = text.find(needle);
    if(pos == std::string::npos) return std::string();
    pos = text.find(':', pos + needle.size());
    if(pos == std::string::npos) return std::string();
    ++pos;
    while(pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\n'))
        ++pos;
    if(pos >= text.size() || text[pos] != '"') return std::string();
    ++pos;
    std::string out;
    while(pos < text.size() && text[pos] != '"') {
        if(text[pos] == '\\' && pos + 1 < text.size()) { ++pos; out.push_back(text[pos]); }
        else out.push_back(text[pos]);
        ++pos;
    }
    return out;
}

std::string JsonStringOf(const fs::path& path, const std::string& key) {
    std::string text;
    if(!ReadTextFileSmall(path, text)) return std::string();
    cJSON* root = cJSON_Parse(text.c_str());
    if(root == nullptr)
        return ExtractQuotedValue(text, key);
    cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key.c_str());
    std::string value;
    if(cJSON_IsString(item) && item->valuestring != nullptr)
        value = item->valuestring;
    cJSON_Delete(root);
    return value;
}

} // namespace

bool CDownloadManager::ScanImportDir(const std::string& dir, const std::string& dataDir,
                                     std::vector<QbScanItem>& out, std::string& error) {
    out.clear();
    error.clear();
    if(!m_btAvailable || m_bt == nullptr) {
        error = "BT 未启用";
        return false;
    }
    std::error_code ec;
    const std::string expanded = ExpandTildePath(dir);
    const fs::path base(expanded);
    if(!fs::is_directory(base, ec)) {
        error = "目录不存在: " + expanded;
        return false;
    }
    const std::string effectiveDataDir = dataDir.empty() ? expanded : ExpandTildePath(dataDir);
    std::vector<fs::path> torrents;
    for(fs::directory_iterator it(base, ec), end; it != end; it.increment(ec)) {
        if(ec) break;
        const std::string name = it->path().filename().string();
        if(name.size() < 8 || name.substr(name.size() - 8) != ".torrent")
            continue;
        torrents.push_back(it->path());
    }
    std::sort(torrents.begin(), torrents.end());
    for(const auto& torrent : torrents) {
        QbScanItem item;
        item.hash = torrent.stem().string();
        CBtEngine::TorrentMeta meta;
        if(!m_bt->InspectTorrent(torrent.string(), meta, item.error)) {
            out.push_back(item);
            continue;
        }
        item.name = meta.name;
        item.infoHash = meta.infoHash;
        item.totalBytes = meta.totalBytes;
        item.fileCount = meta.fileCount;
        item.savePath = effectiveDataDir;
        const fs::path resume = base / (item.hash + ".fastresume");
        if(fs::exists(resume, ec)) {
            CBtEngine::QbResumeInfo info;
            if(m_bt->InspectResume(resume.string(), torrent.string(), info, item.error)) {
                item.hasResume = true;
                item.haveBytes = info.haveBytes;
                item.savePath = info.savePath;
            }
        }
        out.push_back(item);
    }
    return true;
}

bool CDownloadManager::ScanQbDir(const std::string& dir,
                                 std::vector<QbScanItem>& out, std::string& error) {
    if(!ScanImportDir(dir, std::string(), out, error))
        return false;
    for(auto& item : out) {
        if(item.error.empty() && !item.hasResume) {
            item.error = "缺少 fastresume（无法续传）";
            item.savePath.clear();
        }
    }
    return true;
}

std::vector<CDownloadManager::ImportApp> CDownloadManager::DetectImportApps() const {
    std::vector<ImportApp> apps;
    const std::string home = HomeDirPath();
    std::error_code ec;
    auto addExisting = [&ec](std::vector<std::string>& dirs, const fs::path& p) {
        if(p.empty() || !fs::is_directory(p, ec)) return;
        const std::string text = p.string();
        if(std::find(dirs.begin(), dirs.end(), text) == dirs.end())
            dirs.push_back(text);
    };
    auto finish = [](ImportApp app) {
        if(!app.dirs.empty()) app.dir = app.dirs.front();
        return app;
    };
    if(!home.empty()) {
        ImportApp qb;
        qb.id = "qbittorrent";
        qb.name = "qBittorrent";
        for(const char* rel : {"/.local/share/qBittorrent/BT_backup",
                               "/.config/qBittorrent/BT_backup",
                               "/snap/qbittorrent/current/.config/qBittorrent/BT_backup",
                               "/.var/app/org.qbittorrent.qBittorrent/data/qBittorrent/BT_backup"})
            addExisting(qb.dirs, fs::path(home + rel));
        apps.push_back(finish(qb));

        ImportApp tr;
        tr.id = "transmission";
        tr.name = "Transmission";
        for(const char* rel : {"/.config/transmission/torrents",
                               "/.config/transmission-daemon/torrents",
                               "/.var/app/org.transmissionbt.Transmission/config/transmission/torrents"})
            addExisting(tr.dirs, fs::path(home + rel));
        {
            const char* rel = "/.config/transmission/settings.json";
            std::string value = JsonStringOf(fs::path(home + rel), "download-dir");
            if(value.empty())
                value = JsonStringOf(fs::path(home + "/.config/transmission-daemon/settings.json"),
                                     "download-dir");
            tr.dataDir = value.empty() ? (fs::path(home) / "Downloads").string()
                                       : ExpandTildePath(value);
        }
        apps.push_back(finish(tr));

        ImportApp dl;
        dl.id = "deluge";
        dl.name = "Deluge";
        for(const char* rel : {"/.config/deluge/state",
                               "/.var/app/org.deluge_torrent.deluge/config/deluge/state"})
            addExisting(dl.dirs, fs::path(home + rel));
        {
            std::string text, value;
            const fs::path conf = fs::path(home) / ".config/deluge/core.conf";
            if(ReadTextFileSmall(conf, text))
                value = ExtractQuotedValue(text, "download_location");
            dl.dataDir = value.empty() ? (fs::path(home) / "Downloads").string()
                                       : ExpandTildePath(value);
        }
        apps.push_back(finish(dl));
    }
    return apps;
}

bool CDownloadManager::ImportGeneric(const User& user, const std::string& dir,
                                     const std::string& dataDir,
                                     const std::vector<std::string>& keys,
                                     const std::string& torrentBase64,
                                     const std::string& magnet,
                                     const std::string& destRootIn,
                                     const std::string& destPathIn,
                                     std::vector<QbImportResult>& results,
                                     std::string& error) {
    results.clear();
    error.clear();
    if(!m_btAvailable || m_bt == nullptr) {
        error = "BT 未启用";
        return false;
    }
    if(!Enabled()) {
        error = "离线下载未启用";
        return false;
    }
    const std::string expandedDir = ExpandTildePath(dir);
    std::error_code ec;
    if(!fs::is_directory(fs::path(expandedDir), ec)) {
        error = "目录不存在: " + expandedDir;
        return false;
    }
    std::string destRoot = Trim(destRootIn);
    std::string destPath = NormalizeRel(destPathIn);
    if(destRoot.empty()) {
        const std::vector<DownloadRoot> roots = Roots(user);
        for(const auto& root : roots) {
            if(root.writable && root.key == "@private") { destRoot = root.key; break; }
        }
        if(destRoot.empty()) {
            for(const auto& root : roots) {
                if(root.writable) { destRoot = root.key; break; }
            }
        }
        if(destRoot.empty()) {
            error = "没有可用的目标位置";
            return false;
        }
    }
    if(!keys.empty()) {
        std::vector<QbScanItem> items;
        if(!ScanImportDir(expandedDir, dataDir, items, error))
            return false;
        std::map<std::string, QbScanItem> byKey;
        for(const auto& item : items)
            byKey[item.hash] = item;
        for(const auto& key : keys) {
            QbImportResult result;
            result.hash = key;
            auto it = byKey.find(key);
            if(it == byKey.end()) {
                result.error = "未找到对应种子";
                results.push_back(result);
                continue;
            }
            const QbScanItem& item = it->second;
            result.name = item.name;
            if(!item.error.empty()) {
                result.error = item.error;
                results.push_back(result);
                continue;
            }
            if(item.hasResume) {
                std::vector<QbImportResult> sub;
                std::string subError;
                if(!ImportQbTasks(user, expandedDir, {key}, destRoot, destPath, true,
                                  sub, subError)) {
                    result.error = subError.empty() ? "导入失败" : subError;
                    results.push_back(result);
                } else if(!sub.empty()) {
                    results.insert(results.end(), sub.begin(), sub.end());
                } else {
                    results.push_back(result);
                }
                continue;
            }
            std::string content;
            const fs::path torrentPath = fs::path(expandedDir) / (key + ".torrent");
            if(!ReadTextFileSmall(torrentPath, content)) {
                result.error = "读取种子文件失败";
                results.push_back(result);
                continue;
            }
            CDownloadManager::CreateRequest req;
            req.kind = "bt";
            req.torrentBase64 = crypto::Base64::Encode(content);
            req.destRoot = destRoot;
            req.destPath = destPath;
            req.btDataDir = dataDir.empty() ? expandedDir : ExpandTildePath(dataDir);
            int64_t id = 0;
            std::string createError;
            const CreateResult cr = CreateTask(user, req, id, createError);
            result.ok = cr == CreateResult::Ok;
            result.id = id;
            if(!result.ok)
                result.error = createError.empty() ? "导入失败" : createError;
            results.push_back(result);
        }
        return true;
    }
    if(torrentBase64.empty() && magnet.empty()) {
        error = "请选择种子文件或填写磁力地址";
        return false;
    }
    CDownloadManager::CreateRequest req;
    req.kind = "bt";
    req.torrentBase64 = torrentBase64;
    req.source = magnet;
    req.destRoot = destRoot;
    req.destPath = destPath;
    req.btDataDir = dataDir.empty() ? expandedDir : ExpandTildePath(dataDir);
    int64_t id = 0;
    QbImportResult result;
    std::string createError;
    const CreateResult cr = CreateTask(user, req, id, createError);
    result.ok = cr == CreateResult::Ok;
    result.id = id;
    result.name = torrentBase64.empty() ? "magnet" : "torrent";
    if(!result.ok)
        result.error = createError.empty() ? "导入失败" : createError;
    results.push_back(result);
    return true;
}

bool CDownloadManager::ImportQbTasks(const User& user, const std::string& dir,
                                     const std::vector<std::string>& hashes,
                                     const std::string& destRootKey,
                                     const std::string& destPath, bool keepInPlace,
                                     std::vector<QbImportResult>& results,
                                     std::string& error) {
    results.clear();
    error.clear();
    if(!m_btAvailable || m_bt == nullptr) {
        error = "BT 未启用";
        return false;
    }
    if(!Enabled()) {
        error = "离线下载未启用";
        return false;
    }
    std::string expanded = dir;
    if(expanded.rfind("~/", 0) == 0) {
        const char* home = getenv("HOME");
        if(home && *home) expanded = std::string(home) + expanded.substr(1);
    }
    const fs::path base(expanded);
    std::error_code ec;
    if(!fs::is_directory(base, ec)) {
        error = "目录不存在: " + expanded;
        return false;
    }
    // 目标位置校验（与 CreateTask 同口径）
    const std::vector<DownloadRoot> roots = Roots(user);
    const DownloadRoot* root = nullptr;
    for(const auto& item : roots) {
        if(item.key == destRootKey) {
            root = &item;
            break;
        }
    }
    if(root == nullptr) {
        error = "目标位置不在白名单内";
        return false;
    }
    if(!root->writable) {
        error = "目标位置不可写";
        return false;
    }
    fs::path target;
    if(!ResolveRelative(*root, destPath, target, error))
        return false;

    const fs::path dataDir(m_settings.dataDir);

    for(const auto& hash : hashes) {
        QbImportResult result;
        result.hash = hash;
        const fs::path torrentPath = base / (hash + ".torrent");
        const fs::path resumePath = base / (hash + ".fastresume");
        do {
            CBtEngine::TorrentMeta meta;
            CBtEngine::QbResumeInfo info;
            if(!m_bt->InspectTorrent(torrentPath.string(), meta, result.error))
                break;
            if(!m_bt->InspectResume(resumePath.string(), torrentPath.string(),
                                    info, result.error))
                break;
            result.name = meta.name;
            int64_t duplicate = 0;
            if(m_store->FindActiveByInfoHash(std::string(), meta.infoHash, duplicate)) {
                result.error = "该种子已在下载队列中";
                break;
            }
            if(m_auth != nullptr && root->key == "@private") {
                std::string quotaError;
                if(!m_auth->CheckUserQuota(user.name, 0, quotaError)) {
                    result.error = quotaError;
                    break;
                }
            }
            // qB 数据目录必须存在（save_path 取自 fastresume）
            const fs::path savePath = fs::path(info.savePath);
            if(!fs::is_directory(savePath, ec)) {
                result.error = "原始数据目录不存在（" + info.savePath + "）";
                break;
            }
            // 建任务行
            DownloadTask task;
            task.owner = user.name;
            task.kind = "bt";
            task.source = "qBittorrent 导入";
            task.destRoot = root->key;
            task.destPath = NormalizeRel(destPath);
            task.status = DownloadStatus::Queued;
            task.name = SanitizeName(meta.name, 0);
            task.infoHash = meta.infoHash;
            task.totalBytes = meta.totalBytes;
            task.optionsJson = keepInPlace ? WithExternalFlag("{}") : "{}";
            task.etaSeconds = -1;
            task.createdAt = Now();
            task.updatedAt = task.createdAt;
            const int64_t id = m_store->Insert(task, error);
            if(id <= 0) {
                const std::string insertError = error;
                error.clear();
                result.error = insertError.empty() ? "写入下载任务失败" : insertError;
                break;
            }
            task.id = id;
            task.name = SanitizeName(meta.name, id);
            task.stagingPath = StagingDir(root->path, id).string();
            task.resumePath =
                (dataDir / "resume" / (std::to_string(id) + ".fastresume")).string();
            task.torrentPath =
                (dataDir / "torrents" / (std::to_string(id) + ".torrent")).string();
            if(!m_store->UpdatePaths(id, task.stagingPath, task.torrentPath, task.resumePath)
               || !m_store->UpdateMetadata(id, task.infoHash, task.name, task.totalBytes)) {
                m_store->Remove(id);
                result.error = "写入下载任务失败";
                break;
            }
            // 保留原目录模式：暂存目录 = qB 的 save_path，数据原地不动
            std::vector<std::pair<fs::path, fs::path>> moved;
            bool moveFailed = false;
            std::string moveError;
            if(keepInPlace) {
                task.stagingPath = info.savePath;
                while(!task.stagingPath.empty() && task.stagingPath.back() == '/')
                    task.stagingPath.pop_back();
                if(!m_store->UpdatePaths(id, task.stagingPath, task.torrentPath,
                                         task.resumePath)) {
                    m_store->Remove(id);
                    result.error = "写入下载任务失败";
                    break;
                }
            } else {
            fs::create_directories(task.stagingPath, ec);
            if(ec) {
                m_store->Remove(id);
                result.error = "创建暂存目录失败: " + ec.message();
                break;
            }
            // 逐文件移动 qB 数据到暂存目录（清单来自 fastresume 推导；
            // 同盘 rename 保 mtime → 免重校验；失败整体回滚）
            // 注意：save_path 是 qB 多任务共享的根目录，绝不能整目录搬运。
            std::string filePrefix = info.savePath;
            while(!filePrefix.empty() && filePrefix.back() == '/')
                filePrefix.pop_back();
            for(const auto& absSrc : info.files) {
                // 目标相对路径 = 绝对路径去掉 save_path 前缀（即种子内布局）
                std::string rel =
                    absSrc.size() > filePrefix.size()
                        && absSrc.compare(0, filePrefix.size(), filePrefix) == 0
                    ? absSrc.substr(filePrefix.size()) : fs::path(absSrc).filename().string();
                while(!rel.empty() && rel.front() == '/')
                    rel.erase(rel.begin());
                const fs::path dst = fs::path(task.stagingPath) / rel;
                std::error_code mkEc;
                fs::create_directories(dst.parent_path(), mkEc);
                fs::rename(absSrc, dst, ec);
                if(ec) {
                    moveFailed = true;
                    moveError = ec.message() + "（" + absSrc + "）";
                    break;
                }
                moved.emplace_back(dst, absSrc);
            }
            if(moveFailed) {
                std::error_code backEc;
                for(const auto& [dst, src] : moved)
                    fs::rename(dst, src, backEc);
                m_store->Remove(id);
                result.error = "移动原数据失败（qB 数据与目标不在同一磁盘分区？）: "
                               + moveError;
                break;
            }
            }
            // 种子与 resume 数据复制进引擎目录
            fs::copy_file(torrentPath, task.torrentPath,
                          fs::copy_options::overwrite_existing, ec);
            if(!ec)
                fs::create_directories(fs::path(task.resumePath).parent_path(), ec);
            if(!ec)
                fs::copy_file(resumePath, task.resumePath,
                              fs::copy_options::overwrite_existing, ec);
            if(ec) {
                // 尽量回滚：移动模式把数据移回原目录并清理任务行；
                // 保留原目录模式只删任务行（数据从未移动，绝不清理共享目录）
                std::error_code backEc;
                if(!keepInPlace) {
                    const fs::path staging(task.stagingPath);
                    for(const auto& [dst, src] : moved)
                        fs::rename(dst, src, backEc);
                    fs::remove_all(staging, backEc);
                }
                m_store->Remove(id);
                result.error = "保存种子数据失败: " + ec.message();
                break;
            }
            // 预填文件清单：缺失/未完成的文件选中，已完成的取消选中
            {
                std::vector<DownloadFileEntry> prefiles;
                int idx = 0;
                for(const auto& fs2 : info.fileStates) {
                    DownloadFileEntry entry;
                    entry.fileIndex = idx++;
                    entry.path = fs2.relPath;
                    entry.size = fs2.size;
                    entry.downloaded = 0;
                    entry.selected = !fs2.complete;   // 缺失/未完成 → 选中
                    prefiles.push_back(entry);
                }
                m_store->ReplaceFiles(id, prefiles);
            }
            result.ok = true;
            result.id = id;
            LINAS_INFO("qBittorrent 任务已导入: id=%lld hash=%s dest=%s/%s",
                       static_cast<long long>(id), hash.c_str(),
                       task.destRoot.c_str(), task.destPath.c_str());
        } while(false);
        results.push_back(result);
    }
    return true;
}

/*==================== 调度（D2） ====================*/

bool CDownloadManager::HasAccess(const User& user, const DownloadTask& task) const {
    return user.role == "admin" || task.owner == user.name;
}

CBtEngine::Config CDownloadManager::BtConfig() const {
    CBtEngine::Config config;
    config.listenPort = m_settings.listenPort;
    config.listenPortMax = m_settings.listenPortMax;
    config.dht = m_settings.dht;
    config.pex = m_settings.pex;
    config.lsd = m_settings.lsd;
    config.upnp = m_settings.upnp;
    config.natpmp = m_settings.natpmp;
    config.encryption = m_settings.encryption;
    config.downloadLimit = m_settings.downloadLimit;
    config.uploadLimit = m_settings.uploadLimit;
    config.altDownloadLimit = m_settings.altDownloadLimit;
    config.altUploadLimit = m_settings.altUploadLimit;
    config.altSpeedEnabled = m_settings.altSpeedEnabled;
    config.dataDir = m_settings.dataDir;
    return config;
}

CBtEngine::TorrentParams CDownloadManager::BtParamsOf(const DownloadTask& task) const {
    CBtEngine::TorrentParams params;
    params.id = task.id;
    params.infoHash = task.infoHash;
    params.torrentPath = task.torrentPath;
    params.resumePath = task.resumePath;
    params.savePath = task.stagingPath;
    params.name = task.name;
    params.sequential = OptionBool(task.optionsJson, "sequential",
                                   m_settings.defaultSequential);
    params.paused = task.status == DownloadStatus::Paused;
    params.seedAfterComplete = OptionBool(task.optionsJson, "seedAfterComplete",
                                         m_settings.seedAfterComplete);
    // 单任务做种上限：options_json 缺省（<0）时用全局配置；0 = 不按该维度限制
    params.seedRatioLimit = JsonNumber(task.optionsJson, "seedRatioLimit", -1);
    if(params.seedRatioLimit < 0)
        params.seedRatioLimit = m_settings.seedRatioLimit;
    const double seedTime = JsonNumber(task.optionsJson, "seedTimeLimit", -1);
    params.seedTimeLimit = seedTime < 0 ? m_settings.seedTimeLimit
                                        : static_cast<int>(seedTime);
    params.downloadLimit =
        static_cast<int64_t>(JsonNumber(task.optionsJson, "downloadLimit", 0));
    params.uploadLimit =
        static_cast<int64_t>(JsonNumber(task.optionsJson, "uploadLimit", 0));
    if(!task.files.empty()) {
        for(const auto& file : task.files) {
            if(file.selected)
                params.selectedFiles.push_back(file.fileIndex);
        }
        if(params.selectedFiles.size() == task.files.size())
            params.selectedFiles.clear();      // 全选 = 空（引擎默认全部）
    }
    if(StartsWithNoCase(task.source, "magnet:?"))
        params.magnet = task.source;
    params.extraTrackers = JsonStringArray(task.optionsJson, "extraTrackers");
    params.replaceTrackers = OptionBool(task.optionsJson, "trackersReplace", false);
    params.direct = OptionBool(task.optionsJson, "direct", false);
    params.createSubfolder = OptionBool(task.optionsJson, "createFolder", true);
    params.resumeExisting = OptionBool(task.optionsJson, "resume", true);
    params.layoutName = SanitizeName(task.name, task.id);
    return params;
}

bool CDownloadManager::ResolveRootPath(const std::string& rootKey, fs::path& root,
                                       std::string& error) const {
    error.clear();
    if(rootKey == "@private") {
        // 私人空间依赖任务所有者，由 EnsureDestDir 单独拼接
        error = "私人空间路径需要任务所有者";
        return false;
    }
    if(StartsWithNoCase(rootKey, "mount:")) {
        if(m_mounts == nullptr) {
            error = "本地文件夹模块未加载";
            return false;
        }
        const std::string idText = Trim(rootKey.substr(6));
        int id = 0;
        try {
            id = std::stoi(idText);
        } catch(...) {
            error = "目标位置非法";
            return false;
        }
        std::string localRoot;
        if(!m_mounts->LocalRootPath(id, localRoot, error))
            return false;
        root = fs::path(localRoot);
        return true;
    }
    if(StartsWithNoCase(rootKey, "share:")) {
        if(m_shares == nullptr) {
            error = "共享模块未加载";
            return false;
        }
        const std::string name = Trim(rootKey.substr(6));
        const ShareDef* share = name.empty() ? nullptr : m_shares->FindShare(name);
        if(share == nullptr) {
            error = "共享不存在：" + name;
            return false;
        }
        root = fs::path(share->path);
        return true;
    }
    error = "未知目标位置";
    return false;
}

bool CDownloadManager::DestRootPath(const DownloadTask& task, fs::path& rootPath,
                                    std::string& error) const {
    if(task.destRoot == "@private") {
        if(!IsSafeUserName(task.owner)) {
            error = "任务所有者名称非法";
            return false;
        }
        rootPath = fs::path(CConfig::Get("Files", "root", "./files")) / ".users" / task.owner;
        return true;
    }
    return ResolveRootPath(task.destRoot, rootPath, error);
}

bool CDownloadManager::EnsureDestDir(const DownloadTask& task, fs::path& dir,
                                     std::string& error) const {
    fs::path rootPath;
    if(!DestRootPath(task, rootPath, error))
        return false;
    DownloadRoot root;
    root.key = task.destRoot;
    root.path = rootPath.string();
    root.writable = true;
    fs::path target;
    if(!ResolveRelative(root, task.destPath, target, error))
        return false;
    std::error_code ec;
    fs::create_directories(target, ec);
    if(ec) {
        error = "创建目标目录失败: " + ec.message();
        return false;
    }
    dir = target;
    return true;
}

void CDownloadManager::IndexImported(const DownloadTask& task, const fs::path& final) {
    if(m_app == nullptr)
        return;
    if(StartsWithNoCase(task.destRoot, "mount:"))
        return;                             // 本地文件夹不进入网盘索引（无版本/回收站）
    auto* fsService = dynamic_cast<CFileService*>(m_app->FindModule("fs"));
    if(fsService == nullptr) {
        LINAS_WARN("下载落位索引跳过：未加载 fs 模块");
        return;
    }

    fs::path rootPath;
    std::string error;
    if(!DestRootPath(task, rootPath, error)) {
        LINAS_WARN("下载落位后索引跳过：%s", error.c_str());
        return;
    }
    std::error_code ec;
    const fs::path rel = fs::relative(final, rootPath, ec);
    if(ec || rel.empty()) {
        LINAS_WARN("下载落位后索引跳过：无法计算相对路径 %s", final.c_str());
        return;
    }
    const std::string relPath = rel.generic_string();
    const std::string owner = task.destRoot == "@private" ? task.owner : std::string();
    int64_t indexed = 0;
    if(!fsService->IndexTree(task.destRoot, owner, relPath, &indexed, error, true)) {
        LINAS_WARN("下载落位后索引失败 %s：%s", relPath.c_str(), error.c_str());
        return;
    }
    LINAS_INFO("下载落位已写入文件索引：%s（%lld 条）", relPath.c_str(),
               static_cast<long long>(indexed));
}

void CDownloadManager::IndexMedia(const DownloadTask& task, const fs::path& final) {
    if(!m_settings.autoIndexMedia || m_media == nullptr)
        return;
    // IndexFile 内部会校验：只处理媒体扩展名且必须位于相册/媒体根下，
    // 因此对普通下载目标（非媒体库）是安全的空操作。
    const std::string owner = task.destRoot == "@private" ? task.owner : std::string();
    m_media->IndexFile(final.string(), owner);
}

void CDownloadManager::Tick() {
    if(!m_store || !m_settings.enabled)
        return;
    if(!m_engineReady && !m_btAvailable)
        return;

    if(m_btAvailable)
        RefreshBt();

    const int64_t nowMs = NowMs();
    std::vector<DownloadTask> active;
    for(auto it = m_runtime.begin(); it != m_runtime.end();) {
        const int64_t id = it->first;
        DownloadTask task;
        if(!m_store->Get(id, task) || task.Terminal()) {
            it = m_runtime.erase(it);
            continue;
        }
        Runtime& rt = it->second;
        const int64_t elapsed = nowMs - rt.lastSample;
        if(elapsed >= 500) {
            rt.rate = elapsed > 0
                          ? static_cast<int64_t>((rt.downloaded - rt.lastBytes) * 1000 / elapsed)
                          : 0;
            rt.lastBytes = static_cast<int64_t>(rt.downloaded);
            rt.lastSample = nowMs;
        }
        task.downloadedBytes = static_cast<int64_t>(rt.downloaded);
        if(rt.total > 0)
            task.totalBytes = static_cast<int64_t>(rt.total);
        task.downloadRate = rt.rate;
        if(rt.fromBt) {
            task.uploadedBytes = static_cast<int64_t>(rt.uploaded);
            task.uploadRate = rt.uploadRate;
            task.ratio = rt.ratio;
        } else {
            task.uploadRate = 0;
        }
        task.progress = task.totalBytes > 0
                            ? static_cast<int>(std::min<uint64_t>(
                                  1000, rt.downloaded * 1000 / static_cast<uint64_t>(task.totalBytes)))
                            : 0;
        task.etaSeconds = (rt.rate > 0 && task.totalBytes > task.downloadedBytes)
                              ? (task.totalBytes - task.downloadedBytes) / rt.rate
                              : -1;
        if(nowMs - rt.lastPersist >= 5000) {
            if(m_store->UpdateRuntime(task))
                rt.lastPersist = nowMs;
        }
        active.push_back(task);
        ++it;
    }

    if(!active.empty()) {
        cJSON* arr = cJSON_CreateArray();
        for(const auto& task : active) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddNumberToObject(item, "id", static_cast<double>(task.id));
            cJSON_AddStringToObject(item, "status", DownloadStatusName(task.status));
            cJSON_AddNumberToObject(item, "progress", task.progress);
            cJSON_AddNumberToObject(item, "totalBytes", static_cast<double>(task.totalBytes));
            cJSON_AddNumberToObject(item, "downloadedBytes",
                                    static_cast<double>(task.downloadedBytes));
            cJSON_AddNumberToObject(item, "downloadRate",
                                    static_cast<double>(task.downloadRate));
            cJSON_AddNumberToObject(item, "uploadRate",
                                    static_cast<double>(task.uploadRate));
            cJSON_AddNumberToObject(item, "etaSeconds", static_cast<double>(task.etaSeconds));
            cJSON_AddItemToArray(arr, item);
        }
        char* text = cJSON_PrintUnformatted(arr);
        if(text != nullptr) {
            CEventBus::Instance().Publish("download.task", text);
            cJSON_free(text);
        }
        cJSON_Delete(arr);
    }

    StartQueued();
}

void CDownloadManager::StartQueued() {
    int active = 0;
    if(!m_store->CountActive(std::string(), active))
        return;
    if(m_settings.maxActive > 0 && active >= m_settings.maxActive)
        return;

    std::vector<DownloadTask> queued;
    if(!m_store->ListByStatus("queued", queued))
        return;
    // List 按 id 倒序；派发从最老的任务开始（FIFO）
    for(auto it = queued.rbegin(); it != queued.rend(); ++it) {
        if(m_settings.maxActive > 0 && active >= m_settings.maxActive)
            break;
        const DownloadTask& task = *it;
        int ownerActive = 0;
        m_store->CountActive(task.owner, ownerActive);
        if(m_settings.maxActivePerUser > 0
           && ownerActive >= m_settings.maxActivePerUser)
            continue;
        std::string error;
        if(!StartTask(task, error)) {
            FailTask(task.id, error.empty() ? "启动下载失败" : error, true);
            continue;
        }
        ++active;
    }
}

bool CDownloadManager::StartTask(const DownloadTask& task, std::string& error) {
    error.clear();
    if(task.stagingPath.empty()) {
        error = "任务缺少暂存目录";
        return false;
    }
    if(task.kind == "bt") {
        if(!m_btAvailable || !m_bt) {
            error = "BT 引擎未启用";
            return false;
        }
        if(task.source.empty() && task.torrentPath.empty()) {
            error = "种子来源为空";
            return false;
        }
        std::error_code ec;
        fs::create_directories(task.stagingPath, ec);
        if(ec) {
            error = "创建暂存目录失败: " + ec.message();
            return false;
        }
        if(!m_bt->Add(BtParamsOf(task), error))
            return false;
        // 磁力/无元数据的种子先进入 fetching_metadata；.torrent 直接 downloading
        const DownloadStatus next = task.totalBytes > 0 ? DownloadStatus::Downloading
                                                        : DownloadStatus::FetchingMetadata;
        if(!m_store->UpdateStatus(task.id, next, error))
            return false;
        m_store->SetError(task.id, "");
        Runtime rt;
        rt.lastSample = NowMs();
        rt.lastPersist = rt.lastSample;
        rt.lastResume = rt.lastSample;
        rt.fromBt = true;
        m_runtime[task.id] = rt;
        return true;
    }
    if(task.kind != "http") {
        error = "未知的下载类型";
        return false;
    }
    std::error_code ec;
    fs::create_directories(task.stagingPath, ec);
    if(ec) {
        error = "创建暂存目录失败: " + ec.message();
        return false;
    }

    const std::string part = PartPathOf(task);
    if(task.totalBytes > 0 && fs::exists(part, ec) && !ec
       && fs::file_size(part, ec) == static_cast<uint64_t>(task.totalBytes)) {
        // 上次已下完但没来得及落位：直接完成移动
        if(!m_store->UpdateStatus(task.id, DownloadStatus::Moving, error))
            return false;
        DownloadTask moving = task;
        moving.status = DownloadStatus::Moving;
        FinalizeTask(moving);
        return true;
    }

    if(!m_store->UpdateStatus(task.id, DownloadStatus::Downloading, error))
        return false;
    m_store->SetError(task.id, "");

    int64_t limitPerSec = JsonNumber(task.optionsJson, "downloadLimit", 0);
    if(limitPerSec <= 0)
        limitPerSec = m_settings.downloadLimit;          // 未设单任务限速则用全局
    if(limitPerSec < 0)
        limitPerSec = 0;
    if(!m_http->Start(task.id, task.source, part, static_cast<uint64_t>(limitPerSec),
                      OptionText(task.optionsJson, "userAgent"),
                      OptionText(task.optionsJson, "referer"), error))
        return false;
    if(error.empty()) {
        Runtime rt;
        rt.lastSample = NowMs();
        rt.lastPersist = rt.lastSample;
        if(fs::exists(part, ec) && !ec)
            rt.downloaded = fs::file_size(part, ec);
        rt.lastBytes = static_cast<int64_t>(rt.downloaded);
        rt.total = static_cast<uint64_t>(task.totalBytes > 0 ? task.totalBytes : 0);
        m_runtime[task.id] = rt;
    }
    return true;
}

void CDownloadManager::RefreshBt() {
    if(!m_bt || !m_btAvailable)
        return;
    const int64_t nowMs = NowMs();
    const auto snapshots = m_bt->Snapshots();
    for(const auto& snap : snapshots) {
        DownloadTask task;
        if(!m_store->Get(snap.id, task) || task.kind != "bt")
            continue;
        if(task.Terminal()) {
            m_bt->Remove(snap.id, false);
            m_runtime.erase(snap.id);
            continue;
        }
        auto runtimeIt = m_runtime.find(snap.id);
        if(runtimeIt != m_runtime.end() && runtimeIt->second.finalizing)
            continue;

        if(!snap.error.empty()) {
            if(m_bt)
                m_bt->Remove(snap.id, false);
            FailTask(snap.id, snap.error, true);
            continue;
        }

        if(snap.hasMetadata) {
            const std::string name = SanitizeName(snap.name, task.id);
            // Get 不加载文件列表（task.files 恒空），不能用 files.empty() 判断，
            // 否则每秒重复写元数据/刷日志；infoHash/name/totalBytes 首次写入后即一致
            if(task.infoHash != snap.infoHash || task.name != name
               || task.totalBytes != snap.totalBytes) {
                std::string error;
                if(!ApplyBtMetadata(task, snap, error)) {
                    if(m_bt)
                        m_bt->Remove(snap.id, false);
                    FailTask(snap.id, error.empty() ? "BT 元数据处理失败" : error, true);
                    continue;
                }
            }
            if(task.status == DownloadStatus::Queued
               || task.status == DownloadStatus::FetchingMetadata) {
                std::string error;
                if(m_store->UpdateStatus(task.id, DownloadStatus::Downloading, error))
                    task.status = DownloadStatus::Downloading;
                else
                    LINAS_WARN("离线下载：BT 任务 %lld 置下载状态失败：%s",
                               static_cast<long long>(task.id), error.c_str());
            }
        }

        Runtime& rt = m_runtime[snap.id];
        if(rt.lastSample == 0) {
            rt.lastSample = nowMs;
            rt.lastBytes = static_cast<int64_t>(snap.downloadedBytes);
            rt.lastPersist = nowMs;
            rt.lastResume = nowMs;
        }
        rt.fromBt = true;
        rt.downloaded = static_cast<uint64_t>(snap.downloadedBytes);
        rt.total = static_cast<uint64_t>(snap.totalBytes);
        rt.uploaded = static_cast<uint64_t>(snap.uploadedBytes);
        rt.ratio = snap.ratio;
        rt.uploadRate = snap.uploadRate;
        // 有文件选择时，总进度只汇总「选中的文件」（qB 语义）
        rt.allSelComplete = false;
        rt.selKnown = false;
        rt.selDone = 0;
        rt.selTotal = 0;
        if(!snap.files.empty()) {
            uint64_t selDone = 0, selTotal = 0;
            bool allComplete = true;
            for(const auto& f : snap.files) {
                if(!f.selected) continue;
                selTotal += f.size;
                selDone += std::min<uint64_t>(f.downloaded, f.size);
                if(f.downloaded < f.size)
                    allComplete = false;
            }
            rt.selKnown = true;
            rt.selDone = selDone;
            rt.selTotal = selTotal;
            if(selTotal > 0) {
                rt.downloaded = selDone;
                rt.total = selTotal;
            }
            rt.allSelComplete = selTotal > 0 && allComplete;
        }

        // 文件清单修复：历史任务（qB 导入等）缺文件清单时用快照补齐（每会话一次）。
        // 元数据只在 name/totalBytes/infoHash 与快照不一致时写入，导入即一致的任务
        // 永远不会触发该路径 → 文件清单缺失但进度正常。
        if(snap.hasMetadata && !snap.files.empty() && !rt.filesRepaired) {
            rt.filesRepaired = true;
            std::vector<DownloadFileEntry> existing;
            if(m_store->ListFiles(snap.id, existing) && existing.empty()) {
                std::string metaError;
                DownloadTask fixed = task;
                if(ApplyBtMetadata(fixed, snap, metaError)
                   && m_store->UpdateMetadata(fixed.id, fixed.infoHash, fixed.name,
                                              fixed.totalBytes)) {
                    LINAS_INFO("离线下载：BT 任务 %lld 补齐文件清单（%zu 个文件）",
                               static_cast<long long>(snap.id), fixed.files.size());
                } else {
                    LINAS_WARN("离线下载：BT 任务 %lld 文件清单补齐失败：%s",
                               static_cast<long long>(snap.id), metaError.c_str());
                }
            }
        }

        if(nowMs - rt.lastResume >= 60000) {
            m_bt->SaveResume(snap.id);
            rt.lastResume = nowMs;
        }

        if((snap.finished || rt.allSelComplete)
           && task.status == DownloadStatus::Downloading) {
            const bool seedAfter = OptionBool(task.optionsJson, "seedAfterComplete",
                                              m_settings.seedAfterComplete);
            if(!seedAfter) {
                FinalizeBtTask(snap.id);
            } else if(snap.seedDone) {
                FinalizeBtTask(snap.id);
            } else {
                // 继续做种：状态标记 done（暂存仍保留），等分享率/时间达标再落位
                std::string error;
                if(m_store->UpdateStatus(snap.id, DownloadStatus::Moving, error)
                   && m_store->UpdateStatus(snap.id, DownloadStatus::Done, error)) {
                    task.status = DownloadStatus::Done;
                    LINAS_INFO("离线下载：任务 %lld 开始做种（分享率 %.2f）",
                               static_cast<long long>(snap.id), snap.ratio / 1000.0);
                } else {
                    LINAS_WARN("离线下载：任务 %lld 做种状态更新失败：%s",
                               static_cast<long long>(snap.id), error.c_str());
                }
            }
        } else if((snap.finished || rt.allSelComplete)
                  && task.status == DownloadStatus::Done
                  && snap.seedDone) {
            FinalizeBtTask(snap.id);
        }
    }
}

bool CDownloadManager::ApplyBtMetadata(DownloadTask& task,
                                       const CBtEngine::TorrentSnapshot& snapshot,
                                       std::string& error) {
    error.clear();
    const std::string name = SanitizeName(snapshot.name, task.id);
    int64_t duplicate = 0;
    if(m_store->FindActiveByInfoHash(std::string(), snapshot.infoHash, duplicate)
       && duplicate != task.id) {
        error = "该种子已在下载队列中";
        return false;
    }

    std::vector<DownloadFileEntry> files;
    files.reserve(snapshot.files.size());
    for(const auto& file : snapshot.files) {
        DownloadFileEntry entry;
        entry.fileIndex = file.index;
        entry.path = file.path;
        entry.size = file.size;
        entry.downloaded = file.downloaded;
        entry.selected = file.selected;
        files.push_back(entry);
    }

    // 配额 / 磁盘余量：拿到种子总大小后再查一次。
    // 外部数据目录（原地续传/导入）不占用目标根配额，也不需要建目标目录。
    const bool externalDir = OptionBool(task.optionsJson, "externalDataDir", false);
    if(!externalDir) {
        fs::path targetDir;
        if(!EnsureDestDir(task, targetDir, error))
            return false;
        if(task.destRoot == "@private" && m_auth != nullptr
           && !m_auth->CheckUserQuota(task.owner, snapshot.totalBytes, error)) {
            return false;
        }
    }

    if(!m_store->UpdateMetadata(task.id, snapshot.infoHash, name, snapshot.totalBytes)) {
        error = "保存种子元数据失败";
        return false;
    }
    if(!files.empty()) {
        // 已有文件选择（导入时按缺失文件预选 / 用户手选）按 index 保留，
        // 否则元数据重应用会把选择重置为全选
        std::map<int, bool> prevSel;
        std::vector<DownloadFileEntry> prev;
        if(m_store->ListFiles(task.id, prev)) {
            for(const auto& pf : prev)
                prevSel[pf.fileIndex] = pf.selected;
        }
        if(!prevSel.empty()) {
            for(auto& f : files) {
                const auto it = prevSel.find(f.fileIndex);
                if(it != prevSel.end())
                    f.selected = it->second;
            }
        }
        if(!m_store->ReplaceFiles(task.id, files)) {
            error = "保存种子文件列表失败";
            return false;
        }
    }

    task.infoHash = snapshot.infoHash;
    task.name = name;
    task.totalBytes = snapshot.totalBytes;
    task.files = files;
    LINAS_INFO("离线下载：BT 元数据就绪 id=%lld name=%s files=%zu total=%lld",
               static_cast<long long>(task.id), name.c_str(), files.size(),
               static_cast<long long>(snapshot.totalBytes));
    return true;
}

bool CDownloadManager::VerifyDigest(const DownloadTask& task, const fs::path& file,
                                    std::string& error) const {
    const std::string expected = OptionText(task.optionsJson, "sha256");
    if(expected.empty())
        return true;
    const std::string actual = crypto::SHA256::FileHex(file.string().c_str());
    if(actual.empty()) {
        error = "SHA-256 校验失败：无法读取文件";
        return false;
    }
    if(!EqualsIgnoreCase(actual, expected)) {
        error = "SHA-256 校验失败（期望 " + expected + "，实际 " + actual + "）";
        return false;
    }
    LINAS_INFO("离线下载 SHA-256 校验通过: id=%lld %s", static_cast<long long>(task.id),
               actual.c_str());
    return true;
}

void CDownloadManager::FinalizeBtTask(int64_t id) {
    DownloadTask task;
    if(!m_store->Get(id, task))
        return;
    if(task.kind != "bt")
        return;

    auto& rt = m_runtime[id];
    if(rt.finalizing)
        return;
    rt.finalizing = true;

    std::string error;
    if(m_bt) {
        if(!m_bt->PauseAndWait(id, error)) {
            m_runtime.erase(id);
            FailTask(id, error, true);
            return;
        }
        m_bt->Remove(id, false);
    }

    // 外部数据目录（qB 原目录保留 / 指定数据目录续传）：原地标记完成，
    // 不移动、不清理数据（CleanupStaging 的守卫也会跳过外部目录）
    if(OptionBool(task.optionsJson, "externalDataDir", false)) {
        DownloadTask done = task;
        done.status = DownloadStatus::Done;
        done.finalPath = task.stagingPath;
        done.progress = 1000;
        done.etaSeconds = 0;
        done.downloadRate = 0;
        done.uploadRate = 0;
        m_runtime.erase(id);
        m_store->UpdateFinalPath(id, task.stagingPath);
        m_store->UpdateRuntime(done);
        if(!m_store->UpdateStatus(id, DownloadStatus::Done, error))
            LINAS_WARN("下载任务 %lld 状态更新失败：%s", static_cast<long long>(id),
                       error.c_str());
        // 外部数据目录：保留种子/resume 元数据——用户日后对新选的未完成文件
        // 继续下载时任务可原地重启（CleanupStaging 的守卫也不会清理外部目录）
        PublishDone(done, task.stagingPath);
        LINAS_INFO("离线下载完成（外部数据目录，原地保留）: id=%lld %s",
                   static_cast<long long>(id), task.stagingPath.c_str());
        return;
    }

    const fs::path staging(task.stagingPath);
    std::error_code ec;
    if(!fs::exists(staging, ec) || !fs::is_directory(staging, ec)) {
        m_runtime.erase(id);
        FailTask(id, "暂存目录缺失，无法完成移动", true);
        return;
    }

    std::vector<fs::path> children;
    for(fs::directory_iterator it(staging, ec), end; it != end; it.increment(ec)) {
        if(ec)
            break;
        children.push_back(it->path());
    }
    if(ec || children.empty()) {
        m_runtime.erase(id);
        FailTask(id, "暂存目录为空，无法完成移动", true);
        return;
    }

    ec.clear();
    const uint64_t size = TreeSize(staging, ec);
    if(ec || size == 0) {
        m_runtime.erase(id);
        FailTask(id, "暂存文件不可读或为空", true);
        return;
    }

    fs::path dir;
    if(!EnsureDestDir(task, dir, error)) {
        m_runtime.erase(id);
        FailTask(id, error, true);
        return;
    }
    if(task.destRoot == "@private" && m_auth != nullptr
       && !m_auth->CheckUserQuota(task.owner, static_cast<int64_t>(size), error)) {
        m_runtime.erase(id);
        FailTask(id, error, true);
        return;
    }
    const fs::space_info space = fs::space(dir, ec);
    if(!ec && space.available < size) {
        m_runtime.erase(id);
        FailTask(id, "目标磁盘空间不足", true);
        return;
    }

    if(!OptionText(task.optionsJson, "sha256").empty()) {
        if(children.size() == 1) {
            if(!VerifyDigest(task, children.front(), error)) {
                m_runtime.erase(id);
                FailTask(id, error, true);
                return;
            }
        } else {
            // 多文件种子没有单一摘要语义：跳过校验并在日志中说明
            LINAS_WARN("下载任务 %lld 为多文件种子，已跳过 SHA-256 校验",
                       static_cast<long long>(id));
        }
    }

    if(task.status != DownloadStatus::Done) {
        if(!m_store->UpdateStatus(id, DownloadStatus::Moving, error)) {
            m_runtime.erase(id);
            FailTask(id, error.empty() ? "无法进入移动状态" : error, true);
            return;
        }
    }

    const fs::path desired = dir / SanitizeName(task.name, id);
    const fs::path final = UniqueTarget(desired);
    bool moved = false;
    if(children.size() == 1) {
        moved = MovePath(children.front(), final, error);
    } else {
        ec.clear();
        fs::create_directories(final, ec);
        if(ec) {
            error = "创建目标目录失败: " + ec.message();
        } else {
            moved = true;
            for(const auto& child : children) {
                if(!MovePath(child, final / child.filename(), error)) {
                    moved = false;
                    break;
                }
            }
        }
    }
    if(!moved) {
        m_runtime.erase(id);
        FailTask(id, error.empty() ? "移动到目标位置失败" : error, true);
        return;
    }

    IndexImported(task, final);
    IndexMedia(task, final);

    m_store->UpdateFinalPath(id, final.string());
    DownloadTask done = task;
    done.status = DownloadStatus::Done;
    done.finalPath = final.string();
    done.totalBytes = static_cast<int64_t>(size);
    done.downloadedBytes = static_cast<int64_t>(size);
    done.progress = 1000;
    done.downloadRate = 0;
    done.uploadRate = 0;
    done.etaSeconds = 0;
    m_store->UpdateRuntime(done);
    if(!m_store->UpdateStatus(id, DownloadStatus::Done, error)) {
        LINAS_WARN("下载任务 %lld 状态更新失败：%s", static_cast<long long>(id),
                   error.c_str());
    }
    m_runtime.erase(id);
    CleanupStaging(task);
    PublishDone(done, final.string());
    LINAS_INFO("离线下载完成（BT）: id=%lld %s", static_cast<long long>(id),
               final.c_str());
}

void CDownloadManager::OnHttpProgress(int64_t id, uint64_t downloaded, uint64_t total) {
    auto it = m_runtime.find(id);
    if(it == m_runtime.end())
        return;
    it->second.downloaded = downloaded;
    if(total > 0)
        it->second.total = total;
}

void CDownloadManager::OnHttpFinished(int64_t id, const std::string& error) {
    if(!error.empty()) {
        FailTask(id, error, true);
        return;
    }
    DownloadTask task;
    if(!m_store->Get(id, task))
        return;
    std::string moveError;
    if(!m_store->UpdateStatus(id, DownloadStatus::Moving, moveError)) {
        FailTask(id, moveError, false);
        return;
    }
    task.status = DownloadStatus::Moving;
    FinalizeTask(task);
}

void CDownloadManager::FinalizeTask(const DownloadTask& task) {
    const int64_t id = task.id;
    const std::string part = PartPathOf(task);
    std::error_code ec;
    if(!fs::exists(part, ec)) {
        FailTask(id, "暂存文件缺失，无法完成移动", true);
        return;
    }
    const uint64_t size = fs::file_size(part, ec);
    if(ec || size == 0) {
        FailTask(id, "暂存文件为空或不可读", true);
        return;
    }

    fs::path dir;
    std::string error;
    if(!CheckDestAccess(task, error)) {
        FailTask(id, error, true);
        return;
    }
    if(!EnsureDestDir(task, dir, error)) {
        FailTask(id, error, true);
        return;
    }
    if(m_auth != nullptr && task.destRoot == "@private") {
        if(!m_auth->CheckUserQuota(task.owner, size, error)) {
            FailTask(id, error, true);
            return;
        }
    }
    const fs::space_info space = fs::space(dir, ec);
    if(!ec && space.available < size) {
        FailTask(id, "目标磁盘空间不足", true);
        return;
    }

    if(!VerifyDigest(task, part, error)) {
        FailTask(id, error, true);
        return;
    }

    const fs::path final = UniqueTarget(dir / SanitizeName(task.name, id));
    fs::rename(part, final, ec);
    if(ec) {
        // 跨文件系统：复制后删除源
        std::error_code copyEc;
        fs::copy_file(part, final, fs::copy_options::none, copyEc);
        if(copyEc) {
            FailTask(id, "移动到目标位置失败: " + copyEc.message(), true);
            return;
        }
        fs::remove(part, copyEc);
    }

    IndexImported(task, final);
    IndexMedia(task, final);

    m_store->UpdateFinalPath(id, final.string());
    DownloadTask done = task;
    done.status = DownloadStatus::Done;
    done.finalPath = final.string();
    done.totalBytes = static_cast<int64_t>(size);
    done.downloadedBytes = static_cast<int64_t>(size);
    done.progress = 1000;
    done.downloadRate = 0;
    done.uploadRate = 0;
    done.etaSeconds = 0;
    m_store->UpdateRuntime(done);
    if(!m_store->UpdateStatus(id, DownloadStatus::Done, error))
        LINAS_WARN("下载任务 %lld 状态更新失败：%s", static_cast<long long>(id),
                   error.c_str());
    m_runtime.erase(id);
    CleanupStaging(task);
    PublishDone(done, final.string());
    LINAS_INFO("离线下载完成: id=%lld %s", static_cast<long long>(id), final.c_str());
}

void CDownloadManager::FailTask(int64_t id, const std::string& error, bool terminal) {
    m_runtime.erase(id);
    if(!m_store)
        return;
    m_store->SetError(id, error);
    DownloadTask task;
    task.id = id;
    const bool loaded = m_store->Get(id, task);
    if(loaded && terminal && !task.Terminal()) {
        std::string ignored;
        if(!m_store->UpdateStatus(id, DownloadStatus::Failed, ignored))
            LINAS_WARN("下载任务 %lld 置失败状态失败：%s", static_cast<long long>(id),
                       ignored.c_str());
    }
    PublishError(task, error, terminal);
    LINAS_WARN("离线下载失败: id=%lld %s", static_cast<long long>(id), error.c_str());
}

void CDownloadManager::CleanupStaging(const DownloadTask& task) {
    std::error_code ec;
    if(!task.resumePath.empty())
        fs::remove(task.resumePath, ec);
    if(!task.torrentPath.empty())
        fs::remove(task.torrentPath, ec);
    if(task.stagingPath.empty())
        return;
    const fs::path staging(task.stagingPath);
    // 只清理内部暂存目录（<根>/.linas-downloads/<id>），避免误删用户数据
    if(staging.parent_path().filename().string() != ".linas-downloads")
        return;
    fs::remove_all(staging, ec);
    // 暂存根目录为空时一并回收（remove 仅在空目录时成功，非空无副作用）
    if(!ec)
        fs::remove(staging.parent_path(), ec);
}

CDownloadManager::TaskAction CDownloadManager::PauseTask(const User& user, int64_t id,
                                                         std::string& error) {
    DownloadTask task;
    switch(GetTask(user, id, task, error)) {
        case TaskAccess::Ok:        break;
        case TaskAccess::NotFound:  return TaskAction::NotFound;
        case TaskAccess::Denied:    return TaskAction::Denied;
        case TaskAccess::Error:     return TaskAction::Error;
    }
    if(task.status == DownloadStatus::Paused)
        return TaskAction::Ok;
    if(task.status == DownloadStatus::Queued) {
        return m_store->UpdateStatus(id, DownloadStatus::Paused, error)
                   ? TaskAction::Ok : TaskAction::Error;
    }
    if(task.status == DownloadStatus::Downloading
       || task.status == DownloadStatus::FetchingMetadata) {
        if(task.kind == "bt") {
            if(m_bt) {
                m_bt->Pause(id);
                m_bt->SaveResume(id);
            }
            auto it = m_runtime.find(id);
            if(it != m_runtime.end()) {
                DownloadTask snapshot = task;
                snapshot.downloadedBytes = static_cast<int64_t>(it->second.downloaded);
                snapshot.uploadedBytes = static_cast<int64_t>(it->second.uploaded);
                snapshot.ratio = it->second.ratio;
                if(it->second.total > 0)
                    snapshot.totalBytes = static_cast<int64_t>(it->second.total);
                m_store->UpdateRuntime(snapshot);
            }
            return m_store->UpdateStatus(id, DownloadStatus::Paused, error)
                       ? TaskAction::Ok : TaskAction::Error;
        }
        if(m_http)
            m_http->Stop(id);
        auto it = m_runtime.find(id);
        if(it != m_runtime.end()) {
            DownloadTask snapshot = task;
            snapshot.downloadedBytes = static_cast<int64_t>(it->second.downloaded);
            if(it->second.total > 0)
                snapshot.totalBytes = static_cast<int64_t>(it->second.total);
            m_store->UpdateRuntime(snapshot);
            m_runtime.erase(it);
        }
        return m_store->UpdateStatus(id, DownloadStatus::Paused, error)
                   ? TaskAction::Ok : TaskAction::Error;
    }
    if(task.status == DownloadStatus::Moving) {
        error = "任务正在移动文件，无法暂停";
        return TaskAction::Conflict;
    }
    error = "当前状态不可暂停";
    return TaskAction::Conflict;
}

CDownloadManager::TaskAction CDownloadManager::ResumeTask(const User& user, int64_t id,
                                                          std::string& error) {
    DownloadTask task;
    switch(GetTask(user, id, task, error)) {
        case TaskAccess::Ok:        break;
        case TaskAccess::NotFound:  return TaskAction::NotFound;
        case TaskAccess::Denied:    return TaskAction::Denied;
        case TaskAccess::Error:     return TaskAction::Error;
    }
    if(task.Active() || task.status == DownloadStatus::Paused) {
        if(task.status == DownloadStatus::Paused) {
            m_store->SetError(id, "");
            return m_store->UpdateStatus(id, DownloadStatus::Queued, error)
                       ? TaskAction::Ok : TaskAction::Error;
        }
        return TaskAction::Ok;           // 已在队列/下载中：幂等
    }
    if(task.status == DownloadStatus::Failed) {
        // 统一走重试路径：清理 BT 残留并按 resume/.part 续传
        return RetryTask(user, id, error);
    }
    error = "已结束的任务不能继续";
    return TaskAction::Conflict;
}

CDownloadManager::TaskAction CDownloadManager::RetryTask(const User& user, int64_t id,
                                                         std::string& error) {
    DownloadTask task;
    switch(GetTask(user, id, task, error)) {
        case TaskAccess::Ok:        break;
        case TaskAccess::NotFound:  return TaskAction::NotFound;
        case TaskAccess::Denied:    return TaskAction::Denied;
        case TaskAccess::Error:     return TaskAction::Error;
    }
    if(task.status != DownloadStatus::Failed) {
        error = "只有失败的任务可以重试";
        return TaskAction::Conflict;
    }
    if(m_http)
        m_http->Stop(id);
    if(task.kind == "bt" && m_bt) {
        // 失败任务可能仍在 session 中：先移除，下一拍调度按 resume 重新加种
        m_bt->Remove(id, false);
    }
    m_runtime.erase(id);
    m_store->SetError(id, "");
    if(!m_store->UpdateStatus(id, DownloadStatus::Queued, error))
        return TaskAction::Error;

    DownloadTask snapshot = task;
    snapshot.status = DownloadStatus::Queued;
    snapshot.error.clear();
    snapshot.downloadRate = 0;
    snapshot.uploadRate = 0;
    PublishTask(snapshot);
    LINAS_INFO("离线下载重试: id=%lld kind=%s", static_cast<long long>(id),
               task.kind.c_str());
    return TaskAction::Ok;
}

CDownloadManager::TaskAction CDownloadManager::CancelTask(const User& user, int64_t id,
                                                          std::string& error) {
    DownloadTask task;
    switch(GetTask(user, id, task, error)) {
        case TaskAccess::Ok:        break;
        case TaskAccess::NotFound:  return TaskAction::NotFound;
        case TaskAccess::Denied:    return TaskAction::Denied;
        case TaskAccess::Error:     return TaskAction::Error;
    }
    if(task.status == DownloadStatus::Cancelled)
        return TaskAction::Ok;
    if(task.status == DownloadStatus::Done) {
        error = "已完成的下载请直接删除任务";
        return TaskAction::Conflict;
    }
    if(m_http)
        m_http->Stop(id);
    if(m_bt)
        m_bt->Remove(id, false);
    m_runtime.erase(id);
    if(!m_store->UpdateStatus(id, DownloadStatus::Cancelled, error))
        return TaskAction::Error;
    CleanupStaging(task);
    DownloadTask snapshot = task;
    snapshot.status = DownloadStatus::Cancelled;
    PublishTask(snapshot);
    return TaskAction::Ok;
}

CDownloadManager::TaskAction CDownloadManager::RemoveTask(const User& user, int64_t id,
                                                          bool deleteData,
                                                          std::string& error) {
    DownloadTask task;
    switch(GetTask(user, id, task, error)) {
        case TaskAccess::Ok:        break;
        case TaskAccess::NotFound:  return TaskAction::NotFound;
        case TaskAccess::Denied:    return TaskAction::Denied;
        case TaskAccess::Error:     return TaskAction::Error;
    }

    if(m_http)
        m_http->Stop(id);
    if(m_bt)
        m_bt->Remove(id, false);
    m_runtime.erase(id);
    CleanupStaging(task);

    if(deleteData && !task.finalPath.empty()) {
        // 只允许删除目标根内的路径（防止被篡改的 DB 值删到别处）
        fs::path rootPath;
        std::string rootError;
        bool rootOk = false;
        if(task.destRoot == "@private") {
            rootOk = IsSafeUserName(task.owner);
            if(rootOk)
                rootPath = fs::path(CConfig::Get("Files", "root", "./files"))
                           / ".users" / task.owner;
            else
                rootError = "任务所有者名称非法";
        } else {
            rootOk = ResolveRootPath(task.destRoot, rootPath, rootError);
        }
        if(rootOk && IsPathWithinRoot(rootPath.string(), task.finalPath)) {
            std::error_code ec;
            fs::remove_all(task.finalPath, ec);
            if(ec)
                LINAS_WARN("删除下载数据失败 %s: %s", task.finalPath.c_str(),
                           ec.message().c_str());
        } else {
            LINAS_WARN("拒绝删除目标位置之外的数据: %s（%s）", task.finalPath.c_str(),
                       rootError.c_str());
        }
    }

    if(!m_store->Remove(id)) {
        error = "删除任务记录失败";
        return TaskAction::Error;
    }
    error.clear();
    return TaskAction::Ok;
}

CDownloadManager::TaskAction CDownloadManager::BatchAction(const User& user,
                                                           const std::string& action,
                                                           const std::string& status,
                                                           bool deleteData, int& affected,
                                                           std::string& error,
                                                           const std::vector<std::string>& urls,
                                                           bool replace) {
    affected = 0;
    error.clear();
    if(!m_store) {
        error = "离线下载未启用";
        return TaskAction::Error;
    }
    std::vector<DownloadTask> tasks;
    if(!m_store->ListFiltered(user.name, std::string(), "id", "asc", 500, 0, tasks)) {
        error = "读取下载任务失败";
        return TaskAction::Error;
    }

    if(action == "pause" || action == "resume") {
        for(const auto& task : tasks) {
            std::string ignored;
            if(action == "pause") {
                if(task.status == DownloadStatus::Queued
                   || task.status == DownloadStatus::Downloading
                   || task.status == DownloadStatus::FetchingMetadata) {
                    if(PauseTask(user, task.id, ignored) == TaskAction::Ok)
                        ++affected;
                }
            } else if(task.status == DownloadStatus::Paused
                      || task.status == DownloadStatus::Failed) {
                if(ResumeTask(user, task.id, ignored) == TaskAction::Ok)
                    ++affected;
            }
        }
        return TaskAction::Ok;
    }

    if(action == "addTrackers") {
        // 给未结束的 BT 任务批量追加/替换 tracker（管理员）
        if(user.role != "admin") {
            error = "需要管理员权限";
            return TaskAction::Denied;
        }
        if(urls.empty()) {
            error = "tracker 列表为空";
            return TaskAction::Conflict;
        }
        for(const auto& task : tasks) {
            if(task.kind != "bt")
                continue;
            if(task.status == DownloadStatus::Done
               || task.status == DownloadStatus::Cancelled
               || task.status == DownloadStatus::Failed)
                continue;
            std::string ignored;
            std::vector<std::string> mergedOut;
            if(AddTaskTrackers(user, task.id, urls, replace, mergedOut, ignored)
               == TaskAction::Ok)
                ++affected;
        }
        return TaskAction::Ok;
    }

    if(action == "clear") {
        // status 为空 = 清理全部终态（done / cancelled / failed）
        DownloadStatus parsed = DownloadStatus::Done;
        const bool anyTerminal = status.empty();
        if(!anyTerminal
           && (!ParseDownloadStatus(ToLower(status), parsed)
               || (parsed != DownloadStatus::Done && parsed != DownloadStatus::Cancelled
                   && parsed != DownloadStatus::Failed))) {
            error = "只能清理已完成/已取消/失败的任务";
            return TaskAction::Conflict;
        }
        for(const auto& task : tasks) {
            const bool terminal = task.status == DownloadStatus::Done
                || task.status == DownloadStatus::Cancelled
                || task.status == DownloadStatus::Failed;
            if(!terminal)
                continue;
            if(!anyTerminal && task.status != parsed)
                continue;
            std::string ignored;
            if(RemoveTask(user, task.id, deleteData, ignored) == TaskAction::Ok)
                ++affected;
        }
        return TaskAction::Ok;
    }

    error = "未知的批量操作";
    return TaskAction::Conflict;
}

CDownloadManager::TaskAction CDownloadManager::SetTaskLimits(const User& user, int64_t id,
                                                             int64_t downloadLimit,
                                                             int64_t uploadLimit,
                                                             std::string& error) {
    if(downloadLimit < 0 || uploadLimit < 0) {
        error = "限速不能为负数";
        return TaskAction::Conflict;
    }
    DownloadTask task;
    switch(GetTask(user, id, task, error)) {
        case TaskAccess::Ok:        break;
        case TaskAccess::NotFound:  return TaskAction::NotFound;
        case TaskAccess::Denied:    return TaskAction::Denied;
        case TaskAccess::Error:     return TaskAction::Error;
    }
    if(!m_store->UpdateOptions(id, WithLimits(task.optionsJson, downloadLimit, uploadLimit))) {
        error = "保存限速失败";
        return TaskAction::Error;
    }
    // BT 任务立即生效；HTTP 任务更新客户端接收限速（0 = 回落到全局）
    if(task.kind == "bt" && m_bt) {
        m_bt->SetLimits(id, downloadLimit, uploadLimit);
        task.optionsJson = WithLimits(task.optionsJson, downloadLimit, uploadLimit);
        m_bt->Update(BtParamsOf(task));
    } else if(task.kind == "http" && m_http) {
        const int64_t effective = downloadLimit > 0 ? downloadLimit
                                                    : m_settings.downloadLimit;
        m_http->SetLimit(id, static_cast<uint64_t>(effective > 0 ? effective : 0));
    }
    return TaskAction::Ok;
}

CDownloadManager::TaskAction CDownloadManager::SetFileSelection(
    const User& user, int64_t id, const std::vector<int>& selected, std::string& error) {
    DownloadTask task;
    switch(GetTask(user, id, task, error)) {
        case TaskAccess::Ok:        break;
        case TaskAccess::NotFound:  return TaskAction::NotFound;
        case TaskAccess::Denied:    return TaskAction::Denied;
        case TaskAccess::Error:     return TaskAction::Error;
    }
    if(task.kind != "bt") {
        error = "只有 BT 任务支持文件选择";
        return TaskAction::Conflict;
    }
    if(task.status == DownloadStatus::Done || task.status == DownloadStatus::Cancelled) {
        // 外部数据目录的已完成 BT 任务：重新选择文件可继续下载缺失部分
        const bool restartable = task.status == DownloadStatus::Done
            && task.kind == "bt"
            && OptionBool(task.optionsJson, "externalDataDir", false);
        if(!restartable) {
            error = "已结束的任务不能修改文件选择";
            return TaskAction::Conflict;
        }
    }
    if(task.files.empty()) {
        error = "种子元数据尚未就绪";
        return TaskAction::Conflict;
    }

    std::vector<DownloadFileEntry> files = task.files;
    std::vector<bool> keep(files.size(), false);
    for(int index : selected) {
        if(index < 0 || static_cast<size_t>(index) >= files.size()) {
            error = "文件索引超出范围";
            return TaskAction::Conflict;
        }
        keep[static_cast<size_t>(index)] = true;
    }
    bool anySelected = false;
    for(size_t i = 0; i < files.size(); ++i) {
        files[i].selected = keep[i];
        anySelected = anySelected || keep[i];
    }
    if(!anySelected) {
        error = "至少选择一个文件";
        return TaskAction::Conflict;
    }
    if(!m_store->ReplaceFiles(id, files)) {
        error = "保存文件选择失败";
        return TaskAction::Error;
    }
    task.files = files;
    m_bt->SetFileSelection(id, selected);
    m_bt->Update(BtParamsOf(task));
    // 已完成任务新选了未完成的文件 → 回到队列重新下载（外部目录任务原地续传）
    if(task.status == DownloadStatus::Done) {
        bool hasIncomplete = false;
        for(const auto& f : task.files)
            if(f.selected && f.downloaded < f.size) { hasIncomplete = true; break; }
        if(hasIncomplete) {
            m_runtime.erase(id);
            std::string ignored;
            if(m_store->UpdateStatus(id, DownloadStatus::Queued, ignored)) {
                LINAS_INFO("下载任务 %lld 因新选了未完成文件回到队列",
                           static_cast<long long>(id));
            }
        }
    }
    return TaskAction::Ok;
}

CDownloadManager::TaskAction CDownloadManager::AddTaskTrackers(
    const User& user, int64_t id, const std::vector<std::string>& urls,
    bool replace, std::vector<std::string>& mergedOut, std::string& error) {
    mergedOut.clear();    if(urls.empty()) {
        error = "urls 为空";
        return TaskAction::Conflict;
    }
    if(urls.size() > 100) {
        error = "一次最多 100 个 tracker";
        return TaskAction::Conflict;
    }
    for(const auto& url : urls) {
        if(url.size() < 8 || url.find("://") == std::string::npos) {
            error = "tracker 格式不正确（应为 announce URL）：" + url;
            return TaskAction::Conflict;
        }
    }
    DownloadTask task;
    switch(GetTask(user, id, task, error)) {
        case TaskAccess::Ok:        break;
        case TaskAccess::NotFound:  return TaskAction::NotFound;
        case TaskAccess::Denied:    return TaskAction::Denied;
        case TaskAccess::Error:     return TaskAction::Error;
    }
    if(task.kind != "bt") {
        error = "仅 BT 任务支持追加 tracker";
        return TaskAction::Conflict;
    }
    // 与已有 extraTrackers 合并（追加模式去重；替换模式直接用传入列表）
    std::vector<std::string> merged;
    if(!replace) {
        cJSON* root = cJSON_Parse(task.optionsJson.c_str());
        const cJSON* arr = root != nullptr
            ? cJSON_GetObjectItemCaseSensitive(root, "extraTrackers") : nullptr;
        if(cJSON_IsArray(arr)) {
            const cJSON* item = nullptr;
            cJSON_ArrayForEach(item, arr) {
                if(cJSON_IsString(item) && item->valuestring != nullptr)
                    merged.emplace_back(item->valuestring);
            }
        }
        if(root != nullptr)
            cJSON_Delete(root);
        for(const auto& u : urls)
            if(std::find(merged.begin(), merged.end(), u) == merged.end())
                merged.push_back(u);
    } else {
        merged = urls;
    }
    if(!m_store->UpdateOptions(id, WithTrackers(task.optionsJson, merged, replace))) {
        error = "保存 tracker 失败";
        return TaskAction::Error;
    }
    if(m_bt) {
        m_bt->AddTrackers(id, urls, replace);
        task.optionsJson = WithTrackers(task.optionsJson, merged, replace);
        m_bt->Update(BtParamsOf(task));   // 让引擎记住 extraTrackers（重启恢复用）
    }
    mergedOut = merged;
    return TaskAction::Ok;
}

bool CDownloadManager::GetTorrentSnapshot(int64_t id,
                                          CBtEngine::TorrentSnapshot& out) const {
    return m_bt && m_bt->Snapshot(id, out);
}

CBtEngine::SessionInfo CDownloadManager::BtSessionInfo() const {
    return m_bt ? m_bt->Info() : CBtEngine::SessionInfo();
}

CDownloadManager::TaskAction CDownloadManager::ApplyBtSessionConfig(
    const User& user, int64_t downloadLimit, int64_t uploadLimit,
    int64_t altDownloadLimit, int64_t altUploadLimit, bool altSpeedEnabled, bool dht,
    std::string& error) {
    if(user.role != "admin") {
        error = "需要管理员权限";
        return TaskAction::Denied;
    }
    if(downloadLimit < 0 || uploadLimit < 0 || altDownloadLimit < 0
       || altUploadLimit < 0) {
        error = "限速不能为负数";
        return TaskAction::Conflict;
    }
    m_settings.downloadLimit = downloadLimit;
    m_settings.uploadLimit = uploadLimit;
    m_settings.altDownloadLimit = altDownloadLimit;
    m_settings.altUploadLimit = altUploadLimit;
    m_settings.altSpeedEnabled = altSpeedEnabled;
    m_settings.dht = dht;
    if(m_bt)
        m_bt->ApplyConfig(BtConfig());
    return TaskAction::Ok;
}

void CDownloadManager::ApplyRuntimeSettings() {
    LoadSettings();
    if(m_bt)
        m_bt->ApplyConfig(BtConfig());
    LINAS_INFO("离线下载配置已热应用（端口变化需重启）");
}

void CDownloadManager::Recover() {
    if(!m_store)
        return;

    // moving：上次在移动中断，重新移一次（暂存还在就继续）
    std::vector<DownloadTask> moving;
    m_store->ListByStatus("moving", moving);
    for(auto& task : moving) {
        LINAS_INFO("离线下载恢复移动: id=%lld kind=%s", static_cast<long long>(task.id),
                   task.kind.c_str());
        if(task.kind == "bt") {
            FinalizeBtTask(task.id);
            continue;
        }
        std::error_code ec;
        if(!fs::exists(PartPathOf(task), ec)) {
            FailTask(task.id, "暂存文件缺失，无法恢复移动", true);
            continue;
        }
        FinalizeTask(task);
    }

    // 其它活动状态：放回队列等待续传/重新加种
    for(const char* status : {"queued", "fetching_metadata", "downloading", "paused"}) {
        std::vector<DownloadTask> tasks;
        m_store->ListByStatus(status, tasks);
        for(auto& task : tasks) {
            if(task.kind == "bt" && !m_btAvailable) {
                FailTask(task.id, "BT 引擎未启用，任务已停止", true);
                continue;
            }
            if(task.status == DownloadStatus::Paused)
                continue;
            std::string error;
            if(m_store->UpdateStatus(task.id, DownloadStatus::Queued, error))
                LINAS_INFO("离线下载恢复排队: id=%lld（%.1f%%）",
                           static_cast<long long>(task.id), task.progress / 10.0);
            else
                LINAS_WARN("离线下载恢复失败: id=%lld %s",
                           static_cast<long long>(task.id), error.c_str());
        }
    }
}

void CDownloadManager::PublishTask(const DownloadTask& task) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "id", static_cast<double>(task.id));
    cJSON_AddStringToObject(root, "status", DownloadStatusName(task.status));
    cJSON_AddNumberToObject(root, "progress", task.progress);
    cJSON_AddNumberToObject(root, "totalBytes", static_cast<double>(task.totalBytes));
    cJSON_AddNumberToObject(root, "downloadedBytes",
                            static_cast<double>(task.downloadedBytes));
    char* text = cJSON_PrintUnformatted(root);
    if(text != nullptr) {
        CEventBus::Instance().Publish("download.task", text);
        cJSON_free(text);
    }
    cJSON_Delete(root);
}

void CDownloadManager::PublishDone(const DownloadTask& task, const std::string& finalPath) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "id", static_cast<double>(task.id));
    cJSON_AddStringToObject(root, "name", task.name.c_str());
    cJSON_AddStringToObject(root, "destRoot", task.destRoot.c_str());
    cJSON_AddStringToObject(root, "destPath", task.destPath.c_str());
    cJSON_AddStringToObject(root, "path", finalPath.c_str());
    char* text = cJSON_PrintUnformatted(root);
    if(text != nullptr) {
        CEventBus::Instance().Publish("download.done", text);
        cJSON_free(text);
    }
    cJSON_Delete(root);

    if(m_settings.notify) {
        const std::string name = task.name.empty()
                                     ? "任务 " + std::to_string(task.id) : task.name;
        std::string where = task.destRoot;
        if(!task.destPath.empty())
            where += " / " + task.destPath;
        CNotifier::Instance().Notify("离线下载完成: " + name,
                                     "位置：" + where + "\n文件：" + finalPath, "info");
    }
}

void CDownloadManager::PublishError(const DownloadTask& task, const std::string& error,
                                    bool notify) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "id", static_cast<double>(task.id));
    cJSON_AddStringToObject(root, "name", task.name.c_str());
    cJSON_AddStringToObject(root, "error", error.c_str());
    char* text = cJSON_PrintUnformatted(root);
    if(text != nullptr) {
        CEventBus::Instance().Publish("download.error", text);
        cJSON_free(text);
    }
    cJSON_Delete(root);

    if(notify && m_settings.notify) {
        const std::string name = task.name.empty()
                                     ? "任务 " + std::to_string(task.id) : task.name;
        CNotifier::Instance().Notify("离线下载失败: " + name, error, "warn");
    }
}

LINAS_REGISTER_MODULE("download", CDownloadManager);

} // namespace linas

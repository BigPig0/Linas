#include "api_server.h"
#include "api_server_util.h"
#include "acl_provider.h"

#include "api_server.h"
#include "module_registry.h"
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <memory>
#include "application.h"
#include "auth_manager.h"
#include "config.h"
#include "config_writer.h"
#include "schema.h"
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
#include "thumbnail.h"
#include "mount_manager.h"
#include "transcoder.h"
#include "video_library.h"
#include "remux.h"
#include "fs_path.h"
#include "storage_manager.h"

namespace linas {

namespace {

struct RemuxJob {
    uv_work_t            req{};
    CApiServer*          self = nullptr;
    std::string          path;
    std::string          output;
    bool                 compress = false;     // false = 只重排容器；true = H.264+AAC 重编码
    int                  maxHeight = 720;      // 0 = 保持原高度
    int                  videoKbps = 2000;
    int                  audioKbps = 128;
    CVideoRemux::Result  result;
    bool                 ok = false;
    std::string          error;
};

/** 压缩输出名：<主名>.compressed.mp4；已存在则追加 -2、-3…（绝不覆盖） */
std::string SuggestCompressedOutput(const std::string& src) {
    const fs::path path(src);
    const std::string stem = path.stem().string();
    const std::string dir = path.parent_path().string();
    std::error_code ec;
    std::string name = stem + ".compressed.mp4";
    for(int i = 2; fs::exists(fs::path(dir) / name, ec) && i < 1000; ++i)
        name = stem + ".compressed-" + std::to_string(i) + ".mp4";
    return (fs::path(dir) / name).string();
}

/**
 * 去重预筛用的「快速哈希」：文件首尾各 256KB + 大小。
 *
 * 整文件 SHA1 要读完整个文件；同尺寸的大文件（视频/RAW）里绝大多数并不是重复项，
 * 先用首尾一小段排除掉，只有快速哈希也相同的才需要整文件比对。
 * 快速哈希相同**不保证**内容相同 —— 最终仍以整文件 SHA1 分组，结论不受影响。
 */
bool QuickHash(const std::string& path, uint64_t size, uint8_t out[20]) {
    const size_t kChunk = 256 * 1024;
    std::ifstream in(path, std::ios::binary);
    if(!in)
        return false;
    crypto::SHA1 sha;
    sha.Init();
    std::vector<char> buf(kChunk);

    const size_t head = size < kChunk ? static_cast<size_t>(size) : kChunk;
    in.read(buf.data(), static_cast<std::streamsize>(head));
    if(!in && !in.eof())
        return false;
    if(in.gcount() > 0)
        sha.Update(reinterpret_cast<const uint8_t*>(buf.data()),
                   static_cast<size_t>(in.gcount()));

    if(size > kChunk * 2) {
        in.clear();
        in.seekg(-static_cast<std::streamoff>(kChunk), std::ios::end);
        in.read(buf.data(), kChunk);
        if(in.gcount() > 0)
            sha.Update(reinterpret_cast<const uint8_t*>(buf.data()),
                       static_cast<size_t>(in.gcount()));
    }

    uint8_t sizeBytes[8];
    for(int i = 0; i < 8; ++i)
        sizeBytes[i] = static_cast<uint8_t>((size >> (i * 8)) & 0xFF);
    sha.Update(sizeBytes, sizeof(sizeBytes));
    sha.Finalize();
    const uint8_t* digest = sha.Result();
    if(digest == nullptr)
        return false;
    std::memcpy(out, digest, 20);
    return true;
}

/** 20 字节摘要 → 小写十六进制 */
std::string HexDigest(const uint8_t* digest) {
    static const char* kHex = "0123456789abcdef";
    std::string hex;
    hex.reserve(40);
    for(int i = 0; i < 20; ++i) {
        hex.push_back(kHex[digest[i] >> 4]);
        hex.push_back(kHex[digest[i] & 0x0F]);
    }
    return hex;
}

} // namespace

namespace {

/** 后台扫描任务（uv_queue_work） */
struct DedupJob {
    uv_work_t                            req{};
    CApiServer*                          self = nullptr;
    std::vector<CApiServer::DedupRoot>   roots;
    std::vector<CApiServer::DedupGroup>  groups;
    std::atomic<int>                     processed{0};
    std::string                          error;
};

} // namespace

namespace {

/** 从请求体里取一个文件结果对象（单条或批量元素） */
struct AiResultInput {
    std::string model;
    std::string path;
    int64_t     size = -1;
    int64_t     mtime = -1;
    bool        replace = true;
    std::vector<CMetadataStore::AiItem>   items;
    std::vector<CMetadataStore::AiPerson> people;
};

bool ParseAiResult(cJSON* obj, AiResultInput& out, std::string& error) {
    if(!cJSON_IsObject(obj)) {
        error = "结果项必须是对象";
        return false;
    }
    auto text = [obj](const char* key) -> std::string {
        cJSON* item = cJSON_GetObjectItemCaseSensitive(obj, key);
        return cJSON_IsString(item) ? item->valuestring : std::string();
    };
    out.model = text("model");
    out.path = text("path");
    cJSON* size = cJSON_GetObjectItemCaseSensitive(obj, "size");
    if(cJSON_IsNumber(size))
        out.size = static_cast<int64_t>(size->valuedouble);
    cJSON* mtime = cJSON_GetObjectItemCaseSensitive(obj, "mtime");
    if(cJSON_IsNumber(mtime))
        out.mtime = static_cast<int64_t>(mtime->valuedouble);
    cJSON* replace = cJSON_GetObjectItemCaseSensitive(obj, "replace");
    if(cJSON_IsBool(replace))
        out.replace = cJSON_IsTrue(replace);
    if(out.model.empty() || out.path.empty()) {
        error = "model/path 不能为空";
        return false;
    }
    cJSON* items = cJSON_GetObjectItemCaseSensitive(obj, "items");
    if(cJSON_IsArray(items)) {
        const int count = cJSON_GetArraySize(items);
        for(int i = 0; i < count; ++i) {
            cJSON* node = cJSON_GetArrayItem(items, i);
            if(!cJSON_IsObject(node))
                continue;
            CMetadataStore::AiItem item;
            cJSON* kind = cJSON_GetObjectItemCaseSensitive(node, "kind");
            cJSON* label = cJSON_GetObjectItemCaseSensitive(node, "label");
            if(!cJSON_IsString(kind) || !cJSON_IsString(label))
                continue;
            item.kind = kind->valuestring;
            item.label = label->valuestring;
            cJSON* score = cJSON_GetObjectItemCaseSensitive(node, "score");
            if(cJSON_IsNumber(score))
                item.score = score->valuedouble;
            cJSON* box = cJSON_GetObjectItemCaseSensitive(node, "box");
            if(cJSON_IsString(box))
                item.box = box->valuestring;
            cJSON* extra = cJSON_GetObjectItemCaseSensitive(node, "extra");
            if(cJSON_IsString(extra))
                item.extra = extra->valuestring;
            out.items.push_back(std::move(item));
        }
    }
    cJSON* people = cJSON_GetObjectItemCaseSensitive(obj, "people");
    if(cJSON_IsArray(people)) {
        const int count = cJSON_GetArraySize(people);
        for(int i = 0; i < count; ++i) {
            cJSON* node = cJSON_GetArrayItem(people, i);
            if(!cJSON_IsObject(node))
                continue;
            CMetadataStore::AiPerson person;
            cJSON* key = cJSON_GetObjectItemCaseSensitive(node, "key");
            if(!cJSON_IsString(key) || std::string(key->valuestring).empty())
                continue;
            person.key = key->valuestring;
            cJSON* name = cJSON_GetObjectItemCaseSensitive(node, "name");
            if(cJSON_IsString(name))
                person.name = name->valuestring;
            cJSON* cover = cJSON_GetObjectItemCaseSensitive(node, "cover");
            if(cJSON_IsString(cover))
                person.cover = cover->valuestring;
            out.people.push_back(std::move(person));
        }
    }
    return true;
}

} // namespace

bool CApiServer::CanAccessLib(int64_t libId) {
    if(libId < 0)
        return false;                                 // 未索引/不存在
    if(libId == 0)
        return true;                                  // 自建相册：所有登录用户
    // m_currentLibs 在鉴权时加载（管理员 = 全部现存图库）：
    // 已删除的图库 id 不在其中，即使是管理员也视为不可访问。
    if(std::find(m_currentLibs.begin(), m_currentLibs.end(), libId) == m_currentLibs.end())
        return false;
    return m_store.CanAccessLib(libId, m_currentUser, m_currentRole, m_currentAdmin);
}

bool CApiServer::CheckMediaPathAccess(const std::string& fsPath, bool byThumb,
                                      uvNetPlus::Http::CHttpResponse& response) {
    if(fsPath.empty()) {
        SendError(response, 400, "path required");
        return false;
    }
    const int64_t libId = byThumb ? m_store.LibIdOfThumb(fsPath)
                                  : m_store.LibIdOfPath(fsPath);
    if(libId < 0) {
        SendError(response, 403, "forbidden");     // 未索引/越界：统一 403，不泄露索引状态
        return false;
    }
    if(!CanAccessLib(libId)) {
        SendError(response, 403, "forbidden");
        return false;
    }
    return true;
}

void CApiServer::HandleMediaLibs(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                                 const std::string& query,
                                 uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    User user;
    std::string authQuery = query;
    if(m_authRequired && !Authorize(msg, authQuery, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    const bool admin = (user.role == "admin");

    // /api/media/libs/<id>/acl：设置用户/组 × 读/写授权（显式白名单，默认仅管理员）
    if(path.rfind("/api/media/libs/", 0) == 0) {
        if(!admin) {
            SendError(response, 403, "forbidden");
            return;
        }
        if(msg.method != METHOD::POST) {
            SendError(response, 405, "method not allowed");
            return;
        }
        const std::string tail = path.substr(std::string("/api/media/libs/").size());
        const size_t slash = tail.find('/');
        const int64_t id = std::strtoll(UrlDecode(tail.substr(0, slash)).c_str(), nullptr, 10);
        if(id <= 0 || slash == std::string::npos
           || tail.substr(slash) != "/acl") {
            SendError(response, 400, "路径应为 /api/media/libs/<id>/acl");
            return;
        }
        {
            // 私有相册（kind=personal）归本人，管理员也不能改其授权
            bool personal = false;
            for(const auto& lib : m_store.ListMediaLibs()) {
                if(lib.id == id && lib.kind == "personal") {
                    personal = true;
                    break;
                }
            }
            if(personal) {
                SendError(response, 400, "私有相册属于本人数据，不支持分配授权");
                return;
            }
        }
        if(!m_store.SetMediaLibAcl(id,
                                   JsonStringList(msg.content, "readUsers"),
                                   JsonStringList(msg.content, "writeUsers"),
                                   JsonStringList(msg.content, "readGroups"),
                                   JsonStringList(msg.content, "writeGroups"))) {
            SendError(response, 500, "写入授权失败");
            return;
        }
        AuditAdmin("media.lib.acl", std::to_string(id), true, "授权已更新");
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/media/libs" && msg.method == METHOD::GET) {
        cJSON* root = cJSON_CreateArray();
        for(const auto& lib : m_store.ListMediaLibs()) {
            if(!CanAccessLib(lib.id))
                continue;                       // personal 库即使管理员也不列出（非本人）
            cJSON* node = cJSON_CreateObject();
            cJSON_AddNumberToObject(node, "id", static_cast<double>(lib.id));
            cJSON_AddStringToObject(node, "name", lib.name.c_str());
            cJSON_AddStringToObject(node, "kind", lib.kind.c_str());
            cJSON_AddNumberToObject(node, "count", static_cast<double>(lib.count));
            if(admin) {
                cJSON_AddStringToObject(node, "path", lib.path.c_str());
                auto addList = [&node](const char* key, const std::vector<std::string>& v) {
                    cJSON* arr = cJSON_CreateArray();
                    for(const auto& name : v)
                        cJSON_AddItemToArray(arr, cJSON_CreateString(name.c_str()));
                    cJSON_AddItemToObject(node, key, arr);
                };
                addList("readUsers", lib.users);
                addList("writeUsers", lib.writeUsers);
                addList("readGroups", lib.groups);
                addList("writeGroups", lib.writeGroups);
            }
            cJSON_AddItemToArray(root, node);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/media/libs" && msg.method == METHOD::POST) {
        if(!admin) {
            SendError(response, 403, "forbidden");
            return;
        }
        const std::string name = JsonString(msg.content, "name");
        const std::string libPath = JsonString(msg.content, "path");
        int64_t id = 0;
        std::string error;
        if(!m_store.CreateMediaLib(name, libPath, id, error)) {
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("media.lib.create", name, true, libPath);
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddNumberToObject(root, "id", static_cast<double>(id));
        SendJson(response, root, 201);
        cJSON_Delete(root);
        return;
    }

    // 图库内创建文件夹（本地目录；媒体扫描会自动收录其中的媒体）
    if(path == "/api/media/libs/folder" && msg.method == METHOD::POST) {
        const int64_t libId = std::strtoll(JsonString(msg.content, "lib").c_str(),
                                           nullptr, 10);
        const std::string rawName = JsonString(msg.content, "name");
        std::string rel;
        std::string error;
        if(!CFsPath::NormalizeRel(rawName, rel, error)) {
            SendError(response, 400, error.empty() ? "文件夹名非法" : error.c_str());
            return;
        }
        if(!m_store.CanWriteLib(libId, m_currentUser, m_currentRole, m_currentAdmin)) {
            SendError(response, 403, "forbidden");
            return;
        }
        const auto libs = m_store.ListMediaLibs();
        auto it = std::find_if(libs.begin(), libs.end(),
                               [libId](const CMetadataStore::MediaLib& l) { return l.id == libId; });
        if(it == libs.end() || it->path.empty()) {
            SendError(response, 404, "图库不存在");
            return;
        }
        namespace fsns = std::filesystem;
        std::error_code ec;
        const fsns::path root = fsns::weakly_canonical(fsns::path(it->path), ec);
        const fsns::path target = fsns::weakly_canonical(root / fsns::path(rel), ec);
        const std::string rootStr = root.string();
        const std::string targetStr = target.string();
        if(ec || targetStr.size() <= rootStr.size()
           || targetStr.compare(0, rootStr.size(), rootStr) != 0
           || targetStr[rootStr.size()] != '/') {
            SendError(response, 400, "路径越界");
            return;
        }
        fsns::create_directories(target, ec);
        if(ec) {
            SendError(response, 500, ec.message().c_str());
            return;
        }
        AuditAdmin("media.lib.mkdir", it->name + "/" + rel, true);
        SendOk(response, 201, "created");
        return;
    }

    if(path == "/api/media/libs" && msg.method == METHOD::DEL) {
        if(!admin) {
            SendError(response, 403, "forbidden");
            return;
        }
        const int64_t id = std::strtoll(UrlDecode(QueryValue(query, "id")).c_str(), nullptr, 10);
        if(id <= 0) {
            SendError(response, 400, "缺少 id");
            return;
        }
        const int removed = m_store.RemoveMediaLib(id);
        AuditAdmin("media.lib.remove", std::to_string(id), true,
                   std::to_string(removed) + " 条索引（磁盘文件保留）");
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddNumberToObject(root, "removed", removed);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    SendError(response, 405, "method not allowed");
}


void CApiServer::HandleRemux(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                             uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    User user;
    if(m_authRequired && !Authorize(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    if(msg.method == METHOD::GET) {
        cJSON* root = cJSON_CreateObject();
        cJSON* active = cJSON_CreateArray();
        {
            std::lock_guard<std::mutex> lock(m_remuxMutex);
            for(const auto& path : m_remuxActive)
                cJSON_AddItemToArray(active, cJSON_CreateString(path.c_str()));
        }
        cJSON_AddItemToObject(root, "active", active);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    if(msg.method != METHOD::POST) {
        SendError(response, 405, "method not allowed");
        return;
    }

    const std::string file = JsonString(msg.content, "path");
    bool compress = false;
    int maxHeight = 720;
    int videoKbps = 2000;
    int audioKbps = 128;
    {
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr) {
            SendError(response, 400, "invalid json");
            return;
        }
        cJSON* flag = cJSON_GetObjectItemCaseSensitive(body, "compress");
        compress = cJSON_IsTrue(flag) || (cJSON_IsNumber(flag) && flag->valuedouble != 0);
        auto intField = [body](const char* key, int fallback, bool& valid) {
            cJSON* node = cJSON_GetObjectItemCaseSensitive(body, key);
            if(node == nullptr)
                return fallback;
            if(!cJSON_IsNumber(node)) {
                valid = false;
                return fallback;
            }
            return static_cast<int>(node->valuedouble);
        };
        bool valid = true;
        maxHeight = intField("maxHeight", 720, valid);
        videoKbps = intField("videoBitrateKbps", 2000, valid);
        audioKbps = intField("audioBitrateKbps", 128, valid);
        cJSON_Delete(body);
        if(!valid) {
            SendError(response, 400, "压缩参数必须是数字");
            return;
        }
    }
    if(compress && ((maxHeight != 0 && (maxHeight < 144 || maxHeight > 2160))
                    || videoKbps < 200 || videoKbps > 20000
                    || audioKbps < 32 || audioKbps > 512)) {
        SendError(response, 400,
                  "压缩参数超出范围（maxHeight 0/144-2160，视频 200-20000 kbps，"
                  "音频 32-512 kbps）");
        return;
    }
    const std::string mediaRoot = CConfig::Get("Media", "scanDir", "./media");
    if(file.empty() || !IsUnderDir(mediaRoot, file)) {
        SendError(response, 400, "path 必须位于媒体目录内");
        return;
    }
    std::error_code ec;
    if(!fs::is_regular_file(file, ec)) {
        SendError(response, 404, "文件不存在");
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_remuxMutex);
        if(m_remuxActive.count(file) != 0) {
            SendError(response, 409, "该文件正在处理（转封装/压缩）");
            return;
        }
        m_remuxActive.insert(file);
    }

    auto job = new RemuxJob();
    job->self = this;
    job->req.data = job;
    job->path = file;
    job->compress = compress;
    job->maxHeight = maxHeight;
    job->videoKbps = videoKbps;
    job->audioKbps = audioKbps;
    job->output = compress ? SuggestCompressedOutput(file)
                           : CVideoRemux::SuggestOutput(file);

    uv_queue_work(m_app->Loop(), &job->req,
        [](uv_work_t* req) {
            RemuxJob* job = static_cast<RemuxJob*>(req->data);
            if(job->compress) {
                CTranscodeSession::Options options;
                options.maxHeight = job->maxHeight;
                options.videoBitrateKbps = job->videoKbps;
                options.audioBitrateKbps = job->audioKbps;
                job->ok = CTranscodeSession::RunToFile(job->path, job->output, options,
                                                       job->error);
            } else {
                job->ok = CVideoRemux::Run(job->path, job->output, &job->result, job->error);
            }
        },
        [](uv_work_t* req, int) {
            RemuxJob* job = static_cast<RemuxJob*>(req->data);
            CApiServer* self = job->self;
            {
                std::lock_guard<std::mutex> lock(self->m_remuxMutex);
                self->m_remuxActive.erase(job->path);
            }
            cJSON* payload = cJSON_CreateObject();
            cJSON_AddStringToObject(payload, "state", job->ok ? "done" : "error");
            cJSON_AddStringToObject(payload, "path", job->path.c_str());
            cJSON_AddStringToObject(payload, "output", job->output.c_str());
            if(!job->ok)
                cJSON_AddStringToObject(payload, "error", job->error.c_str());
            char* text = cJSON_PrintUnformatted(payload);
            CEventBus::Instance().Publish("media.remux", text != nullptr ? text : "{}");
            cJSON_free(text);
            cJSON_Delete(payload);
            if(job->ok) {
                if(job->compress)
                    LINAS_INFO("转码压缩完成: %s -> %s", job->path.c_str(),
                               job->output.c_str());
                else
                    LINAS_INFO("转封装完成: %s -> %s（视频 %d / 音频 %d 流）",
                               job->path.c_str(), job->output.c_str(),
                               job->result.videoStreams, job->result.audioStreams);
                if(auto* media = dynamic_cast<CMediaLibrary*>(self->m_app->FindModule("media")))
                    media->ScanNow();                  // 增量扫描收录新文件
            } else {
                LINAS_WARN("%s失败: %s（%s）", job->compress ? "转码压缩" : "转封装",
                           job->path.c_str(), job->error.c_str());
            }
            delete job;
        });

    AuditAdmin("media.remux", file, true, compress ? "启动压缩转码" : "启动转封装");
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "started", true);
    cJSON_AddBoolToObject(root, "compress", compress);
    cJSON_AddStringToObject(root, "output", job->output.c_str());
    SendJson(response, root, 202);
    cJSON_Delete(root);
}


std::vector<CApiServer::DedupRoot> CApiServer::DedupRootsFor(const User& user) {
    CConfig::Reload();
    std::vector<DedupRoot> roots;
    auto add = [&roots](const std::string& path, const std::string& name, bool /*writable*/) {
        if(path.empty())
            return;
        std::error_code ec;
        const std::string abs = fs::weakly_canonical(fs::path(path), ec).string();
        if(ec || abs.empty())
            return;
        // 已经被更上层的根覆盖就跳过（避免同一文件被重复统计）
        for(const auto& existing : roots) {
            if(abs == existing.path || (abs.size() > existing.path.size()
                && abs.compare(0, existing.path.size(), existing.path) == 0
                && abs[existing.path.size()] == '/'))
                return;
        }
        DedupRoot root;
        root.path = abs;
        root.share.name = name;
        root.share.path = path;
        root.share.protocol = "webdav";
        roots.push_back(std::move(root));
    };

    // 相册（照片/视频）—— 与网盘是两套存储，这里都覆盖
    add(CConfig::Get("Media", "scanDir", "./photos"), "@album", true);
    // 本人网盘（<网盘根>/.users/<用户名>）
    if(!user.name.empty())
        add((fs::path(CConfig::Get("Files", "root", "./files")) / ".users" / user.name).string(),
            "@private", true);
    // 本地文件夹（管理员登记，按用户授权过滤）
    if(auto* mounts = dynamic_cast<CMountManager*>(m_app->FindModule("mount"))) {
        const bool admin = (user.role == "admin");
        for(const auto& mount : mounts->ListMounts()) {
            if(!mount.enabled || mount.driver != "local")
                continue;
            if(!mounts->CanAccess(mount.id, user.name, user.role, admin, false))
                continue;
            std::string root;
            std::string error;
            if(!mounts->LocalRootPath(mount.id, root, error))
                continue;
            add(root, mount.name, false);
        }
    }
    // 用户可读的共享
    for(const auto& share : ListShares()) {
        if(!ShareAllows(user, share, "webdav"))
            continue;
        add(share.path, share.name, ShareAllowsWrite(user, share, "webdav"));
    }
    return roots;
}

bool CApiServer::StartDedupScan(const User& user) {
    if(m_dedupRunning.exchange(true))
        return false;                                // 已在跑

    auto job = new DedupJob();
    job->self = this;
    job->req.data = job;                             // uv_queue_work 回调通过 req->data 取回
    job->roots = DedupRootsFor(user);
    m_dedupScope = user.name;
    m_dedupRoots = job->roots;
    m_dedupTotal = 0;
    m_dedupProcessed = 0;

    uv_queue_work(m_app->Loop(), &job->req,
        [](uv_work_t* req) {
            DedupJob* job = static_cast<DedupJob*>(req->data);
            // 1) 枚举所有根下的候选文件（跳过回收站与上传中的临时文件）
            std::vector<std::pair<std::string, uint64_t>> files;
            for(const auto& root : job->roots) {
                std::error_code ec;
                for(const auto& entry : fs::recursive_directory_iterator(
                        root.path, fs::directory_options::skip_permission_denied, ec)) {
                    if(ec)
                        break;
                    std::error_code itemEc;
                    if(!entry.is_regular_file(itemEc))
                        continue;
                    if(entry.path().filename().string()
                           .rfind(".linas-part-", 0) == 0)
                        continue;
                    if(CShareTrash::IsTrashPath(entry.path().string()))
                        continue;
                    const uint64_t size = static_cast<uint64_t>(entry.file_size(itemEc));
                    if(itemEc || size == 0)
                        continue;
                    files.emplace_back(entry.path().string(), size);
                }
            }
            job->self->m_dedupTotal = static_cast<int>(files.size());

            // 2) 先按大小分组，只有同尺寸的才需要算哈希
            std::map<uint64_t, std::vector<std::string>> bySize;
            for(const auto& item : files)
                bySize[item.second].push_back(item.first);
            std::vector<std::string> candidates;
            for(const auto& kv : bySize) {
                if(kv.second.size() < 2)
                    continue;
                for(const auto& path : kv.second)
                    candidates.push_back(path);
            }
            job->self->m_dedupTotal = static_cast<int>(candidates.size());

            // 3) 快速哈希预筛：只有首尾相同（且大小相同）的文件才做整文件 SHA1
            std::map<std::string, std::vector<std::string>> byQuick;
            std::vector<std::string> needFull;
            for(const auto& kv : bySize) {
                if(kv.second.size() < 2)
                    continue;                    // 尺寸唯一 → 不可能重复
                for(const auto& path : kv.second) {
                    uint8_t digest[20] = {0};
                    if(QuickHash(path, kv.first, digest))
                        byQuick[HexDigest(digest)].push_back(path);
                    else
                        needFull.push_back(path);   // 读不了首尾 → 直接走整文件
                    job->processed++;
                    job->self->m_dedupProcessed = job->processed.load();
                }
            }
            std::vector<std::string> toHash;
            for(auto& kv : byQuick) {
                if(kv.second.size() > 1)
                    toHash.insert(toHash.end(), kv.second.begin(), kv.second.end());
            }
            toHash.insert(toHash.end(), needFull.begin(), needFull.end());
            job->self->m_dedupTotal =
                static_cast<int>(job->processed.load() + toHash.size());

            // 4) 整文件 SHA1：确定真正的重复组
            std::map<std::string, CApiServer::DedupGroup> byHash;
            for(const auto& path : toHash) {
                crypto::SHA1 sha;
                uint8_t digest[20] = {0};
                if(sha.File(path.c_str(), digest) != nullptr) {
                    const std::string hex = HexDigest(digest);
                    CApiServer::DedupGroup& group = byHash[hex];
                    group.hash = hex;
                    std::error_code ec;
                    group.size = static_cast<uint64_t>(fs::file_size(path, ec));
                    group.paths.push_back(path);
                }
                job->processed++;
                job->self->m_dedupProcessed = job->processed.load();
            }
            for(auto& kv : byHash) {
                if(kv.second.paths.size() > 1)
                    job->groups.push_back(std::move(kv.second));
            }
        },
        [](uv_work_t* req, int) {
            DedupJob* job = static_cast<DedupJob*>(req->data);
            CApiServer* self = job->self;
            {
                std::lock_guard<std::mutex> lock(self->m_dedupMutex);
                self->m_dedupGroups = std::move(job->groups);
                self->m_dedupScannedAt = static_cast<int64_t>(std::time(nullptr));
            }
            self->m_dedupRunning = false;
            self->m_dedupProcessed = self->m_dedupTotal.load();
            LINAS_INFO("重复文件检测完成：扫描 %zu 个根，候选 %d 个，重复组 %zu 组",
                       self->m_dedupRoots.size(), self->m_dedupTotal.load(),
                       self->m_dedupGroups.size());
            {
                cJSON* payload = cJSON_CreateObject();
                cJSON_AddStringToObject(payload, "state", "done");
                cJSON_AddNumberToObject(payload, "groups", static_cast<double>(
                    self->m_dedupGroups.size()));
                char* text = cJSON_PrintUnformatted(payload);
                CEventBus::Instance().Publish("media.dedup", text != nullptr ? text : "{}");
                cJSON_free(text);
                cJSON_Delete(payload);
            }
            delete job;
        });
    m_dedupRunning = true;
    return true;
}

bool CApiServer::RemoveDuplicate(const std::string& fsPath, std::string& error) {
    error.clear();
    std::error_code ec;
    if(!fs::is_regular_file(fsPath, ec)) {
        error = "文件不存在";
        return false;
    }
    const std::string target = fs::weakly_canonical(fs::path(fsPath), ec).string();
    if(ec) {
        error = "无法解析路径";
        return false;
    }
    // 必须落在本次扫描覆盖的某个根内（防止越权删除）
    const DedupRoot* matched = nullptr;
    size_t bestLen = 0;
    for(const auto& root : m_dedupRoots) {
        if(target.size() > root.path.size()
           && target.compare(0, root.path.size(), root.path) == 0
           && target[root.path.size()] == '/' && root.path.size() > bestLen) {
            matched = &root;
            bestLen = root.path.size();
        }
    }
    if(matched == nullptr) {
        error = "路径不在可管理范围内";
        return false;
    }
    const std::string rel = target.substr(matched->path.size() + 1);
    if(CShareTrash::Enabled() && CShareTrash::MoveToTrash(matched->share, rel, error))
        return true;
    if(!error.empty())
        return false;
    fs::remove(target, ec);
    if(ec) {
        error = "删除失败: " + ec.message();
        return false;
    }
    return true;
}

void CApiServer::HandleDedup(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                             const std::string& query, uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    User user;
    if(m_authRequired && !Authorize(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    // 兜底：去重会删除磁盘文件，仅管理员可操作
    if(user.role != "admin") {
        SendError(response, 403, "forbidden");
        return;
    }

    if(path == "/api/media/dedup/scan" && msg.method == METHOD::POST) {
        if(!StartDedupScan(user)) {
            SendError(response, 409, "扫描已在进行中");
            return;
        }
        LINAS_INFO("开始重复文件检测（候选 %d 个）", m_dedupTotal.load());
        AuditAdmin("media.dedup", "scan", true, "启动扫描");
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "started", true);
        SendJson(response, root, 202);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/media/dedup" && msg.method == METHOD::GET) {
        cJSON* root = cJSON_CreateObject();
        // 结果按用户隔离：换人看必须自己再扫（私人空间不串）
        const bool mine = (m_dedupScope == user.name);
        if(!mine) {
            cJSON_AddBoolToObject(root, "running", false);
            cJSON_AddNumberToObject(root, "processed", 0);
            cJSON_AddNumberToObject(root, "total", 0);
            cJSON_AddNumberToObject(root, "scannedAt", 0);
            cJSON_AddItemToObject(root, "groups", cJSON_CreateArray());
            cJSON_AddStringToObject(root, "note", "尚未按当前用户扫描");
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        cJSON_AddBoolToObject(root, "running", m_dedupRunning.load());
        cJSON_AddNumberToObject(root, "processed", m_dedupProcessed.load());
        cJSON_AddNumberToObject(root, "total", m_dedupTotal.load());
        cJSON_AddNumberToObject(root, "scannedAt", static_cast<double>(m_dedupScannedAt));
        cJSON* groups = cJSON_CreateArray();
        {
            std::lock_guard<std::mutex> lock(m_dedupMutex);
            for(const auto& group : m_dedupGroups) {
                cJSON* item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "hash", group.hash.c_str());
                cJSON_AddNumberToObject(item, "size", static_cast<double>(group.size));
                cJSON_AddNumberToObject(item, "count",
                                        static_cast<double>(group.paths.size()));
                cJSON* files = cJSON_CreateArray();
                for(const auto& file : group.paths)
                    cJSON_AddItemToArray(files, cJSON_CreateString(file.c_str()));
                cJSON_AddItemToObject(item, "files", files);
                cJSON_AddItemToArray(groups, item);
            }
        }
        cJSON_AddItemToObject(root, "groups", groups);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/media/dedup/delete" && msg.method == METHOD::POST) {
        std::vector<std::string> files;
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr) {
            SendError(response, 400, "invalid json");
            return;
        }
        cJSON* arr = cJSON_GetObjectItemCaseSensitive(body, "paths");
        if(cJSON_IsArray(arr)) {
            const int count = cJSON_GetArraySize(arr);
            for(int i = 0; i < count; ++i) {
                cJSON* item = cJSON_GetArrayItem(arr, i);
                if(cJSON_IsString(item))
                    files.push_back(item->valuestring);
            }
        }
        cJSON_Delete(body);
        if(files.empty()) {
            SendError(response, 400, "缺少 paths");
            return;
        }
        // 删除前刷新一次可管理范围（含相册/公共/私人/共享），并校验每个路径都在其中
        m_dedupRoots = DedupRootsFor(user);
        int removed = 0;
        std::string firstError;
        for(const auto& file : files) {
            std::string error;
            if(RemoveDuplicate(file, error)) {
                // 缩略图/预览跟着删（按路径前缀整组清理，含历史键版本）
                if(auto* media = dynamic_cast<CMediaLibrary*>(m_app->FindModule("media")))
                    media->RemoveCacheFiles(file);
                m_store.RemoveMedia(file);
                removed++;
            } else if(firstError.empty()) {
                firstError = error;
            }
        }
        AuditAdmin("media.dedup.delete", std::to_string(removed) + " 个文件", removed > 0,
                   firstError);
        if(removed == 0 && !firstError.empty()) {
            SendError(response, 400, firstError.c_str());
            return;
        }
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddNumberToObject(root, "removed", removed);
        if(!firstError.empty())
            cJSON_AddStringToObject(root, "warning", firstError.c_str());
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    SendError(response, 405, "method not allowed");
}

void CApiServer::HandleMediaMeta(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                                 const std::string& query, uvNetPlus::Http::CHttpResponse& response) {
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

    if(path == "/api/media/favorite") {
        const std::string file = JsonString(msg.content, "path");
        if(file.empty()) {
            SendError(response, 400, "缺少 path");
            return;
        }
        if(!CanAccessLib(m_store.LibIdOfPath(file))) {
            SendError(response, 403, "forbidden");
            return;
        }
        bool favorite = true;
        std::vector<std::string> tags;
        {
            cJSON* body = cJSON_Parse(msg.content.c_str());
            if(body != nullptr) {
                cJSON* item = cJSON_GetObjectItemCaseSensitive(body, "favorite");
                if(item != nullptr)
                    favorite = cJSON_IsTrue(item) || (cJSON_IsNumber(item) && item->valuedouble != 0);
                cJSON* tagsArr = cJSON_GetObjectItemCaseSensitive(body, "tags");
                if(cJSON_IsArray(tagsArr)) {
                    const int count = cJSON_GetArraySize(tagsArr);
                    for(int i = 0; i < count && static_cast<int>(tags.size()) < 32; ++i) {
                        cJSON* t = cJSON_GetArrayItem(tagsArr, i);
                        if(cJSON_IsString(t) && t->valuestring[0] != '\0'
                           && std::string(t->valuestring).find(',') == std::string::npos)
                            tags.push_back(t->valuestring);
                    }
                }
                cJSON_Delete(body);
            }
        }
        const std::string key = CMetadataStore::FavoriteKey("media", "", "", "", file);
        if(favorite) {
            if(!m_store.SetFavorite(m_currentUser, "media", key, "", "", "", file, tags)) {
                SendError(response, 500, "收藏失败");
                return;
            }
        } else if(!m_store.RemoveFavorite(m_currentUser, "media", key)) {
            SendError(response, 500, "取消收藏失败");
            return;
        }
        AuditAdmin(favorite ? "media.favorite" : "media.unfavorite", file, true);
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddBoolToObject(root, "favorite", favorite);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/media/favorites") {
        // 收藏列表（kind=media；tag=标签名 / "-" 仅默认）
        const std::string tag = UrlDecode(QueryValue(query, "tag"));
        const auto items = m_store.ListFavorites(m_currentUser, "media", tag, 500);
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

    // 批量收藏（统一收藏，可带标签）：逐项校验图库权限，失败项单独返回
    if(path == "/api/media/batch") {
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr) {
            SendError(response, 400, "invalid json");
            return;
        }
        cJSON* actionItem = cJSON_GetObjectItemCaseSensitive(body, "action");
        cJSON* pathsItem = cJSON_GetObjectItemCaseSensitive(body, "paths");
        if(!cJSON_IsString(actionItem) || !cJSON_IsArray(pathsItem)) {
            cJSON_Delete(body);
            SendError(response, 400, "需要 action 与 paths");
            return;
        }
        const std::string action = actionItem->valuestring;
        std::vector<std::string> paths;
        const int pathCount = cJSON_GetArraySize(pathsItem);
        for(int i = 0; i < pathCount; ++i) {
            cJSON* item = cJSON_GetArrayItem(pathsItem, i);
            if(cJSON_IsString(item) && item->valuestring[0] != '\0')
                paths.push_back(item->valuestring);
        }
        std::vector<std::string> tags;
        if(action == "favorite") {
            cJSON* tagsItem = cJSON_GetObjectItemCaseSensitive(body, "tags");
            if(cJSON_IsArray(tagsItem)) {
                const int tagCount = cJSON_GetArraySize(tagsItem);
                for(int i = 0; i < tagCount && static_cast<int>(tags.size()) < 32; ++i) {
                    cJSON* item = cJSON_GetArrayItem(tagsItem, i);
                    if(cJSON_IsString(item) && item->valuestring[0] != '\0'
                       && std::string(item->valuestring).find(',') == std::string::npos)
                        tags.push_back(item->valuestring);
                }
            }
        }
        cJSON_Delete(body);
        if(action != "favorite" && action != "unfavorite") {
            SendError(response, 400, "未知批量操作");
            return;
        }
        if(paths.empty() || paths.size() > 500) {
            SendError(response, 400, "paths 数量需在 1-500 之间");
            return;
        }

        int updated = 0;
        cJSON* failed = cJSON_CreateArray();
        for(const auto& file : paths) {
            if(!CanAccessLib(m_store.LibIdOfPath(file))) {
                cJSON_AddItemToArray(failed, cJSON_CreateString(file.c_str()));
                continue;
            }
            const std::string key = CMetadataStore::FavoriteKey("media", "", "", "", file);
            bool ok = action == "favorite"
                ? m_store.SetFavorite(m_currentUser, "media", key, "", "", "", file, tags)
                : m_store.RemoveFavorite(m_currentUser, "media", key);
            if(ok)
                updated++;
            else
                cJSON_AddItemToArray(failed, cJSON_CreateString(file.c_str()));
        }
        const int failedCount = cJSON_GetArraySize(failed);
        AuditAdmin("media.batch." + action,
                   std::to_string(updated) + "/" + std::to_string(paths.size()) + " 项",
                   updated > 0,
                   failedCount ? std::to_string(failedCount) + " 项失败" : "");
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", failedCount == 0);
        cJSON_AddStringToObject(root, "action", action.c_str());
        cJSON_AddNumberToObject(root, "updated", updated);
        cJSON_AddItemToObject(root, "failed", failed);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    SendError(response, 404, "not found");
}


void CApiServer::HandleAi(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                          const std::string& query, uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;

    if(path == "/api/ai/models") {
        if(msg.method == METHOD::GET) {
            cJSON* root = cJSON_CreateArray();
            for(const auto& model : m_store.ListAiModels()) {
                cJSON* item = cJSON_CreateObject();
                cJSON_AddStringToObject(item, "name", model.name.c_str());
                cJSON_AddStringToObject(item, "version", model.version.c_str());
                cJSON_AddStringToObject(item, "kind", model.kind.c_str());
                cJSON_AddNumberToObject(item, "createdAt",
                                        static_cast<double>(model.createdAt));
                cJSON_AddItemToArray(root, item);
            }
            SendJson(response, root);
            cJSON_Delete(root);
            return;
        }
        if(msg.method == METHOD::POST) {
            const std::string name = JsonString(msg.content, "name");
            const std::string version = JsonString(msg.content, "version");
            const std::string kind = JsonString(msg.content, "kind");
            if(!m_store.RegisterAiModel(name, version, kind)) {
                SendError(response, 400, "name/version 不能为空");
                return;
            }
            SendOk(response, 201, "created");
            return;
        }
        SendError(response, 405, "method not allowed");
        return;
    }

    if(path == "/api/ai/media") {
        if(msg.method != METHOD::GET) {
            SendError(response, 405, "method not allowed");
            return;
        }
        const std::string model = UrlDecode(QueryValue(query, "model"));
        const int64_t since = QueryInt(query, "since", 0);
        const std::string after = UrlDecode(QueryValue(query, "after"));
        int limit = QueryInt(query, "limit", 100);
        if(limit <= 0 || limit > 500)
            limit = 100;
        long long total = 0;
        const auto items = m_store.ListAiWork(model, since, after, limit, total);
        cJSON* root = cJSON_CreateObject();
        cJSON_AddNumberToObject(root, "total", static_cast<double>(total));
        cJSON_AddStringToObject(root, "model", model.c_str());
        cJSON* list = cJSON_CreateArray();
        for(const auto& item : items) {
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "path", item.record.path.c_str());
            cJSON_AddStringToObject(node, "name", item.record.name.c_str());
            cJSON_AddStringToObject(node, "format", item.record.format.c_str());
            cJSON_AddNumberToObject(node, "kind",
                                    static_cast<double>(MediaKindToInt(item.record.kind)));
            cJSON_AddNumberToObject(node, "size", static_cast<double>(item.record.size));
            cJSON_AddNumberToObject(node, "mtime", static_cast<double>(item.record.mtime));
            cJSON_AddNumberToObject(node, "taken", static_cast<double>(item.record.taken));
            cJSON_AddBoolToObject(node, "analyzed", item.analyzed);
            if(!item.record.thumb.empty())
                cJSON_AddStringToObject(node, "thumb", item.record.thumb.c_str());
            cJSON_AddStringToObject(node, "fileUrl",
                                    ("/api/media/file?path=" + UrlEncode(item.record.path)).c_str());
            cJSON_AddStringToObject(node, "thumbUrl",
                                    ("/api/media/thumb?path=" + UrlEncode(item.record.thumb)).c_str());
            cJSON_AddItemToArray(list, node);
        }
        cJSON_AddItemToObject(root, "items", list);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/ai/results") {
        if(msg.method == METHOD::DEL) {
            const std::string file = UrlDecode(QueryValue(query, "path"));
            const std::string model = UrlDecode(QueryValue(query, "model"));
            if(file.empty()) {
                SendError(response, 400, "缺少 path");
                return;
            }
            // 清理 AI 结果同样是修改库元数据：需要写授权（自建相册登录即可）
            if(!m_store.CanWriteLib(m_store.LibIdOfPath(file),
                                    m_currentUser, m_currentRole, m_currentAdmin)) {
                SendError(response, 403, "forbidden");
                return;
            }
            if(!m_store.ClearAiResults(file, model)) {
                SendError(response, 500, "清理失败");
                return;
            }
            SendOk(response, 200, "cleared");
            return;
        }
        if(msg.method != METHOD::POST) {
            SendError(response, 405, "method not allowed");
            return;
        }
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body == nullptr) {
            SendError(response, 400, "invalid json");
            return;
        }
        // 单条或批量：{"results":[{...},...]} / {...}
        std::vector<cJSON*> nodes;
        cJSON* batch = cJSON_GetObjectItemCaseSensitive(body, "results");
        if(cJSON_IsArray(batch)) {
            const int count = cJSON_GetArraySize(batch);
            for(int i = 0; i < count; ++i)
                nodes.push_back(cJSON_GetArrayItem(batch, i));
        } else {
            nodes.push_back(body);
        }

        int accepted = 0;
        int rejected = 0;
        cJSON* results = cJSON_CreateArray();
        for(cJSON* node : nodes) {
            AiResultInput input;
            std::string error;
            cJSON* item = cJSON_CreateObject();
            if(!ParseAiResult(node, input, error)) {
                cJSON_AddBoolToObject(item, "ok", false);
                cJSON_AddStringToObject(item, "error", error.c_str());
                cJSON_AddItemToArray(results, item);
                rejected++;
                continue;
            }
            cJSON_AddStringToObject(item, "path", input.path.c_str());
            cJSON_AddStringToObject(item, "model", input.model.c_str());

            MediaRecord media;
            if(!m_store.GetMedia(input.path, media)) {
                cJSON_AddBoolToObject(item, "ok", false);
                cJSON_AddStringToObject(item, "error", "文件不存在");
                cJSON_AddItemToArray(results, item);
                rejected++;
                continue;
            }
            // 修改库元数据需要该图库的写授权（管理员/写白名单）
            if(!m_store.CanWriteLib(media.libId, m_currentUser, m_currentRole, m_currentAdmin)) {
                cJSON_AddBoolToObject(item, "ok", false);
                cJSON_AddStringToObject(item, "error", "无该图库的写权限");
                cJSON_AddItemToArray(results, item);
                rejected++;
                continue;
            }
            // 版本校验：AI 分析的必须是当前版本，否则让它重取（避免把旧结果挂到新文件上）
            if(input.size >= 0 && input.mtime >= 0
               && (static_cast<uint64_t>(input.size) != media.size
                   || input.mtime != media.mtime)) {
                cJSON_AddBoolToObject(item, "ok", false);
                cJSON_AddStringToObject(item, "error", "文件已变更，请重新拉取");
                cJSON_AddNumberToObject(item, "currentSize",
                                        static_cast<double>(media.size));
                cJSON_AddNumberToObject(item, "currentMtime",
                                        static_cast<double>(media.mtime));
                cJSON_AddItemToArray(results, item);
                rejected++;
                continue;
            }
            const int64_t size = input.size >= 0 ? input.size
                                                 : static_cast<int64_t>(media.size);
            const int64_t mtime = input.mtime >= 0 ? input.mtime : media.mtime;
            if(!m_store.ReplaceAiResults(input.path, input.model, input.replace,
                                         input.items, input.people, size, mtime, error)) {
                cJSON_AddBoolToObject(item, "ok", false);
                cJSON_AddStringToObject(item, "error", error.c_str());
                cJSON_AddItemToArray(results, item);
                rejected++;
                continue;
            }
            cJSON_AddBoolToObject(item, "ok", true);
            cJSON_AddNumberToObject(item, "items", static_cast<double>(input.items.size()));
            cJSON_AddNumberToObject(item, "people", static_cast<double>(input.people.size()));
            cJSON_AddItemToArray(results, item);
            accepted++;
        }
        cJSON_Delete(body);

        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", rejected == 0);
        cJSON_AddNumberToObject(root, "accepted", accepted);
        cJSON_AddNumberToObject(root, "rejected", rejected);
        cJSON_AddItemToObject(root, "results", results);
        SendJson(response, root, accepted > 0 ? 200 : 400);
        cJSON_Delete(root);
        return;
    }

    if(path == "/api/ai/stats") {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddNumberToObject(root, "media", static_cast<double>(m_store.CountMedia()));
        cJSON* models = cJSON_CreateArray();
        for(const auto& stat : m_store.AiStats()) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "model", stat.model.c_str());
            cJSON_AddNumberToObject(item, "analyzed", static_cast<double>(stat.analyzed));
            cJSON_AddNumberToObject(item, "stale", static_cast<double>(stat.stale));
            cJSON_AddItemToArray(models, item);
        }
        cJSON_AddItemToObject(root, "models", models);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    SendError(response, 404, "not found");
}

void CApiServer::HandlePeople(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                              const std::string& query, uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;

    if(path == "/api/media/people") {
        if(msg.method != METHOD::GET) {
            SendError(response, 405, "method not allowed");
            return;
        }
        cJSON* root = cJSON_CreateArray();
        for(const auto& person : m_store.ListPeople()) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddNumberToObject(item, "id", static_cast<double>(person.id));
            cJSON_AddStringToObject(item, "key", person.key.c_str());
            cJSON_AddStringToObject(item, "name", person.name.c_str());
            cJSON_AddNumberToObject(item, "count", static_cast<double>(person.count));
            if(!person.cover.empty()) {
                cJSON_AddStringToObject(item, "cover", person.cover.c_str());
                MediaRecord cover;
                if(m_store.GetMedia(person.cover, cover) && !cover.thumb.empty())
                    cJSON_AddStringToObject(item, "coverThumb", cover.thumb.c_str());
            }
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }

    // /api/media/people/<id>
    if(msg.method != METHOD::POST) {
        SendError(response, 405, "method not allowed");
        return;
    }
    const std::string tail = path.substr(std::string("/api/media/people/").size());
    const int64_t id = std::strtoll(UrlDecode(tail).c_str(), nullptr, 10);
    if(id <= 0) {
        SendError(response, 400, "无效的人物 id");
        return;
    }
    const std::string name = JsonString(msg.content, "name");
    int64_t mergeInto = 0;
    {
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body != nullptr) {
            cJSON* item = cJSON_GetObjectItemCaseSensitive(body, "mergeInto");
            if(cJSON_IsNumber(item))
                mergeInto = static_cast<int64_t>(item->valuedouble);
            cJSON_Delete(body);
        }
    }
    if(mergeInto > 0) {
        if(!m_store.MergePeople(id, mergeInto)) {
            SendError(response, 400, "合并不允许（来源/目标无效或相同）");
            return;
        }
        AuditAdmin("media.people.merge", std::to_string(id) + " -> "
                   + std::to_string(mergeInto), true);
        SendOk(response, 200, "merged");
        return;
    }
    if(!m_store.RenamePerson(id, name)) {
        SendError(response, 400, "改名失败");
        return;
    }
    AuditAdmin("media.people.rename", std::to_string(id), true, name);
    SendOk(response, 200, "renamed");
}

void CApiServer::ServeMediaFile(const uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                                uvNetPlus::Http::CHttpResponse& response) {
    const std::string file = UrlDecode(QueryValue(query, "path"));
    // 图库授权：外面目录直接 403；索引内条目还要按图库授权判定
    if(!CheckMediaPathAccess(file, false, response))
        return;
    const int64_t libId = m_store.LibIdOfPath(file);
    if(auto* provider = GetAclProvider();
       provider != nullptr
       && provider->AclConfigured("media", std::to_string(libId))
       && !provider->AclAllowed("media", std::to_string(libId), m_currentUser,
                                m_currentRole, kAclDownload)) {
        SendError(response, 403, "forbidden");
        return;
    }
    std::error_code ec;
    if(!fs::is_regular_file(file, ec)) {
        SendError(response, 404, "not found");
        return;
    }
    ServeFileWithRange(msg, response, file, MimeType(file));
}

void CApiServer::ServeThumb(const std::string& query, uvNetPlus::Http::CHttpResponse& response) {
    std::string thumb = UrlDecode(QueryValue(query, "path"));
    if(!CheckMediaPathAccess(thumb, true, response))
        return;

    std::string body;
    if(!ReadFile(thumb, body)) {
        SendError(response, 404, "not found");
        return;
    }
    SendBinary(response, 200, "image/png", body,
               "Cache-Control: private, max-age=604800\r\n");
}

/** 只读文件头解析图片像素尺寸（JPEG 基线/渐进、PNG、GIF、WebP），不整读大图 */
bool ImageDimensions(const std::string& path, int& w, int& h) {
    w = 0; h = 0;
    std::ifstream in(path, std::ios::binary);
    if(!in)
        return false;
    unsigned char head[32] = {0};
    in.read(reinterpret_cast<char*>(head), sizeof(head));
    const std::streamsize got = in.gcount();
    if(got >= 24 && head[0] == 0x89 && head[1] == 'P' && head[2] == 'N' && head[3] == 'G') {
        w = (head[16] << 24) | (head[17] << 16) | (head[18] << 8) | head[19];
        h = (head[20] << 24) | (head[21] << 16) | (head[22] << 8) | head[23];
        return w > 0 && h > 0;
    }
    if(got >= 10 && head[0] == 'G' && head[1] == 'I' && head[2] == 'F') {
        w = head[6] | (head[7] << 8);
        h = head[8] | (head[9] << 8);
        return w > 0 && h > 0;
    }
    if(got >= 30 && head[0] == 'R' && head[1] == 'I' && head[2] == 'F' && head[3] == 'F'
       && head[8] == 'W' && head[9] == 'E' && head[10] == 'B' && head[11] == 'P') {
        if(head[12] == 'V' && head[13] == 'P' && head[14] == '8' && head[15] == 'X') {
            w = 1 + (head[24] | (head[25] << 8) | (head[26] << 16));
            h = 1 + (head[27] | (head[28] << 8) | (head[29] << 16));
            return true;
        }
        if(head[12] == 'V' && head[13] == 'P' && head[14] == '8' && head[15] == ' ') {
            w = (head[26] | (head[27] << 8)) & 0x3FFF;
            h = (head[28] | (head[29] << 8)) & 0x3FFF;
            return w > 0 && h > 0;
        }
        if(head[12] == 'V' && head[13] == 'P' && head[14] == '8' && head[15] == 'L') {
            const uint32_t bits = static_cast<uint32_t>(head[21])
                | (static_cast<uint32_t>(head[22]) << 8)
                | (static_cast<uint32_t>(head[23]) << 16)
                | (static_cast<uint32_t>(head[24]) << 24);
            w = static_cast<int>((bits & 0x3FFF) + 1);
            h = static_cast<int>(((bits >> 14) & 0x3FFF) + 1);
            return w > 0 && h > 0;
        }
        return false;
    }
    if(got < 2 || head[0] != 0xFF || head[1] != 0xD8)
        return false;
    // JPEG：逐段跳读到 SOF（C0-CF，除 C4/C8/CC），取高宽
    in.clear();
    in.seekg(2);
    for(int guard = 0; guard < 1024 && in; ++guard) {
        int c = in.get();
        if(c != 0xFF)
            continue;
        int m = in.get();
        while(m == 0xFF)
            m = in.get();
        if(m < 0)
            break;
        if(m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7))
            continue;
        if(m == 0xD9 || m == 0xDA)
            break;
        unsigned char lb[2] = {0, 0};
        if(!in.read(reinterpret_cast<char*>(lb), 2))
            break;
        const int len = (lb[0] << 8) | lb[1];
        if(len < 2)
            break;
        const bool sof = (m >= 0xC0 && m <= 0xCF) && m != 0xC4 && m != 0xC8 && m != 0xCC;
        if(sof) {
            unsigned char b[5] = {0};
            if(!in.read(reinterpret_cast<char*>(b), 5))
                break;
            h = (b[1] << 8) | b[2];
            w = (b[3] << 8) | b[4];
            return w > 0 && h > 0;
        }
        in.seekg(len - 2, std::ios::cur);
    }
    return false;
}

void CApiServer::ServePreviewMeta(const std::string& query, uvNetPlus::Http::CHttpResponse& response) {
    const std::string src = UrlDecode(QueryValue(query, "src"));
    if(!CheckMediaPathAccess(src, false, response))
        return;

    std::error_code ec;
    const std::string ext = [] (std::string e) {
        for(char& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return e;
    }(std::filesystem::path(src).extension().string());
    const bool regular = std::filesystem::is_regular_file(src, ec);
    const uint64_t fsize = regular ? std::filesystem::file_size(src, ec) : 0;

    int w = 0, h = 0;
    bool ok = false;
    if(ext == ".gif" || (regular && fsize <= 200 * 1024)) {
        ok = ImageDimensions(src, w, h);        // 预览直通原文件：尺寸即原图尺寸
    } else {
        int64_t mtime = 0;
        const auto ft = std::filesystem::last_write_time(src, ec);
        if(!ec) {
            const auto sys = std::chrono::system_clock::now()
                             + (ft - std::filesystem::file_time_type::clock::now());
            mtime = static_cast<int64_t>(std::chrono::system_clock::to_time_t(sys));
        }
        auto* media = dynamic_cast<CMediaLibrary*>(m_app->FindModule("media"));
        if(media != nullptr) {
            const std::string pv = media->PreviewPath(src, mtime, static_cast<int64_t>(fsize));
            if(std::filesystem::exists(pv, ec))
                ok = ImageDimensions(pv, w, h);
        }
        if(!ok) {
            // 预览尚未生成：按原图尺寸与 previewSize 缩放规则推算，加载完再由真实值校正
            int ow = 0, oh = 0;
            if(ImageDimensions(src, ow, oh)) {
                const int pvSize = CConfig::GetInt("Media", "previewSize", 2560);
                const int longSide = std::max(ow, oh);
                const double s = (pvSize > 0 && longSide > pvSize)
                                 ? static_cast<double>(pvSize) / longSide : 1.0;
                w = std::max(1, static_cast<int>(std::lround(ow * s)));
                h = std::max(1, static_cast<int>(std::lround(oh * s)));
                ok = true;
            }
        }
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "w", ok ? w : 0);
    cJSON_AddNumberToObject(root, "h", ok ? h : 0);
    SendJson(response, root, 200, "Cache-Control: private, max-age=3600\r\n");
    cJSON_Delete(root);
}

/** 看图预览任务：线程池里生成渐进式 JPEG，回调回到事件循环线程后应答。
 *  uv 回调必须是普通函数指针 → 上下文全部挂在 job 上（与 ThumbJob 同款）。 */
struct PreviewJob {
    uv_work_t      req{};
    CApiServer*    self = nullptr;
    uvNetPlus::Http::CHttpResponse* res = nullptr;   // async 模式下对象由库保留
    std::string    src;                  // 原图路径
    std::string    dst;                  // 预览缓存路径
    int            maxSize = 2560;
    int            quality = 87;
    bool           ok = false;
    std::shared_ptr<std::atomic_bool> aborted;
};

void CApiServer::ServePreview(const std::string& query, uvNetPlus::Http::CHttpResponse& response) {
    const std::string src = UrlDecode(QueryValue(query, "src"));
    if(!CheckMediaPathAccess(src, false, response))
        return;

    std::error_code ec;
    const std::string ext = [] (std::string e) {
        for(char& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return e;
    }(std::filesystem::path(src).extension().string());
    const bool regular = std::filesystem::is_regular_file(src, ec);
    const uint64_t fsize = regular ? std::filesystem::file_size(src, ec) : 0;

    // 小文件 / 动图直接回源：渐进式收益为零，且重编码 GIF 会丢动画
    if(ext == ".gif" || (regular && fsize <= 200 * 1024)) {
        std::string body;
        if(ReadFile(src, body)) {
            SendBinary(response, 200, MimeType(src), body,
                       "Cache-Control: public, max-age=604800\r\n");
        } else {
            SendError(response, 404, "not found");
        }
        return;
    }

    // 缓存键含 mtime/size：文件改动后自然失效
    int64_t mtime = 0;
    const auto ft = std::filesystem::last_write_time(src, ec);
    if(!ec) {
        const auto sys = std::chrono::system_clock::now()
                         + (ft - std::filesystem::file_time_type::clock::now());
        mtime = static_cast<int64_t>(std::chrono::system_clock::to_time_t(sys));
    }
    auto* media = dynamic_cast<CMediaLibrary*>(m_app->FindModule("media"));
    if(media == nullptr) {
        std::string body;
        if(ReadFile(src, body))
            SendBinary(response, 200, MimeType(src), body);
        else
            SendError(response, 404, "not found");
        return;
    }
    const std::string dst = media->PreviewPath(src, mtime, static_cast<int64_t>(fsize));

    if(std::filesystem::exists(dst, ec)) {
        std::string body;
        if(ReadFile(dst, body)) {
            SendBinary(response, 200, "image/jpeg", body,
                       "Cache-Control: public, max-age=604800\r\n");
            return;
        }
    }

    // 未生成 → 转线程池生成（uv_queue_work 的回调在事件循环线程，可安全应答）；
    // 期间客户端断开则丢弃结果。
    auto aborted = std::make_shared<std::atomic_bool>(false);
    response.OnClose = [aborted](uvNetPlus::Http::CHttpResponse&) { aborted->store(true); };

    PreviewJob* job = new PreviewJob();
    job->self = this;
    job->res = &response;
    job->src = src;
    job->dst = dst;
    job->maxSize = CConfig::GetInt("Media", "previewSize", 2560);
    job->quality = CConfig::GetInt("Media", "previewQuality", 87);
    job->aborted = aborted;
    job->req.data = job;
    response.async = true;                        // 处理器返回后继续应答
    uv_queue_work(m_app->Loop(), &job->req,
        [](uv_work_t* req) {
            auto* job = static_cast<PreviewJob*>(req->data);
            // 客户端已断开（快速拖动/切换时被中止的跳过请求）：不启动转换，直接让出线程
            if(job->aborted != nullptr && job->aborted->load()) {
                job->ok = false;
                return;
            }
            job->ok = CThumbnailer::GeneratePreview(job->src, job->dst,
                                                    job->maxSize, job->quality);
        },
        [](uv_work_t* req, int) {
            auto* job = static_cast<PreviewJob*>(req->data);
            const std::shared_ptr<std::atomic_bool> aborted = job->aborted;
            const std::string src = job->src;
            const std::string dst = job->dst;
            const bool ok = job->ok;
            uvNetPlus::Http::CHttpResponse* res = job->res;
            delete job;
            if(aborted == nullptr || aborted->load() || res == nullptr)
                return;
            std::string body;
            if(ok && ReadFile(dst, body)) {
                SendBinary(*res, 200, "image/jpeg", body,
                           "Cache-Control: public, max-age=604800\r\n");
            } else if(ReadFile(src, body)) {
                SendBinary(*res, 200, MimeType(src), body);   // 回退直发原图
            } else {
                SendError(*res, 500, "preview failed");
            }
        });
}

} // namespace linas

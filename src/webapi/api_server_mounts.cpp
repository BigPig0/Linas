#include "api_server.h"
#include "api_server_util.h"
#include "acl_provider.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>

#include "application.h"
#include "auth_manager.h"
#include "config.h"
#include "fs_path.h"
#include "fs_service.h"
#include "mount_manager.h"
#include "share.h"
#include "mount_sha256.h"
#include "cloud_http.h"
#include "cJSON.h"
#include "log.h"
#include "random.h"
#include "scheduler.h"
#include <zlib.h>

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

/** 夸克公共 agent 凭据（夸克 CLI/OpenList 同款，用于无自有应用时的授权） */
const char kQuarkAgentId[] = "third_party_agent";
const char kQuarkAgentSignKey[] = "cf134812e2de4032bd1cb7c3727e84b3";

std::string QuarkUuid() {
    const std::string h = CryptoRandomHex(16);
    if(h.size() < 32)
        return h;
    return h.substr(0, 8) + "-" + h.substr(8, 4) + "-" + h.substr(12, 4)
           + "-" + h.substr(16, 4) + "-" + h.substr(20, 12);
}

long long QuarkNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string QuarkSign(const std::string& method, const std::string& path,
                      const std::string& tm, const std::string& key) {
    return Sha256Hex(method + "&" + path + "&" + tm + "&" + key);
}

struct QuarkAgentSession {
    std::string pageCode;
    std::string deviceId;
    std::string user;
    int64_t createdAt = 0;
};

std::mutex g_quarkAgentMutex;
std::map<std::string, QuarkAgentSession> g_quarkAgentSessions;

void PurgeQuarkAgentSessions(int64_t now) {
    for(auto it = g_quarkAgentSessions.begin(); it != g_quarkAgentSessions.end();) {
        if(now - it->second.createdAt > 900)
            it = g_quarkAgentSessions.erase(it);
        else
            ++it;
    }
}

std::shared_ptr<CCloudHttp> MakeCloudHttp(CApplication& app, uint32_t timeoutMs) {
    auto client = app.Net()->CreateHttpClient();
    if(client != nullptr)
        client->SetTimeout(timeoutMs);
    auto cloud = std::make_shared<CCloudHttp>(client);
    cloud->SetKeepAlive(false);        // 避免复用半关闭连接导致二维码状态查询卡住
    return cloud;
}

cJSON* EntryToJson(const MountEntry& e) {
    cJSON* item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "name", e.name.c_str());
    cJSON_AddBoolToObject(item, "isDir", e.isDir);
    cJSON_AddNumberToObject(item, "size", static_cast<double>(e.size));
    cJSON_AddNumberToObject(item, "mtime", static_cast<double>(e.mtime));
    return item;
}

std::string HtmlText(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 8);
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

std::string SizeText(uint64_t bytes) {
    static const char* kUnits[] = {"B", "KB", "MB", "GB", "TB"};
    double value = static_cast<double>(bytes);
    int unit = 0;
    while(value >= 1024.0 && unit < 4) {
        value /= 1024.0;
        ++unit;
    }
    char buf[64];
    if(unit == 0)
        std::snprintf(buf, sizeof(buf), "%.0f %s", value, kUnits[unit]);
    else
        std::snprintf(buf, sizeof(buf), "%.1f %s", value, kUnits[unit]);
    return buf;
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

/** 挂载目录流式 ZIP（STORE + data descriptor，不落盘、不整包进内存）。 */
class CMountZipStream : public std::enable_shared_from_this<CMountZipStream> {
public:
    CMountZipStream(CApplication& app, uvNetPlus::Http::CHttpResponse& response,
                    std::shared_ptr<IMountDriver> driver, std::string root,
                    std::string archiveName)
        : m_app(&app), m_res(&response), m_driver(std::move(driver)),
          m_root(std::move(root)), m_name(std::move(archiveName)) {}

    ~CMountZipStream() { StopTimer(); }

    void Start() {
        auto self = shared_from_this();
        Collect(m_root, "", 0, [self](bool ok, const std::string& err) {
            if(!ok) {
                SendError(*self->m_res, 502, err.c_str());
                return;
            }
            self->Begin();
        });
    }

private:
    struct Entry {
        std::string path;
        std::string name;
        std::string header;
        uint64_t    size = 0;
        uint64_t    sent = 0;
        uint64_t    offset = 0;
        uint32_t    crc = 0;
        bool        isDir = false;
        bool        headerWritten = false;
    };

    static void Put16(std::string& out, uint16_t v) {
        out.push_back(static_cast<char>(v & 0xFF));
        out.push_back(static_cast<char>((v >> 8) & 0xFF));
    }
    static void Put32(std::string& out, uint32_t v) {
        for(int i = 0; i < 4; ++i)
            out.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
    }
    static std::string LocalHeader(const std::string& name) {
        std::string head;
        Put32(head, 0x04034b50);
        Put16(head, 20);
        Put16(head, 0x0808);            // data descriptor + UTF-8 文件名
        Put16(head, 0);                 // store
        Put16(head, 0);                 // time
        Put16(head, 0);                 // date
        Put32(head, 0);
        Put32(head, 0);
        Put32(head, 0);
        Put16(head, static_cast<uint16_t>(name.size()));
        Put16(head, 0);
        head += name;
        return head;
    }
    static std::string Descriptor(uint32_t crc, uint64_t size) {
        std::string out;
        Put32(out, 0x08074b50);
        Put32(out, crc);
        Put32(out, static_cast<uint32_t>(size));
        Put32(out, static_cast<uint32_t>(size));
        return out;
    }

    void Collect(const std::string& path, const std::string& prefix, int depth,
                 std::function<void(bool, const std::string&)> done) {
        if(m_aborted || depth > 64) {
            done(false, "目录层级过深");
            return;
        }
        auto self = shared_from_this();
        m_driver->Stat(path, [self, path, prefix, depth, done](
                                 bool ok, const MountEntry& st, const std::string& err) {
            if(!ok) {
                done(false, err);
                return;
            }
            if(!st.isDir) {
                Entry e;
                e.path = path;
                e.name = prefix.empty()
                    ? path.substr(path.find_last_of('/') + 1) : prefix;
                e.size = st.size;
                e.header = LocalHeader(e.name);
                self->m_entries.push_back(std::move(e));
                done(true, "");
                return;
            }
            if(!prefix.empty()) {
                Entry e;
                e.path = path;
                e.name = prefix;
                e.size = 0;
                e.isDir = true;
                e.header = LocalHeader(e.name);
                self->m_entries.push_back(std::move(e));
            }
            self->m_driver->List(path, [self, path, prefix, depth, done](
                                          bool listed,
                                          const std::vector<MountEntry>& entries,
                                          const std::string& lerr) {
                if(!listed) {
                    done(false, lerr);
                    return;
                }
                auto list = std::make_shared<std::vector<MountEntry>>(entries);
                std::sort(list->begin(), list->end(),
                          [](const MountEntry& a, const MountEntry& b) {
                    if(a.isDir != b.isDir)
                        return a.isDir;
                    return a.name < b.name;
                });
                auto index = std::make_shared<size_t>(0);
                auto step = std::make_shared<std::function<void()>>();
                *step = [self, path, prefix, depth, list, index, step, done]() {
                    if(*index >= list->size()) {
                        done(true, "");
                        return;
                    }
                    const MountEntry e = (*list)[(*index)++];
                    const std::string child = path == "/" ? "/" + e.name : path + "/" + e.name;
                    const std::string childPrefix = prefix.empty()
                        ? e.name : prefix + e.name;
                    self->Collect(child, e.isDir ? childPrefix + "/" : childPrefix,
                                  e.isDir ? depth + 1 : depth,
                        [done, step](bool okChild, const std::string& errChild) {
                        if(!okChild) {
                            done(false, errChild);
                            return;
                        }
                        (*step)();
                    });
                };
                (*step)();
            });
        });
    }

    void Begin() {
        uint64_t offset = 0;
        for(auto& e : m_entries) {
            e.offset = offset;
            offset += e.header.size() + e.size + Descriptor(0, 0).size();
        }
        if(m_entries.size() > 65534 || offset > 0xFFFFFFFFull) {
            SendError(*m_res, 413, "目录过大，暂不支持打包下载（4GB / 65534 项以内）");
            return;
        }
        m_centralOffset = offset;
        m_res->async = true;
        m_res->chunked = true;
        m_res->statusCode = 200;
        m_res->WriteHead(200, "", "Content-Type: application/zip\r\n"
                                  "Transfer-Encoding: chunked\r\n"
                                  "Content-Disposition: attachment; filename=\""
                                  + m_name + "\"\r\n" + SecurityHeaders());
        std::weak_ptr<CMountZipStream> weak = weak_from_this();
        m_res->OnClose = [weak](uvNetPlus::Http::CHttpResponse&) {
            if(auto self = weak.lock()) {
                self->m_aborted = true;
                self->StopTimer();
            }
        };
        auto self = shared_from_this();
        m_timer = m_app->Scheduler().Every(1, [self]() { self->Tick(); });
        Tick();
    }

    void Tick() {
        if(m_aborted || m_res == nullptr) {
            StopTimer();
            return;
        }
        auto& res = *m_res;
        for(;;) {
            if(res.PendingBytes() >= 2 * 1024 * 1024)
                return;                    // 背压
            if(m_index >= m_entries.size()) {
                std::string central;
                for(const auto& e : m_entries) {
                    Put32(central, 0x02014b50);
                    Put16(central, 20);
                    Put16(central, 20);
                    Put16(central, 0x0808);
                    Put16(central, 0);
                    Put16(central, 0);
                    Put16(central, 0);
                    Put32(central, e.crc);
                    Put32(central, static_cast<uint32_t>(e.size));
                    Put32(central, static_cast<uint32_t>(e.size));
                    Put16(central, static_cast<uint16_t>(e.name.size()));
                    Put16(central, 0);
                    Put16(central, 0);
                    Put16(central, 0);
                    Put16(central, 0);
                    Put32(central, e.isDir ? 0x10 : 0);
                    Put32(central, static_cast<uint32_t>(e.offset));
                    central += e.name;
                }
                std::string tail;
                Put32(tail, 0x06054b50);
                Put16(tail, 0);
                Put16(tail, 0);
                Put16(tail, static_cast<uint16_t>(m_entries.size()));
                Put16(tail, static_cast<uint16_t>(m_entries.size()));
                Put32(tail, static_cast<uint32_t>(central.size()));
                Put32(tail, static_cast<uint32_t>(m_centralOffset));
                Put16(tail, 0);
                res.Write(central);
                res.Write(tail);
                res.End();
                StopTimer();
                return;
            }
            Entry& e = m_entries[m_index];
            if(!e.headerWritten) {
                res.Write(e.header);
                e.headerWritten = true;
                e.sent = 0;
            }
            if(e.sent < e.size) {
                if(m_reading)
                    return;
                m_reading = true;
                const uint64_t take = std::min<uint64_t>(256 * 1024, e.size - e.sent);
                const size_t index = m_index;
                auto self = shared_from_this();
                m_driver->ReadRange(e.path, e.sent, take,
                    [self, index](bool ok, const std::string& data,
                                  const std::string& err) {
                    self->m_reading = false;
                    if(!ok) {
                        self->m_aborted = true;
                        self->m_res->End();
                        self->StopTimer();
                        return;
                    }
                    auto& ent = self->m_entries[index];
                    if(data.empty()) {
                        ent.sent = ent.size;
                        return;
                    }
                    self->m_res->Write(data);
                    ent.crc = static_cast<uint32_t>(
                        crc32(ent.crc, reinterpret_cast<const Bytef*>(data.data()),
                              static_cast<uInt>(data.size())));
                    ent.sent += data.size();
                });
                return;                    // 等回调完成后由定时器继续
            }
            res.Write(Descriptor(e.crc, e.size));
            m_index++;
        }
    }

    void StopTimer() {
        if(m_timer != 0 && m_app != nullptr) {
            m_app->Scheduler().Cancel(m_timer);
            m_timer = 0;
        }
    }

    CApplication*                    m_app = nullptr;
    uvNetPlus::Http::CHttpResponse*  m_res = nullptr;
    std::shared_ptr<IMountDriver>    m_driver;
    std::string                      m_root;
    std::string                      m_name;
    std::vector<Entry>               m_entries;
    size_t                           m_index = 0;
    uint64_t                         m_centralOffset = 0;
    uint64_t                         m_timer = 0;
    bool                             m_reading = false;
    bool                             m_aborted = false;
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
    if(!manager->CanAccessPerm(mountId, user.name, user.role, user.role == "admin", kAclUpload)) {
        SendError(response, 403, "forbidden");
        return false;
    }
    std::string driverError;
    auto uploadDriver = manager->DriverFor(mount, driverError);
    if(msg.contentLen > 4ull * 1024 * 1024 * 1024 - 1) {
        SendError(response, 413, "文件超过 4GB，暂不支持");
        return false;
    }
    if(msg.contentLen > 512ull * 1024 * 1024
       && (uploadDriver == nullptr || !uploadDriver->SupportsFileWrite())) {
        SendError(response, 413, "该存储暂不支持超过 512MB 的流式上传");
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

/** 解析转存目标：@private（我的网盘）或 mount:<id>（管理员登记的本地文件夹）。 */
bool CApiServer::ResolveSaveTarget(const User& user, const std::string& root,
                                   const std::string& dir, SaveTarget& out,
                                   uvNetPlus::Http::CHttpResponse& response) {
    std::string relDir, error;
    if(!CFsPath::NormalizeRel(dir, relDir, error)) {
        SendError(response, 400, error.c_str());
        return false;
    }
    std::string rootAbs;
    out = SaveTarget();
    if(root.empty() || root == "@private" || root == "@files") {
        if(m_fs == nullptr) {
            SendError(response, 503, "file service not available");
            return false;
        }
        std::string rootKey, owner;
        if(!MapShareToFsRoot(user, "", rootKey, owner)) {
            SendError(response, 400, "网盘不可用");
            return false;
        }
        ShareDef share;
        std::string dirAbs;
        if(!ResolveSharePath(user, "", relDir, true, share, dirAbs, response))
            return false;
        if(!m_fs->ResolveRoot(rootKey, owner, rootAbs, error)) {
            SendError(response, 500, error.c_str());
            return false;
        }
        out.rootKey = rootKey;
        out.owner = owner;
        out.rootAbs = rootAbs;
        out.dirAbs = dirAbs;
        out.relDir = relDir;
        out.label = "我的网盘";
        out.indexed = true;
        return true;
    }
    if(root.rfind("mount:", 0) == 0) {
        const int mountId = std::atoi(root.c_str() + 6);
        auto* manager = dynamic_cast<CMountManager*>(m_app->FindModule("mount"));
        if(manager == nullptr || mountId <= 0) {
            SendError(response, 404, "本地文件夹不存在");
            return false;
        }
        MountInfo mount;
        if(!manager->GetMount(mountId, mount) || !mount.enabled
           || mount.driver != "local") {
            SendError(response, 404, "本地文件夹不存在");
            return false;
        }
        const bool admin = (user.role == "admin");
        if(mount.readOnly
           || !manager->CanAccessPerm(mount.id, user.name, user.role, admin, kAclUpload)) {
            SendError(response, 403, "本地文件夹不可写");
            return false;
        }
        if(!manager->LocalRootPath(mountId, rootAbs, error)) {
            SendError(response, 400, error.c_str());
            return false;
        }
        std::error_code ec;
        const fs::path rootCanon = fs::weakly_canonical(fs::path(rootAbs), ec);
        if(ec) {
            SendError(response, 400, "本地文件夹路径无效");
            return false;
        }
        fs::path dirPath = relDir.empty()
            ? rootCanon
            : fs::weakly_canonical(rootCanon / relDir, ec);
        if(ec) {
            ec.clear();
            dirPath = (rootCanon / relDir).lexically_normal();
        }
        if(!CFsPath::IsSameOrChildPath(rootCanon, dirPath)) {
            SendError(response, 403, "目标路径越界");
            return false;
        }
        out.rootAbs = rootCanon.string();
        out.dirAbs = dirPath.string();
        out.relDir = relDir;
        out.label = mount.name;
        out.indexed = false;
        return true;
    }
    SendError(response, 400, "不支持的目标位置");
    return false;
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
    const bool writable = user.scope != "read" && user.scope != "ai";
    auto allowed = [&](int mountId, int permission) {
        if((permission & (kAclUpload | kAclDelete)) && !writable)
            return false;
        return manager->CanAccessPerm(mountId, user.name, user.role, admin, permission);
    };

    // 百度网盘：用授权码换 refresh_token（浏览器直连百度会受 CORS 限制，由服务端代换）
    if(path == "/api/mounts/baidu/token" && msg.method == METHOD::POST) {
        if(!admin && !writable) {
            SendError(response, 403, "forbidden");
            return;
        }
        const std::string appKey = JsonString(msg.content, "appKey");
        const std::string secretKey = JsonString(msg.content, "secretKey");
        const std::string code = JsonString(msg.content, "code");
        std::string redirect = JsonString(msg.content, "redirectUri");
        if(redirect.empty())
            redirect = "oob";
        if(appKey.empty() || secretKey.empty() || code.empty()) {
            SendError(response, 400, "缺少 appKey / secretKey / code");
            return;
        }
        const std::string url =
            "https://openapi.baidu.com/oauth/2.0/token?grant_type=authorization_code"
            "&code=" + UrlEncode(code) + "&client_id=" + UrlEncode(appKey)
            + "&client_secret=" + UrlEncode(secretKey)
            + "&redirect_uri=" + UrlEncode(redirect);
        auto http = std::make_shared<CCloudHttp>(m_app->Net()->CreateHttpClient());
        response.async = true;                 // 回调返回后继续发送
        auto* res = &response;
        http->Request("GET", url, "", {},
            [http, res](bool ok, int status, const std::string& body,
                        const std::string& error) {
                (void)status;
                if(!ok) {
                    SendError(*res, 502, ("百度授权服务不可达：" + error).c_str());
                    return;
                }
                cJSON* j = cJSON_Parse(body.c_str());
                if(j == nullptr) {
                    SendError(*res, 502, "百度返回内容无法解析");
                    return;
                }
                auto jstr = [](const cJSON* o, const char* k) {
                    const cJSON* it = cJSON_GetObjectItemCaseSensitive(o, k);
                    return (cJSON_IsString(it) && it->valuestring != nullptr)
                               ? std::string(it->valuestring) : std::string();
                };
                const std::string errCode = jstr(j, "error");
                const std::string errDesc = jstr(j, "error_description");
                const std::string refresh = jstr(j, "refresh_token");
                const std::string access = jstr(j, "access_token");
                const cJSON* expires = cJSON_GetObjectItemCaseSensitive(j, "expires_in");
                if(!errCode.empty() || refresh.empty()) {
                    const std::string msg = !errDesc.empty() ? errDesc
                                          : (!errCode.empty() ? errCode : "未返回 refresh_token");
                    const std::string text = "换取失败：" + msg;
                    cJSON_Delete(j);
                    SendError(*res, 400, text.c_str());
                    return;
                }
                cJSON* out = cJSON_CreateObject();
                cJSON_AddStringToObject(out, "refreshToken", refresh.c_str());
                if(!access.empty())
                    cJSON_AddStringToObject(out, "accessToken", access.c_str());
                cJSON_AddNumberToObject(out, "expiresIn",
                                        cJSON_IsNumber(expires) ? expires->valuedouble : 0.0);
                cJSON_Delete(j);
                SendJson(*res, out);
                cJSON_Delete(out);
            });
        return;
    }

    // 阿里云盘：用授权码换 refresh_token（浏览器直连阿里开放平台会受 CORS 限制）
    if(path == "/api/mounts/aliyun/token" && msg.method == METHOD::POST) {
        if(!admin && !writable) {
            SendError(response, 403, "forbidden");
            return;
        }
        const std::string clientId = JsonString(msg.content, "clientId");
        const std::string clientSecret = JsonString(msg.content, "clientSecret");
        const std::string code = JsonString(msg.content, "code");
        const std::string redirect = JsonString(msg.content, "redirectUri");
        if(clientId.empty() || clientSecret.empty() || code.empty() || redirect.empty()) {
            SendError(response, 400, "缺少 clientId / clientSecret / code / redirectUri");
            return;
        }
        cJSON* payload = cJSON_CreateObject();
        cJSON_AddStringToObject(payload, "client_id", clientId.c_str());
        cJSON_AddStringToObject(payload, "client_secret", clientSecret.c_str());
        cJSON_AddStringToObject(payload, "grant_type", "authorization_code");
        cJSON_AddStringToObject(payload, "code", code.c_str());
        cJSON_AddStringToObject(payload, "redirect_uri", redirect.c_str());
        char* text = cJSON_PrintUnformatted(payload);
        cJSON_Delete(payload);
        const std::string body = text ? text : "{}";
        if(text != nullptr)
            cJSON_free(text);

        auto http = MakeCloudHttp(*m_app, 30000);
        response.async = true;                 // 回调返回后继续发送
        auto* res = &response;
        http->Request("POST", "https://openapi.alipan.com/oauth/access_token", body,
            {{"Content-Type", "application/json"}},
            [http, res](bool ok, int status, const std::string& resp,
                        const std::string& error) {
                // 阿里对无效 code/应用会返回 4xx + JSON 错误体：有响应体就按错误信息展示
                if(!ok && resp.empty()) {
                    const std::string why = error.empty()
                        ? ("HTTP " + std::to_string(status)) : error;
                    SendError(*res, 502, ("阿里云盘授权服务不可达：" + why).c_str());
                    return;
                }
                cJSON* j = cJSON_Parse(resp.c_str());
                if(j == nullptr) {
                    const std::string why = error.empty()
                        ? ("HTTP " + std::to_string(status)) : error;
                    SendError(*res, 502, ("阿里云盘返回内容无法解析：" + why).c_str());
                    return;
                }
                auto jstr = [](const cJSON* o, const char* k) {
                    const cJSON* it = cJSON_GetObjectItemCaseSensitive(o, k);
                    return (cJSON_IsString(it) && it->valuestring != nullptr)
                               ? std::string(it->valuestring) : std::string();
                };
                const std::string refresh = jstr(j, "refresh_token");
                const std::string access = jstr(j, "access_token");
                const std::string code = jstr(j, "code");
                const std::string message = jstr(j, "message");
                const cJSON* expires = cJSON_GetObjectItemCaseSensitive(j, "expires_in");
                if(refresh.empty()) {
                    const std::string why = !message.empty() ? message
                                          : (!code.empty() ? code : "未返回 refresh_token");
                    const std::string err = "换取失败：" + why;
                    cJSON_Delete(j);
                    SendError(*res, 400, err.c_str());
                    return;
                }
                cJSON* out = cJSON_CreateObject();
                cJSON_AddStringToObject(out, "refreshToken", refresh.c_str());
                if(!access.empty())
                    cJSON_AddStringToObject(out, "accessToken", access.c_str());
                cJSON_AddNumberToObject(out, "expiresIn",
                                        cJSON_IsNumber(expires) ? expires->valuedouble : 0.0);
                cJSON_Delete(j);
                SendJson(*res, out);
                cJSON_Delete(out);
            });
        return;
    }

    // 夸克 Open：用授权码换 refresh_token（自有应用）
    if(path == "/api/mounts/quark/token" && msg.method == METHOD::POST) {
        if(!admin && !writable) {
            SendError(response, 403, "forbidden");
            return;
        }
        const std::string appId = JsonString(msg.content, "appId");
        const std::string signKey = JsonString(msg.content, "signKey");
        const std::string code = JsonString(msg.content, "code");
        const std::string redirect = JsonString(msg.content, "redirectUri");
        if(appId.empty() || signKey.empty() || code.empty()) {
            SendError(response, 400, "缺少 appId / signKey / code");
            return;
        }
        std::string url = "https://open-api-drive.quark.cn/open/v1/oauth/token"
            "?grant_type=authorization_code&code=" + UrlEncode(code)
            + "&client_id=" + UrlEncode(appId)
            + "&client_secret=" + UrlEncode(signKey)
            + "&scope=" + UrlEncode("clouddrive.base clouddrive.netdisk")
            + "&req_id=" + CryptoRandomHex(16);
        if(!redirect.empty())
            url += "&redirect_uri=" + UrlEncode(redirect);
        // 夸克 Open 的所有接口（含 OAuth token）都要求 x-pan-* 签名头
        const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const std::string tm = std::to_string(ms);
        const std::string sign = Sha256Hex("GET&/open/v1/oauth/token&" + tm + "&"
                                           + signKey);
        std::map<std::string, std::string> headers = {
            {"x-pan-client-id", appId},
            {"x-pan-tm", tm},
            {"x-pan-token", sign},
            {"Accept", "application/json"}};
        auto http = MakeCloudHttp(*m_app, 30000);
        response.async = true;
        auto* res = &response;
        http->Request("GET", url, "", headers,
            [http, res](bool ok, int status, const std::string& body,
                        const std::string& error) {
                if(!ok && body.empty()) {
                    SendError(*res, 502, ("夸克授权服务不可达：" + error).c_str());
                    return;
                }
                cJSON* j = cJSON_Parse(body.c_str());
                if(j == nullptr) {
                    SendError(*res, 502, "夸克返回内容无法解析");
                    return;
                }
                const cJSON* data = cJSON_GetObjectItemCaseSensitive(j, "data");
                auto field = [](const cJSON* obj, const char* key) {
                    const cJSON* item = obj ? cJSON_GetObjectItemCaseSensitive(obj, key)
                                            : nullptr;
                    return (cJSON_IsString(item) && item->valuestring != nullptr)
                               ? std::string(item->valuestring) : std::string();
                };
                const std::string access = field(data, "access_token");
                const std::string refresh = field(data, "refresh_token");
                std::string message = field(data, "error_info");
                if(message.empty())
                    message = field(j, "error_info");
                if(message.empty())
                    message = field(j, "message");
                cJSON_Delete(j);
                if(refresh.empty()) {
                    const std::string text = "换取失败："
                        + (message.empty() ? "未返回 refresh_token" : message);
                    SendError(*res, 400, text.c_str());
                    return;
                }
                cJSON* out = cJSON_CreateObject();
                cJSON_AddStringToObject(out, "refreshToken", refresh.c_str());
                if(!access.empty())
                    cJSON_AddStringToObject(out, "accessToken", access.c_str());
                SendJson(*res, out);
                cJSON_Delete(out);
            });
        return;
    }

    // 夸克公共应用授权：生成授权页（不需要 AppID/SignKey）
    if(path == "/api/mounts/quark/agent/start" && msg.method == METHOD::POST) {
        if(!admin && !writable) {
            SendError(response, 403, "forbidden");
            return;
        }
        const int64_t now = static_cast<int64_t>(std::time(nullptr));
        {
            std::lock_guard<std::mutex> lock(g_quarkAgentMutex);
            PurgeQuarkAgentSessions(now);
        }
        const std::string deviceId = QuarkUuid();
        const std::string reqId = QuarkUuid();
        const std::string tm = std::to_string(QuarkNowMs());
        const std::string sign = QuarkSign("POST", "/agent/v1/get_authorize_page_url",
                                           tm, kQuarkAgentSignKey);
        cJSON* payload = cJSON_CreateObject();
        cJSON_AddStringToObject(payload, "client_device_id", deviceId.c_str());
        cJSON_AddStringToObject(payload, "device_name", "Linas");
        cJSON_AddStringToObject(payload, "agent_id", "linas");
        cJSON_AddStringToObject(payload, "client_id", kQuarkAgentId);
        cJSON_AddStringToObject(payload, "work_dir", "/");
        cJSON_AddStringToObject(payload, "is_cloud_agent", "false");
        cJSON_AddStringToObject(payload, "is_unsure_agent", "false");
        char* raw = cJSON_PrintUnformatted(payload);
        cJSON_Delete(payload);
        const std::string body = raw != nullptr ? raw : "{}";
        if(raw != nullptr)
            cJSON_free(raw);
        std::map<std::string, std::string> headers = {
            {"Content-Type", "application/json"},
            {"Accept", "application/json"},
            {"x-pan-client-id", kQuarkAgentId},
            {"x-pan-tm", tm},
            {"x-pan-token", sign}};
        const std::string url = "https://open-api-drive.quark.cn/agent/v1/"
            "get_authorize_page_url?req_id=" + reqId;
        auto http = MakeCloudHttp(*m_app, 25000);
        response.async = true;
        auto* res = &response;
        const std::string me = user.name;
        http->Request("POST", url, body, headers,
            [http, res, me, now](bool ok, int status, const std::string& resp,
                           const std::string& error) {
                (void)status;
                if(!ok && resp.empty()) {
                    SendError(*res, 502, ("夸克授权服务不可达：" + error).c_str());
                    return;
                }
                cJSON* j = cJSON_Parse(resp.c_str());
                const cJSON* data = j ? cJSON_GetObjectItemCaseSensitive(j, "data")
                                      : nullptr;
                auto field = [](const cJSON* obj, const char* key) {
                    const cJSON* item = obj ? cJSON_GetObjectItemCaseSensitive(obj, key)
                                            : nullptr;
                    return (cJSON_IsString(item) && item->valuestring != nullptr)
                               ? std::string(item->valuestring) : std::string();
                };
                const std::string authUrl = field(data, "authorize_page_url");
                const std::string pageCode = field(data, "page_code");
                const std::string deviceId = field(data, "device_id");
                std::string message = field(j, "error_info");
                if(message.empty())
                    message = field(j, "message");
                if(j != nullptr)
                    cJSON_Delete(j);
                if(authUrl.empty() || pageCode.empty()) {
                    const std::string text = "生成授权链接失败："
                        + (message.empty() ? "未返回 authorize_page_url" : message);
                    SendError(*res, 400, text.c_str());
                    return;
                }
                const std::string session = CryptoRandomHex(16);
                {
                    std::lock_guard<std::mutex> lock(g_quarkAgentMutex);
                    g_quarkAgentSessions[session] = QuarkAgentSession{
                        pageCode, deviceId, me, now};
                }
                cJSON* out = cJSON_CreateObject();
                cJSON_AddStringToObject(out, "session", session.c_str());
                cJSON_AddStringToObject(out, "url", authUrl.c_str());
                if(!deviceId.empty())
                    cJSON_AddStringToObject(out, "deviceId", deviceId.c_str());
                SendJson(*res, out);
                cJSON_Delete(out);
            });
        return;
    }

    // 夸克公共应用授权：轮询授权结果，成功后返回 refresh_token/device_id
    if(path == "/api/mounts/quark/agent/poll" && msg.method == METHOD::GET) {
        const std::string session = QueryValue(query, "session");
        const int64_t now = static_cast<int64_t>(std::time(nullptr));
        QuarkAgentSession qs;
        {
            std::lock_guard<std::mutex> lock(g_quarkAgentMutex);
            PurgeQuarkAgentSessions(now);
            auto it = g_quarkAgentSessions.find(session);
            if(it == g_quarkAgentSessions.end()) {
                cJSON* out = cJSON_CreateObject();
                cJSON_AddStringToObject(out, "status", "expired");
                SendJson(response, out);
                cJSON_Delete(out);
                return;
            }
            if(it->second.user != user.name) {
                SendError(response, 403, "forbidden");
                return;
            }
            qs = it->second;
        }
        const std::string tm = std::to_string(QuarkNowMs());
        const std::string sign = QuarkSign("GET", "/agent/v1/oauth/get_aac_by_pagecode",
                                           tm, kQuarkAgentSignKey);
        const std::string url = "https://open-api-drive.quark.cn/agent/v1/oauth/"
            "get_aac_by_pagecode?req_id=" + QuarkUuid()
            + "&page_code=" + UrlEncode(qs.pageCode);
        std::map<std::string, std::string> headers = {
            {"Accept", "application/json"},
            {"x-pan-client-id", kQuarkAgentId},
            {"x-pan-tm", tm},
            {"x-pan-token", sign}};
        auto http = MakeCloudHttp(*m_app, 20000);
        auto* res = &response;
        response.async = true;
        http->Request("GET", url, "", headers,
            [this, http, res, session, qs](bool ok, int status, const std::string& resp,
                                     const std::string& error) {
                (void)status;
                if(!ok && resp.empty()) {
                    SendError(*res, 502, ("查询夸克授权状态失败：" + error).c_str());
                    return;
                }
                cJSON* j = cJSON_Parse(resp.c_str());
                const cJSON* data = j ? cJSON_GetObjectItemCaseSensitive(j, "data")
                                      : nullptr;
                auto field = [](const cJSON* obj, const char* key) {
                    const cJSON* item = obj ? cJSON_GetObjectItemCaseSensitive(obj, key)
                                            : nullptr;
                    return (cJSON_IsString(item) && item->valuestring != nullptr)
                               ? std::string(item->valuestring) : std::string();
                };
                const std::string state = field(data, "status");
                const std::string authCode = field(data, "agent_auth_code");
                std::string message = field(j, "error_info");
                if(message.empty())
                    message = field(j, "message");
                if(j != nullptr)
                    cJSON_Delete(j);
                if(!authCode.empty()) {
                    const std::string tm2 = std::to_string(QuarkNowMs());
                    const std::string sign2 = QuarkSign(
                        "GET", "/agent/v1/oauth/agent_auth_code", tm2,
                        kQuarkAgentSignKey);
                    const std::string url2 = "https://open-api-drive.quark.cn/agent/v1/"
                        "oauth/agent_auth_code?req_id=" + QuarkUuid()
                        + "&agent_auth_code=" + UrlEncode(authCode);
                    std::map<std::string, std::string> headers2 = {
                        {"Accept", "application/json"},
                        {"x-pan-client-id", kQuarkAgentId},
                        {"x-pan-tm", tm2},
                        {"x-pan-token", sign2}};
                    auto http2 = MakeCloudHttp(*m_app, 25000);
                    http2->Request("GET", url2, "", headers2,
                        [http2, res, session, qs](bool tokOk, int tokStatus,
                                       const std::string& tokBody,
                                       const std::string& tokErr) {
                            (void)tokStatus;
                            if(!tokOk && tokBody.empty()) {
                                SendError(*res, 502,
                                    ("换取夸克令牌失败：" + tokErr).c_str());
                                return;
                            }
                            cJSON* t = cJSON_Parse(tokBody.c_str());
                            const cJSON* d = t ? cJSON_GetObjectItemCaseSensitive(t, "data")
                                               : nullptr;
                            auto f = [](const cJSON* obj, const char* key) {
                                const cJSON* item = obj
                                    ? cJSON_GetObjectItemCaseSensitive(obj, key) : nullptr;
                                return (cJSON_IsString(item) && item->valuestring != nullptr)
                                           ? std::string(item->valuestring)
                                           : std::string();
                            };
                            const std::string access = f(d, "access_token");
                            const std::string refresh = f(d, "refresh_token");
                            const std::string device = f(d, "device_id");
                            std::string msg = f(t, "error_info");
                            if(msg.empty())
                                msg = f(t, "message");
                            if(t != nullptr)
                                cJSON_Delete(t);
                            if(refresh.empty()) {
                                const std::string text = "换取令牌失败："
                                    + (msg.empty() ? "未返回 refresh_token" : msg);
                                SendError(*res, 400, text.c_str());
                                return;
                            }
                            {
                                std::lock_guard<std::mutex> lock(g_quarkAgentMutex);
                                g_quarkAgentSessions.erase(session);
                            }
                            cJSON* out = cJSON_CreateObject();
                            cJSON_AddStringToObject(out, "status", "ok");
                            cJSON_AddStringToObject(out, "refreshToken", refresh.c_str());
                            if(!access.empty())
                                cJSON_AddStringToObject(out, "accessToken", access.c_str());
                            cJSON_AddStringToObject(out, "deviceId",
                                (device.empty() ? qs.deviceId : device).c_str());
                            SendJson(*res, out);
                            cJSON_Delete(out);
                        });
                    return;
                }
                cJSON* out = cJSON_CreateObject();
                if(state == "pending" || state == "0" || state.empty()) {
                    cJSON_AddStringToObject(out, "status", "waiting");
                } else if(state == "expired" || state == "2") {
                    cJSON_AddStringToObject(out, "status", "expired");
                    std::lock_guard<std::mutex> lock(g_quarkAgentMutex);
                    g_quarkAgentSessions.erase(session);
                } else {
                    cJSON_AddStringToObject(out, "status", "error");
                    cJSON_AddStringToObject(out, "detail",
                        (message.empty() ? state : message).c_str());
                }
                SendJson(*res, out);
                cJSON_Delete(out);
            });
        return;
    }

    /*==================== 管理（仅管理员） ====================*/
    if(path == "/api/mounts" && msg.method == METHOD::GET) {
        cJSON* root = cJSON_CreateArray();
        for(const auto& mount : manager->ListMounts()) {
            if(!manager->CanAccessPerm(mount.id, user.name, user.role, admin, kAclView))
                continue;
            const bool owner = manager->IsMountOwner(mount.id, user.name);
            // 凭据只回给所有者；本地文件夹（系统配置）回给管理员
            const bool showConfig = owner || (admin && mount.driver == "local");
            cJSON_AddItemToArray(root, MountToJson(mount, showConfig));
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    if(path == "/api/mounts" && msg.method == METHOD::POST) {
        // 网盘集成（OpenList 式）：登录用户可添加自己的网盘挂载；
        // 本地文件夹是管理员登记的本机目录，仅管理员可创建。
        if(!admin && (!writable || JsonString(msg.content, "driver") == "local")) {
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
        if(JsonString(msg.content, "driver") != "local") {
            // 外站属于创建者本人（管理员添加的也归管理员），写入所有权记录
            for(const auto& m : manager->ListMounts()) {
                if(m.mountPath == mount.mountPath) {
                    MountAcl acl;
                    acl.type = "user";
                    acl.name = user.name;
                    acl.canWrite = true;
                    std::vector<MountAcl> acls{acl};
                    manager->SetAcls(m.id, acls, error);
                    break;
                }
            }
        }
        AuditAdmin("mount.create", mount.name, true, mount.mountPath);
        SendOk(response, 201, "created");
        return;
    }
    if(path == "/api/mounts/update" && msg.method == METHOD::POST) {
        MountInfo mount;
        mount.id = static_cast<int>(JsonUint(msg.content, "id"));
        MountInfo existing;
        if(!manager->GetMount(mount.id, existing)) {
            SendError(response, 404, "挂载不存在");
            return;
        }
        const bool owner = manager->IsMountOwner(mount.id, user.name);
        const bool manageLocal = admin && existing.driver == "local";
        // 外站只有所有者能改（管理员也不例外）；本地文件夹只有管理员能改
        if(!owner && !manageLocal) {
            SendError(response, 403, "forbidden");
            return;
        }
        if(!admin && JsonString(msg.content, "driver") == "local") {
            SendError(response, 403, "forbidden");
            return;
        }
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
        const int id = std::atoi(QueryValue(query, "id").c_str());
        MountInfo existing;
        if(!manager->GetMount(id, existing)) {
            SendError(response, 404, "挂载不存在");
            return;
        }
        const bool owner = manager->IsMountOwner(id, user.name);
        const bool manageLocal = admin && existing.driver == "local";
        if(!owner && !manageLocal) {
            SendError(response, 403, "forbidden");
            return;
        }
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
        const int id = static_cast<int>(JsonUint(msg.content, "id"));
        MountInfo target;
        if(!manager->GetMount(id, target)) {
            SendError(response, 404, "挂载不存在");
            return;
        }
        if(!manager->IsMountOwner(id, user.name)
           && !(admin && target.driver == "local")) {
            SendError(response, 403, "forbidden");
            return;
        }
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

    if(path == "/api/mounts/acl" && msg.method == METHOD::GET) {
        if(!admin) {
            SendError(response, 403, "forbidden");
            return;
        }
        const int id = std::atoi(QueryValue(query, "mount").c_str());
        MountInfo target;
        if(!manager->GetMount(id, target)) {
            SendError(response, 404, "挂载不存在");
            return;
        }
        if(target.driver != "local") {
            SendError(response, 400, "外站（聚合）是添加者自己的数据，不支持分配授权");
            return;
        }
        std::vector<MountAcl> acls;
        manager->ListAcls(id, acls);
        cJSON* root = cJSON_CreateArray();
        for(const auto& a : acls) {
            cJSON* item = cJSON_CreateObject();
            cJSON_AddStringToObject(item, "type", a.type.c_str());
            cJSON_AddStringToObject(item, "name", a.name.c_str());
            cJSON_AddBoolToObject(item, "write", a.canWrite);
            cJSON_AddItemToArray(root, item);
        }
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    if(path == "/api/mounts/acl" && msg.method == METHOD::POST) {
        if(!admin) {
            SendError(response, 403, "forbidden");
            return;
        }
        const int id = static_cast<int>(JsonUint(msg.content, "mount"));
        MountInfo target;
        if(!manager->GetMount(id, target)) {
            SendError(response, 404, "挂载不存在");
            return;
        }
        if(target.driver != "local") {
            SendError(response, 400, "外站（聚合）是添加者自己的数据，不支持分配授权");
            return;
        }
        std::vector<MountAcl> acls;
        cJSON* root = cJSON_Parse(msg.content.c_str());
        cJSON* arr = root ? cJSON_GetObjectItemCaseSensitive(root, "acls") : nullptr;
        if(cJSON_IsArray(arr)) {
            cJSON* it = nullptr;
            cJSON_ArrayForEach(it, arr) {
                MountAcl a;
                cJSON* type = cJSON_GetObjectItemCaseSensitive(it, "type");
                cJSON* name = cJSON_GetObjectItemCaseSensitive(it, "name");
                cJSON* write = cJSON_GetObjectItemCaseSensitive(it, "write");
                if(cJSON_IsString(type))
                    a.type = type->valuestring;
                if(cJSON_IsString(name))
                    a.name = name->valuestring;
                a.canWrite = cJSON_IsTrue(write)
                             || (cJSON_IsNumber(write) && write->valuedouble != 0);
                acls.push_back(std::move(a));
            }
        }
        if(root)
            cJSON_Delete(root);
        std::string error;
        if(!manager->SetAcls(id, acls, error)) {
            SendError(response, 400, error.c_str());
            return;
        }
        AuditAdmin("mount.acl", std::to_string(id), true);
        SendOk(response, 200, "saved");
        return;
    }

    /*==================== 浏览 / 文件操作（任意登录用户） ====================*/
    // 本地文件夹递归搜索（文件页搜索按钮；仅 driver=local，目录遍历有预算上限）
    if(path == "/api/mounts/search" && msg.method == METHOD::GET) {
        const int id = std::atoi(QueryValue(query, "mount").c_str());
        const std::string rel = UrlDecode(QueryValue(query, "path"));
        const std::string keywordRaw = UrlDecode(QueryValue(query, "q"));
        int limit = std::atoi(QueryValue(query, "limit").c_str());
        if(limit <= 0)
            limit = 200;
        if(limit > 500)
            limit = 500;
        std::string keyword;
        keyword.reserve(keywordRaw.size());
        for(char c : keywordRaw) {
            keyword.push_back((c == '\r' || c == '\n' || c == '\t') ? ' ' : c);
        }
        while(!keyword.empty() && keyword.front() == ' ')
            keyword.erase(keyword.begin());
        while(!keyword.empty() && keyword.back() == ' ')
            keyword.pop_back();
        std::string keywordLower;
        keywordLower.reserve(keyword.size());
        for(char c : keyword)
            keywordLower.push_back(static_cast<char>(
                std::tolower(static_cast<unsigned char>(c))));
        if(keywordLower.empty()) {
            SendError(response, 400, "q required");
            return;
        }
        MountInfo mount;
        std::string driverPath, error;
        if(!manager->Resolve(id, rel.empty() ? "/" : rel, mount, driverPath, error)) {
            SendError(response, 404, error.c_str());
            return;
        }
        if(!allowed(mount.id, kAclView)) {
            SendError(response, 403, "forbidden");
            return;
        }
        if(mount.driver != "local") {
            SendError(response, 400, "该位置不支持递归搜索");
            return;
        }
        std::string rootAbs;
        if(!manager->LocalRootPath(mount.id, rootAbs, error)) {
            SendError(response, 502, error.c_str());
            return;
        }
        namespace fsns = std::filesystem;
        std::error_code pathEc;
        const fsns::path base = fsns::weakly_canonical(
            fsns::path(rootAbs) / fsns::path(rel.empty() ? "" : rel), pathEc);
        if(pathEc || !fsns::is_directory(base, pathEc)) {
            SendError(response, 404, "目录不存在");
            return;
        }

        struct Hit {
            std::string rel;
            bool        isDir = false;
            uint64_t    size = 0;
            int64_t     mtime = 0;
        };
        std::vector<Hit> hits;
        size_t visited = 0;
        std::error_code ec;
        const int kMaxDepth = 8;
        const size_t kMaxVisited = 20000;
        for(fsns::recursive_directory_iterator it(base,
                fsns::directory_options::skip_permission_denied, ec);
            it != fsns::recursive_directory_iterator(); it.increment(ec)) {
            if(ec)
                break;
            if(++visited > kMaxVisited)
                break;
            if(it.depth() > kMaxDepth) {
                it.disable_recursion_pending();
                continue;
            }
            std::error_code itemEc;
            const bool isDir = it->is_directory(itemEc);
            if(!isDir && !it->is_regular_file(itemEc))
                continue;
            const std::string name = it->path().filename().string();
            std::string nameLower;
            nameLower.reserve(name.size());
            for(char c : name)
                nameLower.push_back(static_cast<char>(
                    std::tolower(static_cast<unsigned char>(c))));
            if(nameLower.find(keywordLower) == std::string::npos)
                continue;
            Hit hit;
            std::error_code relEc;
            hit.rel = fsns::relative(it->path(), base, relEc).generic_string();
            hit.isDir = isDir;
            if(!isDir) {
                hit.size = static_cast<uint64_t>(it->file_size(itemEc));
                const auto ft = it->last_write_time(itemEc);
                if(!itemEc) {
                    const auto sys = std::chrono::system_clock::now()
                                     + (ft - fsns::file_time_type::clock::now());
                    hit.mtime = static_cast<int64_t>(
                        std::chrono::system_clock::to_time_t(sys));
                }
            }
            hits.push_back(std::move(hit));
            if(static_cast<int>(hits.size()) >= limit)
                break;
        }

        cJSON* root = cJSON_CreateObject();
        cJSON_AddNumberToObject(root, "mount", mount.id);
        cJSON_AddStringToObject(root, "name", mount.name.c_str());
        cJSON_AddStringToObject(root, "query", keyword.c_str());
        cJSON_AddNumberToObject(root, "total", static_cast<double>(hits.size()));
        cJSON* arr = cJSON_CreateArray();
        for(const auto& h : hits) {
            const std::string name = h.rel.substr(h.rel.find_last_of('/') + 1);
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "name", name.c_str());
            cJSON_AddStringToObject(node, "path", h.rel.c_str());
            cJSON_AddBoolToObject(node, "isDir", h.isDir);
            cJSON_AddNumberToObject(node, "size", static_cast<double>(h.size));
            cJSON_AddNumberToObject(node, "mtime", static_cast<double>(h.mtime));
            cJSON_AddItemToArray(arr, node);
        }
        cJSON_AddItemToObject(root, "entries", arr);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    if(path == "/api/mounts/list" && msg.method == METHOD::GET) {
        const int id = std::atoi(QueryValue(query, "mount").c_str());
        const std::string rel = UrlDecode(QueryValue(query, "path"));
        MountInfo mount;
        std::string driverPath, error;
        if(!manager->Resolve(id, rel.empty() ? "/" : rel, mount, driverPath, error)) {
            SendError(response, 404, error.c_str());
            return;
        }
        if(!allowed(mount.id, kAclView)) {
            SendError(response, 403, "forbidden");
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
        if(!allowed(mount.id, kAclView)) {
            SendError(response, 403, "forbidden");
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
    // 转存：把挂载内的文件/目录复制进「我的网盘」或本地文件夹。
    // 大文件/大目录可能很久，接口立即返回任务 id，前端轮询进度。
    if(path == "/api/mounts/save" && msg.method == METHOD::POST) {
        if(!writable) {
            SendError(response, 403, "forbidden");
            return;
        }
        const int id = static_cast<int>(JsonUint(msg.content, "mount"));
        const std::string rel = JsonString(msg.content, "path");
        MountInfo mount;
        std::string driverPath, error;
        if(rel.empty() || !manager->Resolve(id, rel, mount, driverPath, error)
           || driverPath.empty() || driverPath == "/") {
            SendError(response, 400,
                      error.empty() ? "不能转存挂载根目录" : error.c_str());
            return;
        }
        if(!allowed(mount.id, kAclDownload)) {
            SendError(response, 403, "forbidden");
            return;
        }

        SaveTarget target;
        if(!ResolveSaveTarget(user, JsonString(msg.content, "root"),
                              JsonString(msg.content, "dir"), target, response))
            return;

        // 本地源目录若包含目标（例如把包含网盘的目录转存进网盘），
        // 复制时会把正在写入的暂存目录也读进来，必须拒绝。
        if(mount.driver == "local") {
            std::string srcRoot, srcError;
            if(manager->LocalRootPath(mount.id, srcRoot, srcError)) {
                std::string relSrc = driverPath;
                while(!relSrc.empty() && relSrc.front() == '/')
                    relSrc.erase(relSrc.begin());
                std::error_code srcEc;
                fs::path srcAbs = fs::weakly_canonical(
                    fs::path(srcRoot) / relSrc, srcEc);
                if(srcEc) {
                    srcEc.clear();
                    srcAbs = (fs::path(srcRoot) / relSrc).lexically_normal();
                }
                std::error_code dirEc;
                if(fs::is_directory(srcAbs, dirEc)
                   && (CFsPath::IsSameOrChildPath(srcAbs, target.dirAbs)
                       || CFsPath::IsSameOrChildPath(srcAbs, target.rootAbs))) {
                    SendError(response, 400, "源目录包含转存目标，无法转存");
                    return;
                }
            }
        }

        std::error_code targetEc;
        if(!fs::exists(target.dirAbs, targetEc)) {
            fs::create_directories(target.dirAbs, targetEc);
            if(targetEc) {
                SendError(response, 400,
                          ("创建目标目录失败：" + targetEc.message()).c_str());
                return;
            }
        } else if(!fs::is_directory(target.dirAbs, targetEc)) {
            SendError(response, 400, "目标不是目录");
            return;
        }

        std::string name = CFsPath::NameOf(driverPath);
        if(name.empty() || name == "." || name == ".."
           || name.find('/') != std::string::npos) {
            SendError(response, 400, "无法识别的文件名");
            return;
        }
        // 重名自动加序号：name.ext → name (1).ext
        std::string base = name, ext;
        const size_t dot = name.find_last_of('.');
        if(dot != std::string::npos && dot > 0 && dot + 1 < name.size()) {
            base = name.substr(0, dot);
            ext = name.substr(dot);
        }
        std::string finalName = name;
        for(int n = 1; n < 1000; ++n) {
            std::error_code exEc;
            if(!fs::exists(fs::path(target.dirAbs) / finalName, exEc))
                break;
            finalName = base + " (" + std::to_string(n) + ")" + ext;
        }
        {
            std::error_code exEc;
            if(fs::exists(fs::path(target.dirAbs) / finalName, exEc)) {
                SendError(response, 409, "目标目录同名文件过多");
                return;
            }
        }
        const std::string finalRel = target.relDir.empty()
            ? finalName : (target.relDir + "/" + finalName);
        const std::string finalPath =
            (fs::path(target.dirAbs) / finalName).string();

        const int64_t now = static_cast<int64_t>(std::time(nullptr));
        {
            std::lock_guard<std::mutex> lock(m_mountSaveMutex);
            for(auto it = m_mountSaveJobs.begin(); it != m_mountSaveJobs.end();) {
                if((it->second.state == "done" || it->second.state == "failed")
                   && now - it->second.updatedAt > 86400)
                    it = m_mountSaveJobs.erase(it);
                else
                    ++it;
            }
        }
        const std::string jobId = CryptoRandomHex(12);
        const std::string stagingBase =
            (fs::path(target.rootAbs) / ".linas-transfers").string();
        const std::string stagingDir = (fs::path(stagingBase) / jobId).string();
        std::error_code ec;
        fs::create_directories(stagingDir, ec);
        if(ec) {
            SendError(response, 500, ("创建暂存目录失败：" + ec.message()).c_str());
            return;
        }
        const std::string itemPath = (fs::path(stagingDir) / finalName).string();
        std::string normRel = rel;
        while(!normRel.empty() && normRel.front() == '/')
            normRel.erase(normRel.begin());
        const std::string sourceText =
            mount.name + (normRel.empty() ? "" : (" / " + normRel));
        std::string targetText = target.label;
        if(!target.relDir.empty())
            targetText += " / ";
        for(char c : target.relDir) {
            if(c == '/')
                targetText += " / ";
            else
                targetText.push_back(c);
        }
        {
            std::lock_guard<std::mutex> lock(m_mountSaveMutex);
            MountSaveJob job;
            job.kind = "save";
            job.user = user.name;
            job.name = finalName;
            job.source = sourceText;
            job.target = targetText;
            job.relPath = finalRel;
            job.state = "running";
            job.createdAt = now;
            job.updatedAt = now;
            m_mountSaveJobs[jobId] = job;
        }
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "id", jobId.c_str());
        cJSON_AddStringToObject(root, "name", finalName.c_str());
        cJSON_AddStringToObject(root, "path", finalRel.c_str());
        cJSON_AddStringToObject(root, "target", targetText.c_str());
        SendJson(response, root);
        cJSON_Delete(root);

        manager->SaveToLocal(mount.id, rel, itemPath,
            [this, jobId](uint64_t done, uint64_t total) {
                std::lock_guard<std::mutex> lock(m_mountSaveMutex);
                auto it = m_mountSaveJobs.find(jobId);
                if(it == m_mountSaveJobs.end())
                    return;
                it->second.doneBytes = done;
                if(total > 0)
                    it->second.totalBytes = total;
                it->second.updatedAt = static_cast<int64_t>(std::time(nullptr));
            },
            [this, jobId, stagingBase, stagingDir, itemPath, finalPath, finalName,
             target](bool ok, uint64_t bytes, const std::string& err) {
                std::string error = err;
                if(ok) {
                    if(target.indexed) {
                        FsEntry entry;
                        std::string importError;
                        const std::string importRel = target.relDir.empty()
                            ? finalName : (target.relDir + "/" + finalName);
                        if(!m_fs->ImportTree(target.rootKey, target.owner,
                                             importRel, itemPath, &entry,
                                             importError)) {
                            ok = false;
                            error = importError;
                        }
                    } else {
                        std::error_code mvEc;
                        fs::rename(itemPath, finalPath, mvEc);
                        if(mvEc) {
                            mvEc.clear();
                            std::error_code typeEc;
                            if(fs::is_directory(itemPath, typeEc))
                                fs::copy(itemPath, finalPath,
                                         fs::copy_options::recursive
                                             | fs::copy_options::copy_symlinks,
                                         mvEc);
                            else
                                fs::copy_file(itemPath, finalPath,
                                              fs::copy_options::overwrite_existing,
                                              mvEc);
                            if(!mvEc) {
                                std::error_code rmEc;
                                fs::remove_all(itemPath, rmEc);
                            }
                        }
                        if(mvEc) {
                            ok = false;
                            error = "写入目标失败：" + mvEc.message();
                        }
                    }
                }
                std::error_code cleanupEc;
                fs::remove_all(stagingDir, cleanupEc);
                fs::remove(stagingBase, cleanupEc);   // 仅当为空时成功
                std::lock_guard<std::mutex> lock(m_mountSaveMutex);
                auto it = m_mountSaveJobs.find(jobId);
                if(it == m_mountSaveJobs.end())
                    return;
                it->second.state = ok ? "done" : "failed";
                it->second.doneBytes = bytes;
                it->second.updatedAt = static_cast<int64_t>(std::time(nullptr));
                it->second.error = ok ? "" : (error.empty() ? "转存失败" : error);
            });
        return;
    }
    // 从 Linas 上传：把我的网盘/本地文件夹里的文件或目录上传到挂载（转存的反向）。
    // 大文件/目录可能很久，接口立即返回任务 id（复用转存任务表，kind=push），前端轮询进度。
    if(path == "/api/mounts/push" && msg.method == METHOD::POST) {
        if(!writable) {
            SendError(response, 403, "forbidden");
            return;
        }
        const int id = static_cast<int>(JsonUint(msg.content, "mount"));
        const std::string dstDir = JsonString(msg.content, "path");
        const std::string srcRootKey = JsonString(msg.content, "root");
        std::vector<std::string> paths;
        {
            cJSON* body = cJSON_Parse(msg.content.c_str());
            const cJSON* arr = body ? cJSON_GetObjectItemCaseSensitive(body, "paths") : nullptr;
            if(cJSON_IsArray(arr)) {
                const cJSON* item = nullptr;
                cJSON_ArrayForEach(item, arr) {
                    if(cJSON_IsString(item) && item->valuestring && *item->valuestring)
                        paths.push_back(item->valuestring);
                }
            }
            cJSON_Delete(body);
        }
        if(paths.empty()) {
            SendError(response, 400, "缺少 paths");
            return;
        }
        if(paths.size() > 64) {
            SendError(response, 400, "一次最多上传 64 项");
            return;
        }
        MountInfo mount;
        std::string driverPath, error;
        if(!manager->Resolve(id, dstDir.empty() ? "/" : dstDir,
                             mount, driverPath, error)) {
            SendError(response, 400, error.c_str());
            return;
        }
        if(mount.readOnly) {
            SendError(response, 403, "目标挂载为只读");
            return;
        }
        if(!allowed(mount.id, kAclUpload)) {
            SendError(response, 403, "forbidden");
            return;
        }

        // 解析来源根目录（本地绝对路径）
        std::string srcRoot, sourceLabel;
        if(srcRootKey.empty() || srcRootKey == "@private" || srcRootKey == "@files") {
            if(m_fs == nullptr) {
                SendError(response, 503, "file service not available");
                return;
            }
            std::string rootKey, owner;
            if(!MapShareToFsRoot(user, "", rootKey, owner)) {
                SendError(response, 400, "网盘不可用");
                return;
            }
            if(!m_fs->ResolveRoot(rootKey, owner, srcRoot, error)) {
                SendError(response, 500, error.c_str());
                return;
            }
            sourceLabel = "我的网盘";
        } else if(srcRootKey.rfind("mount:", 0) == 0) {
            const int srcId = std::atoi(srcRootKey.c_str() + 6);
            MountInfo srcMount;
            if(!manager->GetMount(srcId, srcMount) || !srcMount.enabled) {
                SendError(response, 400, "来源本地文件夹不存在或已停用");
                return;
            }
            if(!manager->CanAccess(srcId, user.name, user.role, admin, false)) {
                SendError(response, 403, "forbidden");
                return;
            }
            if(srcMount.driver != "local"
               || !manager->LocalRootPath(srcId, srcRoot, error)) {
                SendError(response, 400, "来源必须是本地文件夹或我的网盘");
                return;
            }
            if(srcId == mount.id) {
                SendError(response, 400, "来源与目标是同一位置");
                return;
            }
            sourceLabel = srcMount.name;
        } else {
            SendError(response, 400, "不支持的上传来源");
            return;
        }
        // 目标是本地文件夹时，来源与目标不得互相嵌套（避免自我复制）
        if(mount.driver == "local") {
            std::string dstRoot, dstError;
            if(manager->LocalRootPath(mount.id, dstRoot, dstError)) {
                std::error_code cEc;
                const fs::path srcAbs = fs::weakly_canonical(srcRoot, cEc);
                const fs::path dstAbs = fs::weakly_canonical(dstRoot, cEc);
                if(CFsPath::IsSameOrChildPath(srcAbs, dstAbs)
                   || CFsPath::IsSameOrChildPath(dstAbs, srcAbs)) {
                    SendError(response, 400, "来源与目标互相嵌套，无法上传");
                    return;
                }
            }
        }

        // 清理一天前已结束的任务（与转存一致）
        const int64_t now = static_cast<int64_t>(std::time(nullptr));
        {
            std::lock_guard<std::mutex> lock(m_mountSaveMutex);
            for(auto it = m_mountSaveJobs.begin(); it != m_mountSaveJobs.end();) {
                if((it->second.state == "done" || it->second.state == "failed")
                   && now - it->second.updatedAt > 86400)
                    it = m_mountSaveJobs.erase(it);
                else
                    ++it;
            }
        }
        std::string dstText = mount.name;
        {
            std::string relNorm = dstDir;
            while(!relNorm.empty() && relNorm.front() == '/')
                relNorm.erase(relNorm.begin());
            if(!relNorm.empty()) {
                dstText += " / ";
                for(char c : relNorm) {
                    if(c == '/')
                        dstText += " / ";
                    else
                        dstText.push_back(c);
                }
            }
        }
        cJSON* outRoot = cJSON_CreateObject();
        cJSON* outArr = cJSON_CreateArray();
        std::vector<std::pair<std::string, fs::path>> jobs;   // jobId → 本地路径
        for(const auto& rawPath : paths) {
            std::string rel, normError;
            if(!CFsPath::NormalizeRel(rawPath, rel, normError))
                continue;
            if(rel.empty())
                continue;
            const fs::path itemAbs = fs::path(srcRoot) / rel;
            std::error_code exEc;
            if(!fs::exists(itemAbs, exEc))
                continue;
            const std::string name = CFsPath::NameOf(rel);
            if(name.empty() || name.find('/') != std::string::npos)
                continue;
            const std::string jobId = CryptoRandomHex(12);
            {
                std::lock_guard<std::mutex> lock(m_mountSaveMutex);
                MountSaveJob job;
                job.kind = "push";
                job.user = user.name;
                job.name = name;
                job.source = sourceLabel + " / " + rel;
                job.target = dstText;
                job.state = "running";
                job.createdAt = now;
                job.updatedAt = now;
                m_mountSaveJobs[jobId] = job;
            }
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "id", jobId.c_str());
            cJSON_AddStringToObject(node, "name", name.c_str());
            cJSON_AddItemToArray(outArr, node);
            jobs.emplace_back(jobId, itemAbs);
        }
        if(jobs.empty()) {
            cJSON_Delete(outRoot);
            cJSON_Delete(outArr);
            SendError(response, 400, "没有可上传的条目（路径无效或不存在）");
            return;
        }
        cJSON_AddItemToObject(outRoot, "jobs", outArr);
        SendJson(response, outRoot);
        cJSON_Delete(outRoot);

        for(const auto& kv : jobs) {
            const std::string& jobId = kv.first;
            const std::string& itemAbs = kv.second.string();
            manager->PushFromLocal(mount.id, dstDir, itemAbs,
                [this, jobId](uint64_t done, uint64_t total) {
                    std::lock_guard<std::mutex> lock(m_mountSaveMutex);
                    auto it = m_mountSaveJobs.find(jobId);
                    if(it == m_mountSaveJobs.end())
                        return;
                    it->second.doneBytes = done;
                    if(total > 0)
                        it->second.totalBytes = total;
                    it->second.updatedAt = static_cast<int64_t>(std::time(nullptr));
                },
                [this, jobId](bool ok, uint64_t bytes, const std::string& err) {
                    std::lock_guard<std::mutex> lock(m_mountSaveMutex);
                    auto it = m_mountSaveJobs.find(jobId);
                    if(it == m_mountSaveJobs.end())
                        return;
                    it->second.state = ok ? "done" : "failed";
                    it->second.doneBytes = bytes;
                    it->second.updatedAt = static_cast<int64_t>(std::time(nullptr));
                    it->second.error = ok ? "" : (err.empty() ? "上传失败" : err);
                });
        }
        return;
    }
    if(path == "/api/mounts/save/tasks" && msg.method == METHOD::GET) {
        const int64_t now = static_cast<int64_t>(std::time(nullptr));
        std::lock_guard<std::mutex> lock(m_mountSaveMutex);
        for(auto it = m_mountSaveJobs.begin(); it != m_mountSaveJobs.end();) {
            if((it->second.state == "done" || it->second.state == "failed")
               && now - it->second.updatedAt > 86400)
                it = m_mountSaveJobs.erase(it);
            else
                ++it;
        }
        std::vector<std::pair<std::string, const MountSaveJob*>> jobs;
        for(const auto& kv : m_mountSaveJobs) {
            if(kv.second.user == user.name || admin)
                jobs.emplace_back(kv.first, &kv.second);
        }
        std::sort(jobs.begin(), jobs.end(),
                  [](const std::pair<std::string, const MountSaveJob*>& a,
                     const std::pair<std::string, const MountSaveJob*>& b) {
                      return a.second->createdAt > b.second->createdAt;
                  });
        cJSON* root = cJSON_CreateObject();
        cJSON* arr = cJSON_CreateArray();
        for(const auto& item : jobs) {
            const MountSaveJob* job = item.second;
            cJSON* node = cJSON_CreateObject();
            cJSON_AddStringToObject(node, "id", item.first.c_str());
            cJSON_AddStringToObject(node, "kind", job->kind.c_str());
            cJSON_AddStringToObject(node, "name", job->name.c_str());
            cJSON_AddStringToObject(node, "source", job->source.c_str());
            cJSON_AddStringToObject(node, "target", job->target.c_str());
            cJSON_AddStringToObject(node, "path", job->relPath.c_str());
            cJSON_AddStringToObject(node, "state", job->state.c_str());
            cJSON_AddNumberToObject(node, "doneBytes",
                                    static_cast<double>(job->doneBytes));
            cJSON_AddNumberToObject(node, "totalBytes",
                                    static_cast<double>(job->totalBytes));
            cJSON_AddStringToObject(node, "error", job->error.c_str());
            cJSON_AddNumberToObject(node, "createdAt",
                                    static_cast<double>(job->createdAt));
            cJSON_AddNumberToObject(node, "updatedAt",
                                    static_cast<double>(job->updatedAt));
            cJSON_AddItemToArray(arr, node);
        }
        cJSON_AddItemToObject(root, "tasks", arr);
        SendJson(response, root);
        cJSON_Delete(root);
        return;
    }
    if(path == "/api/mounts/save" && msg.method == METHOD::GET) {
        const std::string jobId = QueryValue(query, "id");
        std::lock_guard<std::mutex> lock(m_mountSaveMutex);
        auto it = m_mountSaveJobs.find(jobId);
        if(jobId.empty() || it == m_mountSaveJobs.end()
           || (it->second.user != user.name && !admin)) {
            SendError(response, 404, "task not found");
            return;
        }
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "id", jobId.c_str());
        cJSON_AddStringToObject(root, "kind", it->second.kind.c_str());
        cJSON_AddStringToObject(root, "state", it->second.state.c_str());
        cJSON_AddStringToObject(root, "name", it->second.name.c_str());
        cJSON_AddStringToObject(root, "source", it->second.source.c_str());
        cJSON_AddStringToObject(root, "target", it->second.target.c_str());
        cJSON_AddStringToObject(root, "path", it->second.relPath.c_str());
        cJSON_AddNumberToObject(root, "doneBytes",
                                static_cast<double>(it->second.doneBytes));
        cJSON_AddNumberToObject(root, "totalBytes",
                                static_cast<double>(it->second.totalBytes));
        cJSON_AddStringToObject(root, "error", it->second.error.c_str());
        SendJson(response, root);
        cJSON_Delete(root);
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
        if(!allowed(mount.id, kAclDownload)) {
            SendError(response, 403, "forbidden");
            return;
        }
        ServeMountFile(mount, driverPath, msg, response);
        return;
    }

    if(path == "/api/mounts/zip" && msg.method == METHOD::GET) {
        const int id = std::atoi(QueryValue(query, "mount").c_str());
        const std::string rel = UrlDecode(QueryValue(query, "path"));
        MountInfo mount;
        std::string driverPath, error;
        if(!manager->Resolve(id, rel.empty() ? "/" : rel, mount, driverPath, error)) {
            SendError(response, 404, error.c_str());
            return;
        }
        if(!allowed(mount.id, kAclDownload)) {
            SendError(response, 403, "forbidden");
            return;
        }
        auto driver = manager->DriverFor(mount, error);
        if(driver == nullptr) {
            SendError(response, 502, error.c_str());
            return;
        }
        std::string archive = mount.name;
        if(driverPath != "/" && !driverPath.empty()) {
            const size_t slash = driverPath.find_last_of('/');
            archive = slash == std::string::npos ? driverPath : driverPath.substr(slash + 1);
        }
        archive += ".zip";
        for(char& c : archive) {
            if(c == '"' || c == '\\')
                c = '_';
        }
        response.async = true;
        auto zip = std::make_shared<CMountZipStream>(*m_app, response, driver,
                                                     driverPath, archive);
        zip->Start();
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
        if(!allowed(mount.id, kAclUpload)) {
            SendError(response, 403, "forbidden");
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
        if(!allowed(mount.id, kAclDelete)) {
            SendError(response, 403, "forbidden");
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
        if(!allowed(mount.id, kAclDelete)) {
            SendError(response, 403, "forbidden");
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
        const int srcId = fromMount > 0 ? fromMount : id;
        const int dstId = toMount > 0 ? toMount : id;
        if(!allowed(srcId, kAclDownload) || !allowed(dstId, kAclUpload)) {
            SendError(response, 403, "forbidden");
            return;
        }
        response.async = true;
        manager->Transfer(srcId, from, dstId, to, move,
            [responsePtr = &response, move](bool ok, const std::string& err) {
            if(ok)
                SendOk(*responsePtr, 201, move ? "moved" : "copied");
            else
                SendError(*responsePtr, 400, err.c_str());
        });
        return;
    }

    if(path == "/api/mounts/links" && msg.method == METHOD::POST) {
        if(!allowed(static_cast<int>(JsonUint(msg.content, "mount")), kAclShare)) {
            SendError(response, 403, "forbidden");
            return;
        }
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
        if(!allowed(static_cast<int>(JsonUint(msg.content, "mount")), kAclUpload)) {
            SendError(response, 403, "forbidden");
            return;
        }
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
        if(state->failed) {
            std::error_code rmEc;
            fs::remove(state->tmpPath, rmEc);
            SendError(response, 500, "upload failed");
            return;
        }
        response.async = true;
        const std::string tmpPath = state->tmpPath;
        driver->WriteFile(state->path, tmpPath, state->written,
            [responsePtr = &response, tmpPath](bool ok, const std::string& err) {
            std::error_code rmEc;
            fs::remove(tmpPath, rmEc);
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
    const size_t qpos = msg.path.find('?');
    const std::string query = qpos == std::string::npos ? "" : msg.path.substr(qpos + 1);
    const bool inlineView = QueryValue(query, "inline") == "1";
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
    driver->Stat(driverPath, [pump, rangeHeader, name, inlineView,
                              responsePtr = &response](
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
        head += "Content-Type: " + MimeType(name) + "\r\n";
        head += "Content-Length: " + std::to_string(length) + "\r\n";
        head += "Accept-Ranges: bytes\r\n";
        head += std::string("Content-Disposition: ")
                + (inlineView ? "inline" : "attachment")
                + "; filename=\"" + name + "\"\r\n";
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
    if(!manager->ResolveLink(token, password, link, error, false)) {
        SendError(response, 403, error.c_str());
        return;
    }
    MountInfo mount;
    if(!manager->GetMount(link.mountId, mount)) {
        SendError(response, 404, "挂载不存在");
        return;
    }
    // 目录分享：?path= 指向链接根之下的路径（目录列出、文件下载）
    std::string target = link.path;
    const std::string sub = UrlDecode(QueryValue(query, "path"));
    if(!sub.empty()) {
        target = NormalizeDriverPath(sub);
        if(target.empty()) {
            SendError(response, 400, "路径非法");
            return;
        }
    }
    auto within = [link](const std::string& path) {
        if(path == link.path)
            return true;
        if(link.path == "/")
            return path.rfind("/", 0) == 0;
        return path.rfind(link.path + "/", 0) == 0;
    };
    if(!within(target)) {
        SendError(response, 403, "路径越界");
        return;
    }
    std::string driverError;
    auto driver = manager->DriverFor(mount, driverError);
    if(driver == nullptr) {
        SendError(response, 502, driverError.c_str());
        return;
    }
    response.async = true;
    driver->Stat(target, [this, &response, manager, mount, driver, link, token,
                          password, target, within, msg](bool ok, const MountEntry& st,
                                                         const std::string& err) {
        if(!ok) {
            SendError(response, 404, err.c_str());
            return;
        }
        if(!st.isDir) {
            // 文件：按下载计数后走通用 Range 下载
            MountLink counted;
            std::string e2;
            if(!manager->ResolveLink(token, password, counted, e2, true)) {
                SendError(response, 403, e2.c_str());
                return;
            }
            ServeMountFile(mount, target, msg, response);
            return;
        }
        driver->List(target, [&response, mount, link, token, password, target, within](
                                 bool listed, const std::vector<MountEntry>& entries,
                                 const std::string& lerr) {
            if(!listed) {
                SendError(response, 502, lerr.c_str());
                return;
            }
            auto sorted = entries;
            std::sort(sorted.begin(), sorted.end(), [](const MountEntry& a,
                                                       const MountEntry& b) {
                if(a.isDir != b.isDir)
                    return a.isDir;
                return a.name < b.name;
            });
            const std::string rootName = link.path == "/"
                ? mount.name : fs::path(link.path).filename().string();
            std::string title = mount.name;
            if(target != link.path)
                title += " / " + target.substr(link.path == "/" ? 0 : link.path.size());
            std::string html = "<!doctype html><html><head><meta charset=\"utf-8\">"
                "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
                "<title>" + HtmlText(title) + "</title><style>"
                "body{font-family:system-ui,sans-serif;margin:24px;color:#222}"
                "table{border-collapse:collapse;width:100%;max-width:900px}"
                "td,th{padding:8px 10px;border-bottom:1px solid #ddd;text-align:left}"
                "th{color:#666;font-weight:600}a{color:#2f6fed;text-decoration:none}"
                ".muted{color:#888;font-size:13px}"
                "</style></head><body><h2>" + HtmlText(title) + "</h2>";
            if(target != link.path) {
                std::string parent = target;
                const size_t slash = parent.rfind('/');
                parent = (slash == std::string::npos || slash == 0)
                    ? "/" : parent.substr(0, slash);
                if(!within(parent))
                    parent = link.path;
                std::string href = "/s/m/" + UrlEncode(token) + "?path="
                    + UrlEncode(parent);
                if(!password.empty())
                    href += "&password=" + UrlEncode(password);
                html += "<p><a href=\"" + HtmlText(href) + "\">↑ 上一级</a></p>";
            }
            html += "<table><thead><tr><th>名称</th><th>大小</th></tr></thead><tbody>";
            for(const auto& e : sorted) {
                const std::string child = target == "/" ? "/" + e.name : target + "/" + e.name;
                std::string href = "/s/m/" + UrlEncode(token) + "?path=" + UrlEncode(child);
                if(!password.empty())
                    href += "&password=" + UrlEncode(password);
                html += "<tr><td>" + std::string(e.isDir ? "📁 " : "📄 ")
                    + "<a href=\"" + HtmlText(href) + "\">" + HtmlText(e.name) + "</a></td>"
                    "<td class=\"muted\">" + (e.isDir ? "—" : SizeText(e.size)) + "</td></tr>";
            }
            html += "</tbody></table><p class=\"muted\">由 Linas 共享</p></body></html>";
            std::string head = "Content-Type: text/html; charset=utf-8\r\n";
            head += "Content-Length: " + std::to_string(html.size()) + "\r\n";
            head += SecurityHeaders();
            response.WriteHead(200, "OK", head);
            response.End(html);
        });
    });
}

} // namespace linas

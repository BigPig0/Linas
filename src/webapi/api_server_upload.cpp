/**
 * 分块上传（P3.1）：/api/files/upload/init、PATCH /api/files/upload/{id}、
 * POST /api/files/upload/{id}/complete、DELETE /api/files/upload/{id}。
 *
 * 会话落盘在 `<根>/.linas-uploads/<uploadId>/`：
 *   meta   键值（root/owner/path/size/chunk/offset/hash/expires）
 *   data   顺序追加的分块
 * 偏移严格匹配（断点续传）；完成时校验 SHA-256 后经 CFileService::CommitFile 原子落位。
 */
#include "api_server.h"
#include "api_server_util.h"

#include <cstdlib>
#include <cctype>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

#include "auth_manager.h"
#include "application.h"
#include "config.h"
#include "crypto/sha256.h"
#include "sync_service.h"
#include "fs_blocks.h"
#include "fs_path.h"
#include "fs_policy.h"
#include "fs_service.h"
#include "http/http_common.h"
#include "log.h"
#include "random.h"
#include "share.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

constexpr uint64_t kDefaultChunk = 4ull * 1024 * 1024;
constexpr uint64_t kMinChunk = 256ull * 1024;
constexpr uint64_t kMaxChunk = 64ull * 1024 * 1024;
constexpr int64_t  kSessionTtl = 24 * 3600;      // 24 小时

struct UploadSession {
    std::string rootKey;
    std::string owner;
    std::string relPath;
    std::string hash;
    uint64_t    size = 0;             // data 流长度（delta 模式 = 缺失块总长）
    uint64_t    chunkSize = kDefaultChunk;
    uint64_t    offset = 0;
    int64_t     baseVersion = 0;      // 客户端上次同步到的版本（0 = 期望新建）
    int64_t     expiresAt = 0;
    std::string dir;
    // ---- delta 模式（S3 块级增量；仅 targetBlocks 非空时生效）----
    uint64_t    tsize = 0;            // 目标文件大小
    int         blockSize = 0;        // 目标块尺寸
    std::vector<FsBlock> targetBlocks;
};

int64_t Now() {
    return static_cast<int64_t>(std::time(nullptr));
}

bool IsValidUploadId(const std::string& id) {
    if(id.size() < 16 || id.size() > 64)
        return false;
    for(char c : id) {
        const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')
                        || (c >= 'A' && c <= 'F');
        if(!ok)
            return false;
    }
    return true;
}

/** meta 单行值编码：保留可打印字符，转义 '%'、换行与不可见字符。 */
std::string EncodeField(const std::string& value) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size());
    for(unsigned char c : value) {
        if(c >= 0x20 && c != '%' && c != 0x7f) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

int HexValue(char c) {
    if(c >= '0' && c <= '9')
        return c - '0';
    if(c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if(c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

std::string DecodeField(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for(size_t i = 0; i < value.size(); ++i) {
        if(value[i] == '%' && i + 2 < value.size()) {
            const int hi = HexValue(value[i + 1]);
            const int lo = HexValue(value[i + 2]);
            if(hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(value[i]);
    }
    return out;
}

fs::path MetaPath(const std::string& dir) {
    return fs::path(dir) / "meta";
}

fs::path DataPath(const std::string& dir) {
    return fs::path(dir) / "data";
}

bool WriteMeta(const UploadSession& session) {
    const fs::path meta = MetaPath(session.dir);
    const fs::path temp = meta.string() + ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if(!out)
            return false;
        out << "root=" << EncodeField(session.rootKey) << "\n"
            << "owner=" << EncodeField(session.owner) << "\n"
            << "path=" << EncodeField(session.relPath) << "\n"
            << "size=" << session.size << "\n"
            << "chunk=" << session.chunkSize << "\n"
            << "offset=" << session.offset << "\n"
            << "hash=" << EncodeField(session.hash) << "\n"
            << "base=" << session.baseVersion << "\n"
            << "expires=" << session.expiresAt << "\n";
        if(!session.targetBlocks.empty()) {
            out << "tsize=" << session.tsize << "\n"
                << "bs=" << session.blockSize << "\n"
                << "blocks=";
            for(size_t i = 0; i < session.targetBlocks.size(); ++i) {
                if(i > 0)
                    out << ',';
                out << session.targetBlocks[i].idx << ':'
                    << session.targetBlocks[i].hash;
            }
            out << "\n";
        }
        if(!out)
            return false;
    }
    std::error_code ec;
    fs::rename(temp, meta, ec);
    if(ec) {
        fs::remove(temp, ec);
        return false;
    }
    return true;
}

bool ReadMeta(const std::string& dir, UploadSession& out) {
    std::ifstream in(MetaPath(dir), std::ios::binary);
    if(!in)
        return false;
    out = UploadSession();
    out.dir = dir;
    std::string line;
    while(std::getline(in, line)) {
        if(!line.empty() && line.back() == '\r')
            line.pop_back();
        const size_t eq = line.find('=');
        if(eq == std::string::npos)
            continue;
        const std::string key = line.substr(0, eq);
        const std::string value = line.substr(eq + 1);
        if(key == "root")
            out.rootKey = DecodeField(value);
        else if(key == "owner")
            out.owner = DecodeField(value);
        else if(key == "path")
            out.relPath = DecodeField(value);
        else if(key == "hash")
            out.hash = DecodeField(value);
        else if(key == "size")
            out.size = std::strtoull(value.c_str(), nullptr, 10);
        else if(key == "chunk")
            out.chunkSize = std::strtoull(value.c_str(), nullptr, 10);
        else if(key == "offset")
            out.offset = std::strtoull(value.c_str(), nullptr, 10);
        else if(key == "base")
            out.baseVersion = static_cast<int64_t>(std::strtoll(value.c_str(), nullptr, 10));
        else if(key == "expires")
            out.expiresAt = static_cast<int64_t>(std::strtoll(value.c_str(), nullptr, 10));
        else if(key == "tsize")
            out.tsize = std::strtoull(value.c_str(), nullptr, 10);
        else if(key == "bs")
            out.blockSize = std::atoi(value.c_str());
        else if(key == "blocks") {
            // 逗号分隔 idx:hash（按 idx 升序）
            size_t pos = 0;
            while(pos <= value.size()) {
                const size_t comma = value.find(',', pos);
                const std::string item = comma == std::string::npos
                                             ? value.substr(pos)
                                             : value.substr(pos, comma - pos);
                if(!item.empty()) {
                    const size_t colon = item.find(':');
                    if(colon != std::string::npos) {
                        FsBlock block;
                        block.idx = std::atoi(item.substr(0, colon).c_str());
                        block.hash = item.substr(colon + 1);
                        block.size = -1;     // complete 时按 tsize/bs 推算
                        out.targetBlocks.push_back(std::move(block));
                    }
                }
                if(comma == std::string::npos)
                    break;
                pos = comma + 1;
            }
        }
    }
    return !out.rootKey.empty() && !out.relPath.empty()
           && (out.targetBlocks.empty() || out.blockSize > 0);
}

/** 清理某根下已过期会话（尽力而为）。 */
void SweepExpired(const std::string& rootAbs) {
    std::error_code ec;
    const fs::path dir = fs::path(rootAbs) / ".linas-uploads";
    if(!fs::is_directory(dir, ec))
        return;
    const int64_t now = Now();
    for(const auto& entry : fs::directory_iterator(dir, ec)) {
        if(ec)
            break;
        std::error_code itemEc;
        if(!entry.is_directory(itemEc))
            continue;
        UploadSession session;
        if(!ReadMeta(entry.path().string(), session))
            continue;
        if(session.expiresAt > 0 && session.expiresAt < now)
            fs::remove_all(entry.path(), itemEc);
    }
}

/** 候选根（当前用户可见范围）：本人 @private、配置中的共享。 */
std::vector<std::pair<std::string, std::string>> CandidateRoots() {
    std::vector<std::pair<std::string, std::string>> roots;
    if(const User* user = CWebFsPolicy::CurrentUser()) {
        if(!user->name.empty())
            roots.emplace_back("@private", user->name);
    }
    for(const auto& share : ListShares())
        roots.emplace_back("share:" + share.name, "");
    return roots;
}

/** 按 uploadId 在可见根中定位会话（写入 meta 的根键必须与目录一致）。 */
bool FindSession(CFileService* fs, const std::string& id, UploadSession& out) {
    if(fs == nullptr || !IsValidUploadId(id))
        return false;
    for(const auto& root : CandidateRoots()) {
        std::string rootAbs;
        std::string error;
        if(!fs->ResolveRoot(root.first, root.second, rootAbs, error))
            continue;
        const std::string dir =
            (fs::path(rootAbs) / ".linas-uploads" / id).string();
        UploadSession session;
        if(!ReadMeta(dir, session))
            continue;
        if(session.rootKey != root.first || session.owner != root.second)
            continue;                    // meta 与目录不一致：拒绝
        out = session;
        return true;
    }
    return false;
}

bool SessionWritable(CFileService* fs, const UploadSession& session, std::string& error) {
    fs::path abs;
    return fs->ResolvePath(session.rootKey, session.owner, session.relPath, abs, error, true);
}

std::string TrimHash(std::string hash) {
    while(!hash.empty() && (hash.back() == '\r' || hash.back() == '\n'
                            || hash.back() == ' '))
        hash.pop_back();
    for(char& c : hash)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return hash;
}

/** 解析 `/api/files/upload/<id>[/complete]`。 */
bool ParseUploadPath(const std::string& path, std::string& id, std::string& action) {
    const std::string prefix = "/api/files/upload/";
    if(path.rfind(prefix, 0) != 0)
        return false;
    std::string rest = path.substr(prefix.size());
    if(rest.empty())
        return false;
    const size_t slash = rest.find('/');
    if(slash == std::string::npos) {
        id = rest;
        action.clear();
    } else {
        id = rest.substr(0, slash);
        action = rest.substr(slash + 1);
    }
    return IsValidUploadId(id);
}

} // namespace

bool CApiServer::HandleChunkUploadHeaders(uvNetPlus::Http::CHttpMsg& msg,
                                          uvNetPlus::Http::CHttpResponse& response) {
    std::string path = msg.path;
    std::string query;
    const size_t qpos = path.find('?');
    if(qpos != std::string::npos) {
        query = path.substr(qpos + 1);
        path = path.substr(0, qpos);
    }
    std::string uploadId;
    std::string action;
    if(!ParseUploadPath(path, uploadId, action) || !action.empty())
        return true;                     // 不是分块上传请求

    User user;
    if(m_authRequired && !AuthorizeUserOrDevice(msg, query, user)) {
        SendError(response, 401, "unauthorized");
        return false;
    }
    if(user.scope == "read" || user.scope == "ai") {
        SendError(response, 403, "forbidden");
        return false;
    }
    CFsUserScope fsScope(user);          // 请求头阶段也要给文件服务提供用户上下文
    UploadSession session;
    std::string error;
    if(!FindSession(m_fs, uploadId, session)) {
        SendError(response, 404, "upload session not found");
        return false;
    }
    if(session.expiresAt > 0 && session.expiresAt < Now()) {
        std::error_code ec;
        fs::remove_all(session.dir, ec);
        SendError(response, 410, "upload session expired");
        return false;
    }
    if(!SessionWritable(m_fs, session, error)) {
        SendError(response, 403, error.c_str());
        return false;
    }

    const uint64_t offset =
        std::strtoull(UrlDecode(QueryValue(query, "offset")).c_str(), nullptr, 10);
    if(offset != session.offset) {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", false);
        cJSON_AddStringToObject(root, "error", "offset mismatch");
        cJSON_AddNumberToObject(root, "offset", static_cast<double>(session.offset));
        SendJson(response, root, 409);
        cJSON_Delete(root);
        return false;
    }

    const uint64_t known = (msg.contentLen == uvNetPlus::Http::kContentLenUnknown)
                               ? 0
                               : msg.contentLen;
    if(known > 0) {
        if(known > session.chunkSize) {
            SendError(response, 413, "chunk too large");
            return false;
        }
        if(known > session.size - session.offset) {
            SendError(response, 413, "chunk exceeds declared size");
            return false;
        }
    }

    std::error_code ec;
    auto state = std::make_shared<UploadState>();
    state->kind = UploadState::Kind::Chunk;
    state->uploadId = uploadId;
    state->sessionDir = session.dir;
    state->chunkStart = session.offset;
    state->out = std::make_shared<std::ofstream>(
        DataPath(session.dir), std::ios::binary | std::ios::app);
    if(!*state->out) {
        SendError(response, 500, "cannot write upload data");
        return false;
    }
    const uint64_t limit = session.chunkSize;
    const void* key = &msg;
    m_uploads[key] = state;
    response.OnClose = [this, key, state](uvNetPlus::Http::CHttpResponse&) {
        if(state->out)
            state->out->close();
        auto it = m_uploads.find(key);
        if(it != m_uploads.end() && it->second == state)
            m_uploads.erase(it);
        std::error_code ec;
        fs::resize_file(DataPath(state->sessionDir), state->chunkStart, ec);
    };
    msg.bodySink = [state, limit](const char* data, size_t len) -> bool {
        if(state->written + len > limit) {
            state->failed = true;
            return false;
        }
        state->out->write(data, static_cast<std::streamsize>(len));
        if(!state->out->good()) {
            state->failed = true;
            return false;
        }
        state->written += len;
        return true;
    };
    return true;                         // 接管请求体（false = 已应答并丢弃请求体）
}

void CApiServer::HandleChunkUploadComplete(const UploadState& state,
                                           uvNetPlus::Http::CHttpResponse& response) {
    UploadSession session;
    std::error_code ec;
    const fs::path data = DataPath(state.sessionDir);
    if(state.failed) {
        fs::resize_file(data, state.chunkStart, ec);
        SendError(response, 500, "write failed");
        return;
    }
    if(!ReadMeta(state.sessionDir, session)) {
        SendError(response, 410, "upload session expired");
        return;
    }
    const uint64_t newOffset = state.chunkStart + state.written;
    if(newOffset > session.size) {
        fs::resize_file(data, state.chunkStart, ec);
        SendError(response, 413, "chunk exceeds declared size");
        return;
    }
    session.offset = newOffset;
    if(!WriteMeta(session)) {
        SendError(response, 500, "cannot update upload session");
        return;
    }
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddNumberToObject(root, "offset", static_cast<double>(newOffset));
    cJSON_AddNumberToObject(root, "size", static_cast<double>(session.size));
    SendJson(response, root, 200);
    cJSON_Delete(root);
}

void CApiServer::HandleUploadSession(uvNetPlus::Http::CHttpMsg& msg,
                                     const std::string& path, const std::string& query,
                                     uvNetPlus::Http::CHttpResponse& response) {
    using uvNetPlus::Http::METHOD;
    User user;
    SyncDevice device;
    if(m_authRequired && !AuthorizeUserOrDevice(msg, query, user, &device)) {
        SendError(response, 401, "unauthorized");
        return;
    }
    if(user.scope == "read" || user.scope == "ai") {
        SendError(response, 403, "forbidden");
        return;
    }
    if(m_fs == nullptr) {
        SendError(response, 503, "file service unavailable");
        return;
    }

    if(msg.method == METHOD::POST && path == "/api/files/upload/init") {
        std::string shareName = UrlDecode(QueryValue(query, "share"));
        std::string relPath = UrlDecode(QueryValue(query, "path"));
        uint64_t size = 0;
        uint64_t chunkSize = kDefaultChunk;
        std::string hash;
        int64_t baseVersion = 0;
        std::vector<FsBlock> targetBlocks;   // delta 请求：目标块清单
        int targetBlockSize = 0;
        cJSON* body = cJSON_Parse(msg.content.c_str());
        if(body != nullptr) {
            const std::string s = JsonString(msg.content, "share");
            const std::string p = JsonString(msg.content, "path");
            // 请求体字段可选：缺省时保留查询参数（避免空串覆盖查询里的 share）
            if(!s.empty())
                shareName = s;
            if(!p.empty())
                relPath = p;
            const cJSON* item = cJSON_GetObjectItem(body, "size");
            if(cJSON_IsNumber(item))
                size = static_cast<uint64_t>(item->valuedouble);
            item = cJSON_GetObjectItem(body, "chunkSize");
            if(cJSON_IsNumber(item) && item->valuedouble > 0)
                chunkSize = static_cast<uint64_t>(item->valuedouble);
            item = cJSON_GetObjectItem(body, "hash");
            if(cJSON_IsString(item))
                hash = item->valuestring;
            item = cJSON_GetObjectItem(body, "baseVersion");
            if(cJSON_IsNumber(item) && item->valuedouble > 0)
                baseVersion = static_cast<int64_t>(item->valuedouble);
            // S3 增量：可选 blockSize + 目标块清单（块不完整/非法 → 忽略走整文件）
            item = cJSON_GetObjectItem(body, "blockSize");
            if(cJSON_IsNumber(item) && item->valuedouble > 0)
                targetBlockSize = static_cast<int>(item->valuedouble);
            item = cJSON_GetObjectItem(body, "blocks");
            if(cJSON_IsArray(item)) {
                int prevIdx = -1;
                bool bad = false;
                for(const cJSON* it = item->child; it != nullptr; it = it->next) {
                    const cJSON* idxItem = cJSON_GetObjectItem(it, "idx");
                    const cJSON* hashItem = cJSON_GetObjectItem(it, "hash");
                    if(!cJSON_IsNumber(idxItem) || !cJSON_IsString(hashItem)
                       || hashItem->valuestring == nullptr
                       || std::strlen(hashItem->valuestring) != 64) {
                        bad = true;
                        break;
                    }
                    const int idx = static_cast<int>(idxItem->valuedouble);
                    if(idx <= prevIdx || idx >= kMaxBlocks) {   // 须严格递增
                        bad = true;
                        break;
                    }
                    prevIdx = idx;
                    FsBlock block;
                    block.idx = idx;
                    block.hash = hashItem->valuestring;
                    block.size = -1;
                    targetBlocks.push_back(std::move(block));
                }
                if(bad)
                    targetBlocks.clear();
            }
            cJSON_Delete(body);
        }
        if(baseVersion <= 0)
            baseVersion = static_cast<int64_t>(
                std::strtoll(UrlDecode(QueryValue(query, "baseVersion")).c_str(), nullptr,
                             10));
        if(!(targetBlockSize >= 128 * 1024 && targetBlockSize <= 16 * 1024 * 1024
             && (targetBlockSize & (targetBlockSize - 1)) == 0
             && !targetBlocks.empty()
             && static_cast<int64_t>(targetBlocks.size())
                    == (static_cast<int64_t>(size) + targetBlockSize - 1)
                           / targetBlockSize))
            targetBlocks.clear();
        if(relPath.empty() || relPath.back() == '/') {
            SendError(response, 400, "path must be a file");
            return;
        }
        if(chunkSize < kMinChunk)
            chunkSize = kMinChunk;
        if(chunkSize > kMaxChunk)
            chunkSize = kMaxChunk;

        ShareDef share;
        std::string fsPath;
        if(!ResolveSharePath(user, shareName, relPath, true, share, fsPath, response))
            return;
        std::string rootKey;
        std::string owner;
        if(!MapShareToFsRoot(user, shareName, rootKey, owner)) {
            SendError(response, 403, "read-only share");
            return;
        }
        if(!SyncWriteGate(device, rootKey, relPath, response))
            return;
        std::string error;
        std::string rootAbs;
        if(!m_fs->ResolveRoot(rootKey, owner, rootAbs, error)) {
            SendError(response, 404, error.c_str());
            return;
        }
        // 配额预检（按声明大小）
        if(auto* auth = dynamic_cast<CAuthManager*>(m_app->FindModule("auth"))) {
            std::string quotaError;
            if(!auth->CheckUserQuota(user.name, size, quotaError)) {
                SendError(response, 507, quotaError.c_str());
                return;
            }
        }

        SweepExpired(rootAbs);
        const std::string uploadId = CryptoRandomHex(16);
        const fs::path dir = fs::path(rootAbs) / ".linas-uploads" / uploadId;
        std::error_code ec;
        fs::create_directories(dir, ec);
        if(ec) {
            SendError(response, 500, "cannot create upload session");
            return;
        }
        UploadSession session;
        session.rootKey = rootKey;
        session.owner = owner;
        session.relPath = relPath;
        session.hash = TrimHash(hash);
        session.size = size;
        session.chunkSize = chunkSize;
        session.offset = 0;
        session.baseVersion = baseVersion;
        session.expiresAt = Now() + kSessionTtl;
        session.dir = dir.string();

        // ---- S3 增量：按 basis（当前版本）块清单计算缺失块 ----
        std::vector<FsBlock> needed;
        if(!targetBlocks.empty()) {
            FsEntry basis;
            std::string statError;
            if(!m_fs->Stat(rootKey, owner, relPath, basis, statError)) {
                // 新建（目标不存在）：无 basis → 整文件路径
                targetBlocks.clear();
            } else if(basis.version != baseVersion) {
                // 版本不匹配：fail fast，同 complete 的冲突语义
                targetBlocks.clear();
                cJSON* conflict = cJSON_CreateObject();
                cJSON_AddBoolToObject(conflict, "ok", false);
                cJSON_AddStringToObject(conflict, "error", "version conflict");
                cJSON_AddNumberToObject(conflict, "version",
                                        static_cast<double>(basis.version));
                cJSON_AddNumberToObject(conflict, "size",
                                        static_cast<double>(basis.size));
                cJSON_AddNumberToObject(conflict, "mtime",
                                        static_cast<double>(basis.mtime));
                cJSON_AddStringToObject(conflict, "hash",
                                        basis.contentHash.c_str());
                SendJson(response, conflict, 409);
                cJSON_Delete(conflict);
                fs::remove_all(dir, ec);
                return;
            } else if(basis.kind == static_cast<int>(FsKind::File)
                      && basis.size > 0) {
                int bs = 0;
                std::vector<FsBlock> basisBlocks;
                m_fs->LoadBlocks(basis.id, bs, basisBlocks, error);
                if(bs == 0) {
                    // basis 尚无块索引：懒回填
                    fs::path basisPath;
                    if(m_fs->ResolvePath(rootKey, owner, relPath, basisPath, error,
                                         false)) {
                        bs = BlockSizeFor(basis.size, 0);
                        std::string wholeHash;
                        if(ComputeBlocks(basisPath, bs, basisBlocks, wholeHash, error))
                            m_fs->StoreBlocks(basis.id, basis.contentHash, bs,
                                              basisBlocks, error);
                        else
                            basisBlocks.clear();
                    }
                }
                if(bs > 0 && !basisBlocks.empty()) {
                    std::set<std::pair<std::string, int>> have;
                    for(const auto& b : basisBlocks)
                        have.emplace(b.hash, b.size);
                    uint64_t dsize = 0;
                    for(size_t i = 0; i < targetBlocks.size(); ++i) {
                        const int64_t off =
                            static_cast<int64_t>(i) * targetBlockSize;
                        const int64_t remain =
                            static_cast<int64_t>(size) - off;
                        const int s =
                            remain <= 0
                                ? 0
                                : static_cast<int>(
                                    std::min<int64_t>(remain, targetBlockSize));
                        if(have.count({targetBlocks[i].hash, s}) > 0)
                            continue;        // basis 已有该块，无需上传
                        FsBlock item = targetBlocks[i];
                        item.size = s;
                        item.offset = off;
                        needed.push_back(std::move(item));
                        dsize += static_cast<uint64_t>(s);
                    }
                    if(!needed.empty()) {
                        session.tsize = size;
                        session.blockSize = targetBlockSize;
                        session.targetBlocks = targetBlocks;
                        session.size = dsize;   // data 流 = 缺失块拼接
                    } else {
                        // 全部命中 basis：内容相同，无需传块，仅组装
                        session.tsize = size;
                        session.blockSize = targetBlockSize;
                        session.targetBlocks = targetBlocks;
                        session.size = 0;
                    }
                } else {
                    targetBlocks.clear();
                }
            } else {
                targetBlocks.clear();
            }
        }
        {
            std::ofstream data(DataPath(session.dir),
                               std::ios::binary | std::ios::trunc);
            if(!data) {
                fs::remove_all(dir, ec);
                SendError(response, 500, "cannot create upload data");
                return;
            }
        }
        if(!WriteMeta(session)) {
            fs::remove_all(dir, ec);
            SendError(response, 500, "cannot write upload meta");
            return;
        }
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddStringToObject(root, "uploadId", uploadId.c_str());
        cJSON_AddNumberToObject(root, "chunkSize", static_cast<double>(chunkSize));
        cJSON_AddNumberToObject(root, "offset", 0);
        cJSON_AddNumberToObject(root, "expiresAt",
                                static_cast<double>(session.expiresAt));
        if(!session.targetBlocks.empty()) {
            // delta：只上传缺失块（客户端按 idx 顺序拼接）
            cJSON_AddNumberToObject(root, "targetSize",
                                    static_cast<double>(session.tsize));
            cJSON_AddNumberToObject(root, "blockSize",
                                    static_cast<double>(session.blockSize));
            cJSON* list = cJSON_CreateArray();
            for(const auto& n : needed) {
                cJSON* node = cJSON_CreateObject();
                cJSON_AddNumberToObject(node, "idx", n.idx);
                cJSON_AddNumberToObject(node, "offset",
                                        static_cast<double>(n.offset));
                cJSON_AddNumberToObject(node, "size", n.size);
                cJSON_AddItemToArray(list, node);
            }
            cJSON_AddItemToObject(root, "needed", list);
        }
        SendJson(response, root, 200);
        cJSON_Delete(root);
        return;
    }

    std::string uploadId;
    std::string action;
    if(!ParseUploadPath(path, uploadId, action)) {
        SendError(response, 404, "not found");
        return;
    }
    UploadSession session;
    if(!FindSession(m_fs, uploadId, session)) {
        SendError(response, 404, "upload session not found");
        return;
    }
    if(session.expiresAt > 0 && session.expiresAt < Now()) {
        std::error_code ec;
        fs::remove_all(session.dir, ec);
        SendError(response, 410, "upload session expired");
        return;
    }
    std::string error;
    if(!SessionWritable(m_fs, session, error)) {
        SendError(response, 403, error.c_str());
        return;
    }

    if(msg.method == METHOD::DEL && action.empty()) {
        std::error_code ec;
        fs::remove_all(session.dir, ec);
        SendOk(response, 200, "cancelled");
        return;
    }

    if(msg.method == METHOD::POST && action == "complete") {
        if(session.offset != session.size) {
            cJSON* root = cJSON_CreateObject();
            cJSON_AddBoolToObject(root, "ok", false);
            cJSON_AddStringToObject(root, "error", "upload incomplete");
            cJSON_AddNumberToObject(root, "offset",
                                    static_cast<double>(session.offset));
            cJSON_AddNumberToObject(root, "size", static_cast<double>(session.size));
            SendJson(response, root, 409);
            cJSON_Delete(root);
            return;
        }
        // 版本冲突检测（同步/多端写入）：baseVersion=0 表示期望新建；
        // 目标已存在或版本不匹配时返回 409，由客户端生成冲突副本后重试。
        if(!SyncWriteGate(device, session.rootKey, session.relPath, response))
            return;
        FsEntry current;
        std::string statError;
        const bool exists = m_fs->Stat(session.rootKey, session.owner, session.relPath,
                                       current, statError);
        if(exists && current.kind == static_cast<int>(FsKind::Dir)) {
            cJSON* conflict = cJSON_CreateObject();
            cJSON_AddBoolToObject(conflict, "ok", false);
            cJSON_AddStringToObject(conflict, "error", "target is a directory");
            SendJson(response, conflict, 409);
            cJSON_Delete(conflict);
            return;
        }
        if(session.baseVersion > 0 ? (!exists || current.version != session.baseVersion)
                                   : exists) {
            cJSON* conflict = cJSON_CreateObject();
            cJSON_AddBoolToObject(conflict, "ok", false);
            cJSON_AddStringToObject(conflict, "error", "version conflict");
            cJSON_AddNumberToObject(conflict, "version",
                                    static_cast<double>(exists ? current.version : 0));
            cJSON_AddNumberToObject(conflict, "size",
                                    static_cast<double>(exists ? current.size : 0));
            cJSON_AddNumberToObject(conflict, "mtime",
                                    static_cast<double>(exists ? current.mtime : 0));
            cJSON_AddStringToObject(conflict, "hash",
                                    exists ? current.contentHash.c_str() : "");
            cJSON_AddBoolToObject(conflict, "isDir", false);
            SendJson(response, conflict, 409);
            cJSON_Delete(conflict);
            return;
        }
        const fs::path data = DataPath(session.dir);
        std::error_code ec;
        if(!fs::is_regular_file(data, ec)) {
            SendError(response, 410, "upload data missing");
            return;
        }

        FsEntry entry;
        std::string actual;
        if(!session.targetBlocks.empty()) {
            // ---- S3 增量组装：basis 命中块拷贝 + 缺失块来自上传流 ----
            std::vector<FsBlock> targets;
            for(size_t i = 0; i < session.targetBlocks.size(); ++i) {
                FsBlock t = session.targetBlocks[i];
                t.offset = static_cast<int64_t>(i) * session.blockSize;
                const int64_t remain =
                    static_cast<int64_t>(session.tsize) - t.offset;
                t.size = remain <= 0
                             ? 0
                             : static_cast<int>(
                                 std::min<int64_t>(remain, session.blockSize));
                targets.push_back(std::move(t));
            }
            FsEntry basis;
            std::string statError;
            if(!m_fs->Stat(session.rootKey, session.owner, session.relPath, basis,
                           statError)
               || basis.version != session.baseVersion) {
                SendError(response, 409, "basis changed, retry with full upload");
                return;
            }
            int bs = 0;
            std::vector<FsBlock> basisBlocks;
            if(!m_fs->LoadBlocks(basis.id, bs, basisBlocks, error)
               || basisBlocks.empty()) {
                SendError(response, 500, "basis blocks unavailable");
                return;
            }
            fs::path basisPath;
            if(!m_fs->ResolvePath(session.rootKey, session.owner, session.relPath,
                                  basisPath, error, false)) {
                SendError(response, 500, error.c_str());
                return;
            }
            const fs::path assembled = fs::path(session.dir) / "assembled";
            if(!AssembleDelta(basisPath, basisBlocks, targets, data, assembled,
                              session.hash, error)) {
                // 哈希不匹配/流不完整 → 客户端应取消会话改整传
                SendError(response, 409,
                          error.empty() ? "delta assemble failed" : error.c_str());
                return;
            }
            actual = session.hash;
            if(!m_fs->CommitFile(session.rootKey, session.owner, session.relPath,
                                 assembled.string(), session.hash, &entry, error)) {
                SendError(response, 500, error.c_str());
                return;
            }
        } else {
            actual = crypto::SHA256::FileHex(data.string().c_str());
            if(!session.hash.empty() && TrimHash(session.hash) != actual) {
                cJSON* root = cJSON_CreateObject();
                cJSON_AddBoolToObject(root, "ok", false);
                cJSON_AddStringToObject(root, "error", "hash mismatch");
                cJSON_AddStringToObject(root, "hash", actual.c_str());
                SendJson(response, root, 400);
                cJSON_Delete(root);
                return;
            }
            if(!m_fs->CommitFile(session.rootKey, session.owner, session.relPath,
                                 data.string(), actual, &entry, error)) {
                SendError(response, 500, error.c_str());
                return;
            }
        }
        fs::remove_all(session.dir, ec);
        cJSON* root = cJSON_CreateObject();
        cJSON_AddBoolToObject(root, "ok", true);
        cJSON_AddNumberToObject(root, "size",
                                static_cast<double>(entry.size));
        cJSON_AddStringToObject(root, "hash", actual.c_str());
        cJSON_AddNumberToObject(root, "version",
                                static_cast<double>(entry.version));
        SendJson(response, root, 201);
        cJSON_Delete(root);
        return;
    }

    SendError(response, 405, "method not allowed");
}

} // namespace linas

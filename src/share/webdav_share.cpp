#include "webdav_share.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>

#include "config.h"
#include "log.h"
#include "sha1.h"
#include "share_manager.h"
#include "share_path.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

int64_t ToEpoch(fs::file_time_type t) {
    auto sys = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        t - fs::file_time_type::clock::now() + std::chrono::system_clock::now());
    return static_cast<int64_t>(std::chrono::system_clock::to_time_t(sys));
}

std::string ContentTypeOf(const std::string& path) {
    size_t dot = path.find_last_of('.');
    if(dot == std::string::npos)
        return "application/octet-stream";
    std::string ext = path.substr(dot + 1);
    for(char& c : ext)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if(ext == "txt" || ext == "log") return "text/plain; charset=utf-8";
    if(ext == "html" || ext == "htm") return "text/html; charset=utf-8";
    if(ext == "json") return "application/json";
    if(ext == "xml") return "application/xml";
    if(ext == "jpg" || ext == "jpeg") return "image/jpeg";
    if(ext == "png") return "image/png";
    if(ext == "gif") return "image/gif";
    if(ext == "pdf") return "application/pdf";
    return "application/octet-stream";
}

/**
 * 上传完成后把绝对路径追加到媒体索引队列（linas-web 每 2s 消费）。
 * 带上归属用户名（"路径\t用户"）：linas-web 据此把文件归档到该用户的私有相册。
 */
void QueueForIndex(const std::string& fsPath, const std::string& owner = std::string()) {
    const std::string queue = CConfig::Get("Media", "uploadQueue", "./data/media-queue.txt");
    std::error_code ec;
    const fs::path path(queue);
    if(path.has_parent_path())
        fs::create_directories(path.parent_path(), ec);
    std::ofstream out(queue, std::ios::binary | std::ios::app);
    if(!out.is_open()) {
        LINAS_WARN("上传队列不可写: %s", queue.c_str());
        return;
    }
    out << fsPath;
    if(!owner.empty())
        out << "\t" << owner;
    out << "\n";
}

/** 上传用的临时文件：点文件，扫描器会跳过（.linas-part-*） */
fs::path PartPathOf(const fs::path& target) {
    static std::atomic<uint64_t> counter{0};
    std::error_code ec;
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    return target.parent_path()
           / (".linas-part-" + std::to_string(now) + "-"
              + std::to_string(counter.fetch_add(1)) + "-" + target.filename().string());
}

/** 与目标内容相同则跳过写入（手机端重试上传的幂等处理） */
bool SameAsExisting(const fs::path& target, const fs::path& temp) {
    std::error_code ec;
    if(!fs::is_regular_file(target, ec))
        return false;
    if(fs::file_size(target, ec) != fs::file_size(temp, ec) || ec)
        return false;
    crypto::SHA1 sha;
    uint8_t a[20] = {0}, b[20] = {0};
    if(sha.File(target.string().c_str(), a) == nullptr)
        return false;
    if(sha.File(temp.string().c_str(), b) == nullptr)
        return false;
    return std::memcmp(a, b, sizeof(a)) == 0;
}

/** 由共享与共享内相对路径得到文件系统路径。 */
fs::path FsOf(const ShareDef& share, const std::string& rest) {
    return ToFsPath(share.path, rest.empty() ? "/" : ("/" + rest));
}

} // namespace

CWebDavShare::CWebDavShare(CShareManager& manager) : m_manager(manager) {}

void CWebDavShare::Fill(const fs::path& fp, const std::string& vpath,
                        uvNetPlus::WebDav::CDavResource& out) {
    std::error_code ec;
    out.exists = true;
    out.href = vpath.empty() ? "/" : vpath;
    out.displayName = fp.filename().string();
    if(out.displayName.empty())
        out.displayName = vpath;
    out.isCollection = fs::is_directory(fp, ec);
    out.lastModified = ToEpoch(fs::last_write_time(fp, ec));
    if(!out.isCollection) {
        out.contentLength = fs::file_size(fp, ec);
        out.contentType = ContentTypeOf(vpath);
    }
}

bool CWebDavShare::Stat(const std::string& path, uvNetPlus::WebDav::CDavResource& out) {
    const ShareDef* share = nullptr;
    std::string rest;
    if(!m_manager.Resolve(m_user, path, share, rest, "webdav"))
        return false;

    if(share == nullptr) { // 共享列表根
        out.exists = true;
        out.href = "/";
        out.displayName = "/";
        out.isCollection = true;
        out.lastModified = static_cast<int64_t>(std::time(nullptr));
        return true;
    }

    fs::path fp = FsOf(*share, rest);
    std::error_code ec;
    if(!fs::exists(fp, ec))
        return false;
    Fill(fp, NormalizeVPath("/", path), out);
    return true;
}

bool CWebDavShare::List(const std::string& path, std::vector<uvNetPlus::WebDav::CDavResource>& out) {
    const ShareDef* share = nullptr;
    std::string rest;
    if(!m_manager.Resolve(m_user, path, share, rest, "webdav"))
        return false;

    if(share == nullptr) {
        for(const ShareDef* s : m_manager.SharesFor(m_user, "webdav")) {
            uvNetPlus::WebDav::CDavResource resource;
            resource.exists = true;
            resource.href = "/" + s->name;
            resource.displayName = s->name;
            resource.isCollection = true;
            std::error_code ec;
            resource.lastModified = ToEpoch(fs::last_write_time(s->path, ec));
            out.push_back(std::move(resource));
        }
        return true;
    }

    std::string base = NormalizeVPath("/", path);
    fs::path dir = FsOf(*share, rest);
    std::error_code ec;
    if(!fs::is_directory(dir, ec))
        return false;

    for(const auto& entry : fs::directory_iterator(dir, ec)) {
        std::string childVpath = (base == "/") ? ("/" + entry.path().filename().string())
                                               : (base + "/" + entry.path().filename().string());
        uvNetPlus::WebDav::CDavResource resource;
        Fill(entry.path(), childVpath, resource);
        out.push_back(std::move(resource));
    }
    return true;
}

bool CWebDavShare::Read(const std::string& path, std::string& out) {
    const ShareDef* share = nullptr;
    std::string rest;
    if(!m_manager.Resolve(m_user, path, share, rest, "webdav") || share == nullptr)
        return false;

    std::ifstream in(FsOf(*share, rest), std::ios::binary);
    if(!in)
        return false;
    std::ostringstream buffer;
    buffer << in.rdbuf();
    out = buffer.str();
    return true;
}

bool CWebDavShare::ReadRange(const std::string& path, uint64_t offset, uint64_t length,
                             std::string& out) {
    out.clear();
    const ShareDef* share = nullptr;
    std::string rest;
    if(!m_manager.Resolve(m_user, path, share, rest, "webdav") || share == nullptr) {
        m_lastError = "无权访问";
        return false;
    }
    const fs::path fp = FsOf(*share, rest);
    std::ifstream in(fp, std::ios::binary);
    if(!in) {
        m_lastError = "无法打开文件";
        return false;
    }
    in.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if(!in) {
        m_lastError = "定位失败";
        return false;
    }
    out.resize(static_cast<size_t>(length));
    in.read(&out[0], static_cast<std::streamsize>(length));
    out.resize(static_cast<size_t>(in.gcount()));
    return true;
}

bool CWebDavShare::Write(const std::string& path, std::string_view data) {
    const ShareDef* share = nullptr;
    std::string rest;
    if(!m_manager.Resolve(m_user, path, share, rest, "webdav") || share == nullptr
       || !m_manager.CanWrite(m_user, *share, "webdav") || IsTrashVPath(path))
        return false;

    fs::path fp = FsOf(*share, rest);
    std::error_code ec;
    if(fp.has_parent_path())
        fs::create_directories(fp.parent_path(), ec);

    const fs::path temp = PartPathOf(fp);
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if(!out)
            return false;
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
        if(!out.good()) {
            out.close();
            fs::remove(temp, ec);
            return false;
        }
    }
    if(SameAsExisting(fp, temp)) {
        fs::remove(temp, ec);                // 内容相同：幂等，不重写
        return true;
    }
    if(fp.has_parent_path())
        fs::create_directories(fp.parent_path(), ec);
    fs::rename(temp, fp, ec);
    if(ec) {
        LINAS_WARN("WebDAV: 落盘失败 %s（%s）", fp.string().c_str(), ec.message().c_str());
        fs::remove(temp, ec);
        return false;
    }
    QueueForIndex(fp.string(), m_user.name);
    return true;
}

bool CWebDavShare::BeginPut(const std::string& path, uint64_t contentLength,
                            std::string& error) {
    error.clear();
    const ShareDef* share = nullptr;
    std::string rest;
    // 权限/根目录等交给默认路径（给出更准确的状态码）
    if(!m_manager.Resolve(m_user, path, share, rest, "webdav") || share == nullptr
       || rest.empty() || !m_manager.CanWrite(m_user, *share, "webdav") || IsTrashVPath(path))
        return false;

    const fs::path fp = FsOf(*share, rest);
    std::error_code ec;
    if(fs::is_directory(fp, ec))
        return false;                       // 目标是目录：交给默认路径报错

    {
        // 用户级配额：按 Content-Length 预检
        std::string userQuotaError;
        if(!m_manager.CheckUserQuota(m_user, contentLength, userQuotaError)) {
            LINAS_WARN("WebDAV: 拒绝 %s 写入 %s（%s）", m_user.name.c_str(), path.c_str(),
                       userQuotaError.c_str());
            error = userQuotaError;
            return false;
        }
    }
    {
        std::string limitError;
        if(!m_manager.BeginTransfer(limitError)) {
            error = limitError;             // 非空 → 507 之前先由调用方回 507（并发上限）
            return false;
        }
    }

    // 硬配额：Content-Length 已知时按该值预检（不足 → 507，请求体不会被接收）；
    // chunked（contentLength == 0，长度未知）只检查是否还有余量
    if(!m_manager.CheckQuota(fp.string(), contentLength, error)) {
        LINAS_WARN("WebDAV: 拒绝流式 PUT %s（%s）", path.c_str(), error.c_str());
        return false;                       // error 非空 → 507
    }

    if(fp.has_parent_path())
        fs::create_directories(fp.parent_path(), ec);
    const fs::path temp = PartPathOf(fp);
    PutState state;
    state.out = std::make_shared<std::ofstream>(temp, std::ios::binary | std::ios::trunc);
    if(!*state.out) {
        m_manager.EndTransfer();
        return false;                       // 打开失败：交给默认路径
    }
    state.fsPath = temp.string();            // 当前写临时文件
    state.target = fp.string();
    m_puts[path] = std::move(state);
    return true;                            // 接管请求体
}

bool CWebDavShare::WritePut(const std::string& path, const char* data, size_t len) {
    auto it = m_puts.find(path);
    if(it == m_puts.end())
        return false;
    it->second.out->write(data, static_cast<std::streamsize>(len));
    if(!it->second.out->good()) {
        LINAS_WARN("WebDAV: 流式 PUT 写入失败，清理半成品 %s", it->second.fsPath.c_str());
        it->second.out->close();
        std::error_code ec;
        fs::remove(it->second.fsPath, ec);
        m_puts.erase(it);
        return false;                       // 中止传输
    }
    return true;
}

void CWebDavShare::EndPut(const std::string& path, bool ok) {
    auto it = m_puts.find(path);
    if(it == m_puts.end())
        return;
    m_manager.EndTransfer();
    it->second.out->close();
    std::error_code ec;
    if(!ok) {
        fs::remove(it->second.fsPath, ec);
        m_puts.erase(it);
        return;
    }
    const fs::path temp(it->second.fsPath);
    const fs::path target(it->second.target);
    if(SameAsExisting(target, temp)) {
        fs::remove(temp, ec);                // 内容相同：幂等
        m_puts.erase(it);
        return;
    }
    if(target.has_parent_path())
        fs::create_directories(target.parent_path(), ec);
    fs::rename(temp, target, ec);
    if(ec) {
        LINAS_WARN("WebDAV: 落盘失败 %s（%s）", target.string().c_str(), ec.message().c_str());
        fs::remove(temp, ec);
    } else {
        QueueForIndex(target.string(), m_user.name);
    }
    m_puts.erase(it);
}

bool CWebDavShare::MkCol(const std::string& path) {
    const ShareDef* share = nullptr;
    std::string rest;
    if(!m_manager.Resolve(m_user, path, share, rest, "webdav") || share == nullptr
       || !m_manager.CanWrite(m_user, *share, "webdav") || IsTrashVPath(path))
        return false;

    std::error_code ec;
    return fs::create_directory(FsOf(*share, rest), ec) && !ec;
}

bool CWebDavShare::Remove(const std::string& path) {
    const ShareDef* share = nullptr;
    std::string rest;
    if(!m_manager.Resolve(m_user, path, share, rest, "webdav") || share == nullptr
       || rest.empty() || !m_manager.CanWrite(m_user, *share, "webdav") || IsTrashVPath(path))
        return false; // 不允许删除共享根

    if(m_manager.TrashOrDelete(*share, rest, m_lastError))
        return true;
    return false;
}

bool CWebDavShare::Copy(const std::string& src, const std::string& dst, bool overwrite) {
    const ShareDef* srcShare = nullptr;
    const ShareDef* dstShare = nullptr;
    std::string srcRest, dstRest;
    // 目的端按 webdav 服务白名单判定（否则可把数据搬进未授权 webdav 的共享）
    if(!m_manager.Resolve(m_user, src, srcShare, srcRest, "webdav") || srcShare == nullptr
       || !m_manager.Resolve(m_user, dst, dstShare, dstRest, "webdav") || dstShare == nullptr
       || !m_manager.CanWrite(m_user, *dstShare, "webdav") || IsTrashVPath(dst))
        return false;

    fs::path from = FsOf(*srcShare, srcRest);
    fs::path to = FsOf(*dstShare, dstRest);
    std::error_code ec;
    if(!fs::exists(from, ec))
        return false;
    if(fs::exists(to, ec) && !overwrite)
        return false;

    fs::copy_options options = fs::copy_options::recursive;
    if(overwrite)
        options |= fs::copy_options::overwrite_existing;
    fs::copy(from, to, options, ec);
    return !ec;
}

bool CWebDavShare::Move(const std::string& src, const std::string& dst, bool overwrite) {
    const ShareDef* srcShare = nullptr;
    const ShareDef* dstShare = nullptr;
    std::string srcRest, dstRest;
    if(!m_manager.Resolve(m_user, src, srcShare, srcRest, "webdav") || srcShare == nullptr
       || !m_manager.Resolve(m_user, dst, dstShare, dstRest, "webdav") || dstShare == nullptr
       || !m_manager.CanWrite(m_user, *dstShare, "webdav") || IsTrashVPath(dst))
        return false;

    fs::path from = FsOf(*srcShare, srcRest);
    fs::path to = FsOf(*dstShare, dstRest);
    std::error_code ec;
    if(!fs::exists(from, ec))
        return false;
    if(fs::exists(to, ec)) {
        if(!overwrite)
            return false;
        fs::remove_all(to, ec);
    }
    if(to.has_parent_path())
        fs::create_directories(to.parent_path(), ec);

    fs::rename(from, to, ec);
    if(ec) {
        ec.clear();
        fs::copy(from, to, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
        if(ec)
            return false;
        fs::remove_all(from, ec);
    }
    return true;
}

} // namespace linas

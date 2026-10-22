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

/** p 是否等于 parent 或位于其下（按路径分量比较，避免 /a 匹配 /ab） */
bool IsSameOrChild(const fs::path& parent, const fs::path& child) {
    auto ip = parent.begin();
    auto ic = child.begin();
    for(; ip != parent.end(); ++ip, ++ic) {
        if(ic == child.end() || *ip != *ic)
            return false;
    }
    return true;
}

/** 共享根内判断：解析符号链接后仍须在 root 内；无法解析一律拒绝 */
bool WithinRoot(const fs::path& root, const fs::path& path) {
    std::error_code ec;
    fs::path r = fs::weakly_canonical(root, ec);
    if(ec || r.empty())
        return false;
    ec.clear();
    fs::path p = fs::weakly_canonical(path, ec);
    if(ec)
        return false;                       // 悬空/异常链接不做猜测
    return IsSameOrChild(r.lexically_normal(), p.lexically_normal());
}

/**
 * 写入目标安全检查：目标本身不能是符号链接（含悬空链接），父目录的真实
 * 路径必须在共享根内。防止经 SFTP 等渠道创建的越界软链被 WebDAV 写穿。
 */
bool SafeWriteTarget(const fs::path& root, const fs::path& target) {
    std::error_code ec;
    if(fs::is_symlink(target, ec))
        return false;
    return WithinRoot(root, target.parent_path());
}

/** 复制/移动暂存用的同目录点文件（媒体扫描器会跳过） */
fs::path SiblingTempPath(const fs::path& target, const char* prefix) {
    static std::atomic<uint64_t> counter{0};
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    std::string name = target.filename().string();
    if(name.size() > 60)
        name.resize(60);
    return target.parent_path() / (std::string(prefix) + std::to_string(now) + "-"
           + std::to_string(counter.fetch_add(1)) + "-" + name);
}

/** 递归统计文件字节数（配额预检；不可读项按 0 计） */
uint64_t TreeBytes(const fs::path& path) {
    std::error_code ec;
    if(!fs::exists(path, ec))
        return 0;
    if(fs::is_regular_file(path, ec))
        return static_cast<uint64_t>(fs::file_size(path, ec));
    uint64_t total = 0;
    for(fs::recursive_directory_iterator it(path, fs::directory_options::skip_permission_denied,
                                           ec), end;
        it != end; it.increment(ec)) {
        if(ec)
            break;
        std::error_code fec;
        if(it->is_regular_file(fec)) {
            const auto size = it->file_size(fec);
            if(!fec)
                total += static_cast<uint64_t>(size);
        }
    }
    return total;
}

/**
 * 服务端复制：先写到同目录暂存名，全部成功后再原子替换目标；目标已存在且
 * 允许覆盖时，先把旧目标挪到另一个暂存名，复制成功后再删，失败则恢复。
 * 这样过大的目录复制失败也不会留下半份内容或丢失原有文件。
 */
bool CopyTreeAtomic(const fs::path& from, const fs::path& to, bool overwrite) {
    std::error_code ec;
    if(!fs::exists(from, ec))
        return false;
    const bool toExists = fs::exists(to, ec);
    if(toExists && !overwrite)
        return false;
    if(!to.has_parent_path() || !fs::is_directory(to.parent_path(), ec))
        return false;                       // WebDAV：父集合不存在 → 409

    const fs::path staging = SiblingTempPath(to, ".linas-part-copy-");
    fs::remove_all(staging, ec);
    ec.clear();
    fs::copy(from, staging,
             fs::copy_options::recursive | fs::copy_options::copy_symlinks, ec);
    if(ec) {
        std::error_code rmEc;
        fs::remove_all(staging, rmEc);
        return false;
    }

    fs::path old;
    if(toExists) {
        old = SiblingTempPath(to, ".linas-part-old-");
        fs::remove_all(old, ec);
        ec.clear();
        fs::rename(to, old, ec);
        if(ec) {
            std::error_code rmEc;
            fs::remove_all(staging, rmEc);
            return false;
        }
    }
    fs::rename(staging, to, ec);
    if(ec) {
        if(!old.empty()) {                   // 尽量恢复原目标
            std::error_code backEc;
            fs::rename(old, to, backEc);
        }
        std::error_code rmEc;
        fs::remove_all(staging, rmEc);
        return false;
    }
    if(!old.empty()) {
        std::error_code rmEc;
        fs::remove_all(old, rmEc);
    }
    return true;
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
    if(IsTrashVPath(path) || !m_manager.Resolve(m_user, path, share, rest, "webdav"))
        return false;                       // 回收站只由回收站 API 管理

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
    if(!WithinRoot(share->path, fp))
        return false;
    if(!fs::exists(fp, ec))
        return false;
    Fill(fp, NormalizeVPath("/", path), out);
    return true;
}

bool CWebDavShare::List(const std::string& path, std::vector<uvNetPlus::WebDav::CDavResource>& out) {
    const ShareDef* share = nullptr;
    std::string rest;
    if(IsTrashVPath(path) || !m_manager.Resolve(m_user, path, share, rest, "webdav"))
        return false;                       // 回收站只由回收站 API 管理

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
    if(!fs::is_directory(dir, ec) || !WithinRoot(share->path, dir))
        return false;

    const std::string trashName = CShareTrash::TrashDirName();
    for(const auto& entry : fs::directory_iterator(dir, ec)) {
        const std::string leaf = entry.path().filename().string();
        if(!trashName.empty() && leaf == trashName)
            continue;                       // 不暴露回收站
        if(leaf.rfind(".linas-part-", 0) == 0)
            continue;                       // 上传/复制暂存文件不列出
        std::error_code lec;
        if(entry.is_symlink(lec) && !WithinRoot(share->path, entry.path()))
            continue;                       // 不列出指向共享外的符号链接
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
    if(IsTrashVPath(path)
       || !m_manager.Resolve(m_user, path, share, rest, "webdav") || share == nullptr)
        return false;

    const fs::path fp = FsOf(*share, rest);
    if(!WithinRoot(share->path, fp))
        return false;
    std::ifstream in(fp, std::ios::binary);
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
    if(IsTrashVPath(path)
       || !m_manager.Resolve(m_user, path, share, rest, "webdav") || share == nullptr) {
        m_lastError = "无权访问";
        return false;
    }
    const fs::path fp = FsOf(*share, rest);
    if(!WithinRoot(share->path, fp)) {
        m_lastError = "无权访问";
        return false;
    }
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
    if(!SafeWriteTarget(share->path, fp))
        return false;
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
    if(!SafeWriteTarget(share->path, fp))
        return false;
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
    const fs::path fp = FsOf(*share, rest);
    if(!SafeWriteTarget(share->path, fp))
        return false;
    return fs::create_directory(fp, ec) && !ec;
}

bool CWebDavShare::Remove(const std::string& path) {
    const ShareDef* share = nullptr;
    std::string rest;
    if(!m_manager.Resolve(m_user, path, share, rest, "webdav") || share == nullptr
       || rest.empty() || !m_manager.CanWrite(m_user, *share, "webdav") || IsTrashVPath(path))
        return false; // 不允许删除共享根

    if(!WithinRoot(share->path, FsOf(*share, rest).parent_path()))
        return false;                       // 父目录经符号链接指向共享外

    if(m_manager.TrashOrDelete(*share, rest, m_lastError))
        return true;
    return false;
}

bool CWebDavShare::Copy(const std::string& src, const std::string& dst, bool overwrite) {
    const ShareDef* srcShare = nullptr;
    const ShareDef* dstShare = nullptr;
    std::string srcRest, dstRest;
    // 源/目的都按 webdav 服务白名单判定；回收站只由回收站 API 管理
    if(!m_manager.Resolve(m_user, src, srcShare, srcRest, "webdav") || srcShare == nullptr
       || !m_manager.Resolve(m_user, dst, dstShare, dstRest, "webdav") || dstShare == nullptr
       || !m_manager.CanWrite(m_user, *dstShare, "webdav")
       || IsTrashVPath(src) || IsTrashVPath(dst))
        return false;

    const fs::path from = FsOf(*srcShare, srcRest);
    const fs::path to = FsOf(*dstShare, dstRest);
    std::error_code ec;
    if(!fs::exists(from, ec) || !WithinRoot(srcShare->path, from))
        return false;
    if(!SafeWriteTarget(dstShare->path, to))
        return false;

    // 规范化后检查源/目标不能相同或互相包含（避免复制进自身/覆盖祖先）
    std::error_code cec;
    const fs::path fromC = fs::weakly_canonical(from, cec);
    if(cec)
        return false;
    const fs::path toC = fs::weakly_canonical(to, cec);
    if(cec)
        return false;
    if(IsSameOrChild(fromC, toC) || IsSameOrChild(toC, fromC))
        return false;

    // 配额：复制会增加目标卷与用户占用
    const uint64_t bytes = TreeBytes(from);
    if(bytes > 0) {
        std::string quotaError;
        if(!m_manager.CheckQuota(to.string(), bytes, quotaError)
           || !m_manager.CheckUserQuota(m_user, bytes, quotaError)) {
            LINAS_WARN("WebDAV: 拒绝复制 %s -> %s（%s）", src.c_str(), dst.c_str(),
                       quotaError.c_str());
            return false;
        }
    }
    return CopyTreeAtomic(from, to, overwrite);
}

bool CWebDavShare::Move(const std::string& src, const std::string& dst, bool overwrite) {
    const ShareDef* srcShare = nullptr;
    const ShareDef* dstShare = nullptr;
    std::string srcRest, dstRest;
    if(!m_manager.Resolve(m_user, src, srcShare, srcRest, "webdav") || srcShare == nullptr
       || !m_manager.Resolve(m_user, dst, dstShare, dstRest, "webdav") || dstShare == nullptr
       || !m_manager.CanWrite(m_user, *dstShare, "webdav")
       || srcRest.empty() || IsTrashVPath(src) || IsTrashVPath(dst))
        return false;                       // 不允许移动共享根/回收站

    const fs::path from = FsOf(*srcShare, srcRest);
    const fs::path to = FsOf(*dstShare, dstRest);
    std::error_code ec;
    if(!fs::exists(from, ec) || !WithinRoot(srcShare->path, from))
        return false;
    if(!SafeWriteTarget(dstShare->path, to))
        return false;
    if(!to.has_parent_path() || !fs::is_directory(to.parent_path(), ec))
        return false;                       // 父集合不存在 → 409

    std::error_code cec;
    const fs::path fromC = fs::weakly_canonical(from, cec);
    if(cec)
        return false;
    const fs::path toC = fs::weakly_canonical(to, cec);
    if(cec)
        return false;
    if(IsSameOrChild(fromC, toC) || IsSameOrChild(toC, fromC))
        return false;

    const bool toExists = fs::exists(to, ec);
    if(toExists && !overwrite)
        return false;

    // 覆盖：先把旧目标挪到暂存名，失败时恢复；同卷 rename 原子完成
    fs::path old;
    if(toExists) {
        old = SiblingTempPath(to, ".linas-part-old-");
        fs::remove_all(old, ec);
        ec.clear();
        fs::rename(to, old, ec);
        if(ec)
            return false;
    }

    ec.clear();
    fs::rename(from, to, ec);
    if(ec) {
        const bool crossDevice = (ec == std::errc::cross_device_link);
        ec.clear();
        if(!crossDevice) {
            if(!old.empty()) {
                std::error_code backEc;
                fs::rename(old, to, backEc);
            }
            return false;
        }
        // 跨卷：复制 + 删除源；先确认目标卷有足够空间（用户配额净增为 0）
        const uint64_t bytes = TreeBytes(from);
        if(bytes > 0) {
            std::string quotaError;
            if(!m_manager.CheckQuota(to.string(), bytes, quotaError)) {
                LINAS_WARN("WebDAV: 拒绝跨卷移动 %s -> %s（%s）", src.c_str(), dst.c_str(),
                           quotaError.c_str());
                if(!old.empty()) {
                    std::error_code backEc;
                    fs::rename(old, to, backEc);
                }
                return false;
            }
        }
        if(!CopyTreeAtomic(from, to, false)) {
            if(!old.empty()) {
                std::error_code backEc;
                fs::rename(old, to, backEc);
            }
            return false;
        }
        std::error_code rmEc;
        fs::remove_all(from, rmEc);
        if(rmEc) {
            LINAS_WARN("WebDAV: 移动后删除源失败 %s（%s）", from.string().c_str(),
                       rmEc.message().c_str());
            if(!old.empty()) {
                std::error_code re;
                fs::remove_all(old, re);
            }
            return false;
        }
    }
    if(!old.empty()) {
        std::error_code rmEc;
        fs::remove_all(old, rmEc);
    }
    return true;
}

} // namespace linas

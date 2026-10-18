#include "webdav_share.h"

#include <chrono>
#include <ctime>
#include <fstream>
#include <sstream>

#include "log.h"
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
    if(!m_manager.Resolve(m_user, path, share, rest))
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
    if(!m_manager.Resolve(m_user, path, share, rest))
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
    if(!m_manager.Resolve(m_user, path, share, rest) || share == nullptr)
        return false;

    std::ifstream in(FsOf(*share, rest), std::ios::binary);
    if(!in)
        return false;
    std::ostringstream buffer;
    buffer << in.rdbuf();
    out = buffer.str();
    return true;
}

bool CWebDavShare::Write(const std::string& path, std::string_view data) {
    const ShareDef* share = nullptr;
    std::string rest;
    if(!m_manager.Resolve(m_user, path, share, rest) || share == nullptr
       || !m_manager.CanWrite(m_user, *share))
        return false;

    fs::path fp = FsOf(*share, rest);
    std::error_code ec;
    if(fp.has_parent_path())
        fs::create_directories(fp.parent_path(), ec);

    std::ofstream out(fp, std::ios::binary | std::ios::trunc);
    if(!out)
        return false;
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    return out.good();
}

bool CWebDavShare::MkCol(const std::string& path) {
    const ShareDef* share = nullptr;
    std::string rest;
    if(!m_manager.Resolve(m_user, path, share, rest) || share == nullptr
       || !m_manager.CanWrite(m_user, *share))
        return false;

    std::error_code ec;
    return fs::create_directory(FsOf(*share, rest), ec) && !ec;
}

bool CWebDavShare::Remove(const std::string& path) {
    const ShareDef* share = nullptr;
    std::string rest;
    if(!m_manager.Resolve(m_user, path, share, rest) || share == nullptr
       || rest.empty() || !m_manager.CanWrite(m_user, *share))
        return false; // 不允许删除共享根

    std::error_code ec;
    fs::remove_all(FsOf(*share, rest), ec);
    return !ec;
}

bool CWebDavShare::Copy(const std::string& src, const std::string& dst, bool overwrite) {
    const ShareDef* srcShare = nullptr;
    const ShareDef* dstShare = nullptr;
    std::string srcRest, dstRest;
    if(!m_manager.Resolve(m_user, src, srcShare, srcRest) || srcShare == nullptr
       || !m_manager.Resolve(m_user, dst, dstShare, dstRest) || dstShare == nullptr
       || !m_manager.CanWrite(m_user, *dstShare))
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
    if(!m_manager.Resolve(m_user, src, srcShare, srcRest) || srcShare == nullptr
       || !m_manager.Resolve(m_user, dst, dstShare, dstRest) || dstShare == nullptr
       || !m_manager.CanWrite(m_user, *dstShare))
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

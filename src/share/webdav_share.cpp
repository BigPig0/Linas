#include "webdav_share.h"

#include <chrono>
#include <fstream>
#include <sstream>

#include "log.h"
#include "share_path.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

/** filesystem 时间 -> unix 秒（跨编译器的通用换算）。 */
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

} // namespace

CWebDavShare::CWebDavShare(std::string root) : m_root(std::move(root)) {}

void CWebDavShare::Fill(const fs::path& fp, const std::string& vpath,
                        uvNetPlus::WebDav::CDavResource& out) {
    std::error_code ec;
    out.exists = true;
    out.href = vpath.empty() ? "/" : vpath;
    out.displayName = fp.filename().string();
    if(out.displayName.empty())
        out.displayName = vpath; // 根目录
    out.isCollection = fs::is_directory(fp, ec);
    out.lastModified = ToEpoch(fs::last_write_time(fp, ec));
    if(!out.isCollection) {
        out.contentLength = fs::file_size(fp, ec);
        out.contentType = ContentTypeOf(vpath);
    }
}

bool CWebDavShare::Stat(const std::string& path, uvNetPlus::WebDav::CDavResource& out) {
    std::string vpath = NormalizeVPath("/", path);
    fs::path fp = ToFsPath(m_root, vpath);
    std::error_code ec;
    if(!fs::exists(fp, ec))
        return false;
    Fill(fp, vpath, out);
    return true;
}

bool CWebDavShare::List(const std::string& path, std::vector<uvNetPlus::WebDav::CDavResource>& out) {
    std::string vpath = NormalizeVPath("/", path);
    fs::path dir = ToFsPath(m_root, vpath);
    std::error_code ec;
    if(!fs::is_directory(dir, ec))
        return false;

    for(const auto& entry : fs::directory_iterator(dir, ec)) {
        std::string childVpath = (vpath == "/") ? ("/" + entry.path().filename().string())
                                                : (vpath + "/" + entry.path().filename().string());
        uvNetPlus::WebDav::CDavResource resource;
        Fill(entry.path(), childVpath, resource);
        out.push_back(std::move(resource));
    }
    return true;
}

bool CWebDavShare::Read(const std::string& path, std::string& out) {
    fs::path fp = ToFsPath(m_root, path);
    std::ifstream in(fp, std::ios::binary);
    if(!in)
        return false;
    std::ostringstream buffer;
    buffer << in.rdbuf();
    out = buffer.str();
    return true;
}

bool CWebDavShare::Write(const std::string& path, std::string_view data) {
    fs::path fp = ToFsPath(m_root, path);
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
    fs::path fp = ToFsPath(m_root, path);
    std::error_code ec;
    return fs::create_directory(fp, ec) && !ec;
}

bool CWebDavShare::Remove(const std::string& path) {
    std::string vpath = NormalizeVPath("/", path);
    if(vpath == "/")
        return false; // 不允许删除共享根
    fs::path fp = ToFsPath(m_root, vpath);
    std::error_code ec;
    fs::remove_all(fp, ec);
    return !ec;
}

bool CWebDavShare::Copy(const std::string& src, const std::string& dst, bool overwrite) {
    fs::path from = ToFsPath(m_root, src);
    fs::path to = ToFsPath(m_root, dst);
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
    fs::path from = ToFsPath(m_root, src);
    fs::path to = ToFsPath(m_root, dst);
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
        // 跨设备等情况：退化为复制 + 删除
        ec.clear();
        fs::copy(from, to, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
        if(ec)
            return false;
        fs::remove_all(from, ec);
    }
    return true;
}

} // namespace linas

#include "media_library.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <sstream>

#include <atomic>
#include <chrono>
#include <ctime>
#include <memory>
#include <set>

#include "config.h"
#include "exif_parser.h"
#include "file_signature.h"
#include "cJSON.h"
#include "event_bus.h"
#include "log.h"
#include "module_registry.h"
#include "thumbnail.h"

#include <set>
namespace fs = std::filesystem;

namespace linas {

namespace {

/** 配置里的相对路径按「当前工作目录」转绝对路径（并确保目录存在）。
 *  媒体库/缩略图目录必须绝对化：否则跨进程（linas-web / linas-share）或换 cwd 后
 *  库里存的相对路径会失效。 */
std::string AbsPath(const std::string& path) {
    if(path.empty())
        return path;
    std::error_code ec;
    fs::create_directories(path, ec);
    const fs::path abs = fs::weakly_canonical(fs::path(path), ec);
    return ec ? fs::absolute(fs::path(path)).lexically_normal().string() : abs.string();
}

} // namespace

namespace {

/** 发布媒体扫描进度事件（JSON）。 */
void PublishScan(const char* state, const std::string& root,
                 size_t indexed, size_t skipped, size_t removed) {
    cJSON* json = cJSON_CreateObject();
    cJSON_AddStringToObject(json, "state", state);
    if(!root.empty())
        cJSON_AddStringToObject(json, "root", root.c_str());
    cJSON_AddNumberToObject(json, "indexed", static_cast<double>(indexed));
    cJSON_AddNumberToObject(json, "skipped", static_cast<double>(skipped));
    cJSON_AddNumberToObject(json, "removed", static_cast<double>(removed));
    char* text = cJSON_PrintUnformatted(json);
    CEventBus::Instance().Publish("media.scan", text != nullptr ? text : "{}");
    if(text != nullptr)
        cJSON_free(text);
    cJSON_Delete(json);
}

} // namespace

bool CMediaLibrary::Init(CApplication& app) {
    m_app = &app;

    const DbConfig dbConfig = CApplication::DatabaseConfig();   // L2：后端可切换
    m_root = CConfig::Get("Media", "scanDir", "./photos");
    m_interval = static_cast<unsigned>(CConfig::GetInt("Media", "scanInterval", 300));
    m_incremental = CConfig::GetBool("Media", "incremental", true);
    m_thumbDir = CConfig::Get("Media", "thumbDir", "./data/thumbs");
    m_root = AbsPath(m_root);
    m_thumbDir = AbsPath(m_thumbDir);
    m_thumbSize = CConfig::GetInt("Media", "thumbSize", 320);

    std::error_code ec;
    if(dbConfig.backend == DbBackend::Sqlite)
        std::filesystem::create_directories(std::filesystem::path(dbConfig.file).parent_path(), ec);
    std::filesystem::create_directories(m_thumbDir, ec);

    if(!m_store.Open(dbConfig)) {
        LINAS_ERROR("媒体元数据存储打开失败: %s", dbConfig.Describe().c_str());
        return false;
    }

    m_scanner = std::make_unique<CMediaScanner>(app.Loop());
    CleanupOrphanPersonalLibs();
    LINAS_INFO("媒体库已就绪，扫描目录=%s 周期=%us 增量=%s 缩略图=%dpx",
               m_root.c_str(), m_interval, m_incremental ? "是" : "否", m_thumbSize);
    return true;
}

void CMediaLibrary::Start() {
    ScanNow();
    // 上传队列：每 2 秒看一眼（手机自动上传后秒级入相册，不必等整目录扫描）
    m_queueTimer = m_app->Scheduler().Every(2000, [this]() { PumpUploadQueue(); });
    // 相册自动归档：收件箱里的新照片按拍摄时间移入 <scanDir>/YYYY/MM/
    if(!CConfig::Get("Media", "inboxDir", "./inbox").empty())
        m_organizeTimer = m_app->Scheduler().Every(5000, [this]() { OrganizeInbox(); });
    if(m_interval > 0) {
        m_scanTimer = m_app->Scheduler().Every(
            static_cast<uint64_t>(m_interval) * 1000,
            [this]() { ScanNow(); });
    }
}

void CMediaLibrary::Stop() {
    if(m_scanTimer != 0) {
        m_app->Scheduler().Cancel(m_scanTimer);
        m_scanTimer = 0;
    }
    if(m_queueTimer != 0) {
        m_app->Scheduler().Cancel(m_queueTimer);
        m_queueTimer = 0;
    }
    if(m_organizeTimer != 0) {
        m_app->Scheduler().Cancel(m_organizeTimer);
        m_organizeTimer = 0;
    }
    m_store.Close();
}

bool CMediaLibrary::ReloadSettings(std::string& error) {
    error.clear();
    if(!CConfig::Reload()) {
        error = "重新读取配置文件失败";
        return false;
    }
    const std::string root = CConfig::Get("Media", "scanDir", "./photos");
    const unsigned interval = static_cast<unsigned>(CConfig::GetInt("Media", "scanInterval", 300));
    const bool incremental = CConfig::GetBool("Media", "incremental", true);
    const int thumbSize = CConfig::GetInt("Media", "thumbSize", 320);
    const std::string thumbDir = CConfig::Get("Media", "thumbDir", "./data/thumbs");

    const bool rootChanged = (root != m_root);
    m_root = AbsPath(root);
    m_interval = interval;
    m_incremental = incremental;
    m_thumbSize = thumbSize;
    m_thumbDir = AbsPath(thumbDir);

    if(rootChanged)
        m_index = std::map<std::string, std::pair<int64_t, uint64_t>>();   // 换目录：不做增量比对
    if(m_scanTimer != 0) {
        m_app->Scheduler().Cancel(m_scanTimer);
        m_scanTimer = 0;
    }
    if(m_interval > 0) {
        m_scanTimer = m_app->Scheduler().Every(static_cast<uint64_t>(m_interval) * 1000,
                                              [this]() { ScanNow(); });
    }
    LINAS_INFO("媒体设置已重载: scanDir=%s 周期=%us 增量=%s 缩略图=%dpx%s", m_root.c_str(),
               m_interval, m_incremental ? "是" : "否", m_thumbSize,
               rootChanged ? "（目录已变更，立即扫描）" : "");
    if(rootChanged && !Scanning())
        ScanNow();
    return rootChanged;
}

void CMediaLibrary::ScanNow() {
    if(m_scanner == nullptr || m_scanner->Busy())
        return;

    m_indexed = 0;
    m_skipped = 0;
    m_seen.clear();
    m_index = m_incremental ? m_store.Index()
                            : std::map<std::string, std::pair<int64_t, uint64_t>>();
    m_missingDims.clear();
    m_refreshThumbs.clear();
    if(m_incremental) {
        // 老库缺尺寸 / 缩略图为旧键（旧生成器未处理 EXIF/视频旋转）：
        // 记录待补齐路径，增量跳过时顺手处理（只跑一次）
        for(const auto& rec : m_store.ListAllMedia()) {
            if(rec.kind == MediaKind::Image && (rec.width <= 0 || rec.height <= 0))
                m_missingDims.insert(rec.path);
            if((rec.kind == MediaKind::Image || rec.kind == MediaKind::Video)
               && !rec.thumb.empty()
               && rec.thumb != ThumbPath(rec.path, rec.mtime, static_cast<int64_t>(rec.size)))
                m_refreshThumbs.insert(rec.path);
        }
    }

    // 扫描范围：自建相册 + 所有外部图库（顺序扫，最后统一清理已消失条目）
    m_scanQueue.clear();
    m_rootCounts.clear();
    m_protectedLibs.clear();
    if(!m_root.empty())
        m_scanQueue.push_back(ScanRoot{0, m_root});
    for(const auto& lib : m_store.ListMediaLibs()) {
        std::error_code ec;
        if(lib.path.empty() || !fs::is_directory(lib.path, ec)) {
            // 路径不可达（掉线/未挂载）：本次不扫，但**必须保留**其已有条目
            m_protectedLibs.push_back(lib.id);
            LINAS_WARN("外部图库不可达，保留其索引条目: %s（%s）", lib.name.c_str(),
                       lib.path.c_str());
            continue;
        }
        m_scanQueue.push_back(ScanRoot{lib.id, lib.path});
    }
    m_scanIndex = 0;
    PublishScan("start", m_root, 0, 0, 0);
    StartNextRoot();
}

void CMediaLibrary::StartNextRoot() {
    if(m_scanner == nullptr)
        return;
    if(m_scanIndex >= m_scanQueue.size()) {
        m_currentLibId = 0;
        OnScanDone();
        return;
    }
    const ScanRoot root = m_scanQueue[m_scanIndex];
    m_currentLibId = root.libId;
    const int64_t libId = root.libId;
    m_scanner->Scan(root.path,
        [this, libId](const MediaFile& file) { OnFile(file, libId); },
        [this]() {
            m_scanIndex++;
            StartNextRoot();            // 扫描器在 Finish 里已清空状态，可安全串联
        });
}

bool CMediaLibrary::Scanning() const {
    return m_scanner != nullptr && m_scanner->Busy();
}

std::string CMediaLibrary::CachePrefix(const std::string& srcPath) const {
    size_t h = std::hash<std::string>{}(srcPath);
    std::ostringstream name;
    name << std::hex << h << "-";
    return name.str();
}

/** 键含 mtime/size 与生成器版本：替换内容或旋转处理修复后自动重新生成 */
std::string CMediaLibrary::ThumbPath(const std::string& srcPath, int64_t mtimeSec,
                                     int64_t size) const {
    return m_thumbDir + "/" + CachePrefix(srcPath)
        + std::to_string(mtimeSec) + "-" + std::to_string(size) + "-v2.png";
}

std::string CMediaLibrary::PreviewPath(const std::string& srcPath, int64_t mtimeSec,
                                       int64_t size) const {
    return m_thumbDir + "/" + CachePrefix(srcPath)
        + std::to_string(mtimeSec) + "-" + std::to_string(size) + "_p.jpg";
}

size_t CMediaLibrary::RemoveCacheFiles(const std::string& srcPath) const {
    if(m_thumbDir.empty())
        return 0;
    const std::string prefix = CachePrefix(srcPath);
    size_t removed = 0;
    std::error_code ec;
    for(const auto& entry : std::filesystem::directory_iterator(m_thumbDir, ec)) {
        if(!entry.is_regular_file(ec))
            continue;
        const std::string name = entry.path().filename().string();
        if(name.compare(0, prefix.size(), prefix) != 0)
            continue;
        const bool ours = (name.size() > 4
                           && name.compare(name.size() - 4, 4, ".png") == 0)
                          || (name.size() > 6
                              && name.compare(name.size() - 6, 6, "_p.jpg") == 0);
        if(!ours)
            continue;
        std::filesystem::remove(entry.path(), ec);
        if(!ec)
            removed++;
    }
    return removed;
}

namespace {

/** 是否本系统的缓存文件名（<hex>[...].png / <hex>[...]_p.jpg）——回收只删这类 */
bool IsOurCacheName(const std::string& name) {
    const bool png = name.size() > 4 && name.compare(name.size() - 4, 4, ".png") == 0;
    const bool jpg = name.size() > 6 && name.compare(name.size() - 6, 6, "_p.jpg") == 0;
    if(!png && !jpg)
        return false;
    size_t i = 0;
    while(i < name.size() && std::isxdigit(static_cast<unsigned char>(name[i])))
        i++;
    return i > 0;
}

/** 缓存回收任务：引用集合已在事件循环线程构建，这里只做遍历与删除 */
struct PruneJob {
    uv_work_t req{};
    std::string dir;
    std::shared_ptr<std::set<std::string>> keep;
    size_t removed = 0;
};

} // namespace

void CMediaLibrary::PruneCache() {
    if(m_thumbDir.empty())
        return;
    auto keep = std::make_shared<std::set<std::string>>();
    for(const auto& record : m_store.ListAllMedia()) {
        if(!record.thumb.empty())
            keep->insert(std::filesystem::path(record.thumb).filename().string());
        keep->insert(std::filesystem::path(
            PreviewPath(record.path, record.mtime, static_cast<int64_t>(record.size)))
            .filename().string());
    }
    auto* job = new PruneJob();
    job->dir = m_thumbDir;
    job->keep = keep;
    job->req.data = job;
    uv_queue_work(m_app->Loop(), &job->req,
        [](uv_work_t* req) {
            auto* job = static_cast<PruneJob*>(req->data);
            std::error_code ec;
            const int64_t now = static_cast<int64_t>(std::time(nullptr));
            for(const auto& entry : std::filesystem::directory_iterator(job->dir, ec)) {
                if(!entry.is_regular_file(ec))
                    continue;
                const std::string name = entry.path().filename().string();
                if(job->keep->count(name) > 0)
                    continue;
                if(!IsOurCacheName(name))
                    continue;                     // 不是本系统的缓存文件，不动
                const auto ft = entry.last_write_time(ec);
                if(ec)
                    continue;
                const auto sys = std::chrono::system_clock::now()
                                 + (ft - std::filesystem::file_time_type::clock::now());
                if(now - static_cast<int64_t>(std::chrono::system_clock::to_time_t(sys)) < 600)
                    continue;                     // 刚生成的可能还在用，跳过
                std::filesystem::remove(entry.path(), ec);
                if(!ec)
                    job->removed++;
            }
        },
        [](uv_work_t* req, int) {
            auto* job = static_cast<PruneJob*>(req->data);
            const size_t removed = job->removed;
            delete job;                           // req 是 job 的成员，随 job 一并释放
            if(removed > 0)
                LINAS_INFO("媒体缓存回收：清理孤儿缩略图/预览 %zu 个", removed);
        });
}


/*====================== 相册自动归档（收件箱 → YYYY/MM）======================*/

std::string CMediaLibrary::DateSubdir(int64_t ts) {
    const std::time_t t = static_cast<std::time_t>(ts > 0 ? ts : std::time(nullptr));
    std::tm tm{};
    localtime_r(&t, &tm);
    char buf[16] = {0};
    std::snprintf(buf, sizeof(buf), "%04d/%02d", tm.tm_year + 1900, tm.tm_mon + 1);
    return buf;
}

std::string CMediaLibrary::UniqueName(const std::string& dir, const std::string& name) {
    std::error_code ec;
    const fs::path target = fs::path(dir) / name;
    if(!fs::exists(target, ec))
        return name;
    const fs::path src(name);
    const std::string stem = src.stem().string();
    const std::string ext = src.extension().string();
    for(int i = 2; i < 10000; ++i) {
        const std::string candidate = stem + "-" + std::to_string(i) + ext;
        if(!fs::exists(fs::path(dir) / candidate, ec))
            return candidate;
    }
    return stem + "-" + std::to_string(static_cast<long long>(std::time(nullptr))) + ext;
}

namespace {

/** 同步探测一个文件（格式 + EXIF + 大小/时间）；非媒体返回 false */
bool ProbeSync(const std::string& path, MediaFile& out) {
    std::ifstream in(path, std::ios::binary);
    if(!in)
        return false;
    std::vector<char> buffer(static_cast<size_t>(CFileSignature::kProbeSize));
    in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    const int nread = static_cast<int>(in.gcount());
    if(nread <= 0)
        return false;
    MediaKind kind = MediaKind::Unknown;
    const std::string format = CFileSignature::Detect(buffer.data(), nread, kind);
    if(format.empty())
        return false;

    std::error_code ec;
    out.path = path;
    out.name = fs::path(path).filename().string();
    out.format = format;
    out.kind = kind;
    out.size = static_cast<uint64_t>(fs::file_size(path, ec));
    const auto ft = fs::last_write_time(path, ec);
    if(!ec) {
        const auto sys = std::chrono::system_clock::now()
                         + (ft - fs::file_time_type::clock::now());
        out.mtime = std::chrono::system_clock::to_time_t(sys);
    }
    if(format == "jpg" || format == "tif") {
        CExifParser::Info info;
        if(CExifParser::Parse(buffer.data(), nread, info)) {
            out.taken = info.taken;
            out.latitude = info.latitude;
            out.longitude = info.longitude;
        }
    }
    return true;
}

/** 移动文件（同盘 rename；跨盘退化为复制+删除） */
bool MoveFile(const fs::path& from, const fs::path& to, std::string& error) {
    std::error_code ec;
    if(to.has_parent_path())
        fs::create_directories(to.parent_path(), ec);
    fs::rename(from, to, ec);
    if(!ec)
        return true;
    std::error_code copyEc;
    fs::copy_file(from, to, fs::copy_options::overwrite_existing, copyEc);
    if(copyEc) {
        error = copyEc.message();
        return false;
    }
    std::error_code rmEc;
    fs::remove(from, rmEc);
    return true;
}

} // namespace

std::string CMediaLibrary::UserRoot() const {
    // 私有相册根：<相册根>/.users（点目录被扫描器跳过，不会混进共享相册）
    const std::string root = CConfig::Get("Media", "scanDir", m_root.empty() ? "./photos" : m_root);
    if(root.empty())
        return std::string();
    return (fs::path(root) / ".users").string();
}

int64_t CMediaLibrary::LibIdForOwner(const std::string& owner) {
    if(owner.empty())
        return 0;
    const std::string userRoot = UserRoot();
    if(userRoot.empty())
        return 0;                                   // 未启用用户相册：进共享相册
    // 管理员的上传仍进共享相册（历史行为；管理员本就能看到全部内容）
    if(m_store.UserRole(owner) == "admin")
        return 0;
    std::error_code ec;
    const fs::path dir = fs::path(userRoot) / owner;
    fs::create_directories(dir, ec);
    const std::string path = fs::weakly_canonical(dir, ec).string();
    if(ec || path.empty())
        return 0;
    std::string error;
    const int64_t id = m_store.PersonalLibFor(owner, path, owner + "的相册", error);
    if(id <= 0)
        LINAS_WARN("创建用户相册失败: %s（%s）", owner.c_str(), error.c_str());
    return id;
}

bool CMediaLibrary::ArchiveInto(const std::string& srcPath, const std::string& albumRoot,
                                std::string& outPath, std::string& error) {
    error.clear();
    MediaFile file;
    if(!ProbeSync(srcPath, file)) {
        error = "非媒体文件";
        return false;
    }
    const int64_t stamp = file.taken > 0 ? file.taken : file.mtime;
    const fs::path dir = fs::path(albumRoot) / DateSubdir(stamp);
    const std::string name = UniqueName(dir.string(), fs::path(srcPath).filename().string());
    const fs::path target = dir / name;
    if(!MoveFile(fs::path(srcPath), target, error))
        return false;
    outPath = target.string();
    return true;
}

void CMediaLibrary::CleanupOrphanPersonalLibs() {
    // 账号被删除后，其私有相册不再有人可见 → 清掉索引（磁盘文件保留，用户可自行处理）
    const std::set<std::string> names = m_store.UserNames();
    for(const auto& lib : m_store.ListMediaLibs()) {
        if(lib.kind != "personal")
            continue;
        const fs::path dir(lib.path);
        const std::string owner = dir.filename().string();
        if(names.find(owner) != names.end())
            continue;
        LINAS_INFO("清理已删除用户的私有相册索引: %s（%s）", lib.name.c_str(), lib.path.c_str());
        m_store.RemoveMediaLib(lib.id);
    }
}

void CMediaLibrary::OrganizeInbox() {
    if(m_root.empty())
        return;
    const std::string inbox = CConfig::Get("Media", "inboxDir", "./inbox");
    if(inbox.empty())
        return;
    std::error_code ec;
    if(!fs::is_directory(inbox, ec))
        return;
    if(m_inboxBusy.exchange(true))
        return;                                 // 上一轮还没跑完

    // 探测与移动都是阻塞 IO → 放到工作线程，事件循环只负责入库与缩略图
    struct InboxJob {
        uv_work_t                      req{};
        CMediaLibrary*                 self = nullptr;
        std::string                    inbox;
        std::string                    root;
        std::vector<std::pair<MediaFile, std::string>> results;   // (记录, 目标路径)
        int                            moved = 0;
    };
    auto* job = new InboxJob();
    job->self = this;
    job->inbox = inbox;
    job->root = m_root;
    job->req.data = job;             // worker/after 回调通过 req->data 取回任务

    uv_queue_work(m_app->Loop(), &job->req,
        [](uv_work_t* req) {
            InboxJob* j = static_cast<InboxJob*>(req->data);
            std::error_code ec;
            // 收集候选（递归：手机 App 可能自己建了子目录；统一按拍摄时间归位）
            std::vector<fs::path> candidates;
            const int64_t now = static_cast<int64_t>(std::time(nullptr));
            for(const auto& entry : fs::recursive_directory_iterator(
                    j->inbox, fs::directory_options::skip_permission_denied, ec)) {
                if(ec)
                    break;
                std::error_code itemEc;
                if(!entry.is_regular_file(itemEc))
                    continue;
                const std::string name = entry.path().filename().string();
                if(name.empty() || name[0] == '.')
                    continue;                    // 跳过点文件（上传中的 .linas-part-*）
                // 稳定性：刚写入的文件先等 3 秒（FTP/SMB 没有原子落盘）
                const auto ft = fs::last_write_time(entry.path(), itemEc);
                if(!itemEc) {
                    const auto sys = std::chrono::system_clock::now()
                                     + (ft - fs::file_time_type::clock::now());
                    // 等 10 秒再归档：给上传队列（带归属）留出处理窗口，
                    // 否则周期归档可能抢先把用户上传的文件放进共享相册
                    if(now - std::chrono::system_clock::to_time_t(sys) < 10)
                        continue;
                }
                candidates.push_back(entry.path());
            }
            for(const auto& path : candidates) {
                MediaFile file;
                if(!ProbeSync(path.string(), file)) {
                    LINAS_DEBUG("归档：非媒体文件，留在收件箱 %s", path.string().c_str());
                    continue;
                }
                const int64_t stamp = file.taken > 0 ? file.taken : file.mtime;
                const fs::path dir = fs::path(j->root) / DateSubdir(stamp);
                const std::string name = UniqueName(dir.string(), path.filename().string());
                const fs::path target = dir / name;
                std::string error;
                if(!MoveFile(path, target, error)) {
                    LINAS_WARN("归档失败 %s -> %s（%s）", path.string().c_str(),
                               target.string().c_str(), error.c_str());
                    continue;
                }
                file.path = target.string();
                file.name = name;
                j->results.emplace_back(std::move(file), target.string());
                j->moved++;
            }
        },
        [](uv_work_t* req, int) {
            InboxJob* j = static_cast<InboxJob*>(req->data);
            CMediaLibrary* self = j->self;
            auto results = std::move(j->results);
            const int moved = j->moved;
            const std::string inbox = j->inbox;
            delete j;
            self->m_inboxBusy = false;
            // 回到事件循环：入库 + 缩略图/时长（自建相册）
            for(const auto& item : results) {
                self->OnFile(item.first, 0);
                LINAS_INFO("相册归档: %s", item.second.c_str());
            }
            if(moved > 0) {
                // 清理收件箱里的空目录（App 自建的日期目录等）
                std::error_code ec;
                std::vector<fs::path> dirs;
                for(const auto& entry : fs::recursive_directory_iterator(
                        inbox, fs::directory_options::skip_permission_denied, ec)) {
                    if(ec)
                        break;
                    std::error_code itemEc;
                    if(entry.is_directory(itemEc))
                        dirs.push_back(entry.path());
                }
                for(auto it = dirs.rbegin(); it != dirs.rend(); ++it) {
                    std::error_code rmEc;
                    fs::remove(*it, rmEc);         // 仅当为空才会成功
                }
                PublishScan("organized", "", moved, 0, 0);
            }
        });
}

void CMediaLibrary::IndexFile(const std::string& path, const std::string& owner) {
    if(m_scanner == nullptr || m_root.empty())
        return;
    LINAS_DEBUG("上传索引开始: %s（归属 %s）", path.c_str(),
                owner.empty() ? "共享" : owner.c_str());
    std::error_code canonEc;
    const std::string root = fs::weakly_canonical(fs::path(m_root), canonEc).string();
    const std::string abs = fs::weakly_canonical(fs::path(path), canonEc).string();
    if(canonEc) {
        LINAS_DEBUG("上传索引：路径无法解析，忽略 %s", path.c_str());
        return;
    }
    // 归属：私有相册（未启用用户相册时为 0 = 共享相册）
    const int64_t libId = LibIdForOwner(owner);
    std::string albumRoot = root;
    if(libId > 0) {
        for(const auto& lib : m_store.ListMediaLibs()) {
            if(lib.id == libId) {
                albumRoot = lib.path;
                break;
            }
        }
    }
    // 收件箱里的文件：按拍摄时间归档到对应相册（归属决定去哪个相册）
    const std::string inbox = CConfig::Get("Media", "inboxDir", "./inbox");
    std::string inboxRoot;
    if(!inbox.empty()) {
        std::error_code ec;
        inboxRoot = fs::weakly_canonical(fs::path(inbox), ec).string();
        if(ec)
            inboxRoot.clear();
    }
    std::string target = abs;
    if(!inboxRoot.empty() && abs.size() > inboxRoot.size()
       && abs.compare(0, inboxRoot.size(), inboxRoot) == 0
       && abs[inboxRoot.size()] == '/') {
        std::string archived;
        std::string error;
        if(!ArchiveInto(abs, albumRoot, archived, error)) {
            if(error != "非媒体文件")
                LINAS_WARN("上传归档失败 %s（%s）", abs.c_str(), error.c_str());
            return;
        }
        target = archived;
        LINAS_INFO("相册归档: %s -> %s（归属 %s）", fs::path(abs).filename().string().c_str(),
                   target.c_str(), owner.empty() ? "共享" : owner.c_str());
    } else if(abs.size() <= root.size() || abs.compare(0, root.size(), root) != 0) {
        // 既不在收件箱也不在相册目录 → 忽略
        bool inPersonal = false;
        for(const auto& lib : m_store.ListMediaLibs()) {
            if(lib.path.empty() || abs.size() <= lib.path.size())
                continue;
            if(abs.compare(0, lib.path.size(), lib.path) == 0 && abs[lib.path.size()] == '/') {
                inPersonal = true;
                break;
            }
        }
        if(!inPersonal) {
            LINAS_DEBUG("上传索引：路径不在相册目录内，忽略 %s", path.c_str());
            return;
        }
    }
    std::error_code ec;
    if(!fs::is_regular_file(target, ec))
        return;
    if(!m_scanner->ProbeOne(target, [this, libId](const MediaFile& file) { OnFile(file, libId); },
                           []() {})) {
        LINAS_WARN("上传索引：扫描器忙，稍后重试 %s", target.c_str());
    }
}

void CMediaLibrary::PumpUploadQueue() {
    const std::string queue = CConfig::Get("Media", "uploadQueue", "./data/media-queue.txt");
    std::error_code ec;
    const auto size = fs::file_size(queue, ec);
    if(ec || size == 0)
        return;
    if(size < m_queueOffset)
        m_queueOffset = 0;                   // 文件被外部清空/替换
    if(size == m_queueOffset)
        return;

    std::ifstream in(queue, std::ios::binary);
    if(!in)
        return;
    in.seekg(static_cast<std::streamoff>(m_queueOffset));

    uint64_t consumed = m_queueOffset;
    std::string line;
    while(std::getline(in, line)) {
        // 长度必须在拆出 owner 前计算：拆完 line 只剩路径，回退偏移会错位
        const uint64_t lineBytes = line.size() + 1;            // 含换行
        const uint64_t next = consumed + lineBytes;
        if(next > size) {
            // 最后一行还没写完（没有换行）：留着下次读
            break;
        }
        consumed = next;
        if(line.empty())
            continue;
        // 队列行格式：<绝对路径> 或 <绝对路径>\t<归属用户名>
        std::string owner;
        {
            const size_t tab = line.find('\t');
            if(tab != std::string::npos) {
                owner = line.substr(tab + 1);
                line = line.substr(0, tab);
            }
        }
        if(m_scanner != nullptr && m_scanner->Busy()) {
            // 整目录扫描进行中：offset 不前进，下次重试本条
            consumed -= lineBytes;
            break;
        }
        LINAS_DEBUG("上传队列处理: %s（归属 %s）", line.c_str(),
                    owner.empty() ? "共享" : owner.c_str());
        IndexFile(line, owner);
    }
    if(consumed != m_queueOffset) {
        m_queueOffset = consumed;
        LINAS_DEBUG("上传队列已消费到偏移 %llu",
                    static_cast<unsigned long long>(m_queueOffset));
    }
}

void CMediaLibrary::OnFile(const MediaFile& file, int64_t libId) {
    m_seen.insert(file.path);

    if(m_incremental) {
        auto it = m_index.find(file.path);
        if(it != m_index.end() && it->second.first == file.mtime
           && it->second.second == file.size) {
            // 图片未变但预览缓存缺失（老库升级/清理后）：后台补生成，打开看图直接流式返回
            if(file.kind == MediaKind::Image && !m_thumbDir.empty()) {
                const std::string pv = PreviewPath(file.path, file.mtime,
                                                   static_cast<int64_t>(file.size));
                std::error_code pec;
                if(!fs::exists(pv, pec))
                    QueuePreviewOnly(file.path, file.mtime, file.size);
            }
            // 缩略图为旧键（旧生成器未处理旋转）：后台重生成（保留原记录其它字段）
            if((file.kind == MediaKind::Image || file.kind == MediaKind::Video)
               && m_refreshThumbs.count(file.path)) {
                MediaRecord rec;
                if(m_store.GetMedia(file.path, rec)) {
                    rec.libId = libId;
                    QueueThumb(std::move(rec), true, false);
                    m_refreshThumbs.erase(file.path);
                }
            }
            // 老库尺寸字段为空（或之前未按 EXIF 方向校正）：探测文件头回填
            if(file.kind == MediaKind::Image && (m_missingDims.count(file.path) || file.rotated)) {
                int dw = file.width, dh = file.height;
                if(dw <= 0 || dh <= 0) {
                    if(CThumbnailer::ProbeImageSize(file.path, dw, dh)) {
                        // 流式探测不含 EXIF 方向：读文件头 64KB 解析方向后校正
                        std::ifstream in(file.path, std::ios::binary);
                        if(in) {
                            std::vector<char> buf(64 * 1024);
                            in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
                            CExifParser::Info info;
                            if(CExifParser::Parse(buf.data(), static_cast<int>(in.gcount()), info)
                               && info.orientation >= 5 && info.orientation <= 8)
                                std::swap(dw, dh);
                        }
                    } else {
                        dw = dh = 0;
                    }
                }
                if(dw > 0 && dh > 0) {
                    m_store.UpdateMediaSize(file.path, dw, dh);
                    m_missingDims.erase(file.path);
                }
            }
            m_skipped++;
            return;
        }
    }

    MediaRecord record = ToRecord(file);
    record.libId = libId;
    m_rootCounts[libId]++;
    // 需要工作线程处理的场景：图片/视频生成缩略图，图片顺带预生成看图预览，
    // 视频/音频探测时长
    const bool needThumb = (file.kind == MediaKind::Image || file.kind == MediaKind::Video)
                           && !m_thumbDir.empty();
    const bool needDuration = (file.kind == MediaKind::Video || file.kind == MediaKind::Audio);
    if(needThumb || needDuration) {
        QueueThumb(std::move(record), needThumb, needDuration);
        m_indexed++;
    } else {
        if(m_store.UpsertMedia(record))
            m_indexed++;
    }

    if((m_indexed + m_skipped) % 50 == 0)
        PublishScan("progress", "", m_indexed, m_skipped, 0);
}

namespace {

/** 缩略图异步任务：work 在线程池执行，after 回到事件循环线程落库。 */
struct ThumbJob {
    uv_work_t      req{};
    CMediaLibrary* self = nullptr;
    MediaRecord    record;
    std::string    target;
    bool           needThumb = true;     // 生成缩略图（图片/视频）
    bool           needDuration = false; // 探测时长（视频/音频）
    bool           needPreview = false;  // 预生成看图预览（图片）
    bool           upsert = true;        // 完成后是否入库（仅补预览的轻量任务不改库）
    bool           ok = false;
};

} // namespace

void CMediaLibrary::QueueThumb(MediaRecord record, bool needThumb, bool needDuration) {
    ThumbJob* job = new ThumbJob();
    job->self = this;
    job->record = std::move(record);
    job->needThumb = needThumb;
    job->needDuration = needDuration;
    job->needPreview = job->record.kind == MediaKind::Image && !m_thumbDir.empty();
    job->target = ThumbPath(job->record.path, job->record.mtime,
                            static_cast<int64_t>(job->record.size));
    job->req.data = job;

    uv_queue_work(m_app->Loop(), &job->req,
        [](uv_work_t* req) {
            ThumbJob* job = static_cast<ThumbJob*>(req->data);
            std::error_code ec;
            // 看图预览预生成（图片）：打开灯箱时直接流式返回，不再等服务端现转
            if(job->needPreview) {
                const std::string pv = job->self->PreviewPath(
                    job->record.path, job->record.mtime,
                    static_cast<int64_t>(job->record.size));
                if(!std::filesystem::exists(pv, ec)) {
                    const int pvSize = CConfig::GetInt("Media", "previewSize", 2560);
                    if(pvSize > 0) {
                        const int pvQ = CConfig::GetInt("Media", "previewQuality", 87);
                        CThumbnailer::GeneratePreview(job->record.path, pv, pvSize, pvQ);
                    }
                }
            }
            const bool hasThumb = job->needThumb && std::filesystem::exists(job->target, ec);
            if(hasThumb) {
                job->ok = true;
                if(job->needDuration)
                    job->record.durationMs = CThumbnailer::ProbeDurationMs(job->record.path);
                return;
            }
            if(!job->needThumb) {
                if(job->needDuration)
                    job->record.durationMs = CThumbnailer::ProbeDurationMs(job->record.path);
                return;
            }
            // 时长与封面共用一次容器打开（视频大文件可省一次 find_stream_info）；
            // 视频封面取 10% 处（片头多是黑屏/厂标）。
            int64_t duration = 0;
            job->ok = CThumbnailer::GenerateWithDuration(
                job->record.path, job->target, job->self->m_thumbSize,
                job->needDuration ? &duration : nullptr, 10, 0);
            if(job->needDuration) {
                if(duration > 0)
                    job->record.durationMs = duration;
                else
                    job->record.durationMs = CThumbnailer::ProbeDurationMs(job->record.path);
            }
        },
        [](uv_work_t* req, int) {
            ThumbJob* job = static_cast<ThumbJob*>(req->data);
            if(job->upsert) {
                if(job->ok)
                    job->record.thumb = job->target;
                if(!job->self->m_store.UpsertMedia(job->record))
                    LINAS_WARN("媒体入库失败: %s", job->record.path.c_str());
            }
            delete job;
        });
}

void CMediaLibrary::QueuePreviewOnly(const std::string& path, int64_t mtime, uint64_t size) {
    MediaRecord record;
    record.path = path;
    record.mtime = mtime;
    record.size = size;
    record.kind = MediaKind::Image;
    ThumbJob* job = new ThumbJob();
    job->self = this;
    job->record = std::move(record);
    job->needThumb = false;
    job->needDuration = false;
    job->needPreview = true;
    job->upsert = false;
    job->target = ThumbPath(job->record.path, job->record.mtime,
                            static_cast<int64_t>(job->record.size));
    job->req.data = job;

    uv_queue_work(m_app->Loop(), &job->req,
        [](uv_work_t* req) {
            ThumbJob* job = static_cast<ThumbJob*>(req->data);
            std::error_code ec;
            const std::string pv = job->self->PreviewPath(
                job->record.path, job->record.mtime,
                static_cast<int64_t>(job->record.size));
            if(!std::filesystem::exists(pv, ec)) {
                const int pvSize = CConfig::GetInt("Media", "previewSize", 2560);
                if(pvSize > 0) {
                    const int pvQ = CConfig::GetInt("Media", "previewQuality", 87);
                    CThumbnailer::GeneratePreview(job->record.path, pv, pvSize, pvQ);
                }
            }
        },
        [](uv_work_t* req, int) {
            delete static_cast<ThumbJob*>(req->data);
        });
}

void CMediaLibrary::OnScanDone() {
    // 某根本次一条都没扫到，但库里仍有它的条目 → 说明该根本次不可用（掉线/权限），
    // 保留其条目（收藏/标签/AI 结果都在这些行上），不要当作"文件已删除"。
    for(const auto& lib : m_store.ListMediaLibs()) {
        const size_t count = m_rootCounts.count(lib.id) ? m_rootCounts[lib.id] : 0;
        if(count == 0 && lib.count > 0
           && std::find(m_protectedLibs.begin(), m_protectedLibs.end(), lib.id)
                  == m_protectedLibs.end()) {
            m_protectedLibs.push_back(lib.id);
            LINAS_WARN("图库本次未扫到任何文件，保留其索引条目: %s（%s）", lib.name.c_str(),
                       lib.path.c_str());
        }
    }
    size_t removed = 0;
    if(m_incremental && !m_seen.empty())
        removed = m_store.RemoveMissing(m_seen, m_protectedLibs);

    LINAS_INFO("媒体库索引完成：更新 %zu，跳过(未变) %zu，删除(已消失) %zu",
               m_indexed, m_skipped, removed);
    PruneCache();
    PublishScan("done", m_root, m_indexed, m_skipped, removed);
}

LINAS_REGISTER_MODULE("media", CMediaLibrary);

} // namespace linas

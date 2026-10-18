#include "media_library.h"

#include <filesystem>
#include <functional>
#include <iomanip>
#include <sstream>

#include "config.h"
#include "cJSON.h"
#include "event_bus.h"
#include "log.h"
#include "module_registry.h"
#include "thumbnail.h"

namespace linas {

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
    m_root = CConfig::Get("Media", "scanDir", "./media");
    m_interval = static_cast<unsigned>(CConfig::GetInt("Media", "scanInterval", 300));
    m_incremental = CConfig::GetBool("Media", "incremental", true);
    m_thumbDir = CConfig::Get("Media", "thumbDir", "./data/thumbs");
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
    LINAS_INFO("媒体库已就绪，扫描目录=%s 周期=%us 增量=%s 缩略图=%dpx",
               m_root.c_str(), m_interval, m_incremental ? "是" : "否", m_thumbSize);
    return true;
}

void CMediaLibrary::Start() {
    ScanNow();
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
    m_store.Close();
}

bool CMediaLibrary::ReloadSettings(std::string& error) {
    error.clear();
    if(!CConfig::Reload()) {
        error = "重新读取配置文件失败";
        return false;
    }
    const std::string root = CConfig::Get("Media", "scanDir", "./media");
    const unsigned interval = static_cast<unsigned>(CConfig::GetInt("Media", "scanInterval", 300));
    const bool incremental = CConfig::GetBool("Media", "incremental", true);
    const int thumbSize = CConfig::GetInt("Media", "thumbSize", 320);
    const std::string thumbDir = CConfig::Get("Media", "thumbDir", "./data/thumbs");

    const bool rootChanged = (root != m_root);
    m_root = root;
    m_interval = interval;
    m_incremental = incremental;
    m_thumbSize = thumbSize;
    m_thumbDir = thumbDir;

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

    PublishScan("start", m_root, 0, 0, 0);
    m_scanner->Scan(m_root,
        [this](const MediaFile& file) { OnFile(file); },
        [this]() { OnScanDone(); });
}

bool CMediaLibrary::Scanning() const {
    return m_scanner != nullptr && m_scanner->Busy();
}

std::string CMediaLibrary::ThumbPath(const std::string& srcPath) const {
    size_t h = std::hash<std::string>{}(srcPath);
    std::ostringstream name;
    name << m_thumbDir << "/" << std::hex << h << ".png";
    return name.str();
}

void CMediaLibrary::OnFile(const MediaFile& file) {
    m_seen.insert(file.path);

    if(m_incremental) {
        auto it = m_index.find(file.path);
        if(it != m_index.end() && it->second.first == file.mtime
           && it->second.second == file.size) {
            m_skipped++;
            return;
        }
    }

    MediaRecord record = ToRecord(file);
    // 需要工作线程处理的场景：图片/视频生成缩略图，视频/音频探测时长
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
    bool           ok = false;
};

} // namespace

void CMediaLibrary::QueueThumb(MediaRecord record, bool needThumb, bool needDuration) {
    ThumbJob* job = new ThumbJob();
    job->self = this;
    job->record = std::move(record);
    job->needThumb = needThumb;
    job->needDuration = needDuration;
    job->target = ThumbPath(job->record.path);
    job->req.data = job;

    uv_queue_work(m_app->Loop(), &job->req,
        [](uv_work_t* req) {
            ThumbJob* job = static_cast<ThumbJob*>(req->data);
            if(job->needDuration)
                job->record.durationMs = CThumbnailer::ProbeDurationMs(job->record.path);
            if(!job->needThumb)
                return;
            std::error_code ec;
            if(std::filesystem::exists(job->target, ec))
                job->ok = true;
            else
                job->ok = CThumbnailer::Generate(job->record.path, job->target, job->self->m_thumbSize);
        },
        [](uv_work_t* req, int) {
            ThumbJob* job = static_cast<ThumbJob*>(req->data);
            if(job->ok)
                job->record.thumb = job->target;
            job->self->m_store.UpsertMedia(job->record);
            delete job;
        });
}

void CMediaLibrary::OnScanDone() {
    size_t removed = 0;
    if(m_incremental && !m_seen.empty())
        removed = m_store.RemoveMissing(m_seen);

    LINAS_INFO("媒体库索引完成：更新 %zu，跳过(未变) %zu，删除(已消失) %zu",
               m_indexed, m_skipped, removed);
    PublishScan("done", m_root, m_indexed, m_skipped, removed);
}

LINAS_REGISTER_MODULE("media", CMediaLibrary);

} // namespace linas

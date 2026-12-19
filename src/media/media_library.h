#pragma once

#include <atomic>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>

#include "application.h"
#include "media_scanner.h"
#include "metadata.h"
#include "module.h"

namespace linas {

/**
 * 媒体库模块。
 *
 * 周期性扫描配置的媒体目录，识别媒体文件并落库到 sqlite；支持：
 *   * 增量扫描：mtime/size 未变则跳过，源文件消失则删除记录；
 *   * 缩略图：对图片/视频生成 PNG 缩略图（依赖 ffmpeg，可选）。
 *
 * 配置（linas.conf）：
 *   [Database] file          = ./data/linas.db
 *   [Media]    scanDir       = ./media
 *   [Media]    scanInterval  = 300
 *   [Media]    incremental   = true
 *   [Media]    thumbDir      = ./data/thumbs
 *   [Media]    thumbSize     = 320
 */
class CMediaLibrary : public IModule {
public:
    const char* Name() const override { return "media"; }

    bool Init(CApplication& app) override;
    void Start() override;
    void Stop() override;

    /** 立即触发一次扫描（若已在扫描则忽略）。 */
    void ScanNow();
    /**
     * 立即索引单个文件（WebDAV 上传完成后由上传队列触发；幂等）。
     * owner 非空 = 该文件属于该用户（归档到其私有相册）；空 = 共享相册。
     */
    void IndexFile(const std::string& path, const std::string& owner = std::string());

    /** 相册自动归档：把收件箱（[Media] inboxDir）里的媒体按拍摄时间移动到 scanDir/YYYY/MM/ */
    void OrganizeInbox();
    /** 归档子目录（本地时间）：如 "2026/10" */
    static std::string DateSubdir(int64_t ts);
    /** 目标目录下的唯一文件名（已存在则 stem-2.ext、stem-3.ext…） */
    static std::string UniqueName(const std::string& dir, const std::string& name);

    /**
     * 运行时重读 `[Media]` 设置（scanDir/scanInterval/incremental/thumbSize/thumbDir）：
     * 重新读取配置文件、更新参数、重建扫描定时器；scanDir 变化时立即触发一次扫描。
     * 返回 scanDir 是否变化。
     */
    bool ReloadSettings(std::string& error);
    bool Scanning() const;

    /**
     * 看图预览（渐进式 JPEG）的缓存路径。
     * 键包含源文件 mtime/size：文件改动后自然换新缓存，不会读到旧预览。
     * 供 API 层按需生成/命中预览缓存用。
     */
    std::string PreviewPath(const std::string& srcPath, int64_t mtimeSec, int64_t size) const;

    /**
     * 删除某源图的全部缓存文件（缩略图/预览，含历史键版本）。
     * 接口删除图片时调用；源文件被硬盘上强制删除的场景由 PruneCache 兜底。
     * @return 实际删除的文件个数
     */
    size_t RemoveCacheFiles(const std::string& srcPath) const;

    /**
     * 缓存垃圾回收：清理 thumbDir 里不再被索引条目引用的缩略图/预览。
     * 覆盖「硬盘上强制删除/替换文件」留下的孤儿缓存；引用集合在调用线程
     * （事件循环，sqlite 仅此线程访问）从 DB 构建，遍历删除在线程池执行。
     * 近 10 分钟内生成的文件跳过（可能正在生成）。返回删除个数（异步完成）。
     */
    void PruneCache();

    CMetadataStore& Store() { return m_store; }

private:
    void OnFile(const MediaFile& file, int64_t libId = 0);
    void OnScanDone();
    std::string ThumbPath(const std::string& srcPath, int64_t mtimeSec, int64_t size) const;

    /** 缓存文件名前缀（<hash(path)>-）：缩略图/预览共用，按前缀可整组清理 */
    std::string CachePrefix(const std::string& srcPath) const;

    /** 在工作线程中生成缩略图/预览/探测时长，完成后回到事件循环线程落库。 */
    void QueueThumb(MediaRecord record, bool needThumb = true, bool needDuration = false);
    /** 仅补生成预览缓存（图片未变但预览缺失：老库升级/清理后补），不改库。 */
    void QueuePreviewOnly(const std::string& path, int64_t mtime, uint64_t size);

    /** 消费上传队列（linas-share 追加、本进程索引），定时调用 */
    void PumpUploadQueue();

    /** 用户私有相册根（<相册根>/.users；点目录不会被共享相册扫描） */
    std::string UserRoot() const;
    /** 取用户的私有相册 id（未启用/失败 → 0，即共享相册） */
    int64_t LibIdForOwner(const std::string& owner);
    /** 把收件箱里的文件按拍摄时间归档到指定相册根；成功返回归档后的路径 */
    bool ArchiveInto(const std::string& srcPath, const std::string& albumRoot,
                     std::string& outPath, std::string& error);
    /** 清理用户已不存在的私有相册（账号被删后残留） */
    void CleanupOrphanPersonalLibs();

    CApplication*                  m_app = nullptr;
    CMetadataStore                 m_store;
    std::unique_ptr<CMediaScanner> m_scanner;
    uint64_t                       m_scanTimer = 0;
    uint64_t                       m_queueTimer = 0;
    uint64_t                       m_organizeTimer = 0;

    /* 多根扫描：自建相册(lib 0) + 管理员登记的外部图库 */
    struct ScanRoot {
        int64_t     libId = 0;
        std::string path;
    };
    std::vector<ScanRoot>          m_scanQueue;
    size_t                         m_scanIndex = 0;
    int64_t                        m_currentLibId = 0;
    std::map<int64_t, size_t>      m_rootCounts;      // 每个扫描根本次扫到的文件数
    std::atomic<bool>              m_inboxBusy{false};// 收件箱归档任务进行中（避免重入）
    std::vector<int64_t>           m_protectedLibs;   // 本次未扫全的图库（清理时保留）
    void StartNextRoot();
    uint64_t                       m_queueOffset = 0;
    std::string                    m_root;
    unsigned                       m_interval = 300;

    bool                           m_incremental = true;
    std::string                    m_thumbDir;
    int                            m_thumbSize = 320;

    std::map<std::string, std::pair<int64_t, uint64_t>> m_index; // path -> (mtime,size)
    std::set<std::string>          m_missingDims;  // 库里尺寸为空待回填的图片路径
    std::set<std::string>          m_refreshThumbs; // 缩略图键为旧版本待重生成的路径
    std::set<std::string>          m_seen;
    size_t                         m_indexed = 0;
    size_t                         m_skipped = 0;
};

} // namespace linas

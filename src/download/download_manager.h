#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "database.h"
#include "destination.h"
#include "download_task.h"
#include "module.h"
#include "bt_engine.h"

namespace linas {

class CApplication;
class CAuthManager;
class CMediaLibrary;
class CDownloadStore;
class CHttpEngine;
class CMountManager;
class CShareManager;
struct User;

/**
 * 离线下载模块（doc/download_design.md）。
 *
 * 目标位置由 [Download] roots 白名单决定：
 *   @private / share:<名称> / mount:<id>（mount:* = 全部可写本地文件夹）
 * 任务持久化于 download_tasks / download_files，普通用户只见自己的任务，
 * 管理员可见全部。
 *
 * D2：HTTP(S) 直链引擎（CHttpEngine）+ 队列调度 + 暂停/继续/取消/删除。
 * BT 引擎（libtorrent）在 D3 接入；未接入时 BtAvailable() 为 false，
 * 新建 BT 任务返回 503。
 *
 * 配置（linas.conf）见 conf/linas.conf [Download] 段。
 */
class CDownloadManager : public IModule {
public:
    CDownloadManager();
    ~CDownloadManager() override;

    const char* Name() const override { return "download"; }

    bool Init(CApplication& app) override;
    void Start() override;
    void Stop() override;

    /** 打开数据库并建表（Init 与单元测试共用）。 */
    bool Open(const DbConfig& config);

    bool Enabled() const { return m_settings.enabled; }
    /** BT 引擎是否可用（libtorrent 已编译并初始化）。 */
    bool BtAvailable() const { return m_btAvailable; }    /** 传输引擎是否已就绪；false 时 API 拒绝新建任务。 */
    bool EngineReady() const { return m_engineReady; }

    /** 重新读取 [Download] 配置（热重载与单元测试用）。 */
    void ReloadConfig();

    /** 当前用户可写目标位置（按 [Download] roots 白名单过滤）。 */
    std::vector<DownloadRoot> Roots(const User& user) const;

    /**
     * 任务列表（排序/分页）。
     * @param all 仅管理员有效：true = 全部用户，false = 仅自己
     * @param status 空 = 全部状态
     * @param sort id|name|status|progress|size|created|updated|rate
     * @param order asc|desc
     * @param total 非空时回填过滤后的总数
     */
    bool ListTasks(const User& user, bool all, const std::string& status,
                   std::vector<DownloadTask>& out, std::string& error,
                   const std::string& sort = "id", const std::string& order = "desc",
                   int limit = 500, int offset = 0, int* total = nullptr) const;

    enum class TaskAccess { Ok, NotFound, Denied, Error };
    TaskAccess GetTask(const User& user, int64_t id, DownloadTask& out,
                       std::string& error) const;

    /** 新建任务的参数（API → 管理器）。 */
    struct CreateRequest {
        std::string kind;               // bt / http
        std::string source;             // magnet 或 URL
        std::string torrentBase64;      // 可选：上传的 .torrent
        std::string destRoot;           // @private / share:<名称> / mount:<id>
        std::string destPath;           // 目标根内的相对目录
        bool        paused = false;
        bool        sequential = false;
        int64_t     downloadLimit = 0;  // 字节/秒，0 = 不限
        int64_t     uploadLimit = 0;
        bool        seedAfterComplete = false;
        double      seedRatioLimit = -1;   // <0 = 使用全局（0 = 不按分享率）
        int         seedTimeLimit = -1;    // <0 = 使用全局（秒；0 = 不按时间）
        std::string userAgent;             // HTTP 可选：自定义 User-Agent
        std::string referer;               // HTTP 可选：Referer
        std::string sha256;                // 可选：下载完成后的 SHA-256（hex）
        std::string btDataDir;             // BT 可选（管理员）：已下载数据目录。
        // 指定后任务直接在该目录校验/续传（不经过 .linas-downloads 内部暂存，
        // options_json 标记 externalDataDir；完成/删除不会移动或清理该目录）。
        bool        direct = false;        // BT 直下到目标目录（可续传已有文件）
        bool        createFolder = true;   // 多文件种子是否创建同名子文件夹
        bool        resumeExisting = true; // 目标目录已有部分文件时是否续传；false = 从 0 重新下载
    };

    /**
     * 校验并落库（status=queued）；引擎就绪后由调度器接手。
     * 失败时不落库，返回值区分 HTTP 语义（400/403/409/503/507/500）。
     */
    enum class CreateResult { Ok, Invalid, Forbidden, Duplicate, Unavailable, Quota, Error };
    CreateResult CreateTask(const User& user, const CreateRequest& request, int64_t& id,
                            std::string& error);

    /*================ qBittorrent 任务导入（管理员） ================*/

    /** 扫描结果条目（BT_backup 里一对 .torrent + .fastresume）。 */
    struct QbScanItem {
        std::string hash;        // 文件名主干（导入 key）
        std::string infoHash;    // 种子真实 info-hash
        std::string name;
        int64_t     totalBytes = 0;
        int64_t     haveBytes = 0;
        std::string savePath;    // 数据目录（qB fastresume 的 save_path / 应用默认下载目录 / 所选目录）
        int         fileCount = 0;
        bool        hasResume = false;   // 存在可解析的 libtorrent fastresume
        std::string error;       // 非空 = 该条目不可导入
    };
    struct ImportApp {
        std::string id;
        std::string name;
        std::string dir;         // 第一个存在的备份/种子目录
        std::string dataDir;     // 应用默认下载目录（可空）
        std::vector<std::string> dirs;   // 所有存在的候选备份目录
    };
    /** 单条导入结果。 */
    struct QbImportResult {
        std::string hash;
        bool        ok = false;
        int64_t     id = 0;
        std::string name;
        std::string error;
    };

    /** 扫描 qBittorrent 的 BT_backup 目录（成对的 .torrent + .fastresume）。 */
    bool ScanQbDir(const std::string& dir, std::vector<QbScanItem>& out,
                   std::string& error);
    /** 探测本机常见下载工具（qBittorrent/Transmission/Deluge）的备份目录。 */
    std::vector<ImportApp> DetectImportApps() const;
    /** 通用导入扫描：目录内任意 .torrent；有同名 .fastresume 则读出进度与数据目录。
     *  dataDir 非空时用作无 fastresume 种子的数据目录（应用默认下载目录）。 */
    bool ScanImportDir(const std::string& dir, const std::string& dataDir,
                       std::vector<QbScanItem>& out, std::string& error);
    /** 通用导入（管理员）：沿用所选目录原地下载（externalDataDir）。
     *  keys 非空：导入扫描目录内所选条目（有 fastresume 走 qB 保留原位；
     *  否则用 seed 所在目录/dataDir 作为数据目录）；无 keys 时必须给
     *  torrentBase64 或 magnet，数据目录为 dataDir（空则 dir）。 */
    bool ImportGeneric(const User& user, const std::string& dir,
                       const std::string& dataDir,
                       const std::vector<std::string>& keys,
                       const std::string& torrentBase64,
                       const std::string& magnet,
                       const std::string& destRoot,
                       const std::string& destPath,
                       std::vector<QbImportResult>& results,
                       std::string& error);
    /**
     * 导入所选 qB 任务（复用原 fastresume 续传）。要求 qBittorrent 已停止。
     * keepInPlace=false：把 save_path 下该任务的文件移动到新任务暂存目录
     *   （同盘 rename，秒完成且保留 mtime → 免重校验；跨盘报错）。
     * keepInPlace=true：数据保留在原目录（staging 即 save_path），原地续传；
     *   options_json 标记 externalDataDir，完成/删除不移动、不清理该目录。
     */
    bool ImportQbTasks(const User& user, const std::string& dir,
                       const std::vector<std::string>& hashes,
                       const std::string& destRoot, const std::string& destPath,
                       bool keepInPlace,
                       std::vector<QbImportResult>& results, std::string& error);

    /** 暂停 / 继续 / 取消 / 删除（owner 或管理员）。 */
    enum class TaskAction { Ok, NotFound, Denied, Conflict, Unavailable, Error };

    TaskAction PauseTask(const User& user, int64_t id, std::string& error);
    TaskAction ResumeTask(const User& user, int64_t id, std::string& error);
    /**
     * 失败任务重试：清空错误并回到队列。
     * HTTP 从 `.part` 续传；BT 重新加种（resume 保留进度）。
     * 仅 `failed` 状态可重试，其余返回 Conflict。
     */
    TaskAction RetryTask(const User& user, int64_t id, std::string& error);
    /** 取消：中止传输并清理暂存；保留任务记录（status=cancelled）。 */
    TaskAction CancelTask(const User& user, int64_t id, std::string& error);
    /** 删除任务记录；deleteData=true 时同时删除已完成的数据。 */
    TaskAction RemoveTask(const User& user, int64_t id, bool deleteData,
                          std::string& error);

    /**
     * 批量操作（仅当前用户自己的任务）：
     *   pause  = 暂停全部活动任务（queued/downloading/fetching_metadata）
     *   resume = 继续全部可继续任务（paused / failed）
     *   clear  = 删除指定终态任务（status 仅 done/cancelled/failed）
     * @param affected 实际处理的条数
     */
    TaskAction BatchAction(const User& user, const std::string& action,
                           const std::string& status, bool deleteData, int& affected,
                           std::string& error,
                           const std::vector<std::string>& urls = {},
                           bool replace = false);

    /** 单任务限速（字节/秒，0 = 回落到全局限速；BT/HTTP 均即时生效）。 */
    TaskAction SetTaskLimits(const User& user, int64_t id, int64_t downloadLimit,
                             int64_t uploadLimit, std::string& error);

    /** 设置页保存后热应用：重读 [Download] 配置并更新引擎（端口除外，需重启）。 */
    void ApplyRuntimeSettings();

    /**
     * BT 任务追加/替换 tracker（资源少的种子补 peer 用）。
     * urls 为 tracker announce URL 列表；replace=true 时替换全部 tracker。
     * 合并结果持久化在 options_json.extraTrackers，重启后仍生效。
     */
    TaskAction AddTaskTrackers(const User& user, int64_t id,
                               const std::vector<std::string>& urls, bool replace,
                               std::vector<std::string>& mergedOut, std::string& error);

    /** BT 文件选择（运行中亦可）；selected 为文件索引集合，空表示全部取消。 */
    TaskAction SetFileSelection(const User& user, int64_t id,
                                const std::vector<int>& selected, std::string& error);

    /** 读取任务对应的 BT 快照（HTTP 任务或未就绪时返回 false）。 */
    bool GetTorrentSnapshot(int64_t id, CBtEngine::TorrentSnapshot& out) const;
    /** 全局 BT session 状态（GET /api/downloads/session）。 */
    CBtEngine::SessionInfo BtSessionInfo() const;

    /** 管理员修改全局 BT 设置（全局限速/DHT 等；监听端口需重启）。 */
    TaskAction ApplyBtSessionConfig(const User& user, int64_t downloadLimit,
                                    int64_t uploadLimit, int64_t altDownloadLimit,
                                    int64_t altUploadLimit, bool altSpeedEnabled,
                                    bool dht, std::string& error);

private:
    struct Settings {
        bool                     enabled = false;
        std::vector<std::string> roots;
        int                      maxActive = 3;
        int                      maxActivePerUser = 1;
        int                      listenPort = 6881;
        int                      listenPortMax = 6891;
        bool                     dht = true;
        bool                     pex = true;
        bool                     lsd = true;
        bool                     upnp = true;
        bool                     natpmp = true;
        std::string              encryption = "preferred";
        int64_t                  downloadLimit = 0;
        int64_t                  uploadLimit = 0;
        int64_t                  altDownloadLimit = 0;
        int64_t                  altUploadLimit = 0;
        bool                     altSpeedEnabled = false;
        bool                     seedAfterComplete = false;
        double                   seedRatioLimit = 1.0;
        int                      seedTimeLimit = 3600;
        std::string              dataDir = "./data/downloads";
        bool                     defaultSequential = false;
        int64_t                  maxTorrentBytes = 10 * 1024 * 1024;
        bool                     notify = true;   // 完成/失败时经 [Notify] 通道通知
        bool                     autoIndexMedia = true;  // 落点在媒体根下时立即入库
    };

    /** 运行中任务的进度快照（仅事件循环线程访问）。 */
    struct Runtime {
        uint64_t downloaded = 0;
        uint64_t total = 0;
        int64_t  rate = 0;
        int64_t  lastBytes = 0;
        int64_t  lastSample = 0;
        int64_t  lastPersist = 0;
        uint64_t uploaded = 0;
        int      ratio = 0;
        int64_t  uploadRate = 0;
        int64_t  lastResume = 0;
        bool     fromBt = false;
        bool     finalizing = false;
        bool     allSelComplete = false;   // 选中的文件全部下载完成
        bool     filesRepaired = false;    // 本会话已尝试补齐文件清单
        bool     selKnown = false;         // 已取得种子文件选择信息（文件列表已加载）
        uint64_t selDone = 0;              // 选中文件已完成字节（选择总大小为 0 时为 0）
        uint64_t selTotal = 0;             // 选中文件总字节
    };

    void LoadSettings();
    std::vector<ShareRoot> CollectShareRoots(const User& user) const;
    std::vector<MountRoot> CollectMountRoots(const User& user) const;
    /** 任务落位前复核目标权限（本地文件夹可能已被停用/收回授权）。 */
    bool CheckDestAccess(const DownloadTask& task, std::string& error) const;

    bool HasAccess(const User& user, const DownloadTask& task) const;

    /** 调度器每秒：刷新速率/进度 → 每 5 秒落库 → 派发 queued 任务。 */
    void Tick();
    void StartQueued();
    bool StartTask(const DownloadTask& task, std::string& error);

    void OnHttpProgress(int64_t id, uint64_t downloaded, uint64_t total);
    void OnHttpFinished(int64_t id, const std::string& error);

    /*==================== BT（libtorrent） ====================*/
    CBtEngine::Config BtConfig() const;
    CBtEngine::TorrentParams BtParamsOf(const DownloadTask& task) const;
    /** 每秒按快照刷新 BT 任务：元数据/进度/完成/错误。 */
    void RefreshBt();
    /** 磁力元数据到达后落库名称、总大小与文件清单。 */
    bool ApplyBtMetadata(DownloadTask& task,
                         const CBtEngine::TorrentSnapshot& snapshot,
                         std::string& error);
    /** 完成后暂停并移出 session，把暂存目录内容移到目标位置。 */
    void FinalizeBtTask(int64_t id);

    /** 完成后从暂存移动到目标目录（同盘 rename / 跨盘 copy+remove）。 */
    void FinalizeTask(const DownloadTask& task);
    void FailTask(int64_t id, const std::string& error, bool terminal);
    void CleanupStaging(const DownloadTask& task);

    /** 目标根 key → 文件系统根目录（不再校验 ACL：创建时已校验）。 */
    bool ResolveRootPath(const std::string& rootKey, std::filesystem::path& root,
                         std::string& error) const;
    /** 目标根（含 @private 的 <Files.root>/.users/<owner>）。 */
    bool DestRootPath(const DownloadTask& task, std::filesystem::path& root,
                      std::string& error) const;
    /** 目标根 + 相对目录 → 目录（含创建）。 */
    bool EnsureDestDir(const DownloadTask& task, std::filesystem::path& dir,
                       std::string& error) const;
    /**
     * 校验下载内容（options_json 的 sha256；未配置 = 跳过）。
     * 只对单文件有效（HTTP 直链 / 单文件 BT）。
     */
    bool VerifyDigest(const DownloadTask& task, const std::filesystem::path& file,
                      std::string& error) const;

    /** 落位后把最终路径加入文件索引（fs 模块未加载时静默跳过）。 */
    void IndexImported(const DownloadTask& task, const std::filesystem::path& final);
    /** 落点在媒体库根下时立即索引/刮削（media 模块未加载时静默跳过）。 */
    void IndexMedia(const DownloadTask& task, const std::filesystem::path& final);

    /** 重启恢复：活动任务回到队列或直接续传；moving 重新落位。 */
    void Recover();
    void PublishTask(const DownloadTask& task);
    void PublishDone(const DownloadTask& task, const std::string& finalPath);
    void PublishError(const DownloadTask& task, const std::string& error,
                      bool notify = true);

    CApplication*                m_app = nullptr;
    CAuthManager*                m_auth = nullptr;
    CShareManager*               m_shares = nullptr;
    CMountManager*               m_mounts = nullptr;
    CMediaLibrary*               m_media = nullptr;
    CDatabase                    m_db;
    std::unique_ptr<CDownloadStore> m_store;
    std::unique_ptr<CHttpEngine> m_http;
    std::unique_ptr<CBtEngine>   m_bt;
    Settings                     m_settings;
    bool                         m_engineReady = false;
    bool                         m_btAvailable = false;

    uint64_t                     m_tickId = 0;
    std::unordered_map<int64_t, Runtime> m_runtime;
};

} // namespace linas

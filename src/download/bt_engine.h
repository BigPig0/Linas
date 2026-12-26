#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace linas {

/**
 * BitTorrent 引擎（doc/download_design.md §3）。
 *
 * 一个进程内只有一个全局 libtorrent session，运行在独立线程：
 *   - 主线程只通过本类的方法投递命令（加种/暂停/继续/删除/限速/选文件），
 *     绝不直接调用 libtorrent；
 *   - 状态由 BT 线程周期性生成快照（TorrentSnapshot），主线程读拷贝，
 *     调度器每秒取一次写库/发事件；
 *   - 磁力链接的元数据到达、完成/做种完成都通过快照标志反映，避免跨线程回调。
 *
 * 编译期未启用 BT（LINAS_WITH_BT 未定义）时仍可构造本类，但 Init() 返回
 * false、Available() 为 false，管理器据此让 BT 任务返回 503。
 */
class CBtEngine {
public:
    struct Config {
        int         listenPort = 6881;
        int         listenPortMax = 6891;
        bool        dht = true;
        bool        pex = true;
        bool        lsd = true;
        bool        upnp = true;
        bool        natpmp = true;
        std::string encryption = "preferred";   // disabled / preferred / forced
        int64_t     downloadLimit = 0;
        int64_t     uploadLimit = 0;
        int64_t     altDownloadLimit = 0;
        int64_t     altUploadLimit = 0;
        bool        altSpeedEnabled = false;
        std::string dataDir = "./data/downloads";
    };

    /** 添加/恢复一个种子所需的参数。 */
    struct TorrentParams {
        int64_t     id = 0;
        std::string infoHash;        // 已知的 v1 hex（可空）
        std::string magnet;          // 磁力链接（torrentPath 为空时使用）
        std::string torrentPath;     // .torrent 文件（可空）
        std::string resumePath;      // <dataDir>/resume/<id>.fastresume（可空）
        std::string savePath;        // 暂存目录 <根>/.linas-downloads/<id>
        std::string name;            // 展示名（磁力 dn 提示）
        bool        sequential = false;
        bool        paused = false;
        bool        seedAfterComplete = false;
        double      seedRatioLimit = 1.0;
        int         seedTimeLimit = 3600;   // 秒；0 = 不按时间
        int64_t     downloadLimit = 0;      // 字节/秒；0 = 不限
        int64_t     uploadLimit = 0;
        std::vector<int> selectedFiles;     // 空 = 全部
        std::vector<std::string> extraTrackers; // 追加 tracker（任务持久化在 options_json）
        bool        replaceTrackers = false;    // true = 用 extraTrackers 替换全部 tracker
        bool        direct = false;             // 直下到 savePath：按 createSubfolder 重排文件路径
        bool        createSubfolder = true;     // 多文件种子创建同名子文件夹（direct 模式）
        bool        resumeExisting = true;      // false = 不校验已有文件，从 0 重新下载
        std::string layoutName;                 // 子文件夹名（清洗后的任务名）
    };

    struct FileInfo {
        int         index = 0;
        std::string path;
        int64_t     size = 0;
        int64_t     downloaded = 0;
        bool        selected = true;
    };

    struct PeerInfo {
        std::string address;
        std::string client;
        int64_t     downloadRate = 0;
        int64_t     uploadRate = 0;
        int64_t     downloaded = 0;
        int64_t     uploaded = 0;
        int         progress = 0;          // 千分比
        bool        seed = false;
    };

    /** BT 线程生成的只读快照。 */
    struct TorrentSnapshot {
        int64_t     id = 0;
        std::string infoHash;
        std::string name;
        std::string state;           // checking/downloading/finished/paused/queued
        std::string error;

        int64_t     totalBytes = 0;
        int64_t     downloadedBytes = 0;
        int64_t     uploadedBytes = 0;
        int64_t     downloadRate = 0;
        int64_t     uploadRate = 0;
        int         progress = 0;    // 0..1000
        int64_t     etaSeconds = -1;
        int         ratio = 0;       // ×1000

        bool        hasMetadata = false;
        bool        finished = false;     // 选中文件全部下载完成
        bool        seedDone = false;     // 做种达到分享率/时间上限
        bool        paused = false;

        std::vector<std::string> trackers;
        std::vector<FileInfo>    files;
        std::vector<PeerInfo>    peers;
    };

    /** 种子文件静态信息（创建任务时校验/去重/命名用）。 */
    struct TorrentMeta {
        std::string infoHash;       // v1 hex
        std::string name;
        int64_t     totalBytes = 0;
        int         fileCount = 0;
    };

    /** qBittorrent 等外部客户端的 fastresume 静态信息（导入扫描用）。 */
    struct QbResumeInfo {
        std::string infoHash;       // v1 hex
        std::string name;
        int64_t     totalBytes = 0;
        int         fileCount = 0;
        std::string savePath;       // resume 里的 save_path（qB 数据目录）
        int64_t     haveBytes = 0;  // 按 pieces 位图估算的已下载字节
        std::vector<std::string> files;   // 每个文件的绝对路径（导入移动用）
        /** 每个文件相对 save_path 的路径、大小与完成状态（预选文件用）。 */
        struct FileState {
            std::string relPath;
            int64_t     size = 0;
            bool        complete = false;
        };
        std::vector<FileState> fileStates;
    };

    /** 解析 .torrent 文件；不依赖 session，可在主线程调用。 */
    bool InspectTorrent(const std::string& path, TorrentMeta& out, std::string& error) const;
    /** 解析磁力链接（拿 v1 info-hash 与 dn 名称）；不依赖 session。 */
    bool InspectMagnet(const std::string& magnet, TorrentMeta& out, std::string& error) const;
    /** 解析 fastresume + .torrent（qBittorrent 导入扫描）；不依赖 session。 */
    bool InspectResume(const std::string& resumePath, const std::string& torrentPath,
                       QbResumeInfo& out, std::string& error) const;

    /** 全局 session 状态（GET /api/downloads/session）。 */    struct SessionInfo {
        bool        available = false;
        std::string version;
        int         listenPort = 0;
        int         connections = 0;
        int         torrents = 0;
        std::string externalIp;    // 观测到的外部地址（external_ip_alert）
        std::string natLog;        // UPnP/NAT-PMP 映射结果（端口测试用）
        int         dhtNodes = -1; // DHT 路由表节点数（-1 = 未知）
        int64_t     downloadRate = 0;
        int64_t     uploadRate = 0;
        int64_t     downloadLimit = 0;   // 当前生效（含备用限速）
        int64_t     uploadLimit = 0;
        int64_t     altDownloadLimit = 0;
        int64_t     altUploadLimit = 0;
        bool        altSpeed = false;
        bool        dht = false;
        bool        lsd = false;
        bool        upnp = false;
        bool        natpmp = false;
    };

    CBtEngine();
    ~CBtEngine();

    CBtEngine(const CBtEngine&) = delete;
    CBtEngine& operator=(const CBtEngine&) = delete;

    /** 启动 BT 线程与全局 session；未编译 BT 时返回 false。 */
    bool Init(const Config& config, std::string& error);
    void Shutdown();

    bool Available() const;
    int  ListenPort() const;

    /** 应用全局配置（限速/DHT/LSD/UPnP/NAT-PMP；端口变更需重启）。 */
    void ApplyConfig(const Config& config);

    /**
     * 添加（或恢复）一个种子。会先在调用线程解析磁力/种子文件，
     * 解析失败立即返回 false（无需等待 BT 线程）。
     */
    bool Add(const TorrentParams& params, std::string& error);

    /** 运行中更新限速/顺序下载/文件选择（先于 Add 调用时忽略）。 */
    void Update(const TorrentParams& params);

    void Pause(int64_t id);
    /** 暂停并等待 libtorrent 真正停下来（完成移动前调用），超时返回 false。 */
    bool PauseAndWait(int64_t id, std::string& error, int timeoutMs = 5000);
    void Resume(int64_t id);
    void Remove(int64_t id, bool deleteFiles);

    void SetFileSelection(int64_t id, const std::vector<int>& selected);
    void SetLimits(int64_t id, int64_t downloadLimit, int64_t uploadLimit);
    /** 追加/替换任务的 tracker（资源少的种子补 peer 用）；完成后触发 save resume。 */
    void AddTrackers(int64_t id, const std::vector<std::string>& urls, bool replace);

    /** 读取单个任务快照；不存在返回 false。 */
    bool Snapshot(int64_t id, TorrentSnapshot& out) const;
    /** 读取全部任务快照。 */
    std::vector<TorrentSnapshot> Snapshots() const;

    SessionInfo Info() const;

    /** 保存 resume 数据（暂停/退出时）；SaveAllResume 会短暂等待写完。 */
    void SaveResume(int64_t id);
    void SaveAllResume();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace linas

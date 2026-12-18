#pragma once

#include <atomic>
#include <chrono>
#include <mutex>
#include <fstream>
#include <map>
#include <set>

#include <cJSON.h>
#include <memory>
#include <string>
#include <vector>

#include "auth_manager.h"
#include "i_driver.h"
#include "backup_manager.h"
#include "geo_index.h"
#include "share_links.h"
#include "zip_stream.h"
#include "share_manager.h"
#include "webdav_share.h"
#include "i_http.h"
#include "i_ws.h"
#include "metadata.h"
#include "metrics_bucket.h"
#include "module.h"
#include "fs_notify.h"

namespace linas {

class CApplication;
class CFileService;
class CSyncService;
struct SyncDevice;

/**
 * Web API 模块：基于 uvNetPlus HTTP 服务端的 REST 接口。
 *
 * 公开接口：
 *   GET  /api/health              健康检查
 *   POST /api/login               登录（返回会话令牌）
 *   POST /api/logout              注销
 * 受保护接口（默认需要 Authorization: Bearer <token>）：
 *   GET  /api/disks               磁盘列表
 *   GET  /api/media?limit=&offset= 媒体列表
 *   GET  /api/users               用户列表
 *
 * 鉴权中间件：除公开接口外，未通过令牌校验的请求一律返回 401。
 *
 * 配置（linas.conf）：
 *   [Web]      host         = 0.0.0.0
 *   [Web]      port         = 8080
 *   [Web]      authRequired = true
 *   [Web]      sessionTtl   = 86400
 *   [Database] file         = ./data/linas.db
 */
class CApiServer : public IModule {
public:
    const char* Name() const override { return "webapi"; }

    bool Init(CApplication& app) override;
    void Start() override;
    void Stop() override;

    /** 去重扫描的一个根（工作线程需要，故置于 public） */
    struct DedupRoot {
        std::string path;        // 规范化后的根目录
        ShareDef    share;       // 删除时进该根的 .linas-trash
    };

    /** 一组内容相同的文件（工作线程/测试需要，故置于 public） */
    struct DedupGroup {
        std::string              hash;      // SHA-1（hex）
        uint64_t                 size = 0;
        std::vector<std::string> paths;
    };

private:
    struct UploadState;

    void Handle(uvNetPlus::Http::CHttpMsg& msg,
                uvNetPlus::Http::CHttpResponse& response);

    /*================ 嵌入式 WebDAV（linas-web 同端口 /dav）================*/
    bool IsDavPath(const std::string& path) const;
    std::string DavPrefix(const std::string& path) const;
    std::string DavRelativePath(const std::string& path) const;
    bool DavAuthorize(const uvNetPlus::Http::CHttpMsg& msg,
                      uvNetPlus::Http::CHttpResponse& response);
    void HandleDav(uvNetPlus::Http::CHttpMsg& msg,
                   uvNetPlus::Http::CHttpResponse& response);
    bool HandleDavPutHeaders(uvNetPlus::Http::CHttpMsg& msg,
                             uvNetPlus::Http::CHttpResponse& response);
    void HandleLogin(uvNetPlus::Http::CHttpMsg& msg,
                     uvNetPlus::Http::CHttpResponse& response);
    void HandleLogout(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                      uvNetPlus::Http::CHttpResponse& response);
    void HandleRefresh(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                       uvNetPlus::Http::CHttpResponse& response);

    /** 鉴权中间件：从请求中提取并校验令牌；成功时输出用户。 */
    bool Authorize(uvNetPlus::Http::CHttpMsg& msg, const std::string& query, User& out);
    /** 校验媒体票据（短时凭据，仅用于 GET） */
    bool AuthorizeTicket(const std::string& ticket, User& out);

    /** 授权：按角色判断是否有权访问该路径/方法。 */
    static bool HasAccess(const User& user, const std::string& path,
                          uvNetPlus::Http::METHOD method);

    /** 存储健康接口（磁盘 SMART / 健康汇总）。 */
    void HandleStorage(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                       const std::string& query, uvNetPlus::Http::CHttpResponse& response);

    /** 远程存储挂载（OpenList 式）：管理 + 浏览/上传/下载/改名/删除/复制。 */
    void HandleMounts(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                      const std::string& query, uvNetPlus::Http::CHttpResponse& response);
    /** 挂载上传：请求头阶段接管请求体（临时文件），完成后由 HandleMounts 落位。 */
    bool HandleMountUploadHeaders(uvNetPlus::Http::CHttpMsg& msg,
                                  uvNetPlus::Http::CHttpResponse& response);
    /** 挂载文件下载（Range/分块泵），HandleMounts 与公开链接共用。 */
    void ServeMountFile(const MountInfo& mount, const std::string& driverPath,
                        const uvNetPlus::Http::CHttpMsg& msg,
                        uvNetPlus::Http::CHttpResponse& response);
    /** 公开挂载分享链接：/s/m/<token>?password=&... */
    void HandleMountPublicLink(const uvNetPlus::Http::CHttpMsg& msg,
                               uvNetPlus::Http::CHttpResponse& response);

    /** 离线下载（BT / HTTP）：目标位置、任务列表/详情、新建任务。 */
    void HandleDownloads(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                         const std::string& query, uvNetPlus::Http::CHttpResponse& response);

    /** 系统状态：版本/运行时长/模块/配置摘要/服务端口（仅管理员）。 */
    void HandleSystem(uvNetPlus::Http::CHttpResponse& response);

    /** 数据库诊断/维护：GET 概要；POST {action:check|optimize|vacuum}（仅管理员）。 */
    void HandleSystemDb(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                        uvNetPlus::Http::CHttpResponse& response);
    /** 每日维护：PRAGMA optimize + quick_check + 缩略图缺失统计（事件循环内执行）。 */
    void RunDbMaintenance(bool deep);

    /** 日志尾部（仅管理员；lines ≤ 500，防目录穿越）。 */
    void HandleLogs(const std::string& query, uvNetPlus::Http::CHttpResponse& response);

    /** 共享现状（配置 + 逐服务可见性；不依赖本进程是否加载 share 模块）。 */
    void HandleShares(uvNetPlus::Http::CHttpResponse& response);
    /** 共享增删改/设置后，通过 privd 同步外部 FTP/SFTP/SMB 服务的 enable/disable/restart。 */
    void ScheduleShareServiceSync(const std::vector<std::string>& services,
                                  bool restartAfterSync = false);
    /** 组管理与功能/资源 ACL（管理员）。 */
    void HandleGroups(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                      const std::string& query, uvNetPlus::Http::CHttpResponse& response);
    void HandlePermissions(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                           const std::string& query, uvNetPlus::Http::CHttpResponse& response);

    /**
     * 运行时设置：GET 返回可在线修改项与当前值（含需重启项说明）；
     * POST 校验 → 写回配置文件（保留其余内容）→ 热应用（媒体扫描/会话 TTL/存储周期）。
     */
    void HandleSettings(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                        uvNetPlus::Http::CHttpResponse& response);

    /** 健康检查增强（公开）：status=ok|degraded + 各组件摘要 */
    void HealthSummary(cJSON* root);

    /**
     * Prometheus 文本指标：GET /metrics（凭据：Bearer <会话令牌> 或 [Web] metricsToken；
     * 未配置 metricsToken 时必须带有效会话令牌）。请求计数按「方法+归一化路径+状态」累计。
     */
    void HandleMetrics(uvNetPlus::Http::CHttpResponse& response);
    /** 请求计数（在 Handle 末尾调用；path 已归一化） */
    /** 记录一次请求（计数 + 耗时直方图；durationMs 为处理耗时） */
    void CountRequest(const std::string& method, const std::string& path, int status,
                      int64_t durationMs = 0);
    /**
     * 需重启项的优雅重启（仅管理员）：POST /api/settings/restart
     * body: {"target":"share"|"web"|"all"}；share 立即重启 FTP/WebDAV/SFTP/SMB 监听，
     * web 在应答后延迟重启 HTTP 监听（客户端需重连）。
     */
    void HandleRestart(const uvNetPlus::Http::CHttpMsg& msg,
                       uvNetPlus::Http::CHttpResponse& response);
    /** 创建并监听 HTTP 服务（Start 与重启共用） */
    void StartWebServer();
    /** 当前对外协议（http / https） */
    std::string Scheme() const { return m_tls ? "https" : "http"; }
    /** 关闭后重建 HTTP 监听（延迟执行，避免打断当前应答） */
    void RestartWebServer();

    /**
     * 带 Range 的大文件响应（媒体原文件/文件下载共用）：
     * 支持 `Range: bytes=a-b` / `bytes=a-` / `bytes=-n` → 206 + Content-Range，
     * 非法区间 → 416；按发送队列积压做背压，不整体读入内存。
     */
    void ServeFileWithRange(const uvNetPlus::Http::CHttpMsg& msg,
                            uvNetPlus::Http::CHttpResponse& response,
                            const std::string& fsPath, const std::string& contentType,
                            const std::string& disposition = std::string(),
                            uint64_t bytesPerSec = 0);

    /**
     * 生效的 HTTP 下载限速（字节/秒）：用户级 downloadKbps 与全局
     * [Web] downloadMaxBytesPerSec 中更严者；两者都为 0 = 不限。
     */
    uint64_t EffectiveDownloadLimit(const std::string& username) const;

    /**
     * 生效的 HTTP 上传限速（字节/秒）：用户级 uploadKbps 与全局
     * [Web] uploadMaxBytesPerSec 中更严者；两者都为 0 = 不限。
     * 结果写入 msg.uploadBytesPerSec 由 uvnetplus 在请求体阶段强制。
     */
    uint64_t EffectiveUploadLimit(const std::string& username) const;

    /*================ 文件管理器（按共享 + 权限）================*/
    /** GET /api/files?share=&path= 列目录；DELETE /api/files?share=&path= 删除 */
    void HandleFiles(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                     const std::string& query, uvNetPlus::Http::CHttpResponse& response);
    /** GET /api/files/zip?share=&path= 流式打包下载目录（不落盘） */
    void HandleFilesZip(const uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                        uvNetPlus::Http::CHttpResponse& response);
    /** GET /api/files/download?share=&path= （带 Range） */
    void HandleFileDownload(const uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                            uvNetPlus::Http::CHttpResponse& response);
    /** 历史版本：列表 / 下载 / 恢复（/api/files/versions*）。 */
    void HandleFilesVersions(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                             const std::string& query,
                             uvNetPlus::Http::CHttpResponse& response);
    /** GET /api/files/search?q=&share=&path=&type=&limit=&offset= 文件检索。 */
    void HandleFilesSearch(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                           uvNetPlus::Http::CHttpResponse& response);
    /** 收藏/最近/活动/条目详情/统计（/api/files/{favorite,favorites,recent,entry,activity,stats}）。 */
    void HandleFilesUserData(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                             const std::string& query,
                             uvNetPlus::Http::CHttpResponse& response);
    /** POST /api/fs/reindex?share= 管理员重建某个根的文件索引。 */
    void HandleFsReindex(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                         uvNetPlus::Http::CHttpResponse& response);
    /** GET /api/fs/browse?path= 管理员浏览服务器目录（路径选择弹窗用）。
     *  path 为空时返回起始视图：Windows = 此电脑（盘符列表），Linux = 用户 home。 */
    void HandleFsBrowse(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                        uvNetPlus::Http::CHttpResponse& response);
    /** 上传：在请求头阶段接管请求体（流式写盘），完成时改名落位 */
    bool HandleUploadHeaders(uvNetPlus::Http::CHttpMsg& msg, uvNetPlus::Http::CHttpResponse& response);
    /** 分块上传：PATCH /api/files/upload/{id}?offset= 的请求体接管。 */
    bool HandleChunkUploadHeaders(uvNetPlus::Http::CHttpMsg& msg,
                                  uvNetPlus::Http::CHttpResponse& response);
    /** 分块上传：init / complete / cancel 与 PATCH 完成后的偏移更新。 */
    void HandleUploadSession(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                             const std::string& query,
                             uvNetPlus::Http::CHttpResponse& response);
    void HandleChunkUploadComplete(const UploadState& state,
                                   uvNetPlus::Http::CHttpResponse& response);

    /*================ 同步（P4）================*/
    /** /api/sync/v1 全部分派（设备令牌或用户会话鉴权）。 */
    void HandleSync(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                    const std::string& query,
                    uvNetPlus::Http::CHttpResponse& response);
    /** 用户会话或同步设备令牌 → 用户（设备令牌仅用于文件/同步接口）。
     *  deviceOut 非空时回传命中的设备（会话登录时为默认值），供同步写方向校验。 */
    bool AuthorizeUserOrDevice(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                               User& out, SyncDevice* deviceOut = nullptr);
    /**
     * 同步方向强制：设备令牌写入命中 direction=down 或只读共享的配对 → 403。
     * rootKey/relPath 为文件服务根坐标；会话登录（无设备）直接放行，返回 true。
     */
    bool SyncWriteGate(const SyncDevice& device, const std::string& rootKey,
                       const std::string& relPath, uvNetPlus::Http::CHttpResponse& response);
    /** 设备令牌 → 设备与用户；失败已写 401。 */
    bool SyncDeviceAuth(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                        SyncDevice& device, User& user,
                        uvNetPlus::Http::CHttpResponse& response);
    /** 解析共享与相对路径（含 .. 防护）；失败已写应答并返回 false */
    bool ResolveSharePath(const User& user, const std::string& shareName,
                          const std::string& relPath, bool write, ShareDef& share,
                          std::string& fsPath, uvNetPlus::Http::CHttpResponse& response,
                          int permission = 0);
    /** "share" 查询参数 → 文件服务根键/owner（旧 @lib 一律返回 false）。 */
    static bool MapShareToFsRoot(const User& user, const std::string& shareName,
                                 std::string& rootKey, std::string& owner);

    /*================ 首次启动引导 ================*/
    /** GET /api/bootstrap（是否需要引导） / POST /api/bootstrap（创建首个管理员） */
    void HandleBootstrap(uvNetPlus::Http::CHttpMsg& msg, uvNetPlus::Http::CHttpResponse& response);

    /*================ 分享链接 ================*/
    /** GET/POST/DELETE /api/share-links（登录用户；普通用户仅限自己创建的） */
    void HandleShareLinks(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                          uvNetPlus::Http::CHttpResponse& response);
    /**
     * 公开访问（无需账号）：GET/POST /s/<token>（浏览/口令），
     * GET /s/<token>/download?path=&pw= （含 Range）。只读，且限制在链接子树内。
     */
    void HandlePublicLink(uvNetPlus::Http::CHttpMsg& msg, uvNetPlus::Http::CHttpResponse& response);
    /** 按名查找共享（以磁盘配置为准）；未找到返回 false */
    bool FindShareByName(const std::string& name, ShareDef& out);
    /** 渲染公开页面（文件或目录） */
    std::string RenderPublicPage(const CShareLinks::Link& link, const ShareDef& share,
                                 const std::string& relPath, const std::string& token,
                                 const std::string& pwQuery, const std::string& message);

    /*================ 外部图库（管理员登记 + 按用户授权）================*/
    /** /api/media/libs（列表/新建/删除）与 /api/media/libs/<id>/users（授权） */
    void HandleMediaLibs(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                         const std::string& query, uvNetPlus::Http::CHttpResponse& response);
    /** 当前请求的用户是否有权访问某图库（-1 表示媒体不存在） */
    bool CanAccessLib(int64_t libId);
    /** 校验某个媒体路径是否可访问（不存在返回 404，越权返回 403，成功返回 true） */
    bool CheckMediaPathAccess(const std::string& fsPath, bool byThumb,
                              uvNetPlus::Http::CHttpResponse& response);

    /*================ 影视库（电影/剧集/进度）================*/
    /** /api/videos*（列表/剧集/详情/进度/封面/播放/字幕/重扫） */
    void HandleVideos(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                      const std::string& query, uvNetPlus::Http::CHttpResponse& response);

    /*================ 远程桌面（RustDesk 客户端 API + 管理页）================*/
    /**
     * 独立监听 RustDesk 客户端 API（[RDesk] apiPort，默认 21114）。
     * 与 linas-web 自身的 /api/login 冲突，故必须单独端口；鉴权复用 CAuthManager。
     */
    void StartRdeskApi();
    void HandleRdeskApi(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                        uvNetPlus::Http::CHttpResponse& response);
    /** 管理页：GET /api/rdesk/peers（设备列表 + 在线状态 + 客户端配置提示） */
    void HandleRdeskPeers(uvNetPlus::Http::CHttpResponse& response);
    /** 管理页：GET /api/rdesk/addressbook（当前用户的官方地址簿 peers） */
    void HandleRdeskAddressBook(uvNetPlus::Http::CHttpResponse& response);
    /** Bearer 令牌校验（RustDesk 客户端 API 用） */
    bool RdeskAuthorize(const uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                        User& out);
    bool EnsureRdeskAbTable();
    bool EnsureRdeskCredTable();
    void HandleRdeskCredentials(uvNetPlus::Http::CHttpMsg& msg,
                                uvNetPlus::Http::CHttpResponse& response);
    void HandleRdeskOwner(uvNetPlus::Http::CHttpMsg& msg,
                          uvNetPlus::Http::CHttpResponse& response);
    void HandleRdeskAlias(uvNetPlus::Http::CHttpMsg& msg,
                          uvNetPlus::Http::CHttpResponse& response);
    /** 管理页：POST /api/rdesk/peers/delete（注册表设备移除，owner 本人或管理员） */
    void HandleRdeskPeersDelete(uvNetPlus::Http::CHttpMsg& msg,
                                uvNetPlus::Http::CHttpResponse& response);
    /** 管理页：POST /api/rdesk/addressbook/delete（当前用户地址簿移除设备） */
    void HandleRdeskAddressBookDelete(uvNetPlus::Http::CHttpMsg& msg,
                                      uvNetPlus::Http::CHttpResponse& response);
    void HandleRdeskConfig(uvNetPlus::Http::CHttpMsg& msg,
                           uvNetPlus::Http::CHttpResponse& response);
    void HandleRdeskRegenKey(uvNetPlus::Http::CHttpMsg& msg,
                             uvNetPlus::Http::CHttpResponse& response);

    /*================ 媒体：AI 识别结果（外部 AI 通过 API 回写）================*/
    /** /api/ai/{models,media,results,stats} */
    void HandleAi(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                  const std::string& query, uvNetPlus::Http::CHttpResponse& response);
    /** 清理所有根的过期回收站（[Share] trashRetentionDays） */
    int PruneTrashes(bool verbose);
    /** /api/media/people（列表）/ /api/media/people/<id>（改名/合并） */
    void HandlePeople(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                      const std::string& query, uvNetPlus::Http::CHttpResponse& response);

    /*================ 媒体：转封装 ================*/

    /** POST /api/media/remux {path} → 后台把音视频流转成 mp4（202） */
    void HandleRemux(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                     uvNetPlus::Http::CHttpResponse& response);

    /*================ 媒体：重复文件检测 ================*/

    /** POST /api/media/dedup/scan（启动后台扫描）、GET /api/media/dedup（状态/结果） */
    void HandleDedup(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                     const std::string& query, uvNetPlus::Http::CHttpResponse& response);
    /** 当前用户可见的去重范围：相册 + 公共空间 + 私人空间 + 可读共享 */
    std::vector<DedupRoot> DedupRootsFor(const User& user);
    /** 启动一次后台扫描（已有在跑则忽略并返回 false） */
    bool StartDedupScan(const User& user);
    /** 删除重复文件中的指定项（优先移入所属共享的回收站） */
    bool RemoveDuplicate(const std::string& fsPath, std::string& error);

    /*================ 媒体：收藏与标签 ================*/
    /** POST /api/media/favorite {path,favorite}；POST /api/media/tags {path,tags[]} */
    void HandleMediaMeta(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                         const std::string& query, uvNetPlus::Http::CHttpResponse& response);

    /*================ 认证增强：会话 / API Token / 2FA ================*/
    void HandleSessions(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                        uvNetPlus::Http::CHttpResponse& response);
    void HandleApiTokens(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                         uvNetPlus::Http::CHttpResponse& response);
    void HandleTwoFactor(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                         uvNetPlus::Http::CHttpResponse& response);
    void HandleLogin2FA(uvNetPlus::Http::CHttpMsg& msg, uvNetPlus::Http::CHttpResponse& response);

    /*================ 备份：浏览 / 下载 / 恢复 ================*/
    /** GET /api/backup/browse?task=&version=&path= */
    void HandleBackupBrowse(const std::string& query, uvNetPlus::Http::CHttpResponse& response);
    /** GET /api/backup/download?task=&version=&path=（带 Range） */
    void HandleBackupDownload(const uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                              uvNetPlus::Http::CHttpResponse& response);
    /** POST /api/backup/restore {task,version,paths[],target?,overwrite?}（后台执行） */
    void HandleBackupRestore(uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                             uvNetPlus::Http::CHttpResponse& response);

    /*================ 回收站 ================*/
    /** GET /api/trash?share= 列表；POST /api/trash/restore；POST /api/trash/purge */
    void HandleTrash(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                     const std::string& query, uvNetPlus::Http::CHttpResponse& response);

    /** 媒体原文件：GET /api/media/file?path= （限制在媒体扫描目录内） */
    void ServeMediaFile(const uvNetPlus::Http::CHttpMsg& msg, const std::string& query,
                        uvNetPlus::Http::CHttpResponse& response);

    /** 容量/索引趋势：历史采样（GET /api/metrics/history?hours=&points=） */
    void HandleMetricHistory(const std::string& query, uvNetPlus::Http::CHttpResponse& response);
    /** 采样一次（容量/索引），按保留期清理；由定时器驱动 */
    void SampleMetrics();

    /** 请求路径归一化（避免指标基数爆炸） */
    static std::string NormalizePath(const std::string& path);

    /** 审计导出（仅管理员）：GET /api/audit/export?format=csv&from=&limit= */
    void HandleAuditExport(const std::string& query, uvNetPlus::Http::CHttpResponse& response);
    /** 立即按保留期清理审计（仅管理员）：POST /api/audit/prune */
    void HandleAuditPrune(uvNetPlus::Http::CHttpResponse& response);

    /** 审计日志（仅管理员）：GET /api/audit?limit=&offset=&user= */
    void HandleAudit(const std::string& query, uvNetPlus::Http::CHttpResponse& response);

    /** 审计统计（图表用，仅管理员）：GET /api/audit/stats?days=14 */
    void HandleAuditStats(const std::string& query, uvNetPlus::Http::CHttpResponse& response);

    /** 记录一条管理操作审计（用户/动作/对象/结果/详情；来源 IP 由请求头或空） */
    void AuditAdmin(const std::string& action, const std::string& target, bool ok,
                    const std::string& detail = "");

    /** 备份任务（列表/新增/修改/删除/立即执行；仅管理员）。 */
    void HandleBackup(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                      const std::string& query, uvNetPlus::Http::CHttpResponse& response);

    /** 用户管理接口（仅管理员）。 */
    void HandleUsers(uvNetPlus::Http::CHttpMsg& msg, const std::string& path,
                     const std::string& query, uvNetPlus::Http::CHttpResponse& response);

    /** 提供静态前端资源（非 /api 路径）。 */
    void ServeStatic(const std::string& path,
                     const uvNetPlus::Http::CHttpMsg& msg,
                     uvNetPlus::Http::CHttpResponse& response);
    /** 静态大文件分块流式发送（超过 [Web] staticStreamMinBytes 时避免整读进内存）。 */
    void ServeStaticStream(const std::string& file, uint64_t size,
                           const std::string& contentType, const std::string& extra,
                           bool webClient, uvNetPlus::Http::CHttpResponse& response);
    /** 提供媒体缩略图字节流。 */
    void ServeThumb(const std::string& query, uvNetPlus::Http::CHttpResponse& response);

    /**
     * 看图预览（渐进式 JPEG）：/api/media/preview?src=<原始路径>。
     * 缓存命中直接发；未生成时转后台线程生成（不阻塞事件循环），失败回退原图。
     */
    void ServePreview(const std::string& query, uvNetPlus::Http::CHttpResponse& response);

    /**
     * 预览图尺寸（只读文件头，几十字节 JSON {w,h}）：
     * /api/media/preview-meta?src=<原始路径>。前端在图片字节到达前即可算出铺满比例。
     */
    void ServePreviewMeta(const std::string& query, uvNetPlus::Http::CHttpResponse& response);

    /** WebSocket：连接建立回调（用于推送任务进度）。 */
    void OnWebSocket(uvNetPlus::WebSocket::CWebSocket& ws,
                     uvNetPlus::WebSocket::CWebSocketMsg& msg);
    void RemoveWsClient(uvNetPlus::WebSocket::CWebSocket* ws);
    /** 同步 WS（/ws/sync）：设备令牌订阅 fs.change 推送。 */
    void RemoveSyncClient(uvNetPlus::WebSocket::CWebSocket* ws);
    void PushSyncChange(const std::string& payload);
    void Broadcast(const std::string& topic, const std::string& payload);

    /** 当前请求的审计上下文（请求在事件循环线程内串行处理） */
    std::string                                  m_currentUser;
    std::string                                  m_currentRole;
    /*---------- HTTPS（[Web] tls=true）----------*/
    bool                                         m_tls = false;
    std::string                                  m_tlsCert;
    std::string                                  m_tlsKey;
    std::string                                  m_tlsCa;
    int                                          m_tlsRedirectPort = 0;
    std::shared_ptr<uvNetPlus::Http::CHttpServer> m_redirectServer;
    std::string                                  m_currentToken;      // 当前请求的令牌（会话/Token）
    std::string                                  m_clientIp;

    CApplication*                                m_app = nullptr;
    CFileService*                                m_fs = nullptr;
    CSyncService*                                m_sync = nullptr;
    std::unique_ptr<IRootPolicy>                 m_fsPolicy;
    std::shared_ptr<uvNetPlus::Http::CHttpServer> m_server;
    /** RustDesk 客户端 API（独立端口，默认 21114；登录/地址簿） */
    std::shared_ptr<uvNetPlus::Http::CHttpServer> m_rdeskServer;
    CDatabase                                    m_rdeskDb;   // rdesk_peer / rdesk_ab（共享 sqlite）
    /** rdesk 数据连接：rdesk 模块同进程时复用其连接（单连接），否则回落 m_rdeskDb。 */
    CDatabase* RdeskDb();
    CMetadataStore                               m_store;
    /** 数据库健康缓存（每日维护/手动检查更新；health 只读缓存） */
    struct DbHealth {
        bool        ok = true;
        std::string quickCheck = "pending";
        int64_t     checkedAt = 0;
        long long   missingThumbs = -1;   // -1 = 未检查
        long long   thumbsChecked = 0;
        int64_t     thumbsCheckedAt = 0;
    };
    DbHealth                                     m_dbHealth;
    uint64_t                                     m_dbMaintTimer = 0;
    std::string                                  m_host = "0.0.0.0";
    int                                          m_port = 8080;
    bool                                         m_authRequired = true;
    int                                          m_sessionTtl = 86400;
    std::string                                  m_metricsToken;   // [Web] metricsToken（可空）
    CGeoIndex                                    m_geo;            // 离线反向地理编码（可空）
    CShareLinks                                  m_links;      // 分享链接（独立表）

    /*---------- 挂载 → Linas 文件「转存」任务（内存态，轮询进度） ----------*/
    struct MountSaveJob {
        std::string kind;      // save（挂载 → Linas）/ push（Linas → 挂载）
        std::string user;
        std::string name;      // 最终文件名
        std::string source;    // 源：挂载名 / 路径
        std::string target;    // 目标：我的网盘或本地文件夹 / 目录
        std::string relPath;   // 网盘内相对路径（本地文件夹为空）
        std::string state;     // running / done / failed
        uint64_t    doneBytes = 0;
        uint64_t    totalBytes = 0;
        std::string error;
        int64_t     createdAt = 0;
        int64_t     updatedAt = 0;
    };
    std::mutex                                   m_mountSaveMutex;
    std::map<std::string, MountSaveJob>          m_mountSaveJobs;

    /** 转存目标（我的网盘 / 本地文件夹）解析结果。 */
    struct SaveTarget {
        std::string rootKey;    // @private 的 fs 根键
        std::string owner;
        std::string rootAbs;    // 目标根绝对路径（暂存目录放在这里）
        std::string dirAbs;     // 目标目录绝对路径
        std::string relDir;     // 归一化相对目录
        std::string label;      // 显示名（我的网盘 / 挂载名）
        bool        indexed = false;  // true = 走 CFileService::ImportTree
    };
    bool ResolveSaveTarget(const User& user, const std::string& root,
                           const std::string& dir, SaveTarget& out,
                           uvNetPlus::Http::CHttpResponse& response);

    /** 重复检测状态（工作线程写、事件循环读，用互斥保护结果集） */
    std::atomic<bool>                            m_dedupRunning{false};
    std::atomic<int>                             m_dedupTotal{0};
    std::atomic<int>                             m_dedupProcessed{0};
    int64_t                                      m_dedupScannedAt = 0;
    std::vector<DedupGroup>                      m_dedupGroups;
    std::vector<int64_t>                         m_currentLibs;   // 当前用户可访问的图库
    bool                                         m_currentAdmin = false;
    std::atomic<int>                             m_transcodeActive{0};  // 进行中的在线转码数
    std::string                                  m_dedupScope;      // 结果所属用户（切换用户重新扫描）
    std::vector<DedupRoot>                       m_dedupRoots;      // 本次扫描的根（删除时用）
    std::mutex                                   m_dedupMutex;

    /** 正在转封装的源文件（避免同一文件并发转封装） */
    std::mutex                                   m_remuxMutex;
    std::set<std::string>                        m_remuxActive;
    /** 已通过口令校验的链接会话：token -> (随机值, 过期时间) */
    std::map<std::string, std::pair<std::string, int64_t>> m_linkSessions;
    /** 媒体票据：短时、仅 GET 的访问凭据（避免把长期令牌放进 URL） */
    struct MediaTicket {
        std::string user;
        std::string role;
        int64_t     expiresAt = 0;
    };
    std::map<std::string, MediaTicket> m_tickets;
    /** 分享链接口令失败计数：token -> (失败次数, 窗口起始毫秒) */
    std::map<std::string, std::pair<int, int64_t>> m_linkFailures;

    /** 进行中的上传（键 = 请求消息地址；完成时取回并改名落位） */
    /** 上传中的文件状态（webapi 与 files 两个编译单元共用 → 定义放在头里） */
    struct UploadState {
        enum class Kind { Put, Chunk };
        std::shared_ptr<std::ofstream> out;
        std::string tmpPath;
        std::string fsPath;
        std::string share;
        std::string relPath;
        std::string rootKey;      // @private / share:<名>
        std::string owner;        // @private 的用户名
        Kind        kind = Kind::Put;
        std::string uploadId;     // 分块上传会话
        std::string sessionDir;
        uint64_t    chunkStart = 0;
        uint64_t    written = 0;
        bool        failed = false;
    };
    std::map<const void*, std::shared_ptr<UploadState>> m_uploads;

    /** 挂载上传状态（请求体先落临时文件，完成后交给驱动写入） */
    struct MountUploadState {
        int         mountId = 0;
        std::string path;
        std::string tmpPath;
        uint64_t    written = 0;
        bool        failed = false;
        std::shared_ptr<std::ofstream> out;
    };
    std::map<const void*, std::shared_ptr<MountUploadState>> m_mountUploads;
    double                                       m_geoRadiusKm = 50;
    /** 请求计数：<方法>|<归一化路径>|<状态码> -> 次数 */
    std::map<std::string, uint64_t>                m_reqCounts;
    /** 请求耗时直方图：key = method|path → 各桶计数（单位 ms） */
    std::map<std::string, std::vector<uint64_t>>   m_reqDurations;
    unsigned                                     m_metricInterval = 300;   // 趋势采样周期（秒；0=关）
    uint64_t                                     m_staticStreamMin = 1024 * 1024; // 静态文件流式阈值（字节；0=全部流式）
    int                                          m_metricRetentionDays = 7; // 趋势保留天数
    uint64_t                                     m_metricTimer = 0;
    uint64_t                                     m_trashTimer = 0;
    bool                                         m_lastDegraded = false;   // 健康降级边沿通知
    uint64_t                                     m_restartTimer = 0;
    int                                          m_restartRetry = 0;
    std::string                                  m_staticDir = "./www";
    std::string                                  m_thumbDir = "./data/thumbs";
    std::chrono::steady_clock::time_point        m_started;
    std::vector<uvNetPlus::WebSocket::CWebSocket*> m_wsClients;
    struct SyncWsClient {
        uvNetPlus::WebSocket::CWebSocket* ws = nullptr;
        std::string user;
        int64_t     deviceId = 0;
    };
    std::vector<SyncWsClient> m_syncClients;
    CShareManager*                  m_share = nullptr;
    std::unique_ptr<CWebDavShare>   m_davShare;
};

} // namespace linas

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace linas {

/**
 * 离线下载任务状态（doc/download_design.md §5.1）。
 *
 *   queued → fetching_metadata → downloading → moving → done
 *   任意活动状态可转 paused / cancelled / failed
 */
enum class DownloadStatus {
    Queued = 0,           // 已入库，等待并发槽位
    FetchingMetadata,     // BT 磁力解析中（尚未拿到 info dict）
    Downloading,          // 传输中
    Paused,               // 用户/配额暂停（保留进度）
    Moving,               // 从暂存目录移动到目标目录
    Done,                 // 完成
    Failed,               // 失败（保留现场与 resume）
    Cancelled             // 已取消（暂存已清理）
};

/** 状态的持久化名称（与 download_tasks.status 一致）。 */
const char* DownloadStatusName(DownloadStatus status);

/** 由持久化名称解析状态；未知名称返回 false。 */
bool ParseDownloadStatus(const std::string& name, DownloadStatus& out);

/** 状态迁移是否合法（写库前的防御性检查）。 */
bool IsValidDownloadTransition(DownloadStatus from, DownloadStatus to);

/** 是否处于活动状态（占用并发槽位 / 需要引擎处理）。 */
bool IsActiveDownloadStatus(DownloadStatus status);

/** 是否终态（不会再自动变化）。 */
bool IsTerminalDownloadStatus(DownloadStatus status);

/** BT 种子内的单个文件。 */
struct DownloadFileEntry {
    int         fileIndex = 0;
    std::string path;
    int64_t     size = 0;
    int64_t     downloaded = 0;
    bool        selected = true;
};

/** 一条离线下载任务（download_tasks 一行的完整镜像）。 */
struct DownloadTask {
    int64_t        id = 0;
    std::string    owner;
    std::string    kind;            // bt / http
    std::string    source;          // magnet / URL
    std::string    infoHash;        // BT v1 hex；HTTP 为空
    std::string    name;
    std::string    destRoot;        // @private / share:<名称> / mount:<id>
    std::string    destPath;        // 目标根内的相对目录（空 = 根）
    std::string    finalPath;       // 完成后的绝对路径（done 时写入）
    std::string    stagingPath;     // <目标根>/.linas-downloads/<id>
    std::string    torrentPath;     // 上传的 .torrent 落盘位置
    DownloadStatus status = DownloadStatus::Queued;

    int64_t        totalBytes = 0;
    int64_t        downloadedBytes = 0;
    int64_t        uploadedBytes = 0;
    int64_t        downloadRate = 0;    // 字节/秒
    int64_t        uploadRate = 0;      // 字节/秒
    int            progress = 0;        // 0..1000（千分比）
    int64_t        etaSeconds = -1;     // -1 = 未知
    int            ratio = 0;           // 分享率 ×1000

    std::string    error;
    std::string    optionsJson;
    std::string    resumePath;
    int64_t        createdAt = 0;
    int64_t        startedAt = 0;
    int64_t        finishedAt = 0;
    int64_t        updatedAt = 0;

    std::vector<DownloadFileEntry> files;

    bool Active() const { return IsActiveDownloadStatus(status); }
    bool Terminal() const { return IsTerminalDownloadStatus(status); }
};

} // namespace linas

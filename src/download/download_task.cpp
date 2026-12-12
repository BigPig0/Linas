#include "download_task.h"

namespace linas {

const char* DownloadStatusName(DownloadStatus status) {
    switch(status) {
        case DownloadStatus::Queued:           return "queued";
        case DownloadStatus::FetchingMetadata: return "fetching_metadata";
        case DownloadStatus::Downloading:      return "downloading";
        case DownloadStatus::Paused:           return "paused";
        case DownloadStatus::Moving:           return "moving";
        case DownloadStatus::Done:             return "done";
        case DownloadStatus::Failed:           return "failed";
        case DownloadStatus::Cancelled:        return "cancelled";
    }
    return "queued";
}

bool ParseDownloadStatus(const std::string& name, DownloadStatus& out) {
    if(name == "queued")            { out = DownloadStatus::Queued; return true; }
    if(name == "fetching_metadata") { out = DownloadStatus::FetchingMetadata; return true; }
    if(name == "downloading")       { out = DownloadStatus::Downloading; return true; }
    if(name == "paused")            { out = DownloadStatus::Paused; return true; }
    if(name == "moving")            { out = DownloadStatus::Moving; return true; }
    if(name == "done")              { out = DownloadStatus::Done; return true; }
    if(name == "failed")            { out = DownloadStatus::Failed; return true; }
    if(name == "cancelled")         { out = DownloadStatus::Cancelled; return true; }
    return false;
}

bool IsActiveDownloadStatus(DownloadStatus status) {
    return status == DownloadStatus::Queued
           || status == DownloadStatus::FetchingMetadata
           || status == DownloadStatus::Downloading
           || status == DownloadStatus::Moving;
}

bool IsTerminalDownloadStatus(DownloadStatus status) {
    return status == DownloadStatus::Done
           || status == DownloadStatus::Cancelled
           || status == DownloadStatus::Failed;
}

bool IsValidDownloadTransition(DownloadStatus from, DownloadStatus to) {
    if(from == to)
        return true;
    switch(from) {
        case DownloadStatus::Queued:
            return to == DownloadStatus::FetchingMetadata
                   || to == DownloadStatus::Downloading
                   || to == DownloadStatus::Paused
                   || to == DownloadStatus::Failed
                   || to == DownloadStatus::Cancelled;
        case DownloadStatus::FetchingMetadata:
            return to == DownloadStatus::Downloading
                   || to == DownloadStatus::Queued      // 重启恢复：回到队列
                   || to == DownloadStatus::Paused
                   || to == DownloadStatus::Failed
                   || to == DownloadStatus::Cancelled;
        case DownloadStatus::Downloading:
            return to == DownloadStatus::Moving
                   || to == DownloadStatus::Done        // 外部数据目录原地完成：不移动直接完成
                   || to == DownloadStatus::Queued      // 重启恢复：回到队列
                   || to == DownloadStatus::Paused
                   || to == DownloadStatus::Failed
                   || to == DownloadStatus::Cancelled;
        case DownloadStatus::Paused:
            return to == DownloadStatus::Queued
                   || to == DownloadStatus::Downloading
                   || to == DownloadStatus::Failed
                   || to == DownloadStatus::Cancelled;
        case DownloadStatus::Moving:
            return to == DownloadStatus::Done
                   || to == DownloadStatus::Failed
                   || to == DownloadStatus::Cancelled;
        case DownloadStatus::Failed:
            return to == DownloadStatus::Queued
                   || to == DownloadStatus::Cancelled;
        case DownloadStatus::Done:
        case DownloadStatus::Cancelled:
            return false;
    }
    return false;
}

} // namespace linas

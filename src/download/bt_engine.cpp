#include "bt_engine.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "log.h"

#ifdef LINAS_WITH_BT
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <libtorrent/add_torrent_params.hpp>
#include <libtorrent/alert.hpp>
#include <libtorrent/alert_types.hpp>
#include <libtorrent/announce_entry.hpp>
#include <libtorrent/bencode.hpp>
#include <libtorrent/download_priority.hpp>
#include <libtorrent/error_code.hpp>
#include <libtorrent/magnet_uri.hpp>
#include <libtorrent/peer_info.hpp>
#include <libtorrent/read_resume_data.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/session_params.hpp>
#include <libtorrent/settings_pack.hpp>
#include <libtorrent/torrent_flags.hpp>
#include <libtorrent/torrent_handle.hpp>
#include <libtorrent/torrent_info.hpp>
#include <libtorrent/torrent_status.hpp>
#include <libtorrent/write_resume_data.hpp>
#endif

namespace fs = std::filesystem;

namespace linas {

#ifdef LINAS_WITH_BT

namespace {

int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

/** 从 [min,max] 里挑一个 TCP+UDP 都可绑定的端口；全被占用时返回 0（交给系统分配）。 */
int PickListenPort(int minPort, int maxPort) {
    if(minPort <= 0)
        return 0;
    if(maxPort < minPort)
        maxPort = minPort;
    for(int port = minPort; port <= maxPort; ++port) {
        bool ok = true;
        for(int type : {SOCK_STREAM, SOCK_DGRAM}) {
            const int fd = ::socket(AF_INET, type, 0);
            if(fd < 0) {
                ok = false;
                break;
            }
            int on = 1;
            ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_ANY);
            addr.sin_port = htons(static_cast<uint16_t>(port));
            if(::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
                ok = false;
            ::close(fd);
            if(!ok)
                break;
        }
        if(ok)
            return port;
    }
    return 0;
}

const char* StateName(lt::torrent_status::state_t state) {
    using S = lt::torrent_status;
    switch(state) {
        case S::checking_files:       return "checking";
        case S::downloading_metadata: return "fetching_metadata";
        case S::downloading:          return "downloading";
        case S::finished:             return "finished";
        case S::seeding:              return "seeding";
        case S::checking_resume_data: return "checking";
        default:                      return "queued";
    }
}

int64_t TorrentIdOf(const lt::torrent_handle& handle) {
    void* p = handle.userdata().get<void>();
    return static_cast<int64_t>(reinterpret_cast<intptr_t>(p));
}

lt::client_data_t ClientDataOf(int64_t id) {
    return lt::client_data_t(reinterpret_cast<void*>(static_cast<intptr_t>(id)));
}

/** 40 位十六进制 v1 info-hash → sha1_hash（非法输入返回全零）。 */lt::sha1_hash Sha1FromHex(const std::string& hex) {
    lt::sha1_hash hash;
    hash.clear();
    if(hex.size() < 40)
        return hash;
    char* out = hash.data();
    for(int i = 0; i < 20; ++i) {
        const char hi = hex[static_cast<size_t>(i * 2)];
        const char lo = hex[static_cast<size_t>(i * 2 + 1)];
        auto digit = [](char c) -> int {
            if(c >= '0' && c <= '9') return c - '0';
            if(c >= 'a' && c <= 'f') return c - 'a' + 10;
            if(c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        const int a = digit(hi);
        const int b = digit(lo);
        if(a < 0 || b < 0)
            return hash;
        out[i] = static_cast<char>((a << 4) | b);
    }
    return hash;
}

/** sha1_hash → 40 位小写十六进制字符串。 */
std::string HexOf(const lt::sha1_hash& hash) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    out.reserve(40);
    const char* data = hash.data();
    for(int i = 0; i < 20; ++i) {
        const unsigned char byte = static_cast<unsigned char>(data[i]);
        out.push_back(digits[byte >> 4]);
        out.push_back(digits[byte & 0x0f]);
    }
    return out;
}

/** 直下模式的落盘路径：返回每个文件相对 save_path 的目标路径。
 *  libtorrent 对多文件种子默认会加根目录；这里按 createSubfolder 明确
 *  保留同名子文件夹或直接平铺到选中目录。 */
std::vector<std::string> DirectLayoutPaths(const lt::torrent_info& ti,
                                           const CBtEngine::TorrentParams& params) {
    std::vector<std::string> out;
    const int count = ti.num_files();
    out.reserve(static_cast<size_t>(count));
    const std::string root = ti.name();
    const std::string rootPrefix = root.empty() ? std::string() : root + "/";
    const std::string folder = params.layoutName.empty() ? root : params.layoutName;
    const bool useFolder = params.createSubfolder && count > 1;
    for(int i = 0; i < count; ++i) {
        std::string rel = ti.files().file_path(lt::file_index_t(i));
        while(!rel.empty() && rel.front() == '/')
            rel.erase(rel.begin());
        if(!rootPrefix.empty() && rel.rfind(rootPrefix, 0) == 0)
            rel = rel.substr(rootPrefix.size());
        if(useFolder && !folder.empty())
            rel = folder + "/" + rel;
        out.push_back(std::move(rel));
    }
    return out;
}

void ApplyDirectLayoutToTorrent(lt::torrent_info& ti,
                                const CBtEngine::TorrentParams& params) {
    if(!params.direct)
        return;
    const auto paths = DirectLayoutPaths(ti, params);
    for(size_t i = 0; i < paths.size(); ++i) {
        const std::string cur = ti.files().file_path(lt::file_index_t(static_cast<int>(i)));
        if(cur != paths[i])
            ti.rename_file(lt::file_index_t(static_cast<int>(i)), paths[i]);
    }
}

void ApplyDirectLayoutToHandle(lt::torrent_handle& handle, const lt::torrent_info& ti,
                               const CBtEngine::TorrentParams& params) {
    if(!params.direct)
        return;
    const auto paths = DirectLayoutPaths(ti, params);
    for(size_t i = 0; i < paths.size(); ++i) {
        try {
            handle.rename_file(lt::file_index_t(static_cast<int>(i)), paths[i]);
        } catch(...) {
        }
    }
}

} // namespace

struct CBtEngine::Impl {
    struct Entry {
        lt::torrent_handle       handle;
        TorrentParams            params;
        std::string              infoHash;
        std::vector<std::string> trackers;
        std::string              error;
        std::vector<FileInfo>    files;
        bool                     filesBuilt = false;
        int64_t                  lastFileRefresh = 0;
        bool                     finishedSeen = false;
        bool                     seedDone = false;
    };

    Config config;
    bool   available = false;
    int    listenPort = 0;

    // 连通性观测（端口测试/排障用）：外部 IP、UPnP/NAT-PMP 映射结果、DHT 节点数
    std::string externalIp;
    std::string natLog;
    int         dhtNodes = -1;

    std::unique_ptr<lt::session> session;
    std::thread                  thread;

    std::mutex                    cmdMutex;
    std::condition_variable       cmdCv;
    std::deque<std::function<void(Impl&)>> commands;
    bool                          running = false;

    mutable std::mutex                                 snapMutex;
    std::unordered_map<int64_t, TorrentSnapshot>        snapshots;
    std::unordered_map<int64_t, std::string>            errors;

    std::atomic<int> pendingResume{0};

    // ---- 仅 BT 线程访问 ----
    std::unordered_map<int64_t, Entry> entries;

    void Post(std::function<void(Impl&)> fn) {
        {
            std::lock_guard<std::mutex> lock(cmdMutex);
            commands.push_back(std::move(fn));
        }
        cmdCv.notify_one();
    }

    void SetError(int64_t id, const std::string& error) {
        std::lock_guard<std::mutex> lock(snapMutex);
        errors[id] = error;
        auto it = snapshots.find(id);
        if(it != snapshots.end())
            it->second.error = error;
    }

    void Loop();
    void DrainAlerts();
    void RefreshSnapshots();
    void ApplyPack(lt::settings_pack& pack) const;
    void AddTorrent(lt::add_torrent_params atp, const TorrentParams& params);
    void ApplyEntrySettings(Entry& entry, const TorrentParams& params);
    void BuildFiles(Entry& entry, const lt::torrent_status& status);
    TorrentSnapshot BuildSnapshot(const Entry& entry, const lt::torrent_status& status);
    void StoreSnapshot(const TorrentSnapshot& snapshot);
};

void CBtEngine::Impl::ApplyPack(lt::settings_pack& pack) const {
    pack.set_str(lt::settings_pack::listen_interfaces,
                 "0.0.0.0:" + std::to_string(listenPort) + ",[::]:" +
                     std::to_string(listenPort));
    pack.set_bool(lt::settings_pack::enable_dht, config.dht);
    pack.set_bool(lt::settings_pack::enable_lsd, config.lsd);
    pack.set_bool(lt::settings_pack::enable_upnp, config.upnp);
    pack.set_bool(lt::settings_pack::enable_natpmp, config.natpmp);

    using EP = lt::settings_pack;
    const int policy = config.encryption == "disabled"
                           ? EP::pe_disabled
                           : (config.encryption == "forced" ? EP::pe_forced : EP::pe_enabled);
    pack.set_int(EP::out_enc_policy, policy);
    pack.set_int(EP::in_enc_policy, policy);

    const bool alt = config.altSpeedEnabled;
    const int64_t down = alt && config.altDownloadLimit >= 0 ? config.altDownloadLimit
                                                             : config.downloadLimit;
    const int64_t up = alt && config.altUploadLimit >= 0 ? config.altUploadLimit
                                                         : config.uploadLimit;
    pack.set_int(EP::download_rate_limit,
                 static_cast<int>(std::min<int64_t>(down, 2000000000LL)));
    pack.set_int(EP::upload_rate_limit,
                 static_cast<int>(std::min<int64_t>(up, 2000000000LL)));

    pack.set_int(EP::alert_mask,
                 static_cast<int>(static_cast<std::uint32_t>(lt::alert_category::error
                                  | lt::alert_category::status
                                  | lt::alert_category::storage
                                  | lt::alert_category::tracker)));
    // 退出/删除时别为了通知 tracker 卡太久
    pack.set_int(EP::stop_tracker_timeout, 2);
}

void CBtEngine::Impl::Loop() {
    while(true) {
        std::deque<std::function<void(Impl&)>> batch;
        {
            std::unique_lock<std::mutex> lock(cmdMutex);
            cmdCv.wait_for(lock, std::chrono::milliseconds(200), [this]() {
                return !running || !commands.empty();
            });
            if(!running)
                break;
            batch.swap(commands);
        }
        for(auto& fn : batch) {
            try {
                fn(*this);
            } catch(const std::exception& e) {
                LINAS_ERROR("离线下载：BT 命令执行异常: %s", e.what());
            } catch(...) {
                LINAS_ERROR("离线下载：BT 命令执行未知异常");
            }
        }
        DrainAlerts();
        RefreshSnapshots();
    }
}

void CBtEngine::Impl::DrainAlerts() {
    // DHT 路由表节点数：post_dht_stats 的应答（dht_stats_alert）下一轮到达
    session->post_dht_stats();
    std::vector<lt::alert*> alerts;
    session->pop_alerts(&alerts);
    for(lt::alert* alert : alerts) {
        if(auto* a = lt::alert_cast<lt::dht_stats_alert>(alert)) {
            int nodes = 0;
            for(const auto& bucket : a->routing_table)
                nodes += bucket.num_nodes;
            dhtNodes = nodes;
            continue;
        }
        if(auto* a = lt::alert_cast<lt::external_ip_alert>(alert)) {
            externalIp = a->external_address.to_string();
            continue;
        }
        if(auto* a = lt::alert_cast<lt::portmap_alert>(alert)) {
            natLog = std::string("UPnP/NAT-PMP 映射成功（外部端口 ") +
                     std::to_string(a->external_port) + "，协议 " +
                     (a->map_protocol == lt::portmap_protocol::udp ? "UDP" : "TCP") + "）";
            continue;
        }
        if(auto* a = lt::alert_cast<lt::portmap_error_alert>(alert)) {
            natLog = "UPnP/NAT-PMP 映射失败: " + a->error.message();
            continue;
        }
        if(auto* a = lt::alert_cast<lt::save_resume_data_alert>(alert)) {
            const int64_t id = TorrentIdOf(a->handle);
            auto it = entries.find(id);
            if(it != entries.end() && !it->second.params.resumePath.empty()) {
                const std::vector<char> data = lt::write_resume_data_buf(a->params);
                std::error_code ec;
                fs::create_directories(fs::path(it->second.params.resumePath).parent_path(), ec);
                std::ofstream out(it->second.params.resumePath,
                                  std::ios::binary | std::ios::trunc);
                if(out) {
                    out.write(data.data(), static_cast<std::streamsize>(data.size()));
                    out.close();
                } else {
                    LINAS_WARN("离线下载：写入 resume 失败 %s",
                               it->second.params.resumePath.c_str());
                }
            }
            pendingResume.fetch_sub(1);
            cmdCv.notify_all();
            continue;
        }
        if(lt::alert_cast<lt::save_resume_data_failed_alert>(alert)) {
            pendingResume.fetch_sub(1);
            cmdCv.notify_all();
            continue;
        }
        if(auto* a = lt::alert_cast<lt::add_torrent_alert>(alert)) {
            if(a->error) {
                const int64_t id = TorrentIdOf(a->handle);
                if(id != 0) {
                    const std::string text = "添加种子失败: " + a->error.message();
                    auto it = entries.find(id);
                    if(it != entries.end())
                        it->second.error = text;
                    SetError(id, text);
                }
            }
            continue;
        }
        if(auto* a = lt::alert_cast<lt::file_error_alert>(alert)) {
            const int64_t id = TorrentIdOf(a->handle);
            if(id != 0)
                SetError(id, "文件错误: " + a->error.message());
            continue;
        }
        if(auto* a = lt::alert_cast<lt::torrent_error_alert>(alert)) {
            const int64_t id = TorrentIdOf(a->handle);
            if(id != 0)
                SetError(id, "下载错误: " + a->error.message());
            continue;
        }
        if(auto* a = lt::alert_cast<lt::metadata_received_alert>(alert)) {
            const int64_t id = TorrentIdOf(a->handle);
            auto it = entries.find(id);
            if(it != entries.end() && it->second.params.direct) {
                auto ti = a->handle.torrent_file();
                if(ti)
                    ApplyDirectLayoutToHandle(a->handle, *ti, it->second.params);
            }
            continue;
        }
        if(auto* a = lt::alert_cast<lt::metadata_failed_alert>(alert)) {
            const int64_t id = TorrentIdOf(a->handle);
            if(id != 0)
                SetError(id, "磁力元数据获取失败: " + a->error.message());
            continue;
        }
    }
}

void CBtEngine::Impl::AddTorrent(lt::add_torrent_params atp, const TorrentParams& params) {
    auto existing = entries.find(params.id);
    if(existing != entries.end()) {
        // 已在引擎中（暂停后继续/重复调度）：只更新设置与暂停状态
        ApplyEntrySettings(existing->second, params);
        if(params.paused)
            existing->second.handle.pause();
        else
            existing->second.handle.resume();
        return;
    }

    atp.save_path = params.savePath;
    atp.userdata = ClientDataOf(params.id);
    atp.flags &= ~lt::torrent_flags::auto_managed;
    atp.flags |= lt::torrent_flags::duplicate_is_error;
    if(params.sequential)
        atp.flags |= lt::torrent_flags::sequential_download;
    if(params.paused)
        atp.flags |= lt::torrent_flags::paused;
    else
        atp.flags &= ~lt::torrent_flags::paused;
    atp.download_limit = static_cast<int>(
        std::min<int64_t>(params.downloadLimit, 2000000000LL));
    atp.upload_limit = static_cast<int>(
        std::min<int64_t>(params.uploadLimit, 2000000000LL));
    if(!params.selectedFiles.empty() && atp.ti) {
        const int count = atp.ti->num_files();
        atp.file_priorities.assign(static_cast<size_t>(count), lt::default_priority);
        for(int index : params.selectedFiles) {
            if(index >= 0 && index < count)
                atp.file_priorities[static_cast<size_t>(index)] = lt::default_priority;
        }
        // 未列出的文件一律不下载（与 API 的“选中集合”语义一致）
        std::vector<bool> keep(static_cast<size_t>(count), false);
        for(int index : params.selectedFiles) {
            if(index >= 0 && index < count)
                keep[static_cast<size_t>(index)] = true;
        }
        for(int i = 0; i < count; ++i) {
            if(!keep[static_cast<size_t>(i)])
                atp.file_priorities[static_cast<size_t>(i)] = lt::dont_download;
        }
    }

    lt::error_code ec;
    lt::torrent_handle handle = session->add_torrent(std::move(atp), ec);
    if(ec) {
        const std::string text = "添加种子失败: " + ec.message();
        SetError(params.id, text);
        LINAS_WARN("离线下载：任务 %lld %s", static_cast<long long>(params.id),
                   text.c_str());
        return;
    }

    Entry entry;
    entry.handle = handle;
    entry.params = params;
    entry.trackers = params.magnet.empty() ? std::vector<std::string>()
                                           : std::vector<std::string>();
    auto ti = handle.torrent_file();
    if(ti) {
        entry.infoHash = HexOf(ti->info_hashes().v1);
        for(const auto& tracker : ti->trackers())
            entry.trackers.push_back(tracker.url);
    } else if(!params.infoHash.empty()) {
        entry.infoHash = params.infoHash;
    }
    entries[params.id] = std::move(entry);

    auto it = entries.find(params.id);
    if(it != entries.end())
        ApplyEntrySettings(it->second, params);
    LINAS_INFO("离线下载：BT 任务已加入 session id=%lld port=%d",
               static_cast<long long>(params.id), listenPort);
}

void CBtEngine::Impl::ApplyEntrySettings(Entry& entry, const TorrentParams& params) {
    entry.params = params;
    entry.handle.set_download_limit(
        static_cast<int>(std::min<int64_t>(params.downloadLimit, 2000000000LL)));
    entry.handle.set_upload_limit(
        static_cast<int>(std::min<int64_t>(params.uploadLimit, 2000000000LL)));
    if(params.sequential)
        entry.handle.set_flags(lt::torrent_flags::sequential_download);
    else
        entry.handle.unset_flags(lt::torrent_flags::sequential_download);
    if(!params.selectedFiles.empty()) {
        auto ti = entry.handle.torrent_file();
        if(ti) {
            std::vector<lt::download_priority_t> priorities(
                static_cast<size_t>(ti->num_files()), lt::dont_download);
            for(int index : params.selectedFiles) {
                if(index >= 0 && index < ti->num_files())
                    priorities[static_cast<size_t>(index)] = lt::default_priority;
            }
            entry.handle.prioritize_files(priorities);
        }
    }
}

void CBtEngine::Impl::BuildFiles(Entry& entry, const lt::torrent_status&) {
    auto ti = entry.handle.torrent_file();
    if(!ti)
        return;
    std::vector<int64_t> progress;
    try {
        progress = entry.handle.file_progress();
    } catch(...) {
        progress.clear();
    }
    std::vector<lt::download_priority_t> priorities;
    try {
        priorities = entry.handle.get_file_priorities();
    } catch(...) {
        priorities.clear();
    }
    entry.files.clear();
    for(int i = 0; i < ti->num_files(); ++i) {
        const lt::file_storage& storage = ti->files();
        FileInfo info;
        info.index = i;
        info.path = storage.file_path(lt::file_index_t(i));
        info.size = storage.file_size(lt::file_index_t(i));
        if(static_cast<size_t>(i) < progress.size())
            info.downloaded = progress[static_cast<size_t>(i)];
        if(static_cast<size_t>(i) < priorities.size())
            info.selected = priorities[static_cast<size_t>(i)] != lt::dont_download;
        entry.files.push_back(info);
    }
    entry.filesBuilt = true;
    entry.lastFileRefresh = NowMs();
}

CBtEngine::TorrentSnapshot CBtEngine::Impl::BuildSnapshot(
    const Entry& entry, const lt::torrent_status& status) {
    TorrentSnapshot snap;
    snap.id = entry.params.id;
    snap.infoHash = entry.infoHash;
    if(snap.infoHash.empty() && status.has_metadata)
        snap.infoHash = HexOf(status.info_hashes.v1);
    snap.name = status.name.empty() ? entry.params.name : status.name;
    snap.state = StateName(status.state);
    snap.error = entry.error;
    if(snap.error.empty() && status.errc)
        snap.error = status.errc.message();

    snap.totalBytes = status.total_wanted;
    snap.downloadedBytes = status.total_wanted_done;
    if(snap.downloadedBytes == 0 && status.total_done > 0)
        snap.downloadedBytes = status.total_done;
    snap.uploadedBytes = status.all_time_upload;
    snap.downloadRate = status.download_payload_rate;
    snap.uploadRate = status.upload_payload_rate;
    snap.progress = std::clamp(status.progress_ppm / 1000, 0, 1000);
    snap.etaSeconds = (status.download_payload_rate > 0
                       && status.total_wanted > status.total_wanted_done)
                          ? (status.total_wanted - status.total_wanted_done)
                                / status.download_payload_rate
                          : -1;
    snap.ratio = status.total_done > 0
                     ? static_cast<int>(status.all_time_upload * 1000 / status.total_done)
                     : 0;

    snap.hasMetadata = status.has_metadata;
    snap.finished = status.is_finished || status.is_seeding;
    snap.paused = bool(status.flags & lt::torrent_flags::paused);

    if(snap.finished && entry.params.seedAfterComplete) {
        const double ratio = snap.ratio / 1000.0;
        const bool ratioOk = entry.params.seedRatioLimit > 0
                             && ratio >= entry.params.seedRatioLimit;
        const bool timeOk = entry.params.seedTimeLimit > 0
                            && status.seeding_duration.count()
                                   >= entry.params.seedTimeLimit;
        const bool noLimit = entry.params.seedRatioLimit <= 0
                             && entry.params.seedTimeLimit <= 0;
        snap.seedDone = ratioOk || timeOk || noLimit;
    } else if(snap.finished) {
        snap.seedDone = true;
    }

    snap.trackers = entry.trackers;
    snap.files = entry.files;

    // 对端列表：只取前 50 个，避免大种子拖慢快照
    try {
        std::vector<lt::peer_info> peers;
        entry.handle.get_peer_info(peers);
        const size_t count = std::min<size_t>(peers.size(), 50);
        snap.peers.reserve(count);
        for(size_t i = 0; i < count; ++i) {
            const lt::peer_info& peer = peers[i];
            PeerInfo info;
            info.address = peer.ip.address().to_string() + ":" + std::to_string(peer.ip.port());
            info.client = peer.client;
            info.downloadRate = peer.payload_down_speed;
            info.uploadRate = peer.payload_up_speed;
            info.downloaded = peer.total_download;
            info.uploaded = peer.total_upload;
            info.progress = std::clamp(peer.progress_ppm / 1000, 0, 1000);
            info.seed = bool(peer.flags & lt::peer_info::seed);
            snap.peers.push_back(std::move(info));
        }
    } catch(...) {
    }
    return snap;
}

void CBtEngine::Impl::StoreSnapshot(const TorrentSnapshot& snapshot) {
    std::lock_guard<std::mutex> lock(snapMutex);
    snapshots[snapshot.id] = snapshot;
}

void CBtEngine::Impl::RefreshSnapshots() {
    const int64_t now = NowMs();
    for(auto& [id, entry] : entries) {
        lt::torrent_status status;
        try {
            status = entry.handle.status();
        } catch(...) {
            continue;
        }
        if(status.has_metadata) {
            if(!entry.filesBuilt || now - entry.lastFileRefresh >= 3000) {
                try {
                    BuildFiles(entry, status);
                } catch(const std::exception& e) {
                    LINAS_WARN("离线下载：读取种子文件列表失败 id=%lld: %s",
                               static_cast<long long>(id), e.what());
                }
            }
            if(entry.infoHash.empty())
                entry.infoHash = HexOf(status.info_hashes.v1);
            if(entry.trackers.empty()) {
                auto ti = entry.handle.torrent_file();
                if(ti) {
                    for(const auto& tracker : ti->trackers())
                        entry.trackers.push_back(tracker.url);
                }
            }
        }
        StoreSnapshot(BuildSnapshot(entry, status));
    }
}

// ======================= 公共接口 =======================

CBtEngine::CBtEngine() : m_impl(std::make_unique<Impl>()) {}
CBtEngine::~CBtEngine() { Shutdown(); }

bool CBtEngine::Init(const Config& config, std::string& error) {
    error.clear();
    if(m_impl->available)
        return true;

    m_impl->config = config;
    m_impl->listenPort = PickListenPort(config.listenPort, config.listenPortMax);
    if(config.listenPort > 0 && m_impl->listenPort == 0) {
        error = "BT 监听端口全部被占用";
        return false;
    }

    try {
        lt::settings_pack pack;
        m_impl->ApplyPack(pack);
        m_impl->session = std::make_unique<lt::session>(pack);
    } catch(const std::exception& e) {
        error = std::string("BT session 创建失败: ") + e.what();
        m_impl->session.reset();
        return false;
    }

    if(m_impl->listenPort == 0)
        m_impl->listenPort = static_cast<int>(m_impl->session->listen_port());
    m_impl->available = true;
    m_impl->running = true;
    m_impl->thread = std::thread([this]() { m_impl->Loop(); });
    LINAS_INFO("离线下载：BT 引擎就绪，监听端口 %d", m_impl->listenPort);
    return true;
}

void CBtEngine::Shutdown() {
    if(!m_impl)
        return;
    if(m_impl->available) {
        SaveAllResume();
        {
            std::lock_guard<std::mutex> lock(m_impl->cmdMutex);
            m_impl->running = false;
        }
        m_impl->cmdCv.notify_all();
        if(m_impl->thread.joinable())
            m_impl->thread.join();
        m_impl->session.reset();
        m_impl->available = false;
    }
    m_impl->entries.clear();
    std::lock_guard<std::mutex> lock(m_impl->snapMutex);
    m_impl->snapshots.clear();
    m_impl->errors.clear();
}

bool CBtEngine::Available() const { return m_impl && m_impl->available; }

int CBtEngine::ListenPort() const { return m_impl ? m_impl->listenPort : 0; }

void CBtEngine::ApplyConfig(const Config& config) {
    if(!m_impl || !m_impl->available)
        return;
    m_impl->config = config;
    m_impl->Post([this, config](Impl& impl) {
        impl.config = config;
        lt::settings_pack pack;
        impl.ApplyPack(pack);
        impl.session->apply_settings(std::move(pack));
    });
}

bool CBtEngine::Add(const TorrentParams& params, std::string& error) {
    error.clear();
    if(!m_impl || !m_impl->available) {
        error = "BT 引擎未启用";
        return false;
    }
    if(params.savePath.empty()) {
        error = "BT 暂存目录为空";
        return false;
    }

    lt::add_torrent_params atp;
    bool resumeLoaded = false;
    if(!params.resumePath.empty()) {
        std::ifstream in(params.resumePath, std::ios::binary);
        if(in) {
            std::vector<char> buffer((std::istreambuf_iterator<char>(in)),
                                     std::istreambuf_iterator<char>());
            if(!buffer.empty()) {
                lt::error_code ec;
                atp = lt::read_resume_data(
                    lt::span<char const>(buffer.data(), buffer.size()), ec);
                if(!ec)
                    resumeLoaded = true;
                else
                    LINAS_WARN("离线下载：读取 resume 失败 %s（%s）",
                               params.resumePath.c_str(), ec.message().c_str());
            }
        }
    }
    if(resumeLoaded)
        atp.flags &= ~lt::torrent_flags::paused;
    if(params.direct && !params.resumeExisting) {
        // 重新从 0 下载：不校验目标目录里的已有文件（覆盖写入）
        atp.have_pieces.clear();
        atp.flags |= lt::torrent_flags::no_verify_files;
    }

    if(!params.torrentPath.empty()) {
        lt::error_code ec;
        auto ti = std::make_shared<lt::torrent_info>(params.torrentPath, ec);
        if(ec) {
            error = "种子文件解析失败: " + ec.message();
            return false;
        }
        ApplyDirectLayoutToTorrent(*ti, params);
        atp.ti = ti;
        atp.info_hashes = ti->info_hashes();
        atp.name = ti->name();
    } else {
        lt::error_code ec;
        lt::add_torrent_params fromMagnet = lt::parse_magnet_uri(params.magnet, ec);
        if(ec) {
            error = "磁力链接解析失败: " + ec.message();
            return false;
        }
        // resume 里可能已经带了元数据（save_info_dict）
        if(!atp.ti)
            atp.ti = fromMagnet.ti;
        if(!atp.ti)
            atp.info_hashes = fromMagnet.info_hashes;
        if(atp.name.empty())
            atp.name = fromMagnet.name.empty() ? params.name : fromMagnet.name;
        if(atp.trackers.empty())
            atp.trackers = fromMagnet.trackers;
        if(atp.url_seeds.empty())
            atp.url_seeds = fromMagnet.url_seeds;
    }
    if(!params.infoHash.empty() && !atp.ti)
        atp.info_hashes.v1 = Sha1FromHex(params.infoHash);

    // 任务持久化的追加/替换 tracker（options_json.extraTrackers）
    if(params.replaceTrackers && !params.extraTrackers.empty()) {
        atp.trackers.clear();
        for(const auto& url : params.extraTrackers)
            atp.trackers.push_back(url);
    } else if(!params.extraTrackers.empty()) {
        for(const auto& url : params.extraTrackers)
            if(std::find(atp.trackers.begin(), atp.trackers.end(), url)
               == atp.trackers.end())
                atp.trackers.push_back(url);
    }

    m_impl->Post([params, atp = std::move(atp)](Impl& impl) mutable {
        impl.AddTorrent(std::move(atp), params);
    });
    return true;
}

void CBtEngine::Update(const TorrentParams& params) {
    if(!m_impl || !m_impl->available)
        return;
    m_impl->Post([params](Impl& impl) {
        auto it = impl.entries.find(params.id);
        if(it != impl.entries.end())
            impl.ApplyEntrySettings(it->second, params);
    });
}

void CBtEngine::Pause(int64_t id) {
    if(!m_impl || !m_impl->available)
        return;
    m_impl->Post([id](Impl& impl) {
        auto it = impl.entries.find(id);
        if(it != impl.entries.end())
            it->second.handle.pause();
    });
}

bool CBtEngine::PauseAndWait(int64_t id, std::string& error, int timeoutMs) {
    error.clear();
    if(!m_impl || !m_impl->available)
        return true;
    auto done = std::make_shared<std::promise<bool>>();
    std::future<bool> future = done->get_future();
    m_impl->Post([id, done](Impl& impl) {
        auto it = impl.entries.find(id);
        if(it == impl.entries.end()) {
            done->set_value(true);
            return;
        }
        it->second.handle.pause();
        for(int i = 0; i < 500; ++i) {
            const lt::torrent_status status = it->second.handle.status();
            if(bool(status.flags & lt::torrent_flags::paused)) {
                done->set_value(true);
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        done->set_value(false);
    });
    if(future.wait_for(std::chrono::milliseconds(timeoutMs)) != std::future_status::ready) {
        error = "等待 BT 任务暂停超时";
        return false;
    }
    const bool ok = future.get();
    if(!ok)
        error = "BT 任务未能暂停";
    return ok;
}

void CBtEngine::Resume(int64_t id) {
    if(!m_impl || !m_impl->available)
        return;
    m_impl->Post([id](Impl& impl) {
        auto it = impl.entries.find(id);
        if(it != impl.entries.end())
            it->second.handle.resume();
    });
}

void CBtEngine::Remove(int64_t id, bool deleteFiles) {
    if(!m_impl || !m_impl->available)
        return;
    m_impl->Post([id, deleteFiles](Impl& impl) {
        auto it = impl.entries.find(id);
        if(it != impl.entries.end()) {
            try {
                impl.session->remove_torrent(
                    it->second.handle,
                    deleteFiles ? lt::session::delete_files : lt::remove_flags_t{});
            } catch(...) {
            }
            impl.entries.erase(it);
        }
        std::lock_guard<std::mutex> lock(impl.snapMutex);
        impl.snapshots.erase(id);
        impl.errors.erase(id);
    });
}

void CBtEngine::SetFileSelection(int64_t id, const std::vector<int>& selected) {
    if(!m_impl || !m_impl->available)
        return;
    m_impl->Post([id, selected](Impl& impl) {
        auto it = impl.entries.find(id);
        if(it == impl.entries.end())
            return;
        auto ti = it->second.handle.torrent_file();
        if(!ti)
            return;
        std::vector<lt::download_priority_t> priorities(
            static_cast<size_t>(ti->num_files()), lt::dont_download);
        for(int index : selected) {
            if(index >= 0 && index < ti->num_files())
                priorities[static_cast<size_t>(index)] = lt::default_priority;
        }
        it->second.handle.prioritize_files(priorities);
        it->second.params.selectedFiles = selected;
        it->second.filesBuilt = false;
    });
}

void CBtEngine::SetLimits(int64_t id, int64_t downloadLimit, int64_t uploadLimit) {
    if(!m_impl || !m_impl->available)
        return;
    m_impl->Post([id, downloadLimit, uploadLimit](Impl& impl) {
        auto it = impl.entries.find(id);
        if(it == impl.entries.end())
            return;
        it->second.params.downloadLimit = downloadLimit;
        it->second.params.uploadLimit = uploadLimit;
        it->second.handle.set_download_limit(
            static_cast<int>(std::min<int64_t>(downloadLimit, 2000000000LL)));
        it->second.handle.set_upload_limit(
            static_cast<int>(std::min<int64_t>(uploadLimit, 2000000000LL)));
    });
}

void CBtEngine::AddTrackers(int64_t id, const std::vector<std::string>& urls,
                            bool replace) {
    if(!m_impl || !m_impl->available)
        return;
    m_impl->Post([id, urls, replace](Impl& impl) {
        auto it = impl.entries.find(id);
        if(it == impl.entries.end())
            return;
        auto& handle = it->second.handle;
        if(replace) {
            std::vector<lt::announce_entry> list;
            for(const auto& url : urls)
                list.emplace_back(url);
            handle.replace_trackers(list);
            it->second.trackers = urls;
        } else {
            for(const auto& url : urls) {
                if(std::find(it->second.trackers.begin(),
                             it->second.trackers.end(), url)
                   == it->second.trackers.end()) {
                    handle.add_tracker(lt::announce_entry(url));
                    it->second.trackers.push_back(url);
                }
            }
        }
        // 立即向新 tracker announce 并持久化（写 resume，重启不丢）
        handle.force_reannounce();
        handle.save_resume_data();
    });
}

bool CBtEngine::InspectTorrent(const std::string& path, TorrentMeta& out,
                               std::string& error) const {
    error.clear();
    if(!m_impl || !m_impl->available) {
        error = "BT 引擎未启用";
        return false;
    }
    lt::error_code ec;
    lt::torrent_info info(path, ec);
    if(ec) {
        error = "种子文件解析失败: " + ec.message();
        return false;
    }
    out.infoHash = HexOf(info.info_hashes().v1);
    out.name = info.name();
    out.totalBytes = info.total_size();
    out.fileCount = info.num_files();
    return true;
}

bool CBtEngine::InspectMagnet(const std::string& magnet, TorrentMeta& out,
                              std::string& error) const {
    error.clear();
    if(!m_impl || !m_impl->available) {
        error = "BT 引擎未启用";
        return false;
    }
    lt::error_code ec;
    const lt::add_torrent_params atp = lt::parse_magnet_uri(magnet, ec);
    if(ec) {
        error = "磁力链接格式不正确: " + ec.message();
        return false;
    }
    if(!atp.info_hashes.has_v1()) {
        error = "磁力链接缺少 v1 info-hash（暂不支持纯 v2 种子）";
        return false;
    }
    out.infoHash = HexOf(atp.info_hashes.v1);
    out.name = atp.name;
    out.totalBytes = 0;
    out.fileCount = 0;
    return true;
}

bool CBtEngine::InspectResume(const std::string& resumePath,
                              const std::string& torrentPath,
                              QbResumeInfo& out, std::string& error) const {
    error.clear();
    if(!m_impl || !m_impl->available) {
        error = "BT 引擎未启用";
        return false;
    }
    // resume 数据（qBittorrent 的 BT_backup/<hash>.fastresume 是 libtorrent 格式）
    lt::add_torrent_params atp;
    {
        std::ifstream in(resumePath, std::ios::binary);
        if(!in) {
            error = "fastresume 文件不存在";
            return false;
        }
        std::vector<char> buffer((std::istreambuf_iterator<char>(in)),
                                 std::istreambuf_iterator<char>());
        lt::error_code ec;
        atp = lt::read_resume_data(
            lt::span<char const>(buffer.data(), buffer.size()), ec);
        if(ec) {
            error = "fastresume 解析失败（libtorrent 版本差异）: " + ec.message();
            return false;
        }
    }
    // 元数据以 .torrent 为准（fastresume 通常不含完整元数据）
    lt::error_code tiEc;
    const lt::torrent_info info(torrentPath, tiEc);
    if(tiEc) {
        error = "种子文件解析失败: " + tiEc.message();
        return false;
    }
    out.infoHash = HexOf(info.info_hashes().v1);
    out.name = info.name();
    out.totalBytes = info.total_size();
    out.fileCount = info.num_files();
    out.savePath = atp.save_path;
    const int plen = static_cast<int>(info.piece_length());
    // 每个文件的绝对路径：resume 自带 files（qB 映射路径）时直接用；
    // 否则按「save_path + 种子内路径」推导，不存在时回退「save_path/种子名/…」
    //（qB「创建子目录」布局）。扫描/导入都用它逐文件移动，绝不整目录搬运。
    const int numFiles = info.num_files();
    std::string prefix = atp.save_path;
    while(!prefix.empty() && prefix.back() == '/')
        prefix.pop_back();
    // pieces 位图（qB 1.2 resume：每字节一个 0/1）；按文件覆盖的 piece 区间判完成
    const auto bit = [&atp](int i) -> bool {
        if(i < 0 || i >= static_cast<int>(atp.have_pieces.size()))
            return false;
        return atp.have_pieces[lt::piece_index_t(i)];
    };
    int64_t off = 0;
    for(int i = 0; i < numFiles; ++i) {
        const std::string rel = info.files().file_path(lt::file_index_t(i));
        const int64_t fsize = info.files().file_size(lt::file_index_t(i));
        const std::string first = prefix + "/" + rel;
        std::error_code existsEc;
        out.files.push_back(fs::exists(first, existsEc)
            ? first : prefix + "/" + out.name + "/" + rel);
        int p0 = 0, p1 = 0;
        if(plen > 0) {
            p0 = static_cast<int>(off / plen);
            p1 = static_cast<int>((off + fsize + plen - 1) / plen);
        }
        bool complete = fsize > 0;
        for(int pi = p0; pi < p1; ++pi)
            if(!bit(pi)) { complete = false; break; }
        out.fileStates.push_back({rel, fsize, complete});
        off += fsize;
    }
    // 已下载估算：pieces 位图中已完成的 piece 数 × piece 大小（封顶总大小）
    if(info.piece_length() > 0) {
        int64_t pieces = 0;
        for(int i = 0; i < atp.have_pieces.size(); ++i)
            if(atp.have_pieces[lt::piece_index_t(i)])
                ++pieces;
        out.haveBytes = std::min<int64_t>(out.totalBytes,
                                          pieces * info.piece_length());
    }
    return true;
}

bool CBtEngine::Snapshot(int64_t id, TorrentSnapshot& out) const {
    if(!m_impl)
        return false;
    std::lock_guard<std::mutex> lock(m_impl->snapMutex);
    auto it = m_impl->snapshots.find(id);
    if(it == m_impl->snapshots.end()) {
        auto err = m_impl->errors.find(id);
        if(err == m_impl->errors.end())
            return false;
        out = TorrentSnapshot();
        out.id = id;
        out.error = err->second;
        return true;
    }
    out = it->second;
    return true;
}

std::vector<CBtEngine::TorrentSnapshot> CBtEngine::Snapshots() const {
    std::vector<TorrentSnapshot> out;
    if(!m_impl)
        return out;
    std::lock_guard<std::mutex> lock(m_impl->snapMutex);
    out.reserve(m_impl->snapshots.size() + m_impl->errors.size());
    for(const auto& kv : m_impl->snapshots)
        out.push_back(kv.second);
    // 加入/解析阶段就失败、还没生成过快照的任务也要让管理器看到错误
    for(const auto& kv : m_impl->errors) {
        if(m_impl->snapshots.find(kv.first) != m_impl->snapshots.end())
            continue;
        TorrentSnapshot snapshot;
        snapshot.id = kv.first;
        snapshot.error = kv.second;
        out.push_back(std::move(snapshot));
    }
    return out;
}

CBtEngine::SessionInfo CBtEngine::Info() const {
    SessionInfo info;
    if(!m_impl || !m_impl->available)
        return info;
    info.available = true;
#ifdef LIBTORRENT_VERSION
    info.version = LIBTORRENT_VERSION;
#endif
    info.listenPort = m_impl->listenPort;
    info.externalIp = m_impl->externalIp;
    info.natLog = m_impl->natLog;
    info.dhtNodes = m_impl->dhtNodes;
    info.dht = m_impl->config.dht;
    info.lsd = m_impl->config.lsd;
    info.upnp = m_impl->config.upnp;
    info.natpmp = m_impl->config.natpmp;
    info.altSpeed = m_impl->config.altSpeedEnabled;
    info.downloadLimit = info.altSpeed ? m_impl->config.altDownloadLimit
                                       : m_impl->config.downloadLimit;
    info.uploadLimit = info.altSpeed ? m_impl->config.altUploadLimit
                                     : m_impl->config.uploadLimit;
    info.altDownloadLimit = m_impl->config.altDownloadLimit;
    info.altUploadLimit = m_impl->config.altUploadLimit;
    {
        std::lock_guard<std::mutex> lock(m_impl->snapMutex);
        info.torrents = static_cast<int>(m_impl->snapshots.size());
        for(const auto& kv : m_impl->snapshots) {
            info.downloadRate += kv.second.downloadRate;
            info.uploadRate += kv.second.uploadRate;
            info.connections += static_cast<int>(kv.second.peers.size());
        }
    }
    return info;
}

void CBtEngine::SaveResume(int64_t id) {
    if(!m_impl || !m_impl->available)
        return;
    m_impl->pendingResume.fetch_add(1);
    m_impl->Post([id](Impl& impl) {
        auto it = impl.entries.find(id);
        if(it == impl.entries.end() || !it->second.handle.is_valid()) {
            impl.pendingResume.fetch_sub(1);
            impl.cmdCv.notify_all();
            return;
        }
        it->second.handle.save_resume_data(lt::torrent_handle::save_info_dict);
    });
}

void CBtEngine::SaveAllResume() {
    if(!m_impl || !m_impl->available)
        return;
    m_impl->Post([](Impl& impl) {
        for(auto& [id, entry] : impl.entries) {
            if(!entry.handle.is_valid())
                continue;
            impl.pendingResume.fetch_add(1);
            entry.handle.save_resume_data(lt::torrent_handle::save_info_dict);
        }
    });
    const int64_t deadline = NowMs() + 3000;
    while(m_impl->pendingResume.load() > 0 && NowMs() < deadline) {
        std::unique_lock<std::mutex> lock(m_impl->cmdMutex);
        m_impl->cmdCv.wait_for(lock, std::chrono::milliseconds(50));
    }
}

#else // !LINAS_WITH_BT

struct CBtEngine::Impl {};

CBtEngine::CBtEngine() = default;
CBtEngine::~CBtEngine() = default;

bool CBtEngine::Init(const Config&, std::string& error) {
    error = "BT 未启用（编译时未找到 libtorrent）";
    return false;
}
void CBtEngine::Shutdown() {}
bool CBtEngine::Available() const { return false; }
int  CBtEngine::ListenPort() const { return 0; }
void CBtEngine::ApplyConfig(const Config&) {}
bool CBtEngine::Add(const TorrentParams&, std::string& error) {
    error = "BT 未启用（编译时未找到 libtorrent）";
    return false;
}
void CBtEngine::Update(const TorrentParams&) {}
void CBtEngine::Pause(int64_t) {}
bool CBtEngine::PauseAndWait(int64_t, std::string&, int) { return true; }
void CBtEngine::Resume(int64_t) {}
void CBtEngine::Remove(int64_t, bool) {}
void CBtEngine::SetFileSelection(int64_t, const std::vector<int>&) {}
void CBtEngine::SetLimits(int64_t, int64_t, int64_t) {}
void CBtEngine::AddTrackers(int64_t, const std::vector<std::string>&, bool) {}
bool CBtEngine::InspectTorrent(const std::string&, TorrentMeta&, std::string& error) const {
    error = "BT 未启用（编译时未找到 libtorrent）";
    return false;
}
bool CBtEngine::InspectMagnet(const std::string&, TorrentMeta&, std::string& error) const {
    error = "BT 未启用（编译时未找到 libtorrent）";
    return false;
}
bool CBtEngine::InspectResume(const std::string&, const std::string&,
                              QbResumeInfo&, std::string& error) const {
    error = "BT 未启用（编译时未找到 libtorrent）";
    return false;
}
bool CBtEngine::Snapshot(int64_t, TorrentSnapshot&) const { return false; }
std::vector<CBtEngine::TorrentSnapshot> CBtEngine::Snapshots() const { return {}; }
CBtEngine::SessionInfo CBtEngine::Info() const { return {}; }
void CBtEngine::SaveResume(int64_t) {}
void CBtEngine::SaveAllResume() {}

#endif // LINAS_WITH_BT

} // namespace linas

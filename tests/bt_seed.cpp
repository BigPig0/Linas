/**
 * 离线下载 e2e 的本地做种器（仅测试用，不参与产品构建）。
 *
 * 用法：
 *   linas-bt-seed --torrent <file.torrent> --save <dir> --port <port> [--seconds 120]
 *
 * 启动后打印 `READY <port>`，然后做种直到超时/被杀。DHT/LSD/UPnP 全部关闭，
 * peer 只通过 torrent 内的本地 HTTP tracker 交换，保证测试可重复。
 */
#include <chrono>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include <libtorrent/add_torrent_params.hpp>
#include <libtorrent/error_code.hpp>
#include <libtorrent/session.hpp>
#include <libtorrent/settings_pack.hpp>
#include <libtorrent/torrent_flags.hpp>
#include <libtorrent/torrent_handle.hpp>
#include <libtorrent/torrent_info.hpp>
#include <libtorrent/torrent_status.hpp>

int main(int argc, char** argv) {
    std::string torrentPath;
    std::string savePath;
    int port = 0;
    int seconds = 180;

    for(int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto next = [&](std::string& out) {
            if(i + 1 < argc)
                out = argv[++i];
        };
        if(arg == "--torrent")
            next(torrentPath);
        else if(arg == "--save")
            next(savePath);
        else if(arg == "--port" && i + 1 < argc)
            port = std::atoi(argv[++i]);
        else if(arg == "--seconds" && i + 1 < argc)
            seconds = std::atoi(argv[++i]);
    }
    if(torrentPath.empty() || savePath.empty() || port <= 0) {
        std::cerr << "usage: --torrent <file> --save <dir> --port <port>\n";
        return 2;
    }

    lt::settings_pack pack;
    pack.set_str(lt::settings_pack::listen_interfaces,
                 "127.0.0.1:" + std::to_string(port));
    pack.set_bool(lt::settings_pack::enable_dht, false);
    pack.set_bool(lt::settings_pack::enable_lsd, false);
    pack.set_bool(lt::settings_pack::enable_upnp, false);
    pack.set_bool(lt::settings_pack::enable_natpmp, false);
    pack.set_int(lt::settings_pack::alert_mask,
                 static_cast<int>(static_cast<std::uint32_t>(
                     lt::alert_category::error | lt::alert_category::status)));

    lt::session session(pack);
    lt::error_code ec;
    auto info = std::make_shared<lt::torrent_info>(torrentPath, ec);
    if(ec) {
        std::cerr << "torrent error: " << ec.message() << "\n";
        return 1;
    }
    lt::add_torrent_params atp;
    atp.ti = info;
    atp.save_path = savePath;
    atp.flags |= lt::torrent_flags::seed_mode;
    atp.flags &= ~lt::torrent_flags::auto_managed;
    atp.flags &= ~lt::torrent_flags::paused;
    const lt::torrent_handle handle = session.add_torrent(std::move(atp), ec);
    if(ec) {
        std::cerr << "add error: " << ec.message() << "\n";
        return 1;
    }

    std::cout << "READY " << port << std::endl;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    while(std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        if(!handle.is_valid())
            break;
    }
    return 0;
}

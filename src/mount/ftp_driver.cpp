#include "ftp_driver.h"

#include <algorithm>
#include <filesystem>
#include <map>

#include "i_ftp.h"
#include "log.h"
#include "uvnetplus.h"

namespace linas {

std::shared_ptr<CFtpMountDriver> CFtpMountDriver::Create(const std::string& config,
                                                         uvNetPlus::CNet* net,
                                                         std::string& error) {
    error.clear();
    std::map<std::string, std::string> cfg;
    if(!ParseDriverConfig(config, cfg, error))
        return nullptr;
    const std::string host = DriverConfigValue(cfg, "host");
    if(host.empty()) {
        error = "FTP 缺少 host";
        return nullptr;
    }
    if(net == nullptr) {
        error = "网络环境不可用";
        return nullptr;
    }
    auto driver = std::shared_ptr<CFtpMountDriver>(new CFtpMountDriver());
    driver->m_client = net->CreateFtpClient();
    if(driver->m_client == nullptr) {
        error = "创建 FTP 客户端失败";
        return nullptr;
    }
    driver->m_host = host;
    driver->m_port = std::atoi(DriverConfigValue(cfg, "port", "21").c_str());
    if(driver->m_port <= 0 || driver->m_port > 65535)
        driver->m_port = 21;
    driver->m_user = DriverConfigValue(cfg, "username");
    driver->m_pass = DriverConfigValue(cfg, "password");
    driver->m_root = DriverConfigValue(cfg, "root");
    if(!driver->m_root.empty() && driver->m_root != "/") {
        const std::string norm = NormalizeDriverPath(driver->m_root);
        if(norm.empty()) {
            error = "root 非法";
            return nullptr;
        }
        driver->m_root = norm;
    }
    driver->m_tls = DriverConfigValue(cfg, "tls", "false") == "true";
    return driver;
}

CFtpMountDriver::~CFtpMountDriver() = default;

std::string CFtpMountDriver::RemotePath(const std::string& path) const {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty())
        return std::string();
    std::string out = m_root;
    if(out == "/")
        out.clear();
    out += norm;
    if(out.empty())
        out = "/";
    return out;
}

void CFtpMountDriver::WithConn(std::function<void(uvNetPlus::Ftp::CFtpConnect&)> fn,
                               std::function<void(bool, const std::string&)> done) {
    if(!m_client) {
        done(false, "FTP 客户端不可用");
        return;
    }
    auto finished = std::make_shared<bool>(false);
    auto fail = [done, finished](const std::string& err) {
        if(*finished)
            return;
        *finished = true;
        done(false, err);
    };
    uvNetPlus::Ftp::CFtpParam param;
    param.host = m_host;
    param.port = m_port;
    param.user = m_user;
    param.pwd = m_pass;
    param.dataMod = uvNetPlus::Ftp::FTP_DATA_MOD::PASV;   // 服务端多为被动模式
    param.character = uvNetPlus::Ftp::FTP_CHARACTER_SET::UTF8;
    param.useTls = m_tls;
    param.tlsVerify = false;
    param.onSuccess = [fn](uvNetPlus::Ftp::CFtpConnect& conn) { fn(conn); };
    param.onError = [fail](uvNetPlus::Ftp::CFtpConnect&, uvNetPlus::Ftp::CFtpMsg& msg) {
        fail(msg.replyStr.empty() ? "FTP 错误" : msg.replyStr);
    };
    m_client->Connect(param);
}

void CFtpMountDriver::List(const std::string& path, ListCb cb) {
    const std::string remote = RemotePath(path);
    if(remote.empty()) {
        cb(false, {}, "路径非法");
        return;
    }
    WithConn([this, remote, cb](uvNetPlus::Ftp::CFtpConnect& conn) {
        conn.ChangeWorkingDirectory(remote, [this, connPtr = &conn, cb](
                                              uvNetPlus::Ftp::CFtpConnect& c) {
            (void)connPtr;
            c.List([cb](uvNetPlus::Ftp::CFtpConnect& cc,
                        std::list<uvNetPlus::Ftp::CFtpFile> files) {
                std::vector<MountEntry> out;
                for(const auto& f : files) {
                    if(f.name == "." || f.name == "..")
                        continue;
                    MountEntry e;
                    e.name = f.name;
                    e.isDir = f.isDir;
                    e.size = f.size;
                    out.push_back(std::move(e));
                }
                std::sort(out.begin(), out.end(), [](const MountEntry& a, const MountEntry& b) {
                    if(a.isDir != b.isDir)
                        return a.isDir;
                    return a.name < b.name;
                });
                cc.Close();
                cb(true, out, "");
            });
        });
    }, [cb](bool, const std::string& err) { cb(false, {}, err); });
}

void CFtpMountDriver::Stat(const std::string& path, StatCb cb) {
    const std::string remote = RemotePath(path);
    if(remote.empty() || remote == "/") {
        MountEntry e;
        e.name = "/";
        e.isDir = true;
        cb(true, e, "");
        return;
    }
    const size_t slash = remote.rfind('/');
    const std::string parent = slash == std::string::npos || slash == 0
                                   ? "/" : remote.substr(0, slash);
    const std::string name = remote.substr(slash == std::string::npos ? 0 : slash + 1);
    WithConn([parent, name, cb](uvNetPlus::Ftp::CFtpConnect& conn) {
        conn.ChangeWorkingDirectory(parent, [name, cb](uvNetPlus::Ftp::CFtpConnect& c) {
            c.List([name, cb](uvNetPlus::Ftp::CFtpConnect& cc,
                              std::list<uvNetPlus::Ftp::CFtpFile> files) {
                for(const auto& f : files) {
                    if(f.name != name)
                        continue;
                    MountEntry e;
                    e.name = f.name;
                    e.isDir = f.isDir;
                    e.size = f.size;
                    cc.Close();
                    cb(true, e, "");
                    return;
                }
                cc.Close();
                cb(false, {}, "不存在");
            });
        });
    }, [cb](bool, const std::string& err) { cb(false, {}, err); });
}

void CFtpMountDriver::ReadRange(const std::string& path, uint64_t offset,
                                uint64_t length, DataCb cb) {
    const std::string remote = RemotePath(path);
    if(remote.empty() || length == 0) {
        cb(false, {}, "路径非法");
        return;
    }
    WithConn([offset, length, remote, cb](uvNetPlus::Ftp::CFtpConnect& conn) {
        // DownloadFrom 的数据回调在传输完成时一次性交付全部数据
        conn.DownloadFrom(remote, offset,
            [length, cb](uvNetPlus::Ftp::CFtpConnect& c, std::string_view chunk) {
                std::string out(chunk.data(), std::min<size_t>(chunk.size(),
                                                               static_cast<size_t>(length)));
                c.Close();
                cb(true, out, "");
            });
    }, [cb](bool, const std::string& err) { cb(false, {}, err); });
}

void CFtpMountDriver::Write(const std::string& path, const std::string& data, OpCb cb) {
    const std::string remote = RemotePath(path);
    if(remote.empty()) {
        cb(false, "路径非法");
        return;
    }
    WithConn([remote, data, cb](uvNetPlus::Ftp::CFtpConnect& conn) {
        conn.Upload(remote, data, [cb](uvNetPlus::Ftp::CFtpConnect& c) {
            c.Close();
            cb(true, "");
        });
    }, [cb](bool, const std::string& err) { cb(false, err); });
}

void CFtpMountDriver::WriteFile(const std::string& path, const std::string& filePath,
                                uint64_t size, OpCb cb) {
    (void)size;
    const std::string remote = RemotePath(path);
    if(remote.empty()) {
        cb(false, "路径非法");
        return;
    }
    WithConn([remote, filePath, cb](uvNetPlus::Ftp::CFtpConnect& conn) {
        conn.UploadFile(remote, filePath, [cb](uvNetPlus::Ftp::CFtpConnect& c) {
            c.Close();
            cb(true, "");
        });
    }, [cb](bool, const std::string& err) { cb(false, err); });
}

bool CFtpMountDriver::ReadToFile(const std::string& path,
                                 const std::string& filePath, ProgressCb progress,
                                 OpCb cb) {
    const std::string remote = RemotePath(path);
    if(remote.empty()) {
        cb(false, "路径非法");
        return true;
    }
    WithConn([remote, filePath, progress, cb](uvNetPlus::Ftp::CFtpConnect& conn) {
        conn.DownloadFile(remote, filePath,
            [filePath, progress, cb](uvNetPlus::Ftp::CFtpConnect& c) {
            c.Close();
            if(progress) {
                std::error_code ec;
                const uint64_t size = std::filesystem::file_size(filePath, ec);
                progress(ec ? 0 : size, ec ? 0 : size);
            }
            cb(true, "");
        });
    }, [cb](bool, const std::string& err) { cb(false, err); });
    return true;
}

void CFtpMountDriver::Mkdir(const std::string& path, OpCb cb) {
    const std::string remote = RemotePath(path);
    if(remote.empty()) {
        cb(false, "路径非法");
        return;
    }
    WithConn([remote, cb](uvNetPlus::Ftp::CFtpConnect& conn) {
        conn.MakeDirectory(remote, [cb](uvNetPlus::Ftp::CFtpConnect& c) {
            c.Close();
            cb(true, "");
        });
    }, [cb](bool, const std::string& err) { cb(false, err); });
}

void CFtpMountDriver::Remove(const std::string& path, OpCb cb) {
    const std::string remote = RemotePath(path);
    if(remote.empty()) {
        cb(false, "路径非法");
        return;
    }
    WithConn([remote, cb](uvNetPlus::Ftp::CFtpConnect& conn) {
        // 先按文件删除，失败再按目录删除（PHP/FTP 无通用“按类型删除”）
        conn.DelFile(remote, [cb, remote](uvNetPlus::Ftp::CFtpConnect& c) {
            c.RmDirectory(remote, [cb](uvNetPlus::Ftp::CFtpConnect& cc) {
                cc.Close();
                cb(true, "");
            });
        });
    }, [cb](bool, const std::string& err) { cb(false, err); });
}

void CFtpMountDriver::Rename(const std::string& from, const std::string& to, OpCb cb) {
    const std::string src = RemotePath(from);
    const std::string dst = RemotePath(to);
    if(src.empty() || dst.empty()) {
        cb(false, "路径非法");
        return;
    }
    WithConn([src, dst, cb](uvNetPlus::Ftp::CFtpConnect& conn) {
        conn.Rename(src, dst, [cb](uvNetPlus::Ftp::CFtpConnect& c) {
            c.Close();
            cb(true, "");
        });
    }, [cb](bool, const std::string& err) { cb(false, err); });
}

} // namespace linas

#include "sftp_driver.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <vector>

#include "i_ssh.h"
#include "log.h"
#include "random.h"
#include "uvnetplus.h"

namespace fs = std::filesystem;

namespace linas {

std::shared_ptr<CSftpMountDriver> CSftpMountDriver::Create(const std::string& config,
                                                           uvNetPlus::CNet* net,
                                                           std::string& error) {
    error.clear();
    std::map<std::string, std::string> cfg;
    if(!ParseDriverConfig(config, cfg, error))
        return nullptr;
    if(net == nullptr) {
        error = "网络环境不可用";
        return nullptr;
    }
    auto driver = std::shared_ptr<CSftpMountDriver>(new CSftpMountDriver());
    driver->m_net = net;
    driver->m_host = DriverConfigValue(cfg, "host");
    if(driver->m_host.empty()) {
        error = "SFTP 缺少 host";
        return nullptr;
    }
    driver->m_port = std::atoi(DriverConfigValue(cfg, "port", "22").c_str());
    if(driver->m_port <= 0 || driver->m_port > 65535)
        driver->m_port = 22;
    driver->m_user = DriverConfigValue(cfg, "username");
    driver->m_pass = DriverConfigValue(cfg, "password");
    const std::string root = DriverConfigValue(cfg, "root");
    if(!root.empty() && root != "/") {
        const std::string norm = NormalizeDriverPath(root);
        if(norm.empty()) {
            error = "root 非法";
            return nullptr;
        }
        driver->m_root = norm;
    }
    return driver;
}

std::string CSftpMountDriver::Remote(const std::string& path) const {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty())
        return std::string();
    std::string base = m_root;
    if(base == "/")
        base.clear();
    std::string out = base + norm;
    return out.empty() ? std::string("/") : out;
}

void CSftpMountDriver::Submit(std::function<void()> run, Fail fail) {
    m_jobs.push_back(Job{std::move(run), std::move(fail)});
    if(m_ready) {
        Pump();
        return;
    }
    if(!m_connecting)
        Connect();
}

void CSftpMountDriver::Pump() {
    if(!m_ready || m_busy || m_jobs.empty())
        return;
    Job job = std::move(m_jobs.front());
    m_jobs.pop_front();
    m_busy = true;
    job.run();
}

void CSftpMountDriver::Finish() {
    m_busy = false;
    Pump();
}

void CSftpMountDriver::FailAll(const std::string& error) {
    LINAS_WARN("SFTP 挂载会话失败: %s", error.c_str());
    m_ready = false;
    m_connecting = false;
    m_busy = false;
    m_sftp.reset();
    m_ssh.reset();
    auto jobs = std::move(m_jobs);
    m_jobs.clear();
    for(auto& job : jobs) {
        if(job.fail)
            job.fail(error);
    }
}

void CSftpMountDriver::Connect() {
    if(m_connecting)
        return;
    m_connecting = true;
    auto self = shared_from_this();
    m_ssh = m_net->CreateSshClient();
    if(m_ssh == nullptr) {
        FailAll("创建 SSH 客户端失败");
        return;
    }
    m_ssh->OnHostKey = [](uvNetPlus::Ssh::CSSHClient&, std::string_view,
                          std::string_view) { return true; };
    m_ssh->OnConnect = [self](uvNetPlus::Ssh::CSSHClient&, std::string_view err) {
        if(!err.empty())
            self->FailAll(std::string(err));
    };
    m_ssh->OnKexDone = [self](uvNetPlus::Ssh::CSSHClient& c, std::string_view err) {
        if(!err.empty()) {
            self->FailAll(std::string(err));
            return;
        }
        c.AuthPassword(self->m_user, self->m_pass);
    };
    m_ssh->OnAuth = [self](uvNetPlus::Ssh::CSSHClient&, bool ok, std::string_view err) {
        if(!ok) {
            self->FailAll(err.empty() ? "认证失败" : std::string(err));
            return;
        }
        self->m_sftp = uvNetPlus::Ssh::CSftpClient::Create(self->m_ssh);
        if(self->m_sftp == nullptr) {
            self->FailAll("创建 SFTP 会话失败");
            return;
        }
        self->m_sftp->OnReady = [self](uvNetPlus::Ssh::CSftpClient&,
                                       std::string_view e) {
            if(!e.empty()) {
                self->FailAll(std::string(e));
                return;
            }
            self->m_ready = true;
            self->m_connecting = false;
            self->Pump();
        };
        self->m_sftp->OnClosed = [self](uvNetPlus::Ssh::CSftpClient&,
                                        std::string_view) {
            self->FailAll("SFTP 会话已断开");
        };
    };
    if(!m_ssh->Connect(m_host, static_cast<uint32_t>(m_port)))
        FailAll("无法连接 SFTP 服务器");
}

void CSftpMountDriver::List(const std::string& path, ListCb cb) {
    const std::string remote = Remote(path);
    if(remote.empty()) {
        cb(false, {}, "路径非法");
        return;
    }
    auto self = shared_from_this();
    Submit([self, remote, cb]() {
        self->m_sftp->List(remote, [self, cb](
            uint32_t status, const std::vector<uvNetPlus::Ssh::SftpDirEntry>& entries,
            std::string_view msg) {
            if(status != 0) {
                cb(false, {}, msg.empty() ? "列目录失败" : std::string(msg));
                self->Finish();
                return;
            }
            std::vector<MountEntry> out;
            for(const auto& e : entries) {
                if(e.name == "." || e.name == "..")
                    continue;
                MountEntry item;
                item.name = e.name;
                item.isDir = e.attrs.IsDir();
                item.size = e.attrs.size;
                item.mtime = e.attrs.mtime;
                out.push_back(std::move(item));
            }
            std::sort(out.begin(), out.end(), [](const MountEntry& a,
                                                 const MountEntry& b) {
                if(a.isDir != b.isDir)
                    return a.isDir;
                return a.name < b.name;
            });
            cb(true, out, "");
            self->Finish();
        });
    }, [cb](const std::string& error) { cb(false, {}, error); });
}

void CSftpMountDriver::Stat(const std::string& path, StatCb cb) {
    const std::string remote = Remote(path);
    if(remote.empty()) {
        cb(false, {}, "路径非法");
        return;
    }
    auto self = shared_from_this();
    Submit([self, remote, cb]() {
        self->m_sftp->Stat(remote, [self, cb, remote](
            uint32_t status, const uvNetPlus::Ssh::SftpAttrs& attrs,
            std::string_view msg) {
            if(status != 0) {
                cb(false, {}, msg.empty() ? "不存在" : std::string(msg));
                self->Finish();
                return;
            }
            MountEntry e;
            const size_t slash = remote.rfind('/');
            e.name = slash == std::string::npos ? remote : remote.substr(slash + 1);
            e.isDir = attrs.IsDir();
            e.size = attrs.size;
            e.mtime = attrs.mtime;
            cb(true, e, "");
            self->Finish();
        });
    }, [cb](const std::string& error) { cb(false, {}, error); });
}

void CSftpMountDriver::ReadRange(const std::string& path, uint64_t offset,
                                 uint64_t length, DataCb cb) {
    const std::string remote = Remote(path);
    if(remote.empty() || length == 0) {
        cb(false, {}, "路径非法");
        return;
    }
    auto self = shared_from_this();
    const std::string tmp = (fs::temp_directory_path()
                             / ("linas-sftp-" + CryptoRandomHex(12))).string();
    Submit([self, remote, offset, length, tmp, cb]() {
        self->m_sftp->Download(remote, tmp,
            [self, offset, length, tmp, cb](uint32_t status, std::string_view msg) {
            auto done = [self, tmp, cb](bool ok, const std::string& data,
                                        const std::string& err) {
                std::error_code ec;
                fs::remove(tmp, ec);
                cb(ok, data, err);
                self->Finish();
            };
            if(status != 0) {
                done(false, {}, msg.empty() ? "下载失败" : std::string(msg));
                return;
            }
            std::ifstream in(tmp, std::ios::binary);
            if(!in) {
                done(false, {}, "无法读取临时文件");
                return;
            }
            in.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
            std::string data(static_cast<size_t>(length), '\0');
            in.read(&data[0], static_cast<std::streamsize>(length));
            data.resize(static_cast<size_t>(in.gcount()));
            done(true, data, "");
        });
    }, [cb](const std::string& error) { cb(false, {}, error); });
}

void CSftpMountDriver::Write(const std::string& path, const std::string& data, OpCb cb) {
    const std::string remote = Remote(path);
    if(remote.empty() || remote == "/") {
        cb(false, "路径非法");
        return;
    }
    if(data.size() > 512ull * 1024 * 1024) {
        cb(false, "文件超过 512MB");
        return;
    }
    auto self = shared_from_this();
    const std::string tmp = (fs::temp_directory_path()
                             / ("linas-sftp-up-" + CryptoRandomHex(12))).string();
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if(!out) {
            cb(false, "无法创建临时文件");
            return;
        }
        out.write(data.data(), static_cast<std::streamsize>(data.size()));
    }
    Submit([self, remote, tmp, cb]() {
        self->m_sftp->Upload(tmp, remote,
            [self, tmp, cb](uint32_t status, std::string_view msg) {
            std::error_code ec;
            fs::remove(tmp, ec);
            cb(status == 0, status == 0 ? ""
                                        : (msg.empty() ? "上传失败" : std::string(msg)));
            self->Finish();
        });
    }, [cb](const std::string& error) { cb(false, error); });
}

void CSftpMountDriver::WriteFile(const std::string& path, const std::string& filePath,
                                 uint64_t size, OpCb cb) {
    (void)size;
    const std::string remote = Remote(path);
    if(remote.empty() || remote == "/") {
        cb(false, "路径非法");
        return;
    }
    auto self = shared_from_this();
    Submit([self, remote, filePath, cb]() {
        self->m_sftp->Upload(filePath, remote,
            [self, cb](uint32_t status, std::string_view msg) {
            cb(status == 0, status == 0 ? ""
                                        : (msg.empty() ? "上传失败" : std::string(msg)));
            self->Finish();
        });
    }, [cb](const std::string& error) { cb(false, error); });
}

bool CSftpMountDriver::ReadToFile(const std::string& path,
                                  const std::string& filePath, ProgressCb progress,
                                  OpCb cb) {
    const std::string remote = Remote(path);
    if(remote.empty() || remote == "/") {
        cb(false, "路径非法");
        return true;
    }
    auto self = shared_from_this();
    Submit([self, remote, filePath, progress, cb]() {
        self->m_sftp->Download(remote, filePath,
            [self, filePath, progress, cb](uint32_t status, std::string_view msg) {
            if(status != 0) {
                cb(false, msg.empty() ? "下载失败" : std::string(msg));
                self->Finish();
                return;
            }
            if(progress) {
                std::error_code ec;
                const uint64_t size = fs::file_size(filePath, ec);
                progress(ec ? 0 : size, ec ? 0 : size);
            }
            cb(true, "");
            self->Finish();
        });
    }, [cb](const std::string& error) { cb(false, error); });
    return true;
}

void CSftpMountDriver::Mkdir(const std::string& path, OpCb cb) {
    const std::string remote = Remote(path);
    if(remote.empty() || remote == "/") {
        cb(false, "路径非法");
        return;
    }
    auto self = shared_from_this();
    Submit([self, remote, cb]() {
        self->m_sftp->Mkdir(remote, [self, cb](uint32_t status, std::string_view msg) {
            cb(status == 0, status == 0 ? ""
                                        : (msg.empty() ? "创建目录失败" : std::string(msg)));
            self->Finish();
        });
    }, [cb](const std::string& error) { cb(false, error); });
}

void CSftpMountDriver::Remove(const std::string& path, OpCb cb) {
    const std::string remote = Remote(path);
    if(remote.empty() || remote == "/") {
        cb(false, "路径非法");
        return;
    }
    auto self = shared_from_this();
    Submit([self, remote, cb]() {
        self->m_sftp->Stat(remote, [self, remote, cb](
            uint32_t status, const uvNetPlus::Ssh::SftpAttrs& attrs,
            std::string_view msg) {
            if(status != 0) {
                cb(false, msg.empty() ? "不存在" : std::string(msg));
                self->Finish();
                return;
            }
            auto done = [self, cb](uint32_t st, std::string_view m) {
                cb(st == 0, st == 0 ? "" : (m.empty() ? "删除失败" : std::string(m)));
                self->Finish();
            };
            if(attrs.IsDir())
                self->m_sftp->Rmdir(remote, done);
            else
                self->m_sftp->Remove(remote, done);
        });
    }, [cb](const std::string& error) { cb(false, error); });
}

void CSftpMountDriver::Rename(const std::string& from, const std::string& to, OpCb cb) {
    const std::string src = Remote(from);
    const std::string dst = Remote(to);
    if(src.empty() || dst.empty() || src == "/" || dst == "/") {
        cb(false, "路径非法");
        return;
    }
    auto self = shared_from_this();
    Submit([self, src, dst, cb]() {
        self->m_sftp->Rename(src, dst,
            [self, cb](uint32_t status, std::string_view msg) {
            cb(status == 0, status == 0 ? ""
                                        : (msg.empty() ? "重命名失败" : std::string(msg)));
            self->Finish();
        });
    }, [cb](const std::string& error) { cb(false, error); });
}

} // namespace linas

#include "smb_driver.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <vector>

#include "i_smb.h"
#include "log.h"
#include "uvnetplus.h"

namespace linas {

std::shared_ptr<CSmbMountDriver> CSmbMountDriver::Create(const std::string& config,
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
    auto driver = std::shared_ptr<CSmbMountDriver>(new CSmbMountDriver());
    driver->m_net = net;
    driver->m_host = DriverConfigValue(cfg, "host");
    if(driver->m_host.empty()) {
        error = "SMB 缺少 host";
        return nullptr;
    }
    driver->m_port = std::atoi(DriverConfigValue(cfg, "port", "445").c_str());
    if(driver->m_port <= 0 || driver->m_port > 65535)
        driver->m_port = 445;
    driver->m_share = DriverConfigValue(cfg, "share");
    if(driver->m_share.empty()) {
        error = "SMB 缺少 share（共享名）";
        return nullptr;
    }
    driver->m_user = DriverConfigValue(cfg, "username");
    driver->m_pass = DriverConfigValue(cfg, "password");
    driver->m_domain = DriverConfigValue(cfg, "domain");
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

std::string CSmbMountDriver::Remote(const std::string& path) const {
    const std::string norm = NormalizeDriverPath(path);
    if(norm.empty())
        return std::string();
    std::string base = m_root;
    if(base == "/")
        base.clear();
    std::string out = base + norm;
    if(out == "/")
        out.clear();
    while(!out.empty() && out.front() == '/')
        out.erase(out.begin());
    return out;
}

void CSmbMountDriver::Submit(std::function<void()> run, Fail fail) {
    m_jobs.push_back(Job{std::move(run), std::move(fail)});
    if(m_ready) {
        Pump();
        return;
    }
    if(!m_connecting)
        Connect();
}

void CSmbMountDriver::Pump() {
    if(!m_ready || m_busy || m_jobs.empty())
        return;
    Job job = std::move(m_jobs.front());
    m_jobs.pop_front();
    m_busy = true;
    job.run();
}

void CSmbMountDriver::Finish() {
    m_busy = false;
    Pump();
}

void CSmbMountDriver::FailAll(const std::string& error) {
    LINAS_WARN("SMB 挂载会话失败: %s", error.c_str());
    m_ready = false;
    m_connecting = false;
    m_busy = false;
    m_client.reset();
    auto jobs = std::move(m_jobs);
    m_jobs.clear();
    for(auto& job : jobs) {
        if(job.fail)
            job.fail(error);
    }
}

void CSmbMountDriver::Connect() {
    if(m_connecting)
        return;
    m_connecting = true;
    auto self = shared_from_this();
    m_client = m_net->CreateSmbClient();
    if(m_client == nullptr) {
        FailAll("创建 SMB 客户端失败");
        return;
    }
    m_client->OnConnect = [self](uvNetPlus::Smb::CSmbClient&,
                                 std::string_view err) {
        if(!err.empty()) {
            self->FailAll(std::string(err));
            return;
        }
        self->m_client->Auth(self->m_user, self->m_pass, self->m_domain);
    };
    m_client->OnAuth = [self](uvNetPlus::Smb::CSmbClient&, bool ok,
                              std::string_view err) {
        if(!ok) {
            self->FailAll(err.empty() ? "认证失败" : std::string(err));
            return;
        }
        self->m_ready = true;
        self->m_connecting = false;
        self->Pump();
    };
    m_client->OnError = [self](uvNetPlus::Smb::CSmbClient&,
                               std::string_view err) {
        self->FailAll(err.empty() ? "SMB 连接断开" : std::string(err));
    };
    if(!m_client->Connect(m_host, static_cast<uint32_t>(m_port)))
        FailAll("无法连接 SMB 服务器");
}

void CSmbMountDriver::List(const std::string& path, ListCb cb) {
    const std::string remote = Remote(path);
    if(remote.empty() && NormalizeDriverPath(path) != "/") {
        cb(false, {}, "路径非法");
        return;
    }
    auto self = shared_from_this();
    Submit([self, remote, cb]() {
        self->m_client->List(self->m_share, remote,
            [self, cb](uvNetPlus::Smb::CSmbClient&, bool ok,
                       const std::vector<uvNetPlus::Smb::SmbDirEntry>& entries,
                       std::string_view err) {
            if(!ok) {
                cb(false, {}, err.empty() ? "列目录失败" : std::string(err));
                self->Finish();
                return;
            }
            std::vector<MountEntry> out;
            for(const auto& e : entries) {
                if(e.name == "." || e.name == "..")
                    continue;
                MountEntry item;
                item.name = e.name;
                item.isDir = e.IsDir();
                item.size = e.size;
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

void CSmbMountDriver::Stat(const std::string& path, StatCb cb) {
    const std::string remote = Remote(path);
    if(remote.empty() && NormalizeDriverPath(path) != "/") {
        cb(false, {}, "路径非法");
        return;
    }
    auto self = shared_from_this();
    Submit([self, remote, cb, path]() {
        self->m_client->Stat(self->m_share, remote,
            [self, cb, path](uvNetPlus::Smb::CSmbClient&, bool ok,
                             const uvNetPlus::Smb::SmbFileInfo& info,
                             std::string_view err) {
            if(!ok) {
                cb(false, {}, err.empty() ? "不存在" : std::string(err));
                self->Finish();
                return;
            }
            MountEntry e;
            const std::string norm = NormalizeDriverPath(path);
            const size_t slash = norm.rfind('/');
            e.name = slash == std::string::npos ? norm : norm.substr(slash + 1);
            e.isDir = info.isDir;
            e.size = info.size;
            cb(true, e, "");
            self->Finish();
        });
    }, [cb](const std::string& error) { cb(false, {}, error); });
}

void CSmbMountDriver::ReadRange(const std::string& path, uint64_t offset,
                                uint64_t length, DataCb cb) {
    const std::string remote = Remote(path);
    if(remote.empty() || length == 0) {
        cb(false, {}, "路径非法");
        return;
    }
    auto self = shared_from_this();
    Submit([self, remote, offset, length, cb]() {
        auto data = std::make_shared<std::string>();
        self->m_client->Download(self->m_share, remote,
            [data](uint64_t, const char* buf, size_t len) {
                data->append(buf, len);
            },
            [self, data, offset, length, cb](uvNetPlus::Smb::CSmbClient&, bool ok,
                                             uint64_t, std::string_view err) {
            if(!ok) {
                cb(false, {}, err.empty() ? "下载失败" : std::string(err));
                self->Finish();
                return;
            }
            if(offset >= data->size()) {
                cb(true, std::string(), "");
                self->Finish();
                return;
            }
            const size_t take = static_cast<size_t>(
                std::min<uint64_t>(length, data->size() - offset));
            cb(true, data->substr(static_cast<size_t>(offset), take), "");
            self->Finish();
        });
    }, [cb](const std::string& error) { cb(false, {}, error); });
}

void CSmbMountDriver::Write(const std::string& path, const std::string& data, OpCb cb) {
    const std::string remote = Remote(path);
    if(remote.empty()) {
        cb(false, "路径非法");
        return;
    }
    if(data.size() > 512ull * 1024 * 1024) {
        cb(false, "文件超过 512MB");
        return;
    }
    auto self = shared_from_this();
    auto buffered = std::make_shared<std::string>(data);
    Submit([self, remote, buffered, cb]() {
        auto source = [buffered](uint64_t offset, char* buf, size_t maxLen) -> size_t {
            if(offset >= buffered->size())
                return 0;
            const size_t take = static_cast<size_t>(
                std::min<uint64_t>(maxLen, buffered->size() - offset));
            std::memcpy(buf, buffered->data() + offset, take);
            return take;
        };
        self->m_client->Upload(self->m_share, remote, source,
            [self, cb](uvNetPlus::Smb::CSmbClient&, bool ok, uint64_t,
                       std::string_view err) {
            cb(ok, ok ? "" : (err.empty() ? "上传失败" : std::string(err)));
            self->Finish();
        });
    }, [cb](const std::string& error) { cb(false, error); });
}

void CSmbMountDriver::WriteFile(const std::string& path, const std::string& filePath,
                               uint64_t size, OpCb cb) {
    (void)size;
    const std::string remote = Remote(path);
    if(remote.empty()) {
        cb(false, "路径非法");
        return;
    }
    auto file = std::make_shared<std::ifstream>(filePath, std::ios::binary);
    if(!*file) {
        cb(false, "无法打开临时文件");
        return;
    }
    auto self = shared_from_this();
    Submit([self, remote, file, cb]() {
        auto source = [file](uint64_t offset, char* buf, size_t maxLen) -> size_t {
            file->clear();
            file->seekg(static_cast<std::streamoff>(offset));
            if(!*file)
                return 0;
            file->read(buf, static_cast<std::streamsize>(maxLen));
            return static_cast<size_t>(file->gcount());
        };
        self->m_client->Upload(self->m_share, remote, source,
            [self, cb](uvNetPlus::Smb::CSmbClient&, bool ok, uint64_t,
                       std::string_view err) {
            cb(ok, ok ? "" : (err.empty() ? "上传失败" : std::string(err)));
            self->Finish();
        });
    }, [cb](const std::string& error) { cb(false, error); });
}

bool CSmbMountDriver::ReadToFile(const std::string& path,
                                 const std::string& filePath, ProgressCb progress,
                                 OpCb cb) {
    const std::string remote = Remote(path);
    if(remote.empty()) {
        cb(false, "路径非法");
        return true;
    }
    auto out = std::make_shared<std::ofstream>(filePath,
                                               std::ios::binary | std::ios::trunc);
    if(!*out) {
        cb(false, "无法创建本地文件");
        return true;
    }
    auto self = shared_from_this();
    Submit([self, remote, out, progress, cb]() {
        auto written = std::make_shared<uint64_t>(0);
        self->m_client->Download(self->m_share, remote,
            [out, written, progress](uint64_t, const char* buf, size_t len) {
            out->write(buf, static_cast<std::streamsize>(len));
            *written += len;
            if(progress)
                progress(*written, 0);
        },
            [self, out, written, progress, cb](uvNetPlus::Smb::CSmbClient&, bool ok,
                                               uint64_t total, std::string_view err) {
            out->close();
            if(!ok) {
                cb(false, err.empty() ? "下载失败" : std::string(err));
                self->Finish();
                return;
            }
            if(progress)
                progress(total ? total : *written, total ? total : *written);
            cb(true, "");
            self->Finish();
        });
    }, [cb](const std::string& error) { cb(false, error); });
    return true;
}

void CSmbMountDriver::Mkdir(const std::string& path, OpCb cb) {
    const std::string remote = Remote(path);
    if(remote.empty()) {
        cb(false, "路径非法");
        return;
    }
    auto self = shared_from_this();
    Submit([self, remote, cb]() {
        self->m_client->Mkdir(self->m_share, remote,
            [self, cb](uvNetPlus::Smb::CSmbClient&, bool ok, std::string_view err) {
            cb(ok, ok ? "" : (err.empty() ? "创建目录失败" : std::string(err)));
            self->Finish();
        });
    }, [cb](const std::string& error) { cb(false, error); });
}

void CSmbMountDriver::Remove(const std::string& path, OpCb cb) {
    const std::string remote = Remote(path);
    if(remote.empty()) {
        cb(false, "路径非法");
        return;
    }
    auto self = shared_from_this();
    Submit([self, remote, cb]() {
        self->m_client->Stat(self->m_share, remote,
            [self, remote, cb](uvNetPlus::Smb::CSmbClient&, bool ok,
                               const uvNetPlus::Smb::SmbFileInfo& info,
                               std::string_view err) {
            if(!ok) {
                cb(false, err.empty() ? "不存在" : std::string(err));
                self->Finish();
                return;
            }
            auto done = [self, cb](uvNetPlus::Smb::CSmbClient&, bool good,
                                   std::string_view e) {
                cb(good, good ? "" : (e.empty() ? "删除失败" : std::string(e)));
                self->Finish();
            };
            if(info.isDir)
                self->m_client->Rmdir(self->m_share, remote, done);
            else
                self->m_client->Remove(self->m_share, remote, done);
        });
    }, [cb](const std::string& error) { cb(false, error); });
}

void CSmbMountDriver::Rename(const std::string& from, const std::string& to, OpCb cb) {
    const std::string src = Remote(from);
    const std::string dst = Remote(to);
    if(src.empty() || dst.empty()) {
        cb(false, "路径非法");
        return;
    }
    auto self = shared_from_this();
    Submit([self, src, dst, cb]() {
        self->m_client->Rename(self->m_share, src, dst,
            [self, cb](uvNetPlus::Smb::CSmbClient&, bool ok, std::string_view err) {
            cb(ok, ok ? "" : (err.empty() ? "重命名失败" : std::string(err)));
            self->Finish();
        });
    }, [cb](const std::string& error) { cb(false, error); });
}

} // namespace linas

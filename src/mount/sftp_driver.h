#pragma once

#include "i_driver.h"

#include <deque>
#include <functional>
#include <memory>
#include <string>

namespace uvNetPlus {
class CNet;
namespace Ssh {
class CSSHClient;
class CSftpClient;
} // namespace Ssh
} // namespace uvNetPlus

namespace linas {

/**
 * SFTP 驱动（基于 uvnetplus SFTP 客户端）：
 * 配置：host / port（默认 22）/ username / password / root（可选子目录）。
 * 注意：当前实现将整文件下载到本地临时文件后按 Range 读取；
 * 上传直接使用服务端落盘的临时文件（≤4GB 流式）。
 */
class CSftpMountDriver : public IMountDriver,
                         public std::enable_shared_from_this<CSftpMountDriver> {
public:
    static std::shared_ptr<CSftpMountDriver> Create(const std::string& config,
                                                    uvNetPlus::CNet* net,
                                                    std::string& error);
    ~CSftpMountDriver() override = default;

    void List(const std::string& path, ListCb cb) override;
    void Stat(const std::string& path, StatCb cb) override;
    void ReadRange(const std::string& path, uint64_t offset, uint64_t length,
                   DataCb cb) override;
    void Write(const std::string& path, const std::string& data, OpCb cb) override;
    void WriteFile(const std::string& path, const std::string& filePath,
                   uint64_t size, OpCb cb) override;
    bool ReadToFile(const std::string& path, const std::string& filePath,
                    ProgressCb progress, OpCb cb) override;
    bool SupportsFileWrite() const override { return true; }
    void Mkdir(const std::string& path, OpCb cb) override;
    void Remove(const std::string& path, OpCb cb) override;
    void Rename(const std::string& from, const std::string& to, OpCb cb) override;

private:
    CSftpMountDriver() = default;

    using Fail = std::function<void(const std::string&)>;
    void Submit(std::function<void()> run, Fail fail);
    void Pump();
    void Finish();
    void Connect();
    void FailAll(const std::string& error);
    std::string Remote(const std::string& path) const;

    uvNetPlus::CNet*                          m_net = nullptr;
    std::shared_ptr<uvNetPlus::Ssh::CSSHClient>  m_ssh;
    std::shared_ptr<uvNetPlus::Ssh::CSftpClient> m_sftp;
    struct Job {
        std::function<void()> run;
        Fail                  fail;
    };
    std::deque<Job> m_jobs;
    bool        m_connecting = false;
    bool        m_ready = false;
    bool        m_busy = false;
    std::string m_host;
    int         m_port = 22;
    std::string m_user;
    std::string m_pass;
    std::string m_root;
};

} // namespace linas

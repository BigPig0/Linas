#pragma once

#include "i_driver.h"

#include <deque>
#include <functional>
#include <memory>
#include <string>

namespace uvNetPlus {
class CNet;
namespace Smb { class CSmbClient; }
} // namespace uvNetPlus

namespace linas {

/**
 * SMB 驱动（基于 uvnetplus SMB2 客户端）：
 * 配置：host / port（默认 445）/ share / username / password / domain /
 *       root（共享内子目录）/ encrypt（要求加密，可选）。
 * 注意：下载整文件到内存后按 Range 切片；上传支持临时文件流式（≤4GB）。
 */
class CSmbMountDriver : public IMountDriver,
                        public std::enable_shared_from_this<CSmbMountDriver> {
public:
    static std::shared_ptr<CSmbMountDriver> Create(const std::string& config,
                                                   uvNetPlus::CNet* net,
                                                   std::string& error);
    ~CSmbMountDriver() override = default;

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
    CSmbMountDriver() = default;

    using Fail = std::function<void(const std::string&)>;
    void Submit(std::function<void()> run, Fail fail);
    void Pump();
    void Finish();
    void Connect();
    void FailAll(const std::string& error);
    std::string Remote(const std::string& path) const;

    uvNetPlus::CNet* m_net = nullptr;
    std::shared_ptr<uvNetPlus::Smb::CSmbClient> m_client;
    struct Job {
        std::function<void()> run;
        Fail                  fail;
    };
    std::deque<Job> m_jobs;
    bool        m_connecting = false;
    bool        m_ready = false;
    bool        m_busy = false;
    std::string m_host;
    int         m_port = 445;
    std::string m_share;
    std::string m_user;
    std::string m_pass;
    std::string m_domain;
    std::string m_root;
};

} // namespace linas

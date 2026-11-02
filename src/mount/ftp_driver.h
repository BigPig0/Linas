#pragma once

#include "i_driver.h"

#include <memory>

namespace uvNetPlus { namespace Ftp { class CFtpClient; class CFtpConnect; } }

namespace linas {

/**
 * FTP 驱动（参考 OpenList 的 FTP 驱动）：每次操作建立一条连接，完成后关闭。
 * 配置字段：host / port / username / password / root（可选子目录）/ tls（bool）
 */
class CFtpMountDriver : public IMountDriver {
public:
    static std::shared_ptr<CFtpMountDriver> Create(const std::string& config,
                                                   uvNetPlus::CNet* net,
                                                   std::string& error);
    ~CFtpMountDriver() override;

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
    CFtpMountDriver() = default;

    /** 建立连接后执行 fn；失败走 cb(false)。done 由各操作在完成时调用。 */
    void WithConn(std::function<void(uvNetPlus::Ftp::CFtpConnect&)> fn,
                  std::function<void(bool, const std::string&)> done);
    std::string RemotePath(const std::string& path) const;

    std::shared_ptr<uvNetPlus::Ftp::CFtpClient> m_client;
    std::string m_host;
    int         m_port = 21;
    std::string m_user;
    std::string m_pass;
    std::string m_root;
    bool        m_tls = false;
};

} // namespace linas

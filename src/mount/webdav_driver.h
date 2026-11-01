#pragma once

#include "i_driver.h"

#include <memory>
#include <string>

namespace uvNetPlus { namespace Http { class CHttpClient; } }

namespace linas {

/**
 * WebDAV 驱动（参考 OpenList 的 WebDAV 驱动）：基于 uvnetplus HTTP 客户端的
 * PROPFIND/GET/PUT/MKCOL/DELETE/MOVE。配置字段：
 *   url      基地址（如 http://host:8090/dav/public）
 *   username / password  Basic 认证（可空）
 *   root     基地址下可选的子目录
 */
class CWebDavMountDriver : public IMountDriver {
public:
    static std::shared_ptr<CWebDavMountDriver> Create(const std::string& config,
                                                      uvNetPlus::CNet* net,
                                                      std::string& error);

    ~CWebDavMountDriver() override = default;

    void List(const std::string& path, ListCb cb) override;
    void Stat(const std::string& path, StatCb cb) override;
    void ReadRange(const std::string& path, uint64_t offset, uint64_t length,
                   DataCb cb) override;
    void Write(const std::string& path, const std::string& data, OpCb cb) override;
    void WriteFile(const std::string& path, const std::string& filePath,
                   uint64_t size, OpCb cb) override;
    bool SupportsFileWrite() const override { return true; }
    void Mkdir(const std::string& path, OpCb cb) override;
    void Remove(const std::string& path, OpCb cb) override;
    void Rename(const std::string& from, const std::string& to, OpCb cb) override;

private:
    CWebDavMountDriver() = default;

    using RespFn = std::function<void(bool ok, int status, const std::string& body,
                                      const std::string& error)>;
    void Request(const std::string& method, const std::string& path,
                 const std::string& body, bool hasBody,
                 const std::map<std::string, std::string>& headers, RespFn cb);
    std::string FullUrl(const std::string& path) const;
    std::string EncodedPath(const std::string& path) const;

    std::shared_ptr<uvNetPlus::Http::CHttpClient> m_client;
    std::string m_baseUrl;    // scheme://host[:port]
    std::string m_basePath;   // 基地址路径（无尾斜杠）
    std::string m_username;
    std::string m_password;
};

} // namespace linas

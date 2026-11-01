#pragma once

#include "i_driver.h"

#include <map>
#include <memory>
#include <string>

namespace uvNetPlus { class CNet; }
namespace linas { class CCloudHttp; }

namespace linas {

/**
 * S3 兼容对象存储驱动（AWS SigV4；MinIO/阿里云 OSS/腾讯 COS 等 S3 兼容端点）。
 * 配置：
 *   endpoint   https://s3.amazonaws.com 或 http://minio:9000（可带 base path）
 *   region     默认 us-east-1
 *   bucket     桶名
 *   accessKey / secretKey
 *   root       可选前缀（如 linas）
 *   pathStyle  默认 true（MinIO 常用；AWS 可设 false）
 */
class CS3MountDriver : public IMountDriver,
                       public std::enable_shared_from_this<CS3MountDriver> {
public:
    static std::shared_ptr<CS3MountDriver> Create(const std::string& config,
                                                  uvNetPlus::CNet* net,
                                                  std::string& error);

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
    CS3MountDriver() = default;

    using Cb = std::function<void(bool ok, int status, const std::string& body,
                                  const std::string& error)>;
    using Headers = std::map<std::string, std::string>;

    void Request(const std::string& method, const std::string& key,
                 const std::string& query, const std::string& body,
                 const Headers& extraHeaders, Cb cb,
                 std::function<void(const std::string&, const std::string&)> headerCb = {});
    std::string ObjectUrl(const std::string& key) const;
    std::string ListUrl(const std::string& query) const;
    std::string Sign(const std::string& method, const std::string& canonicalUri,
                     const std::string& query, const Headers& headers,
                     const std::string& payloadHash);
    std::string KeyOf(const std::string& path, bool dirMarker = false) const;
    static std::string EncodeKey(const std::string& key);
    static std::string EncodeValue(const std::string& value);
    static std::string XmlText(const std::string& xml, const std::string& tag);
    static std::string XmlUnescape(const std::string& text);

    std::shared_ptr<CCloudHttp> m_http;
    std::string m_scheme;
    std::string m_host;
    std::string m_basePath;
    std::string m_region = "us-east-1";
    std::string m_bucket;
    std::string m_accessKey;
    std::string m_secretKey;
    std::string m_root;
    bool        m_pathStyle = true;
};

} // namespace linas

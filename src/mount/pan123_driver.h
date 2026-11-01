#pragma once

#include "i_driver.h"

#include <map>
#include <memory>
#include <string>

namespace uvNetPlus { class CNet; }
namespace linas { class CCloudHttp; }

namespace linas {

/**
 * 123pan 驱动（按 OpenList 的 web API 逻辑）：
 *   账号登录 → Bearer token + 每请求 CRC32 签名（auth-key）
 *   列表/下载（Range）/建目录/改名/移动/删除。
 * 上传需要 S3 预签名，首期不支持（Write 返回明确错误）。
 *
 * 配置：
 *   username / password（或 token）
 *   rootParentId  根目录 fileId（默认 "0"）
 *   platform      默认 web
 *   apiBase       默认 https://yun.123pan.com/b/api
 *   loginBase     默认 https://login.123pan.com/api
 */
class CPan123Driver : public IMountDriver,
                      public std::enable_shared_from_this<CPan123Driver> {
public:
    static std::shared_ptr<CPan123Driver> Create(const std::string& config,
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
    CPan123Driver() = default;

    struct Item {
        std::string fileId;
        std::string name;
        bool        isDir = false;
        uint64_t    size = 0;
        int64_t     mtime = 0;
        std::string etag;
        std::string s3KeyFlag;
        int         type = 0;
    };
    using Cb = std::function<void(bool ok, int status, const std::string& body,
                                  const std::string& error)>;
    using ItemCb = std::function<void(bool ok, const Item& item,
                                      const std::string& error)>;

    void EnsureAuth(std::function<void(bool, const std::string&)> done);
    void Api(const std::string& method, const std::string& path,
             const std::map<std::string, std::string>& query,
             const std::string& body, Cb cb);
    std::string SignKey(const std::string& path) const;
    void Resolve(const std::string& path, ItemCb cb);
    void ListChildren(const std::string& parentId,
                      std::function<void(bool, const std::vector<Item>&,
                                         const std::string&)> cb);
    void ClearCache() { m_cache.clear(); }
    static Item ParseItem(const std::string& json);
    static std::string JsonEscape(const std::string& text);
    /** 上传主流程（内存数据或临时文件） */
    void Upload(const std::string& norm, uint64_t size, const std::string& etag,
                const std::string& filePath, const std::string& payloadHash,
                const std::string& data, OpCb cb);
    /** 123pan 返回的 S3 预签名上传（单 PUT，≤512MB） */
    void S3Put(const std::string& endpoint, const std::string& bucket,
               const std::string& key, const std::string& accessKey,
               const std::string& secretKey, const std::string& sessionToken,
               const std::string& data, OpCb cb);
    /** 计算预签名 PUT 的 URL/头部（内存与文件流式上传共用） */
    bool PrepareS3Put(const std::string& endpoint, const std::string& bucket,
                      const std::string& key, const std::string& accessKey,
                      const std::string& secretKey, const std::string& sessionToken,
                      const std::string& payloadHash, std::string& url,
                      std::map<std::string, std::string>& headers,
                      std::string& error);
    /** 同一 S3 预签名流程，但请求体来自临时文件 */
    void S3PutFile(const std::string& endpoint, const std::string& bucket,
                   const std::string& key, const std::string& accessKey,
                   const std::string& secretKey, const std::string& sessionToken,
                   const std::string& filePath, uint64_t size,
                   const std::string& payloadHash, OpCb cb);

    std::shared_ptr<CCloudHttp> m_http;
    std::string m_apiBase;
    std::string m_loginBase;
    std::string m_username;
    std::string m_password;
    std::string m_token;
    std::string m_platform = "web";
    std::string m_rootId = "0";
    std::map<std::string, Item> m_cache;   // path -> item
};

} // namespace linas

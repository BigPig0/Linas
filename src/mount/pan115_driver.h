#pragma once

#include "i_driver.h"

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace uvNetPlus { class CNet; }
namespace linas { class CCloudHttp; }

namespace linas {

/**
 * 115 网盘驱动（官方开放平台接口，非 Cookie 网页版）：
 *   access_token / refresh_token（Bearer 认证）
 *   列表 / 属性 / 下载(Range) / 上传 / 建目录 / 改名 / 移动 / 删除。
 *
 * 上传：SHA1(秒传 fileid) + 前 128KB SHA1(preid) → /open/upload/init →
 *       可选二次校验(sign_key/sign_check) → /open/upload/get_token 取
 *       OSS STS → OSS v1 签名 PutObject（带 callback 头）→ 回调数据 file_id。
 *
 * 配置：
 *   accessToken    必填
 *   refreshToken   可选（到期自动刷新）
 *   rootParentId   根目录 cid（默认 "0"）
 *   apiBase        默认 https://proapi.115.com
 *   passportBase   默认 https://passportapi.115.com
 */
class CPan115Driver : public IMountDriver,
                      public std::enable_shared_from_this<CPan115Driver> {
public:
    static std::shared_ptr<CPan115Driver> Create(const std::string& config,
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
    CPan115Driver() = default;

    struct Item {
        std::string fid;
        std::string pid;
        std::string pickCode;
        std::string name;
        bool        isDir = false;
        uint64_t    size = 0;
        int64_t     mtime = 0;
        std::string sha1;
    };
    struct Token {
        std::string accessKeyId;
        std::string accessKeySecret;
        std::string securityToken;
        std::string endpoint;
    };
    using Cb = std::function<void(bool ok, int status, const std::string& body,
                                  const std::string& error)>;
    using ItemCb = std::function<void(bool ok, const Item& item,
                                      const std::string& error)>;

    void Api(const std::string& method, const std::string& path,
             const std::map<std::string, std::string>& params,
             const std::string& body, bool form, Cb cb, bool retried = false);
    void RefreshToken(std::function<void(bool, const std::string&)> done);
    void Resolve(const std::string& path, ItemCb cb);
    void ListChildren(const std::string& parentId,
                      std::function<void(bool, const std::vector<Item>&,
                                         const std::string&)> cb);
    void ClearCache() { m_cache.clear(); }
    static Item ParseItem(const std::string& json);
    static std::string JsonEscape(const std::string& text);

    /** 上传主流程（内存数据或临时文件） */
    void Upload(const std::string& norm, uint64_t size, const std::string& sha1,
                const std::string& pre, const std::string& filePath,
                const std::string& data, OpCb cb);
    /** 计算 OSS PutObject 的 URL 与签名头 */
    bool BuildOssPut(const Token& token, const std::string& bucket,
                     const std::string& object, const std::string& callback,
                     const std::string& callbackVar, std::string& url,
                     std::map<std::string, std::string>& headers,
                     std::string& error);
    /** OSS v1 签名 PutObject（115 STS） */
    void OssPut(const Token& token, const std::string& bucket,
                const std::string& object, const std::string& callback,
                const std::string& callbackVar, const std::string& data, OpCb cb);
    /** 同上，请求体来自临时文件（流式） */
    void OssPutFile(const Token& token, const std::string& bucket,
                    const std::string& object, const std::string& callback,
                    const std::string& callbackVar, const std::string& filePath,
                    uint64_t size, OpCb cb);

    std::shared_ptr<CCloudHttp> m_http;
    std::string m_apiBase;
    std::string m_passportBase;
    std::string m_accessToken;
    std::string m_refreshToken;
    std::string m_rootId = "0";
    std::map<std::string, Item> m_cache;   // path -> item
};

} // namespace linas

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
 * 夸克网盘 Open 驱动（open-api-drive.quark.cn）：
 *   OAuth access_token + AppID/SignKey 请求签名（不再使用浏览器 Cookie）。
 *
 * 配置：
 *   appId         应用 AppID（x-pan-client-id）
 *   signKey       签名密钥（x-pan-token = SHA256(method&path&tm&signKey)）
 *   refreshToken  刷新令牌（必填，除非只给短期 accessToken）
 *   accessToken   可选，短期令牌
 *   renewApi      可选，OpenList 在线刷新
 *                 （https://api.oplist.org/quarkyun/renewapi）
 *   rootParentId  根目录 fid（默认 "0"）
 *   apiBase       默认 https://open-api-drive.quark.cn
 */
class CQuarkDriver : public IMountDriver,
                     public std::enable_shared_from_this<CQuarkDriver> {
public:
    static std::shared_ptr<CQuarkDriver> Create(const std::string& config,
                                                uvNetPlus::CNet* net,
                                                std::string& error);

    /** 刷新令牌轮换 / 在线刷新带回 AppID、SignKey 时回调，便于上层写回配置 */
    void SetTokenUpdateCallback(std::function<void(const std::string& refreshToken,
                                                   const std::string& appId,
                                                   const std::string& signKey)> cb) {
        m_onToken = std::move(cb);
    }

    void List(const std::string& path, ListCb cb) override;
    void Stat(const std::string& path, StatCb cb) override;
    void ReadRange(const std::string& path, uint64_t offset, uint64_t length,
                   DataCb cb) override;
    void Write(const std::string& path, const std::string& data, OpCb cb) override;
    void WriteFile(const std::string& path, const std::string& filePath,
                   uint64_t size, OpCb cb) override;
    bool SupportsFileWrite() const override { return false; }
    void Mkdir(const std::string& path, OpCb cb) override;
    void Remove(const std::string& path, OpCb cb) override;
    void Rename(const std::string& from, const std::string& to, OpCb cb) override;

private:
    CQuarkDriver() = default;

    struct Item {
        std::string fid;
        std::string name;
        bool        isDir = false;
        uint64_t    size = 0;
        int64_t     mtime = 0;
    };

    using Cb = std::function<void(bool ok, int status, const std::string& body,
                                  const std::string& error)>;
    using ItemCb = std::function<void(bool ok, const Item& item,
                                      const std::string& error)>;

    void Api(const std::string& method, const std::string& path,
             const std::map<std::string, std::string>& query,
             const std::string& body, Cb cb, bool allowRetry = true);
    void RefreshToken(std::function<void(bool, const std::string&)> done);
    void RefreshOnline(std::function<void(bool, const std::string&)> done);
    /** 夸克公共 agent 授权：用 device_id + refresh_token 轮换 */
    void RefreshAgent(std::function<void(bool, const std::string&)> done);
    void RefreshOwn(std::function<void(bool, const std::string&)> done);
    void ListChildren(const std::string& parentId,
                      std::function<void(bool, const std::vector<Item>&,
                                         const std::string&)> cb);
    void Resolve(const std::string& path, ItemCb cb);
    std::string SignToken(const std::string& method, const std::string& path,
                          const std::string& tm) const;

    std::shared_ptr<CCloudHttp> m_http;
    std::string m_apiBase;
    std::string m_appId;
    std::string m_signKey;
    std::string m_accessToken;
    std::string m_refreshToken;
    std::string m_renewApi;
    std::string m_deviceId;
    std::string m_rootId = "0";
    std::map<std::string, Item> m_cache;
    bool m_refreshing = false;
    std::vector<std::function<void(bool, const std::string&)>> m_refreshWaiters;
    std::function<void(const std::string&, const std::string&,
                       const std::string&)> m_onToken;
};

} // namespace linas

#pragma once

#include "cloud_http.h"
#include "i_driver.h"

#include <map>
#include <memory>
#include <string>

namespace uvNetPlus { class CNet; }
namespace linas { class CCloudHttp; }

namespace linas {

/**
 * 百度网盘驱动（参考 OpenList 的 baidu_netdisk 驱动）：
 * OAuth refresh_token → access_token；xpan API 列表/下载/分片上传/管理。
 *
 * 配置：
 *   refreshToken / clientId / clientSecret（或 accessToken）
 *   rootDir       根目录（默认 "/"，如 "/Linas"）
 *   apiBase       默认 https://pan.baidu.com
 *   uploadBase    默认 https://d.pcs.baidu.com
 *   oauthBase     默认 https://openapi.baidu.com/oauth/2.0/token
 */
class CBaiduPanDriver : public IMountDriver,
                        public std::enable_shared_from_this<CBaiduPanDriver> {
public:
    static std::shared_ptr<CBaiduPanDriver> Create(const std::string& config,
                                                   uvNetPlus::CNet* net,
                                                   std::string& error);

    void List(const std::string& path, ListCb cb) override;
    void Stat(const std::string& path, StatCb cb) override;
    void ReadRange(const std::string& path, uint64_t offset, uint64_t length,
                   DataCb cb) override;
    void Write(const std::string& path, const std::string& data, OpCb cb) override;
    void Mkdir(const std::string& path, OpCb cb) override;
    void Remove(const std::string& path, OpCb cb) override;
    void Rename(const std::string& from, const std::string& to, OpCb cb) override;

private:
    CBaiduPanDriver() = default;

    using Cb = std::function<void(bool ok, int status, const std::string& body,
                                  const std::string& error)>;
    using IdCb = std::function<void(bool ok, long long fsId, bool isDir,
                                    const std::string& error)>;

    void EnsureAuth(std::function<void(bool, const std::string&)> done);
    void Get(const std::string& apiPath, const std::map<std::string, std::string>& params,
             Cb cb, CCloudHttp::HeaderCb headerCb = {});
    void PostForm(const std::string& apiPath,
                  const std::map<std::string, std::string>& params,
                  const std::string& form, Cb cb);
    void PostMultipart(const std::string& url,
                       const std::map<std::string, std::string>& params,
                       const std::string& fileName, const std::string& part, Cb cb);
    std::string FullPath(const std::string& path) const;
    std::string ParentPath(const std::string& path) const;
    std::string BaseName(const std::string& path) const;
    void ResolveId(const std::string& path, IdCb cb);
    static MountEntry ParseItem(const std::string& json);
    static std::string FormEncode(const std::map<std::string, std::string>& values);
    static std::string FormValue(const std::string& text);

    std::shared_ptr<CCloudHttp> m_http;
    std::string m_apiBase;
    std::string m_uploadBase;
    std::string m_oauthBase;
    std::string m_clientId;
    std::string m_clientSecret;
    std::string m_refreshToken;
    std::string m_accessToken;
    std::string m_rootDir;
    int64_t     m_expiresAt = 0;
};

} // namespace linas

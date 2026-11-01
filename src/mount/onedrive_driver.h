#pragma once

#include "i_driver.h"

#include <map>
#include <memory>
#include <string>

namespace uvNetPlus { class CNet; }
namespace linas { class CCloudHttp; }

namespace linas {

/**
 * OneDrive 驱动（Microsoft Graph，参考 OpenList 的 Onedrive 驱动）：
 * OAuth refresh_token → access_token；按路径访问 /me/drive（或 /drives/<id>）。
 * 列表/下载(Range)/简单上传 + 分片上传会话/建目录/删除/改名/移动。
 *
 * 配置：
 *   refreshToken / clientId / clientSecret（或 accessToken）
 *   tenant      默认 common
 *   driveId     留空 = /me/drive（个人盘）；填 shared/business drive id 用 /drives/<id>
 *   root        可选子目录（如 /Linas）
 *   apiBase     默认 https://graph.microsoft.com/v1.0
 *   oauthBase   默认 https://login.microsoftonline.com/<tenant>/oauth2/v2.0
 */
class COneDriveDriver : public IMountDriver,
                        public std::enable_shared_from_this<COneDriveDriver> {
public:
    static std::shared_ptr<COneDriveDriver> Create(const std::string& config,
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
    COneDriveDriver() = default;

    using Cb = std::function<void(bool ok, int status, const std::string& body,
                                  const std::string& error)>;
    using IdCb = std::function<void(bool ok, const std::string& id,
                                    const std::string& error)>;

    void EnsureAuth(std::function<void(bool, const std::string&)> done);
    /** 上传主流程（≤4MB 直接 PUT，大文件走上传会话；支持临时文件流式） */
    void Upload(const std::string& norm, uint64_t size, const std::string& filePath,
                const std::string& data, OpCb cb);
    void Api(const std::string& method, const std::string& url, const std::string& body,
             const std::string& contentType, bool withAuth, Cb cb);
    std::string ItemUrl(const std::string& path, bool childOfItem) const;
    std::string RootUrl(const std::string& path) const;
    void ResolveId(const std::string& path, IdCb cb);
    static MountEntry ParseItem(const std::string& json);
    static std::string EncodePath(const std::string& path);
    static bool IsFolderJson(const std::string& json);

    std::shared_ptr<CCloudHttp> m_http;
    std::string m_apiBase;
    std::string m_oauthBase;
    std::string m_clientId;
    std::string m_clientSecret;
    std::string m_refreshToken;
    std::string m_accessToken;
    std::string m_driveId;
    std::string m_root;        // 规范化子目录
    std::string m_driveBase;   // apiBase + /me/drive 或 /drives/<id>
    int64_t     m_expiresAt = 0;
};

} // namespace linas

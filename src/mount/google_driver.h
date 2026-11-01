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
 * Google Drive 驱动（参考 OpenList 的 GoogleDrive 驱动）：
 * OAuth refresh_token → access_token；以 rootFolderId 为根逐级解析目录 id。
 * 列表（files.list 分页）/元数据/Range 下载/多段上传（≤5MB）+ 可续传分片/
 * 建目录/删除/改名与跨目录移动（PATCH addParents/removeParents）。
 *
 * 配置：
 *   refreshToken / clientId / clientSecret（或 accessToken）
 *   rootFolderId  默认 "root"
 *   driveId       共享盘 id（可选）
 *   apiBase       默认 https://www.googleapis.com/drive/v3
 *   uploadBase    默认 https://www.googleapis.com/upload/drive/v3
 *   oauthBase     默认 https://oauth2.googleapis.com/token
 */
class CGoogleDriveDriver : public IMountDriver,
                           public std::enable_shared_from_this<CGoogleDriveDriver> {
public:
    static std::shared_ptr<CGoogleDriveDriver> Create(const std::string& config,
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
    CGoogleDriveDriver() = default;

    using Cb = std::function<void(bool ok, int status, const std::string& body,
                                  const std::string& error)>;
    using IdCb = std::function<void(bool ok, const std::string& id,
                                    const std::string& error)>;

    void EnsureAuth(std::function<void(bool, const std::string&)> done);
    void Api(const std::string& method, const std::string& url, const std::string& body,
             const std::string& contentType, bool withAuth, Cb cb,
             CCloudHttp::HeaderCb headerCb = {});
    /** 上传主流程（≤5MB multipart，大文件/临时文件走可续传分片） */
    void Upload(const std::string& norm, uint64_t size, const std::string& filePath,
                const std::string& data, OpCb cb);
    std::string FilesUrl() const;
    std::string Query(const std::string& q) const;
    void ResolveId(const std::string& path, IdCb cb);
    static MountEntry ParseItem(const std::string& json);
    static std::string Encode(const std::string& text);
    void ClearPathCache() { m_pathIds.clear(); }

    std::shared_ptr<CCloudHttp> m_http;
    std::string m_apiBase;
    std::string m_uploadBase;
    std::string m_oauthBase;
    std::string m_clientId;
    std::string m_clientSecret;
    std::string m_refreshToken;
    std::string m_accessToken;
    std::string m_rootId = "root";
    std::string m_driveId;
    int64_t     m_expiresAt = 0;
    std::map<std::string, std::string> m_pathIds;
};

} // namespace linas

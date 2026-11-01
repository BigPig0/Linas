#pragma once

#include "i_driver.h"

#include <map>
#include <memory>
#include <string>

namespace uvNetPlus { class CNet; }
namespace linas { class CCloudHttp; }

namespace linas {

/**
 * 阿里云盘驱动（参考 OpenList 的 Aliyundrive 驱动）：
 * OAuth refresh_token 换 access_token → 云盘 API（list/get/getDownloadUrl/
 * create+part+complete/recycle/update/move）。
 *
 * 配置：
 *   refreshToken / clientId / clientSecret   OAuth 凭据（推荐）
 *   accessToken                              直接给访问令牌（可选，二选一）
 *   driveId                                  资源库 id（留空自动取 getDriveInfo）
 *   rootFileId                               根目录 file_id（默认 "root"）
 *   apiBase                                  默认 https://openapi.alipan.com（测试/镜像可改）
 */
class CAliyunDrive : public IMountDriver,
                     public std::enable_shared_from_this<CAliyunDrive> {
public:
    static std::shared_ptr<CAliyunDrive> Create(const std::string& config,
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
    CAliyunDrive() = default;

    using IdCb = std::function<void(bool ok, const std::string& id, const std::string& err)>;
    using Cb = std::function<void(bool ok, int status, const std::string& body,
                                  const std::string& err)>;

    void EnsureAuth(std::function<void(bool, const std::string&)> done);
    void EnsureDrive(std::function<void(bool, const std::string&)> done);
    void Api(const std::string& method, const std::string& path, const std::string& body,
             Cb cb);
    void ApiUrl(const std::string& method, const std::string& url, const std::string& body,
                bool withAuth, Cb cb);
    /** 上传主流程（内存数据或临时文件，4MB 分片） */
    void Upload(const std::string& norm, uint64_t size, const std::string& filePath,
                const std::string& data, OpCb cb);
    /** path → file_id（逐级 list 解析并缓存） */
    void ResolveId(const std::string& path, IdCb cb);
    void ListAll(const std::string& parentId,
                 std::function<void(bool, const std::string& itemsJson,
                                    const std::string& err)> cb);
    /** 把阿里云盘 item JSON 转成 MountEntry */
    static MountEntry ParseItem(const std::string& item);
    void ClearPathCache() { m_pathIds.clear(); }

    std::shared_ptr<CCloudHttp> m_http;
    std::string m_apiBase;
    std::string m_clientId;
    std::string m_clientSecret;
    std::string m_refreshToken;
    std::string m_accessToken;
    std::string m_driveId;
    std::string m_rootId = "root";
    int64_t     m_expiresAt = 0;
    std::map<std::string, std::string> m_pathIds;
};

} // namespace linas

#pragma once

#include "i_driver.h"

#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace uvNetPlus { class CNet; }
namespace linas { class CCloudHttp; }

namespace linas {

/**
 * 夸克网盘驱动（按公开的 web/PC 接口实现）：
 *   Cookie 认证（__pus / __puus 等）→ 列表/下载（Range）/建目录/改名/移动/删除。
 * 上传需要 OSS 上传授权流程，首期不支持（Write 返回明确错误）。
 *
 * 配置：
 *   cookie        必填，浏览器登录后的完整 Cookie
 *   rootParentId  根目录 fid（默认 "0"）
 *   apiBase       默认 https://drive-pc.quark.cn/1/clouddrive
 */
class CQuarkDriver : public IMountDriver,
                     public std::enable_shared_from_this<CQuarkDriver> {
public:
    static std::shared_ptr<CQuarkDriver> Create(const std::string& config,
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
             const std::string& body, Cb cb);
    void Resolve(const std::string& path, ItemCb cb);
    void ListChildren(const std::string& parentId,
                      std::function<void(bool, const std::vector<Item>&,
                                         const std::string&)> cb);
    void ClearCache() { m_cache.clear(); }
    static Item ParseItem(const std::string& json);
    static std::string JsonEscape(const std::string& text);

    /** 夸克 OSS 分片上传状态 */
    struct UpState {
        std::string data;
        std::string filePath;      // 非空 = 从临时文件分片读取
        uint64_t    fileSize = 0;
        std::string contentType;
        std::string taskId;
        std::string uploadId;
        std::string objKey;
        std::string uploadUrl;
        std::string bucket;
        std::string authInfo;
        std::string callbackUrl;
        std::string callbackBody;
        size_t      partSize = 5 * 1024 * 1024;
        size_t      offset = 0;
        int         partNumber = 1;
        std::vector<std::pair<int, std::string>> parts;  // partNumber -> etag
    };
    /** 上传主流程（内存数据或临时文件） */
    void Upload(const std::string& norm, uint64_t size, const std::string& filePath,
                const std::string& data, OpCb cb);
    void UploadStep(std::shared_ptr<UpState> st, OpCb cb);
    void CommitUpload(std::shared_ptr<UpState> st, OpCb cb);
    void FinishUpload(std::shared_ptr<UpState> st, OpCb cb);

    std::shared_ptr<CCloudHttp> m_http;
    std::string m_apiBase;
    std::string m_cookie;
    std::string m_rootId = "0";
    std::map<std::string, Item> m_cache;   // path -> item
};

} // namespace linas

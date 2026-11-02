#pragma once

#include <functional>
#include <map>
#include <memory>
#include <string>

namespace uvNetPlus { class CNet; namespace Http { class CHttpClient; } }

namespace linas {

/**
 * 轻量 JSON HTTP 客户端（云盘驱动共用）：
 * 基于 uvnetplus CHttpClient，支持任意方法 + 自定义头 + JSON 体。
 * 回调在 uv 线程执行；respBody 为完整响应体（云盘 API 响应通常很小）。
 */
class CCloudHttp {
public:
    using Cb = std::function<void(bool ok, int status, const std::string& body,
                                  const std::string& error)>;

    explicit CCloudHttp(std::shared_ptr<uvNetPlus::Http::CHttpClient> client);

    /** 响应头回调（分片上传需要 Location 等头部；只回调一次） */
    using HeaderCb = std::function<void(const std::string& name, const std::string& value)>;

    void Request(const std::string& method, const std::string& url,
                 const std::string& body,
                 const std::map<std::string, std::string>& headers, Cb cb,
                 HeaderCb headerCb = {});

    /**
     * 以文件内容作为请求体（分块读取，不整文件驻留内存；总长最大 4GB-1）。
     * offset/length 可只发送文件的某个区间（length=0 表示到文件末尾），
     * 供分片上传按片读取。
     */
    void RequestFile(const std::string& method, const std::string& url,
                     const std::string& filePath, uint64_t size,
                     const std::map<std::string, std::string>& headers, Cb cb,
                     HeaderCb headerCb = {}, uint64_t offset = 0,
                     uint64_t length = 0);

    /** 下载进度（已接收 / 总大小；总大小未知时为 0） */
    using ProgressCb = std::function<void(uint64_t downloaded, uint64_t total)>;

    /**
     * 流式下载到本地文件：响应体不整包缓冲，边收边写（最多 4GB-1）。
     * headers 可带 Range / 认证等；失败时不会自动删除已写入的部分文件，
     * 由调用方清理。
     */
    void DownloadToFile(const std::string& url, const std::string& filePath,
                        const std::map<std::string, std::string>& headers,
                        ProgressCb progress, Cb cb);

    /**
     * 流式 multipart：按 prefix → 文件区间 → suffix 的顺序发出，
     * Content-Length 自动计算。用于百度分片上传这类「表单头 + 文件 + 结尾」的请求。
     */
    void RequestMultipartFile(const std::string& method, const std::string& url,
                              const std::string& prefix, const std::string& suffix,
                              const std::string& filePath, uint64_t offset,
                              uint64_t length,
                              const std::map<std::string, std::string>& headers,
                              Cb cb, HeaderCb headerCb = {});

    /** 是否自动跟随重定向（百度下载需要手动处理 302 Location） */
    void SetFollowRedirects(bool follow, int maxRedirects = 5);
    /** 是否复用连接（部分服务端/测试桩会立即关闭连接） */
    void SetKeepAlive(bool keepAlive) { m_keepAlive = keepAlive; }

private:
    std::shared_ptr<uvNetPlus::Http::CHttpClient> m_client;
    bool m_keepAlive = true;
};

/** 解析 JSON 字符串字段（缺省返回 def） */
std::string JsonStr(const std::string& json, const char* key, const std::string& def = "");
/** 解析 JSON 整数字段 */
long long JsonInt(const std::string& json, const char* key, long long def = 0);
/** ISO8601（含 Z/毫秒）→ unix 秒；失败返回 0 */
int64_t ParseIso8601(const std::string& text);

} // namespace linas

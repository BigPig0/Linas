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

    /** 以文件内容作为请求体（分块读取，不整文件驻留内存；size 最大 4GB-1） */
    void RequestFile(const std::string& method, const std::string& url,
                     const std::string& filePath, uint64_t size,
                     const std::map<std::string, std::string>& headers, Cb cb,
                     HeaderCb headerCb = {});

    /** 是否自动跟随重定向（百度下载需要手动处理 302 Location） */
    void SetFollowRedirects(bool follow, int maxRedirects = 5);
    /** 是否复用连接（部分服务端/测试桩会立即关闭连接） */
    void SetKeepAlive(bool keepAlive) { m_keepAlive = keepAlive; }
    /** 绑定网络环境：设置后 RequestFile 会把首块发送推迟到下一事件循环 tick，
     *  避免在别的响应回调里嵌套发起流式请求时 drain 不触发。 */
    void SetNet(uvNetPlus::CNet* net) { m_net = net; }

private:
    std::shared_ptr<uvNetPlus::Http::CHttpClient> m_client;
    uvNetPlus::CNet* m_net = nullptr;
    bool m_keepAlive = true;
};

/** 解析 JSON 字符串字段（缺省返回 def） */
std::string JsonStr(const std::string& json, const char* key, const std::string& def = "");
/** 解析 JSON 整数字段 */
long long JsonInt(const std::string& json, const char* key, long long def = 0);
/** ISO8601（含 Z/毫秒）→ unix 秒；失败返回 0 */
int64_t ParseIso8601(const std::string& text);

} // namespace linas

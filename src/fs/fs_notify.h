#pragma once

#include <string>

namespace linas {

/**
 * 文件根解析与权限策略（IRootPolicy）。
 *
 * `linas_fs` 本身不依赖 `linas_share` / `linas_auth`：根目录怎么解析、
 * 当前用户能不能读写某个相对路径，由上层（webapi / share / auth）实现本接口后
 * 注入给 CFileService。这样既避免 `fs ↔ share` 循环依赖，也让同一套文件服务
 * 同时服务网盘、同步与各文件协议。
 *
 * 未注入策略时，CFileService 使用内置默认规则：
 *   @public       → [Files] root
 *   @private      → [Files] root/.users/<owner>
 *   share:<名称>  → 解析失败（必须由上层注入）
 */
class IRootPolicy {
public:
    virtual ~IRootPolicy() = default;

    /**
     * 根键 → 绝对目录路径。
     * @param rootKey  @private | @public | share:<名称>
     * @param owner    @private 的用户名；其它根为空
     */
    virtual bool ResolveRoot(const std::string& rootKey, const std::string& owner,
                             std::string& absPath, std::string& error) = 0;

    /** 当前用户是否可读（rootKey + 根内相对路径）。 */
    virtual bool CanRead(const std::string& rootKey, const std::string& owner,
                         const std::string& relPath) = 0;

    /** 当前用户是否可写（rootKey + 根内相对路径）。 */
    virtual bool CanWrite(const std::string& rootKey, const std::string& owner,
                          const std::string& relPath) = 0;
};

/**
 * 文件变更上报接口（IFileChangeSink）。
 *
 * 各文件协议（WebDAV / FTP / SFTP / SMB）直接写盘后，通过本接口把写操作
 * 告诉文件服务，由后者补索引与变更日志；漏报的部分由定期对账兜底。
 * 接口定义在 `fs` 中、由 `fs` 实现，`linas_share` 只依赖头文件，不反向依赖实现。
 */
class IFileChangeSink {
public:
    virtual ~IFileChangeSink() = default;

    /**
     * @param rootKey  @private | @public | share:<名称>
     * @param owner    @private 的用户名；其它根为空
     * @param relPath  根内相对路径（正斜杠、无前导 /）
     * @param op       create/update/delete/move/rename/trash/purge
     * @param source   来源：web/api/sync:<device>/share:webdav/scan/download
     * @param oldRelPath 改名/移动前的相对路径（其它操作为空）
     */
    virtual void OnFileChanged(const std::string& rootKey, const std::string& owner,
                               const std::string& relPath, const std::string& op,
                               const std::string& source,
                               const std::string& oldRelPath = std::string()) = 0;
};

} // namespace linas

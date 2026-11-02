#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace uvNetPlus { class CNet; }

namespace linas {

/** 挂载中的一条目录/文件记录。 */
struct MountEntry {
    std::string name;
    bool        isDir = false;
    uint64_t    size = 0;
    int64_t     mtime = 0;     // unix 秒（0 = 未知）
};

/** 一个存储挂载（对应数据库 storage_mounts 一行）。 */
struct MountInfo {
    int         id = 0;
    std::string name;          // 显示名
    std::string mountPath;     // 虚拟挂载点，如 /nas
    std::string driver;        // local / webdav / ftp / sftp / smb
    std::string config;        // JSON 配置（各驱动字段不同）
    bool        readOnly = false;
    bool        enabled = true;
    int         sort = 0;
};

/**
 * 远程/本地存储驱动接口（参考 OpenList drivers 的分层：driver 只负责
 * 一个存储根内的操作，路径均为驱动内路径，以 "/" 开头）。
 *
 * 所有操作异步回调，回调在 uv 线程执行；实现需保证同一驱动实例可并发调用
 * （或内部串行化）。
 */
class IMountDriver {
public:
    using ListCb = std::function<void(bool ok, const std::vector<MountEntry>& entries,
                                      const std::string& error)>;
    using StatCb = std::function<void(bool ok, const MountEntry& entry,
                                      const std::string& error)>;
    using DataCb = std::function<void(bool ok, const std::string& data,
                                      const std::string& error)>;
    using OpCb   = std::function<void(bool ok, const std::string& error)>;

    virtual ~IMountDriver() = default;

    virtual void List(const std::string& path, ListCb cb) = 0;
    virtual void Stat(const std::string& path, StatCb cb) = 0;
    /** 读取 [offset, offset+length) 区间（length 上限由调用方控制） */
    virtual void ReadRange(const std::string& path, uint64_t offset, uint64_t length,
                           DataCb cb) = 0;
    using ProgressCb = std::function<void(uint64_t done, uint64_t total)>;
    /**
     * 可选：把整个文件流式下载到本地文件（大文件复制用）。
     * 返回 true 表示已接管（异步完成后调用 cb）；返回 false 表示未实现，
     * 调用方应回落到 Stat + 分块 ReadRange。
     */
    virtual bool ReadToFile(const std::string& path, const std::string& filePath,
                            ProgressCb progress, OpCb cb) {
        (void)path;
        (void)filePath;
        (void)progress;
        (void)cb;
        return false;
    }
    /** 覆盖/新建文件 */
    virtual void Write(const std::string& path, const std::string& data, OpCb cb) = 0;
    /**
     * 以临时文件写入（大文件上传）：默认读入内存后调用 Write；
     * 支持的驱动可覆盖为流式上传，避免整文件驻留内存。
     */
    virtual void WriteFile(const std::string& path, const std::string& filePath,
                           uint64_t size, OpCb cb);
    /** 是否实现了真正的文件流式写入（false 时上传仍受 512MB 限制） */
    virtual bool SupportsFileWrite() const { return false; }
    virtual void Mkdir(const std::string& path, OpCb cb) = 0;
    virtual void Remove(const std::string& path, OpCb cb) = 0;
    virtual void Rename(const std::string& from, const std::string& to, OpCb cb) = 0;
};

/** 解析驱动配置 JSON（字符串/数字/布尔统一成字符串值）。 */
bool ParseDriverConfig(const std::string& json, std::map<std::string, std::string>& out,
                       std::string& error);
std::string DriverConfigValue(const std::map<std::string, std::string>& cfg,
                              const std::string& key, const std::string& def = "");

/** 规范化驱动内路径：以 "/" 开头、去掉 "." 分量、拒绝 ".." 越界。 */
std::string NormalizeDriverPath(const std::string& path);

/** 读取文件区间（大文件分片/二次校验用）。 */
bool ReadFileRange(const std::string& filePath, uint64_t offset, uint64_t length,
                   std::string& out, std::string& error);
/** 临时文件 SHA-256 小写十六进制（流式，不整文件驻留内存）。 */
bool Sha256FileHex(const std::string& filePath, std::string& out, std::string& error);
/** 临时文件 SHA-1 大写十六进制。 */
bool Sha1FileHexUpper(const std::string& filePath, std::string& out, std::string& error);
/** 临时文件 MD5 小写十六进制。 */
bool Md5FileHex(const std::string& filePath, std::string& out, std::string& error);

/** 工厂：按 driver 名创建实例；失败时 error 非空。 */
std::shared_ptr<IMountDriver> CreateMountDriver(const std::string& driver,
                                                const std::string& config,
                                                uvNetPlus::CNet* net,
                                                std::string& error);

} // namespace linas

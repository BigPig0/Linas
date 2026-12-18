#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "uv.h"

namespace uvNetPlus {
class CUnixServer;
class CUnixSocket;
} // namespace uvNetPlus

namespace linas {

class CApplication;

/**
 * 特权助手服务端（linas-privd）。
 *
 * 只在本机 unix socket 上提供固定动词：ping/mount/umount/mkfs/mdadm/smart/sleep/led。
 * 不读配置、不碰数据库、不监听 TCP；请求按行分隔（JSON），串行执行。
 *
 * 协议与安全约束见 doc/privd.md。
 */
class CPrivServer {
public:
    struct Options {
        std::string      socketPath = "/run/linas/priv.sock";
        uint32_t         socketMode = 0660;
        std::string      socketGroup;          // 可选：套接字所属组名
        std::vector<int> allowUids;            // 允许连接的对端 uid（root 始终允许）
        std::vector<int> allowGids;            // 允许连接的对端 gid
        bool             allowNonRoot = false; // 仅测试：允许非 root 启动
        std::string      smartctlBin = "smartctl";
        std::string      hdparmBin = "hdparm";
        std::string      mdadmBin = "mdadm";
        std::string      systemctlBin = "systemctl";
    };

    explicit CPrivServer(CApplication& app);
    ~CPrivServer();

    bool Start(const Options& options, std::string& error);
    void Stop();
    bool Listening() const;
    const std::string& SocketPath() const { return m_options.socketPath; }

    /*---------- 纯校验入口（单测直接调用） ----------*/
    /** /dev 下的块设备：存在、是块设备、名字能在 /sys/block 找到。 */
    static bool ValidateDevice(const std::string& device, std::string& error);
    /** 挂载点：绝对路径、无 ..、非系统关键目录。 */
    static bool ValidateMountPoint(const std::string& path, std::string& error);
    /** 文件系统类型：字母数字与 ._-（mount 用）。 */
    static bool ValidateFsType(const std::string& fstype, bool allowEmpty);
    /** 挂载选项：只允许常见字符集。 */
    static bool ValidateMountOptions(const std::string& options);
    /** 对端凭据是否允许连接。 */
    static bool PeerAllowed(int uid, int gid, const Options& options, int socketGid);

    /**
     * 执行一条请求行，返回应答 JSON（不含换行）。
     * 同步执行，供工作线程与单元测试调用；绝不通过 shell 拼接命令。
     */
    static std::string Execute(const std::string& line, const Options& options);

private:
    struct Job;

    void HandleConnection(std::shared_ptr<uvNetPlus::CUnixSocket> client);
    void Enqueue(std::shared_ptr<uvNetPlus::CUnixSocket> client, const std::string& line);
    void StartNext();
    static void OnWork(uv_work_t* req);
    static void AfterWork(uv_work_t* req, int status);

    CApplication*                               m_app = nullptr;
    Options                                     m_options;
    int                                         m_socketGid = -1;
    bool                                        m_stopped = false;
    std::shared_ptr<uvNetPlus::CUnixServer>     m_server;
    std::deque<Job*>                            m_queue;
    Job*                                        m_current = nullptr;
    std::map<uvNetPlus::CUnixSocket*, std::shared_ptr<std::string>> m_buffers;
};

} // namespace linas

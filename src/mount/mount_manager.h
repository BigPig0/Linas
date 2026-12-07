#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "database.h"
#include "i_driver.h"
#include "module.h"

namespace linas {

class CApplication;

/** 离线下载任务（HTTP/HTTPS → 挂载）。 */
struct MountTask {
    int         id = 0;
    std::string url;
    int         mountId = 0;
    std::string path;          // 驱动内目标路径
    std::string status;        // queued/running/done/failed/cancelled
    uint64_t    downloaded = 0;
    uint64_t    total = 0;
    std::string error;
    std::string createdBy;
    int64_t     createdAt = 0;
    int64_t     updatedAt = 0;
};

/** 挂载授权（用户/组 × 读/写；无记录 = 所有登录用户可访问）。 */
struct MountAcl {
    std::string type;          // user / group
    std::string name;
    bool        canWrite = false;
};

/** 挂载分享链接（免登录下载）。 */
struct MountLink {
    std::string token;
    int         mountId = 0;
    std::string path;          // 驱动内路径
    std::string password;      // 空 = 无密码
    int64_t     expireAt = 0;  // unix 秒；0 = 永久
    int         maxDownloads = 0;   // 0 = 不限
    int         downloads = 0;
    std::string createdBy;
    int64_t     createdAt = 0;
};

/**
 * 存储挂载模块（参考 OpenList 的 storage/VFS 分层）：
 *   driver（local/webdav/ftp…）→ mount（挂载到虚拟路径）→ 统一文件操作。
 *
 * 配置（linas.conf）：
 *   [Core] modules 需包含 mount（linas-web 默认包含）
 * 数据表：storage_mounts（name/mount_path/driver/config/read_only/enabled/sort）
 */
class CMountManager : public IModule {
public:
    const char* Name() const override { return "mount"; }

    bool Init(CApplication& app) override;
    bool Open(const DbConfig& config);
    void Close();

    std::vector<MountInfo> ListMounts();
    bool AddMount(const MountInfo& mount, std::string& error);
    bool UpdateMount(const MountInfo& mount, std::string& error);
    bool RemoveMount(int id, std::string& error);
    bool GetMount(int id, MountInfo& out);

    /**
     * 本地驱动的真实根目录（仅 driver=local 且已启用；只读/停用返回 false）。
     * 文件页“本地文件夹”和离线下载目标都从这里取路径。
     */
    bool LocalRootPath(int id, std::string& root, std::string& error);
    /** 删除某用户的全部挂载授权（删除用户时级联清理）。 */
    bool RemoveUserAcls(const std::string& user);
    /** 该用户是否在挂载 ACL 中拥有显式条目（网盘集成“自己的挂载”判定）。 */
    bool IsMountOwner(int mountId, const std::string& user);

    /** 校验驱动配置（创建实例，不访问网络） */
    bool ValidateDriver(const std::string& driver, const std::string& config,
                        std::string& error);
    /** 用某个挂载发起一次真实连接测试（列根目录） */
    void TestMount(int id, std::function<void(bool, const std::string&)> cb);

    /** 取挂载的驱动实例（按需创建；失败返回 nullptr 并写 error） */
    std::shared_ptr<IMountDriver> DriverFor(const MountInfo& mount, std::string& error);
    /** 挂载 id + 驱动内路径 → 校验并用驱动执行（路径归一化/越界在驱动内再次校验） */
    bool Resolve(int mountId, const std::string& path, MountInfo& mount,
                 std::string& driverPath, std::string& error);

    /**
     * 虚拟路径解析：/mountPath/... → 挂载 + 驱动路径
     * （WebDAV 暴露等场景使用；当前 API 直接按 mount id 访问）
     */
    bool ResolveVirtual(const std::string& virtualPath, MountInfo& mount,
                        std::string& driverPath, std::string& error);

    /** 同一挂载内复制文件（分块读 + 写，限制单文件 1GB） */
    void CopyMountFile(int mountId, const std::string& from, const std::string& to,
                  std::function<void(bool, const std::string&)> cb);
    /** 跨挂载复制/移动文件（≤1GB；move=true 时目标写成功后删除源） */
    void Transfer(int srcMountId, const std::string& from,
                  int dstMountId, const std::string& to, bool move,
                  std::function<void(bool, const std::string&)> cb);
    /**
     * 把挂载内的文件/目录复制到本地路径（目录递归；文件流式写入）。
     * @param localPath 目标绝对路径（目录会在此创建，文件会写入该路径）
     * @param progress 可选：已复制字节/总字节（目录总计未知时为 0）
     * @param cb       完成回调：成功标志、总字节数、错误
     */
    void SaveToLocal(int mountId, const std::string& path, const std::string& localPath,
                     std::function<void(uint64_t done, uint64_t total)> progress,
                     std::function<void(bool, uint64_t bytes, const std::string& error)> cb);
    /**
     * 把本地文件/目录上传到挂载目录（聚合页「从 Linas 上传」；目录递归）。
     * @param remoteDir 驱动内目标目录（源条目会落在该目录下）
     * @param localPath 源文件/目录的本地绝对路径
     */
    void PushFromLocal(int mountId, const std::string& remoteDir,
                       const std::string& localPath,
                       std::function<void(uint64_t done, uint64_t total)> progress,
                       std::function<void(bool, uint64_t bytes, const std::string& error)> cb);

    /*---------- 授权 ----------*/
    bool ListAcls(int mountId, std::vector<MountAcl>& out);
    bool SetAcls(int mountId, const std::vector<MountAcl>& acls, std::string& error);
    /** 管理员授权：无 ACL 行时仅管理员可访问（本地文件夹）；远程挂载沿用旧行为 */
    bool CanAccess(int mountId, const std::string& user, const std::string& role,
                   bool admin, bool write);
    /** 细粒度权限判定（未配置新 ACL 时按旧读/写规则回退）。 */
    bool CanAccessPerm(int mountId, const std::string& user, const std::string& role,
                       bool admin, int permission);

    /*---------- 分享链接 ----------*/
    bool CreateLink(MountLink& link, std::string& error);
    bool ListLinks(const std::string& user, bool admin, std::vector<MountLink>& out);
    bool RemoveLink(const std::string& token, const std::string& user, bool admin,
                    std::string& error);
    /** 解析链接（校验密码/过期/次数）；countDownload=true 时 downloads++ */
    bool ResolveLink(const std::string& token, const std::string& password,
                     MountLink& out, std::string& error, bool countDownload = true);

    /*---------- 离线下载任务 ----------*/
    bool AddTask(const std::string& url, int mountId, const std::string& path,
                 const std::string& user, std::string& error);
    bool ListTasks(const std::string& user, bool admin, std::vector<MountTask>& out);
    bool CancelTask(int id, const std::string& user, bool admin, std::string& error);
    bool RemoveTask(int id, const std::string& user, bool admin, std::string& error);

private:
    bool InitSchema();
    /** 本地文件夹路径校验：不得位于网盘根内；包含网盘根时只允许只读；不得与其它本地文件夹嵌套 */
    bool ValidateLocalRoot(const MountInfo& mount, int excludeId, std::string& error);
    /** [Files] libraries（旧“本地库”）一次性迁移为只读本地文件夹（幂等） */
    void MigrateLegacyLibraries();
    std::shared_ptr<IMountDriver> CreateDriver(const MountInfo& mount, std::string& error);
    void MaybeRunTask();
    void UpdateTaskStatus(int id, const std::string& status, uint64_t downloaded,
                          const std::string& error);
    void UpdateTaskProgress(int id, uint64_t downloaded, uint64_t total);
    /** 清理 24 小时前遗留的传输临时文件（进程崩溃残留） */
    void SweepTempFiles();
    /** 阿里云盘 refresh_token 轮换后写回 storage_mounts.config */
    void PersistRefreshToken(int mountId, const std::string& refreshToken);
    /** 夸克 Open 刷新令牌/在线刷新带回的 AppID、SignKey 写回配置 */
    void PersistQuarkTokens(int mountId, const std::string& refreshToken,
                            const std::string& appId, const std::string& signKey);

    /*---------- 复制/移动（文件与目录，流式经临时文件） ----------*/
    using OpDone = std::function<void(bool, const std::string&)>;
    void CopyEntry(const std::shared_ptr<IMountDriver>& src,
                   const std::shared_ptr<IMountDriver>& dst,
                   const std::string& srcPath, const std::string& dstPath, int depth,
                   OpDone cb);
    void CopyFileEntry(const std::shared_ptr<IMountDriver>& src,
                       const std::shared_ptr<IMountDriver>& dst,
                       const std::string& srcPath, const std::string& dstPath,
                       uint64_t size, OpDone cb);
    void ReadToTemp(const std::shared_ptr<IMountDriver>& src,
                    const std::string& srcPath, uint64_t size, const std::string& tmp,
                    OpDone cb,
                    std::function<void(uint64_t done, uint64_t total)> progress = nullptr);
    /** 递归复制挂载目录到本地路径（供 SaveToLocal 使用）。 */
    void SaveTree(const std::shared_ptr<IMountDriver>& src, const std::string& srcPath,
                  const std::string& dstPath, int depth,
                  const std::shared_ptr<uint64_t>& bytes,
                  std::function<void(uint64_t done, uint64_t total)> progress,
                  OpDone cb);
    /** 递归上传本地目录到挂载路径（供 PushFromLocal 使用）。 */
    void UploadTree(const std::shared_ptr<IMountDriver>& dst,
                    const std::string& localDir, const std::string& remoteDir,
                    int depth, const std::shared_ptr<uint64_t>& bytes,
                    std::function<void(uint64_t done, uint64_t total)> progress,
                    OpDone cb);
    void EnsureDir(const std::shared_ptr<IMountDriver>& dst, const std::string& path,
                   OpDone cb);
    void RemoveTree(const std::shared_ptr<IMountDriver>& src, const std::string& path,
                    int depth, OpDone cb);

    CApplication* m_app = nullptr;
    CDatabase     m_db;
    std::map<int, std::shared_ptr<IMountDriver>> m_drivers;
    bool        m_taskRunning = false;
    uint64_t    m_taskTimer = 0;
};

} // namespace linas

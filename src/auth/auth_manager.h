#pragma once

#include <cstdint>
#include <mutex>
#include <string>
#include <map>
#include <unordered_map>
#include <tuple>
#include <vector>

#include "acl_provider.h"
#include "database.h"
#include "module.h"

namespace linas {

class CApplication;

/** 用户信息（不含密码）。 */
struct User {
    int         id = 0;
    std::string name;
    std::string role;    // admin / user
    std::string scope;   // 空 = 会话令牌（全权）；"read" = 只读 API Token
    std::string device;  // 设备令牌登录时的设备名（同步 modifiedBy 用）
    int         uploadKbps = 0;    // 每用户上传限速（KB/s，0 = 不限）
    int         downloadKbps = 0;  // 每用户下载限速（KB/s，0 = 不限）
};

struct GroupInfo {
    std::string name;
    std::string description;
    bool        isDefault = false;
    int         users = 0;
};

/** 功能/资源权限：groups/users 为空表示未配置（默认放行）。 */
struct Acl {
    std::vector<std::string> groups;
    std::vector<std::string> users;
    bool Empty() const { return groups.empty() && users.empty(); }
};

/**
 * 用户与认证模块。
 *
 * 用户数据存放于 sqlite；密码使用 SHA1(salt + password) 摘要后存储。
 * 另存 NT 哈希 ntHash = MD4(UTF-16LE(口令))（hex），供 SMB/NTLM 认证使用：
 * 创建/重置口令时写入；存量用户在该用户首次口令验证成功后自动回填。
 *
 * 配置（linas.conf）：
 *   [Database] file = ./data/linas.db
 *   [Auth]     adminUser = admin
 *   [Auth]     adminPassword = admin   # 首次运行用于创建管理员
 */
class CAuthManager : public IModule, public IAclProvider {
public:
    const char* Name() const override { return "auth"; }

    bool Init(CApplication& app) override;
    void Stop() override;

    /** 打开数据库并建表（Init 与单测共用） */
    bool Open(const DbConfig& cfg);

    /**
     * 创建/重置用户口令。口令复杂度校验已移除：仅要求非空。
     */
    bool CreateUser(const std::string& name, const std::string& password,
                    const std::string& role = "user", bool enforcePolicy = true);
    /** 同上；失败时经 error 给出原因（口令强度/写入失败） */
    bool CreateUser(const std::string& name, const std::string& password,
                    const std::string& role, bool enforcePolicy, std::string& error);
    /** 是否需要第二步验证（用户名 + 已启用 TOTP） */
    bool NeedTwoFactor(const std::string& name);

    /** 口令强度校验（失败时给出原因） */
    bool CheckPasswordStrength(const std::string& password, std::string& error) const;
    bool RemoveUser(const std::string& name);
    /** 重置口令（保留角色与 2FA 材料；成功后应吊销该用户的其它会话） */
    bool SetPassword(const std::string& name, const std::string& password, std::string& error);
    /** 吊销某用户的全部会话（keepToken 保留当前会话）；返回吊销数 */
    int  RevokeUserSessions(const std::string& user, const std::string& keepToken = std::string());
    /** 修改角色（admin/user）；改后吊销其会话，强制重新登录获取新权限 */
    bool UpdateUserRole(const std::string& name, const std::string& role, std::string& error);
    /** 设置用户配额（字节，0 = 不限） */
    bool SetUserQuota(const std::string& name, int64_t quota, std::string& error);
    /** 用户配额（字节，0 = 不限；用户不存在返回 -1） */
    int64_t UserQuota(const std::string& name);
    /** 用户已用空间（字节：私人空间 + 私有相册；10 秒缓存） */
    uint64_t UserUsage(const std::string& name);
    /**
     * 用户级配额检查（写入口调用）。
     * addBytes=0 表示「流式写入、大小未知」：仅判断是否还有余量。
     */
    bool CheckUserQuota(const std::string& user, uint64_t addBytes, std::string& error);
    /** 每用户传输限速（KB/s，0 = 不限；负数视为非法） */
    bool SetUserLimits(const std::string& name, int uploadKbps, int downloadKbps,
                       std::string& error);
    /** 用户上传/下载限速（KB/s，0 = 不限；用户不存在返回 0） */
    int UserUploadKbps(const std::string& name);
    int UserDownloadKbps(const std::string& name);
    /** 一次取回上/下行限速（10 秒缓存；共享协议每条读写命令都会查询） */
    void UserLimits(const std::string& name, int& uploadKbps, int& downloadKbps);
    /** 读取用户界面偏好（theme/accent 等 key-value；无记录返回空 map） */
    std::map<std::string, std::string> UserPrefs(const std::string& name);
    /** 覆盖写入用户界面偏好；空值也会落库，用于表达「显式恢复默认」 */
    bool SetUserPrefs(const std::string& name, const std::map<std::string, std::string>& prefs,
                      std::string& error);
    /**
     * 共享协议（FTP/WebDAV/SFTP/SMB）认证：带失败限速，且**拒绝启用 2FA 的账号**
     * （这些协议无法承载二次验证；此类账号请改用 API Token）。
     */
    bool AuthenticateShare(const std::string& name, const std::string& password, User& out,
                            std::string& error, const std::string& clientIp = std::string());
    /** 是否已有任何用户（首次启动引导用） */
    bool HasUsers();
    bool Verify(const std::string& name, const std::string& password);
    bool GetUser(const std::string& name, User& out);
    std::vector<User> ListUsers();

    /*---------- 组（角色）与功能权限 ----------*/
    std::vector<GroupInfo> ListGroups() const;
    bool GroupExists(const std::string& name) const;
    bool CreateGroup(const std::string& name, const std::string& description, std::string& error);
    bool RemoveGroup(const std::string& name, std::string& error);

    /**
     * 功能 ACL：feature 没有配置任何条目时视为“未限制”；有配置时只有列出的
     * 用户/组可访问（admin 始终放行）。资源 ACL 无配置时回退到功能 ACL。
     */
    bool FeatureAllowed(const std::string& feature, const std::string& user,
                        const std::string& group) const;
    bool ResourceAllowed(const std::string& feature, const std::string& resource,
                         const std::string& user, const std::string& group) const;
    Acl  GetFeatureAcl(const std::string& feature) const;
    Acl  GetResourceAcl(const std::string& feature, const std::string& resource) const;
    std::map<std::string, Acl> ListResourceAcls(const std::string& feature) const;
    bool SetFeatureAcl(const std::string& feature, const Acl& acl, std::string& error);
    bool SetResourceAcl(const std::string& feature, const std::string& resource,
                        const Acl& acl, std::string& error);

    /*---------- 细粒度 ACL（5 位权限 + 组三态）----------*/
    struct AclState {
        int allowMask = 0;
        int denyMask = 0;
    };
    struct AclTreeState {
        bool configured = false;
        std::map<std::string, AclState> groups;   // 组：允许/禁止
        std::map<std::string, int>      users;    // 用户：仅允许位
    };
    bool GetAclState(const std::string& scope, const std::string& resource,
                     AclTreeState& out, std::string& error) const;
    bool SetAclState(const std::string& scope, const std::string& resource,
                     const AclTreeState& state, std::string& error);

    // ---- IAclProvider ----
    bool AclConfigured(const std::string& scope,
                       const std::string& resource) const override;
    bool AclAllowed(const std::string& scope, const std::string& resource,
                    const std::string& user, const std::string& group,
                    int permission) const override;

    /**
     * 取用户的 NT 哈希（16 字节；SMB/NTLM 认证用）。
     * 用户不存在或未存 NT 哈希（存量用户尚未回填）时返回 false。
     */
    bool GetNtHash(const std::string& name, std::string& hash);

    /**
     * 迁移/外部账号导入：写入/更新 NT 哈希（32 位十六进制）。
     * 新用户的口令哈希留空（Web/FTP 口令登录不可用，仅 SMB NTLM 可用）；
     * 已存在用户只更新 ntHash，不改变其角色与口令。
     */
    bool UpsertNtlmUser(const std::string& name, const std::string& ntHashHex,
                        const std::string& role, std::string& error);

    /**
     * 登录：校验口令并签发会话令牌（内存会话 + sessions 表持久化）。
     * 失败会累计（按「用户名|来源」）：连续失败达到阈值后临时锁定并返回
     * 429 语义的 reason（防在线暴力破解）。
     * @param reason 失败原因（可选出参），成功时清空
     * @return 成功返回令牌；失败返回空串
     */
    std::string Login(const std::string& name, const std::string& password,
                      int ttlSeconds = 86400, std::string* reason = nullptr,
                      const std::string& clientIp = std::string());

    /** 校验令牌；有效时输出对应用户（会话持久化于 sqlite，重启不掉线）。 */
    bool Validate(const std::string& token, User& out);

    /** 续期令牌；成功返回新的过期时间（unix 秒），失败返回 0。 */
    int64_t Refresh(const std::string& token, int ttlSeconds);

    /** 注销会话。 */
    void Logout(const std::string& token);

    /*---------- 会话管理 ----------*/
    struct SessionInfo {
        std::string id;          // 不透明标识（令牌摘要前缀，不暴露原令牌）
        std::string user;
        std::string role;
        std::string ip;
        int64_t     createdAt = 0;
        int64_t     lastSeenAt = 0;
        int64_t     expiresAt = 0;
    };
    /** 会话列表（user 为空 = 全部） */
    std::vector<SessionInfo> ListSessions(const std::string& user);
    /** 按不透明 id 踢下线（管理员可踢任意；普通用户仅自己） */
    bool KickSession(const std::string& id, const std::string& requester, bool isAdmin,
                     std::string& error);
    /** 当前令牌对应的不透明 id（用于前端标记"当前会话"） */
    std::string SessionIdOf(const std::string& token) const;

    /*---------- API Token ----------*/
    struct ApiToken {
        int64_t     id = 0;
        std::string name;
        std::string user;
        std::string scope;       // "read" | "full"
        std::string prefix;      // 令牌前 8 位（展示用）
        int64_t     expiresAt = 0;
        int64_t     createdAt = 0;
        int64_t     lastUsedAt = 0;
    };
    bool CreateApiToken(const std::string& user, const std::string& name,
                        const std::string& scope, int64_t expiresAt, std::string& token,
                        std::string& error);
    std::vector<ApiToken> ListApiTokens(const std::string& user);
    bool RemoveApiToken(int64_t id, const std::string& requester, bool isAdmin,
                        std::string& error);

    /*---------- 2FA（TOTP） ----------*/
    /** 当前用户的 2FA 状态 */
    bool TwoFactorEnabled(const std::string& user);
    /** 生成/重置密钥（未启用状态；返回 Base32 密钥与 otpauth URL） */
    bool StartTwoFactorSetup(const std::string& user, std::string& secret,
                             std::string& otpauth);
    /** 用一次验证码确认启用；返回恢复码（一次性） */
    bool EnableTwoFactor(const std::string& user, const std::string& code,
                         std::vector<std::string>& recoveryCodes, std::string& error);
    /** 关闭 2FA（需口令 + 当前验证码） */
    bool DisableTwoFactor(const std::string& user, const std::string& password,
                          const std::string& code, std::string& error);
    /** 校验 TOTP（时间步长 30s，允许 ±1 步） */
    bool CheckTotp(const std::string& user, const std::string& code);
    /** 登录第二步：challenge（登录第一步签发）+ code/恢复码 → 令牌 */
    std::string LoginTwoFactor(const std::string& challenge, const std::string& code,
                               std::string* reason = nullptr);

    /*---------- 审计日志 ----------*/
    /** 追加一条审计记录（时间/用户/来源/动作/对象/结果/详情） */
    void Audit(const std::string& user, const std::string& action,
               const std::string& target, bool ok, const std::string& detail = "",
               const std::string& clientIp = std::string());
    struct AuditEntry {
        int64_t     ts = 0;
        std::string user, ip, action, target, detail;
        bool        ok = true;
    };
    /** 最近审计记录（倒序；userFilter 非空时按用户过滤） */
    std::vector<AuditEntry> ListAudit(int limit, int offset, const std::string& userFilter);
    /** 导出用：按时间下界（unix 秒，0 = 不限）取记录，最多 limit 条（上限 100000） */
    std::vector<AuditEntry> ListAuditRange(int64_t fromTs, int limit);

    /** 审计统计（图表用）：按天分桶 + 高频动作/用户 */
    struct AuditSummary {
        struct Day {
            std::string date;              // YYYY-MM-DD（本地时区）
            long long   total = 0, ok = 0, fail = 0;
        };
        struct Count {
            std::string name;
            long long   count = 0;
        };
        int         days = 14;
        int64_t     from = 0;              // 统计起点（unix 秒，当地零点）
        long long   total = 0, ok = 0, fail = 0;
        std::vector<Day>   daily;          // 升序、按天连续（空白日补零）
        std::vector<Count> actions;        // 高频动作（前 8）
        std::vector<Count> users;          // 高频用户（前 8）
    };
    /** 汇总最近 days 天（1-90，超出截断）的审计记录；数据库未打开返回 false */
    bool SummarizeAudit(int days, AuditSummary& out);
    /**
     * 清理早于保留期的审计记录（[Auth] auditRetentionDays，默认 90；0/负数 = 不清理）。
     * 返回删除条数。保留期可通过 SetAuditRetentionDays 运行时调整（随后立即清理一次）。
     */
    int  PruneAudit(int retentionDays);
    int  AuditRetentionDays() const { return m_auditRetentionDays; }
    void SetAuditRetentionDays(int days) { m_auditRetentionDays = days; }

private:
    bool InitSchema();

    struct Session {
        int         userId = 0;
        std::string name;
        std::string role;
        int64_t     expireAt = 0;
    };

    /*---------- 登录失败限速 ----------*/
    struct FailState {
        int     count = 0;
        int64_t firstMs = 0;
        int64_t lockUntilMs = 0;
    };
    /** 记录一次失败并返回锁定剩余秒数（0 = 未锁定） */
    int  RecordFailure(const std::string& key);

    /*---------- 来源 IP 全局限速（防用户名喷洒） ----------*/
    struct IpFailState {
        int     count = 0;
        int64_t firstMs = 0;
        int64_t lockUntilMs = 0;
        int     lockLevel = 0;      // 反复触发时逐次加倍（上限 1 小时）
    };
    /** 记录一次来源 IP 失败；达到阈值时置 lockedSec（>0）表示本次触发锁定 */
    void RecordIpFailure(const std::string& ip, int& lockedSec);
    /** 该来源 IP 的锁定剩余秒数（0 = 未锁定） */
    int  IpLockRemaining(const std::string& ip);
    /** 查询锁定剩余秒数（0 = 未锁定）；成功登录时清零 */
    int  LockRemaining(const std::string& key);
    void ClearFailures(const std::string& key);

    CApplication*                             m_app = nullptr;
    int                                       m_auditRetentionDays = 90;
    uint64_t                                  m_auditPruneTimer = 0;
    mutable CDatabase                         m_db;
    std::mutex                                m_sessionMutex;
    std::mutex                                m_failMutex;
    std::unordered_map<std::string, FailState>   m_failures;
    /** 用户用量缓存：用户名 -> (用量字节, 统计时刻毫秒) */
    std::unordered_map<std::string, std::pair<uint64_t, int64_t>> m_usageCache;
    /* 限速查询缓存：user -> (upKbps, downKbps, 过期时刻 ms) */
    std::unordered_map<std::string, std::tuple<int, int, int64_t>> m_limitsCache;
    std::unordered_map<std::string, IpFailState> m_ipFailures;
    int                                       m_ipFailLimit = 30;       // 窗口内失败次数上限（0=关）
    int                                       m_ipFailWindowSec = 300;  // 统计窗口（秒）
    int                                       m_ipLockSec = 300;        // 首次锁定时长（秒）
    std::unordered_map<std::string, Session>  m_sessions;

    /** 2FA 登录挑战：challenge -> (user, expireAt, 失败次数) */
    struct TwoFactorChallenge {
        std::string user;
        int64_t     expireAt = 0;
        int         attempts = 0;
    };
    std::unordered_map<std::string, TwoFactorChallenge> m_twoFactorChallenges;
    int                                       m_twoFactorMaxAttempts = 5;   // 挑战失败次数上限
};

} // namespace linas

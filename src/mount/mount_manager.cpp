#include "mount_manager.h"

#include "acl_provider.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>

#include "aliyun_driver.h"
#include "application.h"
#include "cJSON.h"
#include "config.h"
#include "ftp_driver.h"
#include "local_driver.h"
#include "quark_driver.h"
#include "log.h"
#include "cloud_http.h"
#include "module_registry.h"
#include "random.h"
#include "schema.h"
#include "sql.h"
#include "webdav_driver.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

std::string Escape(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for(char c : value) {
        if(c == '\'')
            out.push_back('\'');
        out.push_back(c);
    }
    return out;
}

bool IsSupportedDriver(const std::string& driver) {
    return driver == "local" || driver == "webdav" || driver == "ftp"
           || driver == "aliyun" || driver == "onedrive" || driver == "google"
           || driver == "baidu" || driver == "sftp" || driver == "smb" || driver == "s3"
           || driver == "123pan" || driver == "quark" || driver == "115";
}

/** 绝对化 + weakly_canonical（路径不存在时退回词法归一化）。 */
fs::path CanonicalPath(const std::string& path) {
    std::error_code ec;
    const fs::path p(path);
    const fs::path abs = p.is_absolute() ? p : fs::absolute(p, ec);
    const fs::path canonical = fs::weakly_canonical(abs, ec);
    return (ec ? abs : canonical).lexically_normal();
}

/** child 是否等于 parent 或位于 parent 之内。 */
bool IsSameOrChild(const fs::path& child, const fs::path& parent) {
    const std::string c = child.string();
    const std::string p = parent.string();
    if(c == p)
        return true;
    if(p.empty() || c.size() <= p.size())
        return false;
    if(c.compare(0, p.size(), p) != 0)
        return false;
    return p.back() == '/' || c[p.size()] == '/';
}

bool PathsOverlap(const fs::path& a, const fs::path& b) {
    return IsSameOrChild(a, b) || IsSameOrChild(b, a);
}

std::string JsonEscape(const std::string& value) {
    std::string out;
    out.reserve(value.size() + 8);
    for(char c : value) {
        switch(c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default: out.push_back(c); break;
        }
    }
    return out;
}

std::vector<std::string> SplitPathList(const std::string& text) {
    std::vector<std::string> out;
    std::string cur;
    auto flush = [&]() {
        if(cur.empty())
            return;
        if(std::find(out.begin(), out.end(), cur) == out.end())
            out.push_back(cur);
        cur.clear();
    };
    for(char c : text) {
        if(c == ',' || c == ';' || c == '\n' || c == '\r') {
            flush();
        } else if(c != ' ' && c != '\t') {
            cur.push_back(c);
        }
    }
    flush();
    return out;
}

/** 目录名 → 可用的挂载路径片段（保持唯一性由调用方处理）。 */
std::string NameSlug(const std::string& name) {
    std::string out;
    for(char c : name) {
        const auto uc = static_cast<unsigned char>(c);
        if((uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z')
           || (uc >= '0' && uc <= '9') || c == '_' || c == '-' || c == '.')
            out.push_back(c);
        else
            out.push_back('_');
    }
    while(!out.empty() && (out.front() == '.' || out.front() == '_'))
        out.erase(out.begin());
    if(out.empty())
        out = "folder";
    if(out.size() > 48)
        out.resize(48);
    return out;
}

} // namespace

bool CMountManager::Init(CApplication& app) {
    m_app = &app;
    if(!Open(CApplication::DatabaseConfig())) {
        LINAS_ERROR("存储挂载初始化失败");
        return false;
    }
    SweepTempFiles();
    MigrateLegacyLibraries();
    // 兼容旧数据：非 local 挂载在“所有权记录”机制之前创建时没有 ACL 行，
    // 统一归到 admin 名下（否则管理员自己也看不到/改不了自己的外站）。
    m_db.Execute(
        "INSERT INTO mount_acls(mount_id,principal_type,principal,can_write) "
        "SELECT m.id,'user','admin',1 FROM storage_mounts m "
        "WHERE m.driver<>'local' AND NOT EXISTS("
        "  SELECT 1 FROM mount_acls a WHERE a.mount_id=m.id);");
    LINAS_INFO("存储挂载模块就绪：%zu 个挂载", ListMounts().size());
    m_taskTimer = app.Scheduler().Every(2000, [this]() { MaybeRunTask(); });
    return true;
}

bool CMountManager::Open(const DbConfig& config) {
    std::error_code ec;
    if(config.backend == DbBackend::Sqlite)
        fs::create_directories(fs::path(config.file).parent_path(), ec);
    return m_db.Open(config) && InitSchema();
}

void CMountManager::Close() {
    m_drivers.clear();
    m_db.Close();
}

bool CMountManager::InitSchema() {
    const SqlDialect sql = DialectOf(m_db);
    bool ok = m_db.Execute(
        "CREATE TABLE IF NOT EXISTS storage_mounts ("
        "  id         " + std::string(sql.AutoIncrementPk()) + ","
        "  name       VARCHAR(128),"
        "  mount_path VARCHAR(512) UNIQUE,"
        "  driver     VARCHAR(32),"
        "  config     TEXT,"
        "  read_only  INTEGER DEFAULT 0,"
        "  enabled    INTEGER DEFAULT 1,"
        "  sort       INTEGER DEFAULT 0"
        ");");
    ok = ok && m_db.Execute(
        "CREATE TABLE IF NOT EXISTS mount_links ("
        "  token         VARCHAR(64) PRIMARY KEY,"
        "  mount_id      INTEGER,"
        "  path          VARCHAR(2048),"
        "  password      VARCHAR(128),"
        "  expire_at     BIGINT,"
        "  max_downloads INTEGER,"
        "  downloads     INTEGER DEFAULT 0,"
        "  created_by    VARCHAR(128),"
        "  created_at    BIGINT"
        ");");
    ok = ok && m_db.Execute(
        "CREATE TABLE IF NOT EXISTS mount_acls ("
        "  mount_id       INTEGER,"
        "  principal_type VARCHAR(16),"
        "  principal      VARCHAR(128),"
        "  can_write      INTEGER DEFAULT 0"
        ");");
    ok = ok && m_db.Execute(
        "CREATE TABLE IF NOT EXISTS mount_tasks ("
        "  id         " + std::string(sql.AutoIncrementPk()) + ","
        "  url        VARCHAR(2048),"
        "  mount_id   INTEGER,"
        "  path       VARCHAR(2048),"
        "  status     VARCHAR(16),"
        "  downloaded BIGINT DEFAULT 0,"
        "  total      BIGINT DEFAULT 0,"
        "  error      VARCHAR(1024),"
        "  created_by VARCHAR(128),"
        "  created_at BIGINT,"
        "  updated_at BIGINT"
        ");");
    return ok;
}

std::vector<MountInfo> CMountManager::ListMounts() {
    std::vector<MountInfo> out;
    auto r = m_db.Query("SELECT id,name,mount_path,driver,config,read_only,enabled,sort"
                        " FROM storage_mounts ORDER BY sort,id;");
    if(r == nullptr)
        return out;
    while(r->Next()) {
        MountInfo m;
        m.id = r->GetInt(1);
        m.name = r->GetString(2);
        m.mountPath = r->GetString(3);
        m.driver = r->GetString(4);
        m.config = r->GetString(5);
        m.readOnly = r->GetInt(6) != 0;
        m.enabled = r->GetInt(7) != 0;
        m.sort = r->GetInt(8);
        out.push_back(std::move(m));
    }
    return out;
}

bool CMountManager::ListAcls(int mountId, std::vector<MountAcl>& out) {
    out.clear();
    auto r = m_db.Query("SELECT principal_type,principal,can_write FROM mount_acls"
                        " WHERE mount_id=" + std::to_string(mountId)
                        + " ORDER BY principal_type,principal;");
    if(r == nullptr)
        return false;
    while(r->Next()) {
        MountAcl a;
        a.type = r->GetString(1);
        a.name = r->GetString(2);
        a.canWrite = r->GetInt(3) != 0;
        out.push_back(std::move(a));
    }
    return true;
}

bool CMountManager::SetAcls(int mountId, const std::vector<MountAcl>& acls,
                            std::string& error) {
    error.clear();
    MountInfo mount;
    if(!GetMount(mountId, mount)) {
        error = "挂载不存在";
        return false;
    }
    for(const auto& a : acls) {
        if(a.type != "user" && a.type != "group") {
            error = "授权类型必须是 user/group";
            return false;
        }
        if(a.name.empty()) {
            error = "授权对象不能为空";
            return false;
        }
    }
    m_db.Execute("DELETE FROM mount_acls WHERE mount_id="
                 + std::to_string(mountId) + ";");
    for(const auto& a : acls) {
        m_db.Execute("INSERT INTO mount_acls(mount_id,principal_type,principal,can_write)"
                     " VALUES(" + std::to_string(mountId) + ",'" + Escape(a.type)
                     + "','" + Escape(a.name) + "',"
                     + (a.canWrite ? "1" : "0") + ");");
    }
    return true;
}

bool CMountManager::CanAccess(int mountId, const std::string& user,
                              const std::string& role, bool admin, bool write) {
    return CanAccessPerm(mountId, user, role, admin,
                         write ? kAclUpload : kAclView);
}

bool CMountManager::CanAccessPerm(int mountId, const std::string& user,
                                  const std::string& role, bool admin,
                                  int permission) {
    auto m = m_db.Query("SELECT read_only,driver FROM storage_mounts WHERE id="
                        + std::to_string(mountId) + ";");
    if(m == nullptr || !m->Next())
        return false;
    if((permission & (kAclUpload | kAclDelete)) && m->GetInt(1) != 0)
        return false;
    const std::string driver = m->GetString(2);
    // 两类挂载的权限模型不同：
    //   本地文件夹（local）= 管理员登记的系统配置/ NAS 内容 → 管理员始终可见可管；
    //   聚合外站（其它驱动）= 用户自己的业务数据 → 管理员不因角色获得访问权，
    //   只按所有权/授权行判定（避免管理员看到用户的网盘凭据与内容）。
    if(admin && driver == "local")
        return true;
    if(auto* provider = GetAclProvider();
       provider != nullptr
       && provider->AclConfigured("mount", std::to_string(mountId))) {
        return provider->AclAllowed("mount", std::to_string(mountId),
                                    user, role, permission);
    }
    auto count = m_db.Query("SELECT COUNT(*) FROM mount_acls WHERE mount_id="
                            + std::to_string(mountId) + ";");
    const int rows = (count != nullptr && count->Next()) ? count->GetInt(1) : 0;
    if(rows == 0) {
        // 本地文件夹必须显式授权；无所有者的历史外站按“管理员早期创建”处理
        return driver == "local" ? false : admin;
    }
    if(user.empty())
        return false;
    std::string sql = "SELECT 1 FROM mount_acls WHERE mount_id="
        + std::to_string(mountId)
        + " AND ((principal_type='user' AND principal='" + Escape(user) + "')"
        + " OR (principal_type='group' AND principal='" + Escape(role) + "'))";
    if(permission & (kAclUpload | kAclDelete))
        sql += " AND can_write=1";
    sql += " LIMIT 1;";
    auto hit = m_db.Query(sql);
    return hit != nullptr && hit->Next();
}

bool CMountManager::GetMount(int id, MountInfo& out) {
    auto r = m_db.Query("SELECT id,name,mount_path,driver,config,read_only,enabled,sort"
                        " FROM storage_mounts WHERE id=" + std::to_string(id) + ";");
    if(r == nullptr || !r->Next())
        return false;
    out.id = r->GetInt(1);
    out.name = r->GetString(2);
    out.mountPath = r->GetString(3);
    out.driver = r->GetString(4);
    out.config = r->GetString(5);
    out.readOnly = r->GetInt(6) != 0;
    out.enabled = r->GetInt(7) != 0;
    out.sort = r->GetInt(8);
    return true;
}

bool CMountManager::LocalRootPath(int id, std::string& root, std::string& error) {
    root.clear();
    error.clear();
    MountInfo mount;
    if(!GetMount(id, mount)) {
        error = "本地文件夹不存在";
        return false;
    }
    if(!mount.enabled) {
        error = "本地文件夹已停用";
        return false;
    }
    if(mount.driver != "local") {
        error = "不是本地文件夹";
        return false;
    }
    std::map<std::string, std::string> cfg;
    if(!ParseDriverConfig(mount.config, cfg, error))
        return false;
    const std::string value = DriverConfigValue(cfg, "root");
    if(value.empty()) {
        error = "本地文件夹缺少目录";
        return false;
    }
    std::error_code ec;
    if(!fs::is_directory(value, ec)) {
        error = "目录不存在: " + value;
        return false;
    }
    root = CanonicalPath(value).string();
    return true;
}

bool CMountManager::RemoveUserAcls(const std::string& user) {
    if(user.empty())
        return false;
    return m_db.Execute("DELETE FROM mount_acls WHERE principal_type='user' AND principal='"
                        + Escape(user) + "';");
}

bool CMountManager::IsMountOwner(int mountId, const std::string& user) {
    if(user.empty())
        return false;
    auto r = m_db.Query("SELECT 1 FROM mount_acls WHERE mount_id="
                        + std::to_string(mountId)
                        + " AND principal_type='user' AND principal='"
                        + Escape(user) + "' LIMIT 1;");
    return r != nullptr && r->Next();
}

bool CMountManager::ValidateLocalRoot(const MountInfo& mount, int excludeId,
                                      std::string& error) {
    if(mount.driver != "local")
        return true;
    std::map<std::string, std::string> cfg;
    if(!ParseDriverConfig(mount.config, cfg, error))
        return false;
    const std::string value = DriverConfigValue(cfg, "root");
    if(value.empty()) {
        error = "本地文件夹缺少目录";
        return false;
    }
    std::error_code ec;
    if(!fs::is_directory(value, ec)) {
        error = "目录不存在或不是目录: " + value;
        return false;
    }
    const fs::path root = CanonicalPath(value);
    if(root == root.root_path()) {
        error = "不能选择文件系统根目录";
        return false;
    }

    const fs::path filesRoot = CanonicalPath(CConfig::Get("Files", "root", "./files"));
    if(IsSameOrChild(root, filesRoot)) {
        error = "该目录位于网盘根内，请直接在网盘中使用";
        return false;
    }
    if(IsSameOrChild(filesRoot, root) && !mount.readOnly) {
        error = "该目录包含网盘数据（含 .users），只能添加为只读本地文件夹";
        return false;
    }

    for(const auto& other : ListMounts()) {
        if(other.id == excludeId || other.driver != "local")
            continue;
        std::map<std::string, std::string> otherCfg;
        std::string parseError;
        if(!ParseDriverConfig(other.config, otherCfg, parseError))
            continue;
        const std::string otherValue = DriverConfigValue(otherCfg, "root");
        if(otherValue.empty())
            continue;
        const fs::path otherRoot = CanonicalPath(otherValue);
        if(PathsOverlap(root, otherRoot)) {
            error = "与已有本地文件夹重叠: " + other.name + "（" + otherRoot.string() + "）";
            return false;
        }
    }
    return true;
}

void CMountManager::MigrateLegacyLibraries() {
    const std::vector<std::string> libs = SplitPathList(CConfig::Get("Files", "libraries", ""));
    if(libs.empty())
        return;

    auto localRootOf = [](const MountInfo& mount, fs::path& out) -> bool {
        if(mount.driver != "local")
            return false;
        std::map<std::string, std::string> cfg;
        std::string error;
        if(!ParseDriverConfig(mount.config, cfg, error))
            return false;
        const std::string value = DriverConfigValue(cfg, "root");
        if(value.empty())
            return false;
        out = CanonicalPath(value);
        return true;
    };

    std::vector<std::pair<int, fs::path>> existing;
    for(const auto& mount : ListMounts()) {
        fs::path root;
        if(localRootOf(mount, root))
            existing.emplace_back(mount.id, root);
    }

    int migrated = 0;
    for(const auto& lib : libs) {
        std::error_code ec;
        if(!fs::is_directory(lib, ec)) {
            LINAS_WARN("本地库迁移跳过（目录不存在）: %s", lib.c_str());
            continue;
        }
        const fs::path root = CanonicalPath(lib);
        bool seen = false;
        for(const auto& item : existing) {
            if(item.second == root) {
                seen = true;
                break;
            }
        }
        if(seen)
            continue;                        // 幂等：已迁移过

        MountInfo mount;
        mount.name = root.filename().string();
        if(mount.name.empty())
            mount.name = root.string();
        mount.driver = "local";
        mount.config = std::string("{\"root\":\"") + JsonEscape(root.string()) + "\"}";
        mount.readOnly = true;
        mount.enabled = true;
        std::string base = "/local/" + NameSlug(mount.name);
        std::string mountPath = base;
        int suffix = 2;
        while(true) {
            auto used = m_db.Query("SELECT id FROM storage_mounts WHERE mount_path='"
                                   + Escape(mountPath) + "';");
            if(used == nullptr || !used->Next())
                break;
            mountPath = base + "-" + std::to_string(suffix++);
        }
        mount.mountPath = mountPath;

        std::string error;
        if(!AddMount(mount, error)) {
            LINAS_WARN("本地库迁移失败 %s：%s", lib.c_str(), error.c_str());
            continue;
        }
        ++migrated;
        existing.emplace_back(0, root);

        // 旧“本地库”是全员只读：迁移后给现有用户补只读授权（之后由管理员调整）。
        // 直接查 users 表，避免 mount 模块反向依赖 auth。
        int id = 0;
        auto row = m_db.Query("SELECT id FROM storage_mounts WHERE mount_path='"
                              + Escape(mountPath) + "';");
        if(row != nullptr && row->Next())
            id = row->GetInt(1);
        if(id > 0) {
            auto users = m_db.Query("SELECT name FROM users;");
            while(users != nullptr && users->Next()) {
                const std::string name = users->GetString(1);
                if(name.empty())
                    continue;
                m_db.Execute("INSERT INTO mount_acls(mount_id,principal_type,principal,"
                             "can_write) VALUES(" + std::to_string(id) + ",'user','"
                             + Escape(name) + "',0);");
            }
        }
    }
    if(migrated > 0) {
        LINAS_INFO("旧本地库已迁移为只读本地文件夹：%d 个（[Files] libraries 不再使用）",
                   migrated);
    }
}

std::shared_ptr<IMountDriver> CMountManager::CreateDriver(const MountInfo& mount,
                                                          std::string& error) {
    error.clear();
    if(mount.driver == "local") {
        std::map<std::string, std::string> cfg;
        if(!ParseDriverConfig(mount.config, cfg, error))
            return nullptr;
        const std::string root = DriverConfigValue(cfg, "root");
        if(root.empty()) {
            error = "本地驱动缺少 root";
            return nullptr;
        }
        std::error_code ec;
        if(!fs::is_directory(root, ec)) {
            error = "本地目录不存在: " + root;
            return nullptr;
        }
        return std::make_shared<CLocalMountDriver>(root);
    }
    if(mount.driver == "webdav")
        return CWebDavMountDriver::Create(mount.config,
                                          m_app ? m_app->Net() : nullptr, error);
    if(mount.driver == "ftp")
        return CFtpMountDriver::Create(mount.config,
                                       m_app ? m_app->Net() : nullptr, error);
    if(mount.driver == "aliyun" || mount.driver == "onedrive" || mount.driver == "google"
       || mount.driver == "baidu" || mount.driver == "sftp" || mount.driver == "smb" || mount.driver == "s3"
       || mount.driver == "123pan" || mount.driver == "quark"
       || mount.driver == "115")
        return CreateMountDriver(mount.driver, mount.config, m_app ? m_app->Net() : nullptr,
                                 error);
    error = "不支持的驱动: " + mount.driver;
    return nullptr;
}

bool CMountManager::ValidateDriver(const std::string& driver, const std::string& config,
                                   std::string& error) {
    if(!IsSupportedDriver(driver)) {
        error = "不支持的驱动: " + driver + "（可用：local/webdav/ftp/aliyun/onedrive/google/baidu/sftp/smb/s3/123pan/quark/115）";
        return false;
    }
    MountInfo m;
    m.driver = driver;
    m.config = config;
    return CreateDriver(m, error) != nullptr;
}

bool CMountManager::AddMount(const MountInfo& mount, std::string& error) {
    error.clear();
    if(mount.name.empty()) {
        error = "名称不能为空";
        return false;
    }
    const std::string mountPath = NormalizeDriverPath(mount.mountPath);
    if(mountPath.empty() || mountPath == "/") {
        error = "挂载路径不能为空且不能是 /";
        return false;
    }
    if(!ValidateDriver(mount.driver, mount.config, error))
        return false;
    if(!ValidateLocalRoot(mount, 0, error)) {
        error = "本地文件夹路径不可用：" + error;
        return false;
    }
    auto r = m_db.Query("SELECT id FROM storage_mounts WHERE mount_path='"
                        + Escape(mountPath) + "';");
    if(r != nullptr && r->Next()) {
        error = "挂载路径已被使用: " + mountPath;
        return false;
    }
    if(!m_db.Execute(
           "INSERT INTO storage_mounts(name,mount_path,driver,config,read_only,enabled,sort)"
           " VALUES('" + Escape(mount.name) + "','" + Escape(mountPath) + "','"
           + Escape(mount.driver) + "','" + Escape(mount.config) + "',"
           + (mount.readOnly ? "1" : "0") + "," + (mount.enabled ? "1" : "0") + ","
           + std::to_string(mount.sort) + ");")) {
        error = "写入数据库失败";
        return false;
    }
    return true;
}

bool CMountManager::UpdateMount(const MountInfo& mount, std::string& error) {
    error.clear();
    if(mount.id <= 0) {
        error = "缺少挂载 id";
        return false;
    }
    if(mount.name.empty()) {
        error = "名称不能为空";
        return false;
    }
    const std::string mountPath = NormalizeDriverPath(mount.mountPath);
    if(mountPath.empty() || mountPath == "/") {
        error = "挂载路径不能为空且不能是 /";
        return false;
    }
    if(!ValidateDriver(mount.driver, mount.config, error))
        return false;
    if(!ValidateLocalRoot(mount, mount.id, error)) {
        error = "本地文件夹路径不可用：" + error;
        return false;
    }
    auto r = m_db.Query("SELECT id FROM storage_mounts WHERE mount_path='"
                        + Escape(mountPath) + "' AND id<>" + std::to_string(mount.id) + ";");
    if(r != nullptr && r->Next()) {
        error = "挂载路径已被使用: " + mountPath;
        return false;
    }
    if(!m_db.Execute(
           "UPDATE storage_mounts SET name='" + Escape(mount.name)
           + "',mount_path='" + Escape(mountPath) + "',driver='" + Escape(mount.driver)
           + "',config='" + Escape(mount.config) + "',read_only="
           + (mount.readOnly ? "1" : "0") + ",enabled=" + (mount.enabled ? "1" : "0")
           + ",sort=" + std::to_string(mount.sort)
           + " WHERE id=" + std::to_string(mount.id) + ";")) {
        error = "写入数据库失败";
        return false;
    }
    m_drivers.erase(mount.id);                     // 配置已变，丢弃缓存实例
    return true;
}

bool CMountManager::RemoveMount(int id, std::string& error) {
    error.clear();
    m_drivers.erase(id);
    if(!m_db.Execute("DELETE FROM storage_mounts WHERE id=" + std::to_string(id) + ";")) {
        error = "删除失败";
        return false;
    }
    return true;
}

std::shared_ptr<IMountDriver> CMountManager::DriverFor(const MountInfo& mount,
                                                       std::string& error) {
    auto it = m_drivers.find(mount.id);
    if(it != m_drivers.end())
        return it->second;
    auto driver = CreateDriver(mount, error);
    if(driver != nullptr) {
        // 阿里云盘刷新会轮换 refresh_token：在线刷新服务下必须写回配置，
        // 否则进程重启后旧令牌失效（阿里只给很短的宽限期）。
        if(mount.driver == "aliyun") {
            if(auto* aliyun = dynamic_cast<CAliyunDrive*>(driver.get())) {
                const int mountId = mount.id;
                aliyun->SetTokenUpdateCallback([this, mountId](const std::string& token) {
                    PersistRefreshToken(mountId, token);
                });
            }
        } else if(mount.driver == "quark") {
            if(auto* quark = dynamic_cast<CQuarkDriver*>(driver.get())) {
                const int mountId = mount.id;
                quark->SetTokenUpdateCallback(
                    [this, mountId](const std::string& refresh, const std::string& appId,
                                    const std::string& signKey) {
                        PersistQuarkTokens(mountId, refresh, appId, signKey);
                    });
            }
        }
        m_drivers[mount.id] = driver;
    }
    return driver;
}

void CMountManager::PersistQuarkTokens(int mountId, const std::string& refreshToken,
                                       const std::string& appId,
                                       const std::string& signKey) {
    if(mountId <= 0 || refreshToken.empty())
        return;
    auto row = m_db.Query("SELECT config FROM storage_mounts WHERE id="
                          + std::to_string(mountId) + ";");
    if(row == nullptr || !row->Next())
        return;
    cJSON* root = cJSON_Parse(row->GetString(1).c_str());
    if(root == nullptr)
        root = cJSON_CreateObject();
    cJSON_DeleteItemFromObjectCaseSensitive(root, "refreshToken");
    cJSON_AddStringToObject(root, "refreshToken", refreshToken.c_str());
    if(!appId.empty()) {
        cJSON_DeleteItemFromObjectCaseSensitive(root, "appId");
        cJSON_AddStringToObject(root, "appId", appId.c_str());
    }
    if(!signKey.empty()) {
        cJSON_DeleteItemFromObjectCaseSensitive(root, "signKey");
        cJSON_AddStringToObject(root, "signKey", signKey.c_str());
    }
    char* text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if(text == nullptr)
        return;
    const std::string config = text;
    cJSON_free(text);
    if(!m_db.Execute("UPDATE storage_mounts SET config='" + Escape(config)
                     + "' WHERE id=" + std::to_string(mountId) + ";")) {
        LINAS_WARN("夸克刷新令牌写回失败：挂载 %d", mountId);
    }
}

void CMountManager::PersistRefreshToken(int mountId, const std::string& refreshToken) {
    if(mountId <= 0 || refreshToken.empty())
        return;
    auto row = m_db.Query("SELECT config FROM storage_mounts WHERE id="
                          + std::to_string(mountId) + ";");
    if(row == nullptr || !row->Next())
        return;
    cJSON* root = cJSON_Parse(row->GetString(1).c_str());
    if(root == nullptr)
        root = cJSON_CreateObject();
    cJSON_DeleteItemFromObjectCaseSensitive(root, "refreshToken");
    cJSON_AddStringToObject(root, "refreshToken", refreshToken.c_str());
    char* text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if(text == nullptr)
        return;
    const std::string config = text;
    cJSON_free(text);
    if(!m_db.Execute("UPDATE storage_mounts SET config='" + Escape(config)
                     + "' WHERE id=" + std::to_string(mountId) + ";")) {
        LINAS_WARN("阿里云盘刷新令牌写回失败：挂载 %d", mountId);
    }
}

bool CMountManager::Resolve(int mountId, const std::string& path, MountInfo& mount,
                            std::string& driverPath, std::string& error) {
    error.clear();
    if(!GetMount(mountId, mount)) {
        error = "挂载不存在";
        return false;
    }
    if(!mount.enabled) {
        error = "挂载已停用";
        return false;
    }
    driverPath = NormalizeDriverPath(path);
    if(driverPath.empty()) {
        error = "路径非法";
        return false;
    }
    return true;
}

bool CMountManager::ResolveVirtual(const std::string& virtualPath, MountInfo& mount,
                                   std::string& driverPath, std::string& error) {
    error.clear();
    const std::string norm = NormalizeDriverPath(virtualPath);
    if(norm.empty()) {
        error = "路径非法";
        return false;
    }
    MountInfo best;
    size_t bestLen = 0;
    for(const auto& m : ListMounts()) {
        if(!m.enabled)
            continue;
        const std::string prefix = NormalizeDriverPath(m.mountPath);
        if(norm == prefix
           || (norm.size() > prefix.size() && norm.compare(0, prefix.size(), prefix) == 0
               && norm[prefix.size()] == '/')) {
            if(prefix.size() > bestLen) {
                best = m;
                bestLen = prefix.size();
            }
        }
    }
    if(bestLen == 0) {
        error = "没有匹配的挂载";
        return false;
    }
    mount = best;
    driverPath = norm.substr(bestLen);
    if(driverPath.empty())
        driverPath = "/";
    return true;
}

void CMountManager::TestMount(int id, std::function<void(bool, const std::string&)> cb) {
    MountInfo mount;
    if(!GetMount(id, mount)) {
        cb(false, "挂载不存在");
        return;
    }
    std::string error;
    auto driver = DriverFor(mount, error);
    if(driver == nullptr) {
        cb(false, error);
        return;
    }
    driver->List("/", [cb](bool ok, const std::vector<MountEntry>&,
                            const std::string& err) {
        cb(ok, ok ? "连接成功" : err);
    });
}

bool CMountManager::CreateLink(MountLink& link, std::string& error) {
    error.clear();
    MountInfo mount;
    std::string driverPath;
    if(!Resolve(link.mountId, link.path, mount, driverPath, error))
        return false;
    link.path = driverPath;
    if(link.token.empty())
        link.token = CryptoRandomHex(16);
    link.createdAt = static_cast<int64_t>(std::time(nullptr));
    if(!m_db.Execute(
           "INSERT INTO mount_links(token,mount_id,path,password,expire_at,"
           "max_downloads,downloads,created_by,created_at) VALUES('"
           + Escape(link.token) + "'," + std::to_string(link.mountId) + ",'"
           + Escape(link.path) + "','" + Escape(link.password) + "',"
           + std::to_string(link.expireAt) + "," + std::to_string(link.maxDownloads)
           + ",0,'" + Escape(link.createdBy) + "'," + std::to_string(link.createdAt)
           + ");")) {
        error = "写入数据库失败";
        return false;
    }
    return true;
}

bool CMountManager::ListLinks(const std::string& user, bool admin,
                              std::vector<MountLink>& out) {
    out.clear();
    std::string sql = "SELECT token,mount_id,path,password,expire_at,max_downloads,"
                      "downloads,created_by,created_at FROM mount_links";
    if(!admin)
        sql += " WHERE created_by='" + Escape(user) + "'";
    sql += " ORDER BY created_at DESC;";
    auto r = m_db.Query(sql);
    if(r == nullptr)
        return false;
    while(r->Next()) {
        MountLink link;
        link.token = r->GetString(1);
        link.mountId = r->GetInt(2);
        link.path = r->GetString(3);
        link.password = r->GetString(4);
        link.expireAt = r->GetInt64(5);
        link.maxDownloads = r->GetInt(6);
        link.downloads = r->GetInt(7);
        link.createdBy = r->GetString(8);
        link.createdAt = r->GetInt64(9);
        out.push_back(std::move(link));
    }
    return true;
}

bool CMountManager::RemoveLink(const std::string& token, const std::string& user,
                               bool admin, std::string& error) {
    error.clear();
    if(token.empty()) {
        error = "缺少 token";
        return false;
    }
    if(!admin) {
        auto r = m_db.Query("SELECT created_by FROM mount_links WHERE token='"
                            + Escape(token) + "';");
        if(r == nullptr || !r->Next() || r->GetString(1) != user) {
            error = "链接不存在或无权删除";
            return false;
        }
    }
    m_db.Execute("DELETE FROM mount_links WHERE token='" + Escape(token) + "';");
    return true;
}

bool CMountManager::ResolveLink(const std::string& token, const std::string& password,
                                MountLink& out, std::string& error, bool countDownload) {
    error.clear();
    auto r = m_db.Query("SELECT token,mount_id,path,password,expire_at,max_downloads,"
                        "downloads,created_by,created_at FROM mount_links WHERE token='"
                        + Escape(token) + "';");
    if(r == nullptr || !r->Next()) {
        error = "链接不存在";
        return false;
    }
    out.token = r->GetString(1);
    out.mountId = r->GetInt(2);
    out.path = r->GetString(3);
    out.password = r->GetString(4);
    out.expireAt = r->GetInt64(5);
    out.maxDownloads = r->GetInt(6);
    out.downloads = r->GetInt(7);
    out.createdBy = r->GetString(8);
    out.createdAt = r->GetInt64(9);
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    if(out.expireAt > 0 && now > out.expireAt) {
        error = "链接已过期";
        return false;
    }
    if(out.maxDownloads > 0 && out.downloads >= out.maxDownloads) {
        error = "链接下载次数已用完";
        return false;
    }
    if(!out.password.empty() && out.password != password) {
        error = "密码错误";
        return false;
    }
    if(countDownload) {
        m_db.Execute("UPDATE mount_links SET downloads=downloads+1 WHERE token='"
                     + Escape(token) + "';");
        out.downloads++;
    }
    return true;
}

void CMountManager::UpdateTaskStatus(int id, const std::string& status,
                                     uint64_t downloaded, const std::string& error) {
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    m_db.Execute("UPDATE mount_tasks SET status='" + Escape(status) + "',downloaded="
                 + std::to_string(downloaded) + ",error='" + Escape(error)
                 + "',updated_at=" + std::to_string(now) + " WHERE id="
                 + std::to_string(id) + ";");
}

void CMountManager::SweepTempFiles() {
    std::error_code dirEc;
    const fs::path dir = fs::temp_directory_path(dirEc);
    if(dirEc)
        return;
    static const char* kPrefixes[] = {
        "linas-offline-", "linas-copy-", "linas-mount-",
        "linas-sftp-", "linas-sftp-up-"};
    std::error_code iterEc;
    size_t removed = 0;
    for(fs::directory_iterator it(dir, iterEc), end; !iterEc && it != end;
        it.increment(iterEc)) {
        const std::string name = it->path().filename().string();
        bool matched = false;
        for(const char* prefix : kPrefixes) {
            if(name.rfind(prefix, 0) == 0) {
                matched = true;
                break;
            }
        }
        if(!matched)
            continue;
        std::error_code timeEc;
        const auto mtime = fs::last_write_time(it->path(), timeEc);
        if(timeEc)
            continue;
        if(fs::file_time_type::clock::now() - mtime < std::chrono::hours(24))
            continue;
        std::error_code rmEc;
        fs::remove(it->path(), rmEc);
        if(!rmEc)
            ++removed;
    }
    if(removed > 0)
        LINAS_INFO("清理传输临时文件：%zu 个", removed);
}

void CMountManager::UpdateTaskProgress(int id, uint64_t downloaded, uint64_t total) {
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    std::string sql = "UPDATE mount_tasks SET downloaded=" + std::to_string(downloaded);
    if(total > 0)
        sql += ",total=" + std::to_string(total);
    sql += ",updated_at=" + std::to_string(now) + " WHERE id="
           + std::to_string(id) + ";";
    m_db.Execute(sql);
}

bool CMountManager::AddTask(const std::string& url, int mountId, const std::string& path,
                            const std::string& user, std::string& error) {
    error.clear();
    if(url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
        error = "只支持 http/https 下载地址";
        return false;
    }
    MountInfo mount;
    std::string driverPath;
    if(!Resolve(mountId, path, mount, driverPath, error))
        return false;
    if(mount.readOnly) {
        error = "挂载为只读";
        return false;
    }
    if(driverPath.empty() || driverPath.back() == '/') {
        error = "目标必须是文件路径";
        return false;
    }
    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    if(!m_db.Execute(
           "INSERT INTO mount_tasks(url,mount_id,path,status,downloaded,total,error,"
           "created_by,created_at,updated_at) VALUES('" + Escape(url) + "',"
           + std::to_string(mountId) + ",'" + Escape(driverPath) + "','queued',0,0,'','"
           + Escape(user) + "'," + std::to_string(now) + "," + std::to_string(now) + ");")) {
        error = "写入数据库失败";
        return false;
    }
    return true;
}

bool CMountManager::ListTasks(const std::string& user, bool admin,
                              std::vector<MountTask>& out) {
    out.clear();
    std::string sql = "SELECT id,url,mount_id,path,status,downloaded,total,error,"
                      "created_by,created_at,updated_at FROM mount_tasks";
    if(!admin)
        sql += " WHERE created_by='" + Escape(user) + "'";
    sql += " ORDER BY id DESC LIMIT 200;";
    auto r = m_db.Query(sql);
    if(r == nullptr)
        return false;
    while(r->Next()) {
        MountTask t;
        t.id = r->GetInt(1);
        t.url = r->GetString(2);
        t.mountId = r->GetInt(3);
        t.path = r->GetString(4);
        t.status = r->GetString(5);
        t.downloaded = static_cast<uint64_t>(r->GetInt64(6));
        t.total = static_cast<uint64_t>(r->GetInt64(7));
        t.error = r->GetString(8);
        t.createdBy = r->GetString(9);
        t.createdAt = r->GetInt64(10);
        t.updatedAt = r->GetInt64(11);
        out.push_back(std::move(t));
    }
    return true;
}

bool CMountManager::CancelTask(int id, const std::string& user, bool admin,
                               std::string& error) {
    error.clear();
    auto r = m_db.Query("SELECT status,created_by FROM mount_tasks WHERE id="
                        + std::to_string(id) + ";");
    if(r == nullptr || !r->Next()) {
        error = "任务不存在";
        return false;
    }
    if(!admin && r->GetString(2) != user) {
        error = "无权操作";
        return false;
    }
    if(r->GetString(1) == "running") {
        error = "任务正在运行，暂不支持取消";
        return false;
    }
    UpdateTaskStatus(id, "cancelled", 0, "已取消");
    return true;
}

bool CMountManager::RemoveTask(int id, const std::string& user, bool admin,
                               std::string& error) {
    error.clear();
    auto r = m_db.Query("SELECT status,created_by FROM mount_tasks WHERE id="
                        + std::to_string(id) + ";");
    if(r == nullptr || !r->Next()) {
        error = "任务不存在";
        return false;
    }
    if(!admin && r->GetString(2) != user) {
        error = "无权操作";
        return false;
    }
    if(r->GetString(1) == "running") {
        error = "任务正在运行，暂不能删除";
        return false;
    }
    m_db.Execute("DELETE FROM mount_tasks WHERE id=" + std::to_string(id) + ";");
    return true;
}

void CMountManager::MaybeRunTask() {
    if(m_taskRunning || m_app == nullptr)
        return;
    auto r = m_db.Query("SELECT id,url,mount_id,path,created_by FROM mount_tasks"
                        " WHERE status='queued' ORDER BY id LIMIT 1;");
    if(r == nullptr || !r->Next())
        return;
    const int id = r->GetInt(1);
    const std::string url = r->GetString(2);
    const int mountId = r->GetInt(3);
    const std::string path = r->GetString(4);
    m_taskRunning = true;
    UpdateTaskStatus(id, "running", 0, "");
    MountInfo mount;
    std::string error;
    std::shared_ptr<IMountDriver> driver;
    if(!GetMount(mountId, mount)) {
        UpdateTaskStatus(id, "failed", 0, "挂载不存在");
        m_taskRunning = false;
        return;
    }
    driver = DriverFor(mount, error);
    if(driver == nullptr) {
        UpdateTaskStatus(id, "failed", 0, error);
        m_taskRunning = false;
        return;
    }
    if(mount.readOnly) {
        UpdateTaskStatus(id, "failed", 0, "挂载为只读");
        m_taskRunning = false;
        return;
    }
    // 流式下载到临时文件（不整文件驻留内存），完成后交给驱动的 WriteFile
    std::error_code tmpEc;
    const std::string tmp = (fs::temp_directory_path(tmpEc)
                             / ("linas-offline-" + CryptoRandomHex(12))).string();
    if(tmpEc) {
        UpdateTaskStatus(id, "failed", 0, "无法创建下载临时文件");
        m_taskRunning = false;
        return;
    }
    auto http = std::make_shared<CCloudHttp>(m_app->Net()->CreateHttpClient());
    auto lastUpdate = std::make_shared<int64_t>(0);
    auto lastBytes = std::make_shared<uint64_t>(0);
    http->DownloadToFile(url, tmp, {},
        [this, id, lastUpdate, lastBytes](uint64_t downloaded, uint64_t total) {
            const int64_t now = static_cast<int64_t>(std::time(nullptr));
            // 节流：每 4MB 或每秒最多写一次进度
            if(downloaded - *lastBytes < 4ull * 1024 * 1024
               && now - *lastUpdate < 1)
                return;
            *lastUpdate = now;
            *lastBytes = downloaded;
            UpdateTaskProgress(id, downloaded, total);
        },
        [this, http, id, driver, path, tmp](bool ok, int status,
                                            const std::string&,
                                            const std::string& err) {
        m_taskRunning = false;
        auto removeTmp = [tmp]() {
            std::error_code ec;
            fs::remove(tmp, ec);
        };
        if(!ok) {
            removeTmp();
            UpdateTaskStatus(id, "failed", 0,
                             err.empty() ? ("HTTP " + std::to_string(status)) : err);
            return;
        }
        std::error_code sizeEc;
        const uint64_t size = fs::file_size(tmp, sizeEc);
        if(sizeEc) {
            removeTmp();
            UpdateTaskStatus(id, "failed", 0, "读取下载临时文件失败");
            return;
        }
        UpdateTaskProgress(id, size, size);
        driver->WriteFile(path, tmp, size,
            [this, id, size, removeTmp](bool writeOk, const std::string& we) {
            removeTmp();
            UpdateTaskStatus(id, writeOk ? "done" : "failed", size,
                             writeOk ? "" : we);
        });
    });
}

namespace {

std::string JoinDriverPath(const std::string& base, const std::string& name) {
    if(base.empty() || base == "/")
        return "/" + name;
    return base + "/" + name;
}

} // namespace

void CMountManager::CopyMountFile(int mountId, const std::string& from, const std::string& to,
                             std::function<void(bool, const std::string&)> cb) {
    Transfer(mountId, from, mountId, to, false, std::move(cb));
}

void CMountManager::Transfer(int srcMountId, const std::string& from,
                             int dstMountId, const std::string& to, bool move,
                             std::function<void(bool, const std::string&)> cb) {
    MountInfo srcMount, dstMount;
    std::string srcPath, dstPath, error;
    if(!Resolve(srcMountId, from, srcMount, srcPath, error)
       || !Resolve(dstMountId, to, dstMount, dstPath, error)) {
        cb(false, error);
        return;
    }
    if(srcMount.readOnly && move) {
        cb(false, "源挂载为只读，无法移动");
        return;
    }
    if(dstMount.readOnly) {
        cb(false, "目标挂载为只读");
        return;
    }
    if(srcMountId == dstMountId) {
        if(srcPath == dstPath) {
            cb(false, "源和目标相同");
            return;
        }
        const std::string selfPrefix = srcPath == "/" ? "/" : srcPath + "/";
        if(dstPath.rfind(selfPrefix, 0) == 0) {
            cb(false, "不能复制/移动到自身子目录");
            return;
        }
    }
    auto src = DriverFor(srcMount, error);
    auto dst = DriverFor(dstMount, error);
    if(src == nullptr || dst == nullptr) {
        cb(false, error);
        return;
    }
    src->Stat(srcPath, [this, src, dst, srcPath, dstPath, move, cb](
                            bool ok, const MountEntry& st, const std::string& err) {
        if(!ok) {
            cb(false, err);
            return;
        }
        const bool isDir = st.isDir;
        CopyEntry(src, dst, srcPath, dstPath, 0,
            [this, src, srcPath, move, isDir, cb](bool copied, const std::string& cerr) {
            if(!copied) {
                cb(false, cerr);
                return;
            }
            if(!move) {
                cb(true, "");
                return;
            }
            if(isDir) {
                RemoveTree(src, srcPath, 0,
                    [cb](bool removed, const std::string& rerr) {
                    cb(removed, removed ? "" : ("目标已完成，但删除源目录失败："
                                                + rerr));
                });
            } else {
                src->Remove(srcPath, [cb](bool removed, const std::string& rerr) {
                    cb(removed, removed ? "" : ("目标已完成，但删除源文件失败："
                                                + rerr));
                });
            }
        });
    });
}

void CMountManager::CopyEntry(const std::shared_ptr<IMountDriver>& src,
                              const std::shared_ptr<IMountDriver>& dst,
                              const std::string& srcPath, const std::string& dstPath,
                              int depth, OpDone cb) {
    if(depth > 64) {
        cb(false, "目录层级过深");
        return;
    }
    src->Stat(srcPath, [this, src, dst, srcPath, dstPath, depth, cb](
                            bool ok, const MountEntry& st, const std::string& err) {
        if(!ok) {
            cb(false, err);
            return;
        }
        if(!st.isDir) {
            CopyFileEntry(src, dst, srcPath, dstPath, st.size, cb);
            return;
        }
        EnsureDir(dst, dstPath, [this, src, dst, srcPath, dstPath, depth, cb](
                                    bool made, const std::string& derr) {
            if(!made) {
                cb(false, derr);
                return;
            }
            src->List(srcPath, [this, src, dst, srcPath, dstPath, depth, cb](
                                    bool listed, const std::vector<MountEntry>& entries,
                                    const std::string& lerr) {
                if(!listed) {
                    cb(false, lerr);
                    return;
                }
                auto list = std::make_shared<std::vector<MountEntry>>(entries);
                auto index = std::make_shared<size_t>(0);
                auto step = std::make_shared<std::function<void()>>();
                *step = [this, src, dst, srcPath, dstPath, depth, cb, list, index, step]() {
                    if(*index >= list->size()) {
                        cb(true, "");
                        return;
                    }
                    const std::string name = (*list)[(*index)++].name;
                    CopyEntry(src, dst, JoinDriverPath(srcPath, name),
                              JoinDriverPath(dstPath, name), depth + 1,
                        [cb, step](bool okChild, const std::string& errChild) {
                        if(!okChild) {
                            cb(false, errChild);
                            return;
                        }
                        (*step)();
                    });
                };
                (*step)();
            });
        });
    });
}

void CMountManager::CopyFileEntry(const std::shared_ptr<IMountDriver>& src,
                                  const std::shared_ptr<IMountDriver>& dst,
                                  const std::string& srcPath, const std::string& dstPath,
                                  uint64_t size, OpDone cb) {
    if(size > 4ull * 1024 * 1024 * 1024 - 1) {
        cb(false, "文件超过 4GB，暂不支持");
        return;
    }
    std::error_code tmpEc;
    const std::string tmp = (fs::temp_directory_path(tmpEc)
                             / ("linas-copy-" + CryptoRandomHex(12))).string();
    if(tmpEc) {
        cb(false, "无法创建复制临时文件");
        return;
    }
    auto removeTmp = [tmp]() {
        std::error_code ec;
        fs::remove(tmp, ec);
    };
    ReadToTemp(src, srcPath, size, tmp,
        [dst, dstPath, srcPath, tmp, removeTmp, cb](bool readOk,
                                                    const std::string& readErr) {
        if(!readOk) {
            removeTmp();
            cb(false, readErr.empty() ? srcPath : (srcPath + ": " + readErr));
            return;
        }
        std::error_code sizeEc;
        const uint64_t actual = fs::file_size(tmp, sizeEc);
        if(sizeEc) {
            removeTmp();
            cb(false, "读取复制临时文件失败");
            return;
        }
        dst->WriteFile(dstPath, tmp, actual,
            [dstPath, tmp, removeTmp, cb](bool writeOk, const std::string& writeErr) {
            removeTmp();
            cb(writeOk, writeOk ? ""
                                : (writeErr.empty() ? dstPath
                                                    : (dstPath + ": " + writeErr)));
        });
    });
}

void CMountManager::ReadToTemp(const std::shared_ptr<IMountDriver>& src,
                               const std::string& srcPath, uint64_t size,
                               const std::string& tmp, OpDone cb,
                               std::function<void(uint64_t done, uint64_t total)> progress) {
    if(src->ReadToFile(srcPath, tmp, progress, cb))
        return;
    // 驱动未实现流式读取：按 4MB 分块 ReadRange 写入临时文件
    auto out = std::make_shared<std::ofstream>(tmp, std::ios::binary | std::ios::trunc);
    if(!*out) {
        cb(false, "无法创建复制临时文件");
        return;
    }
    auto offset = std::make_shared<uint64_t>(0);
    auto step = std::make_shared<std::function<void()>>();
    *step = [src, srcPath, size, out, offset, step, progress, cb]() {
        if(*offset >= size) {
            out->close();
            if(progress)
                progress(size, size);
            cb(true, "");
            return;
        }
        const uint64_t take = std::min<uint64_t>(4ull * 1024 * 1024, size - *offset);
        src->ReadRange(srcPath, *offset, take,
            [size, out, offset, step, progress, cb](bool ok, const std::string& data,
                                                    const std::string& err) {
            if(!ok) {
                out->close();
                cb(false, err);
                return;
            }
            if(data.empty()) {
                out->close();
                cb(false, "读取源文件失败");
                return;
            }
            out->write(data.data(), static_cast<std::streamsize>(data.size()));
            if(!out->good()) {
                out->close();
                cb(false, "写入复制临时文件失败");
                return;
            }
            *offset += data.size();
            if(progress)
                progress(*offset, size);
            (*step)();
        });
    };
    (*step)();
}

void CMountManager::SaveToLocal(
    int mountId, const std::string& path, const std::string& localPath,
    std::function<void(uint64_t done, uint64_t total)> progress,
    std::function<void(bool, uint64_t bytes, const std::string& error)> cb) {
    MountInfo mount;
    std::string driverPath, error;
    if(!Resolve(mountId, path, mount, driverPath, error)) {
        cb(false, 0, error);
        return;
    }
    auto driver = DriverFor(mount, error);
    if(driver == nullptr) {
        cb(false, 0, error);
        return;
    }
    driver->Stat(driverPath, [this, driver, driverPath, localPath, progress, cb](
                                 bool ok, const MountEntry& entry,
                                 const std::string& err) {
        if(!ok) {
            cb(false, 0, err);
            return;
        }
        if(!entry.isDir) {
            if(progress)
                progress(0, entry.size);
            ReadToTemp(driver, driverPath, entry.size, localPath,
                [entry, cb](bool okFile, const std::string& errFile) {
                    cb(okFile, okFile ? entry.size : 0, errFile);
                },
                progress);
            return;
        }
        auto bytes = std::make_shared<uint64_t>(0);
        SaveTree(driver, driverPath, localPath, 0, bytes, progress,
            [bytes, cb](bool okTree, const std::string& errTree) {
                cb(okTree, *bytes, errTree);
            });
    });
}

void CMountManager::SaveTree(const std::shared_ptr<IMountDriver>& src,
                             const std::string& srcPath, const std::string& dstPath,
                             int depth, const std::shared_ptr<uint64_t>& bytes,
                             std::function<void(uint64_t done, uint64_t total)> progress,
                             OpDone cb) {
    if(depth > 64) {
        cb(false, "目录层级过深");
        return;
    }
    std::error_code dirEc;
    fs::create_directories(dstPath, dirEc);
    if(dirEc) {
        cb(false, "创建本地目录失败: " + dirEc.message());
        return;
    }
    src->List(srcPath, [this, src, srcPath, dstPath, depth, bytes, progress, cb](
                            bool ok, const std::vector<MountEntry>& entries,
                            const std::string& err) {
        if(!ok) {
            cb(false, err);
            return;
        }
        auto list = std::make_shared<std::vector<MountEntry>>(entries);
        auto index = std::make_shared<size_t>(0);
        auto step = std::make_shared<std::function<void()>>();
        *step = [this, src, srcPath, dstPath, depth, bytes, progress, cb,
                 list, index, step]() {
            if(*index >= list->size()) {
                cb(true, "");
                return;
            }
            const MountEntry entry = (*list)[(*index)++];
            if(entry.name.empty() || entry.name == "." || entry.name == ".."
               || entry.name.find('/') != std::string::npos
               || entry.name.find('\\') != std::string::npos) {
                cb(false, "远端返回了非法文件名");
                return;
            }
            const std::string childSrc = JoinDriverPath(srcPath, entry.name);
            const std::string childDst = (fs::path(dstPath) / entry.name).string();
            if(entry.isDir) {
                SaveTree(src, childSrc, childDst, depth + 1, bytes, progress,
                    [cb, step](bool okChild, const std::string& errChild) {
                        if(!okChild) {
                            cb(false, errChild);
                            return;
                        }
                        (*step)();
                    });
                return;
            }
            const uint64_t base = *bytes;
            std::function<void(uint64_t, uint64_t)> childProgress;
            if(progress)
                childProgress = [progress, base](uint64_t done, uint64_t) {
                    progress(base + done, 0);
                };
            ReadToTemp(src, childSrc, entry.size, childDst,
                [bytes, entry, cb, step](bool okFile, const std::string& errFile) {
                    if(!okFile) {
                        cb(false, errFile);
                        return;
                    }
                    *bytes += entry.size;
                    (*step)();
                },
                childProgress);
        };
        (*step)();
    });
}

void CMountManager::PushFromLocal(
    int mountId, const std::string& remoteDir, const std::string& localPath,
    std::function<void(uint64_t done, uint64_t total)> progress,
    std::function<void(bool, uint64_t bytes, const std::string& error)> cb) {
    MountInfo mount;
    std::string error;
    if(!GetMount(mountId, mount)) {
        cb(false, 0, "挂载不存在");
        return;
    }
    if(!mount.enabled) {
        cb(false, 0, "挂载已停用");
        return;
    }
    if(mount.readOnly) {
        cb(false, 0, "目标挂载为只读");
        return;
    }
    auto driver = DriverFor(mount, error);
    if(driver == nullptr) {
        cb(false, 0, error.empty() ? "驱动创建失败" : error);
        return;
    }
    std::error_code ec;
    const bool isDir = fs::is_directory(localPath, ec);
    if(ec || (!isDir && !fs::is_regular_file(localPath, ec))) {
        cb(false, 0, "本地源不存在");
        return;
    }
    // 预计算总字节数（目录递归求和；单文件取 file_size）
    auto total = std::make_shared<uint64_t>(0);
    if(isDir) {
        for(fs::recursive_directory_iterator it(localPath,
                fs::directory_options::skip_permission_denied, ec), end;
            it != end; it.increment(ec)) {
            if(ec) break;
            std::error_code fe;
            if(it->is_regular_file(fe))
                *total += static_cast<uint64_t>(it->file_size(fe));
        }
    } else {
        *total = static_cast<uint64_t>(fs::file_size(localPath, ec));
        if(ec) {
            *total = 0;
            ec.clear();
        }
    }
    const std::string dir = NormalizeDriverPath(remoteDir.empty() ? "/" : remoteDir);
    const std::string name = fs::path(localPath).filename().string();
    if(name.empty() || name == "." || name == "..") {
        cb(false, 0, "无法识别的文件名");
        return;
    }
    auto bytes = std::make_shared<uint64_t>(0);
    EnsureDir(driver, dir, [this, driver, dir, name, isDir, localPath,
                            total, bytes, progress, cb](bool okDir, const std::string& errDir) {
        if(!okDir) {
            cb(false, 0, errDir);
            return;
        }
        const std::string remote = JoinDriverPath(dir, name);
        auto finish = [bytes, cb](bool ok, const std::string& err) {
            cb(ok, *bytes, err);
        };
        if(!isDir) {
            std::error_code fe;
            const uint64_t size =
                static_cast<uint64_t>(fs::file_size(localPath, fe));
            driver->WriteFile(remote, localPath, size,
                [this, bytes, size, total, progress, finish]
                    (bool okFile, const std::string& errFile) {
                    if(!okFile) {
                        finish(false, errFile.empty() ? "上传文件失败" : errFile);
                        return;
                    }
                    *bytes += size;
                    if(progress)
                        progress(*bytes, *total);
                    finish(true, "");
                });
            return;
        }
        UploadTree(driver, localPath, remote, 0, bytes,
            [total, progress](uint64_t done, uint64_t) {
                if(progress)
                    progress(done, *total);
            }, finish);
    });
}

void CMountManager::UploadTree(const std::shared_ptr<IMountDriver>& dst,
                               const std::string& localDir, const std::string& remoteDir,
                               int depth, const std::shared_ptr<uint64_t>& bytes,
                               std::function<void(uint64_t done, uint64_t total)> progress,
                               OpDone cb) {
    if(depth > 64) {
        cb(false, "目录层级过深");
        return;
    }
    EnsureDir(dst, remoteDir, [this, dst, localDir, remoteDir, depth, bytes,
                               progress, cb](bool okDir, const std::string& errDir) {
        if(!okDir) {
            cb(false, errDir);
            return;
        }
        std::error_code ec;
        fs::directory_iterator it(localDir,
                                  fs::directory_options::skip_permission_denied, ec), end;
        if(ec) {
            cb(false, "读取本地目录失败: " + ec.message());
            return;
        }
        auto list = std::make_shared<std::vector<fs::path>>();
        for(; it != end; it.increment(ec)) {
            if(ec) break;
            list->push_back(it->path());
        }
        if(ec) {
            cb(false, "读取本地目录失败: " + ec.message());
            return;
        }
        std::sort(list->begin(), list->end(),
                  [](const fs::path& a, const fs::path& b) {
                      return a.filename().string() < b.filename().string();
                  });
        auto index = std::make_shared<size_t>(0);
        auto step = std::make_shared<std::function<void()>>();
        *step = [this, dst, localDir, remoteDir, depth, bytes, progress, cb,
                 list, index, step]() {
            if(*index >= list->size()) {
                cb(true, "");
                return;
            }
            const fs::path child = (*list)[(*index)++];
            const std::string name = child.filename().string();
            if(name.empty() || name == "." || name == ".."
               || name.find('/') != std::string::npos
               || name.find('\\') != std::string::npos) {
                cb(false, "本地返回了非法文件名");
                return;
            }
            const std::string childRemote = JoinDriverPath(remoteDir, name);
            std::error_code fe;
            if(fs::is_directory(child, fe)) {
                UploadTree(dst, child.string(), childRemote, depth + 1, bytes,
                    progress,
                    [cb, step](bool okChild, const std::string& errChild) {
                        if(!okChild) {
                            cb(false, errChild);
                            return;
                        }
                        (*step)();
                    });
                return;
            }
            if(!fs::is_regular_file(child, fe)) {
                (*step)();          // 跳过非常规文件（套接字/设备等）
                return;
            }
            const uint64_t size = static_cast<uint64_t>(fs::file_size(child, fe));
            dst->WriteFile(childRemote, child.string(), size,
                [this, bytes, size, progress, cb, step]
                    (bool okFile, const std::string& errFile) {
                    if(!okFile) {
                        cb(false, errFile.empty() ? "上传文件失败" : errFile);
                        return;
                    }
                    *bytes += size;
                    if(progress)
                        progress(*bytes, 0);   // 总计由顶层传入
                    (*step)();
                });
        };
        (*step)();
    });
}

void CMountManager::EnsureDir(const std::shared_ptr<IMountDriver>& dst,
                              const std::string& path, OpDone cb) {
    dst->Stat(path, [dst, path, cb](bool ok, const MountEntry& st, const std::string&) {
        if(ok && st.isDir) {
            cb(true, "");
            return;
        }
        if(ok && !st.isDir) {
            cb(false, "目标已存在同名文件");
            return;
        }
        dst->Mkdir(path, cb);
    });
}

void CMountManager::RemoveTree(const std::shared_ptr<IMountDriver>& src,
                               const std::string& path, int depth, OpDone cb) {
    if(depth > 64) {
        cb(false, "目录层级过深");
        return;
    }
    src->Stat(path, [this, src, path, depth, cb](
                            bool ok, const MountEntry& st, const std::string& err) {
        if(!ok) {
            cb(false, err);
            return;
        }
        if(!st.isDir) {
            src->Remove(path, cb);
            return;
        }
        src->List(path, [this, src, path, depth, cb](
                                bool listed, const std::vector<MountEntry>& entries,
                                const std::string& lerr) {
            if(!listed) {
                cb(false, lerr);
                return;
            }
            auto list = std::make_shared<std::vector<MountEntry>>(entries);
            auto index = std::make_shared<size_t>(0);
            auto step = std::make_shared<std::function<void()>>();
            *step = [this, src, path, depth, cb, list, index, step]() {
                if(*index >= list->size()) {
                    src->Remove(path, cb);
                    return;
                }
                const std::string name = (*list)[(*index)++].name;
                RemoveTree(src, JoinDriverPath(path, name), depth + 1,
                    [cb, step](bool okChild, const std::string& errChild) {
                    if(!okChild) {
                        cb(false, errChild);
                        return;
                    }
                    (*step)();
                });
            };
            (*step)();
        });
    });
}

LINAS_REGISTER_MODULE("mount", CMountManager);

} // namespace linas

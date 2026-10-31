#include "mount_manager.h"

#include <algorithm>
#include <filesystem>

#include "application.h"
#include "config.h"
#include "ftp_driver.h"
#include "local_driver.h"
#include "log.h"
#include "module_registry.h"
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
           || driver == "baidu" || driver == "sftp" || driver == "smb" || driver == "s3";
}

} // namespace

bool CMountManager::Init(CApplication& app) {
    m_app = &app;
    if(!Open(CApplication::DatabaseConfig())) {
        LINAS_ERROR("存储挂载初始化失败");
        return false;
    }
    LINAS_INFO("存储挂载模块就绪：%zu 个挂载", ListMounts().size());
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
    return m_db.Execute(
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
       || mount.driver == "baidu" || mount.driver == "sftp" || mount.driver == "smb" || mount.driver == "s3")
        return CreateMountDriver(mount.driver, mount.config, m_app ? m_app->Net() : nullptr,
                                 error);
    error = "不支持的驱动: " + mount.driver;
    return nullptr;
}

bool CMountManager::ValidateDriver(const std::string& driver, const std::string& config,
                                   std::string& error) {
    if(!IsSupportedDriver(driver)) {
        error = "不支持的驱动: " + driver + "（可用：local/webdav/ftp/aliyun/onedrive/google/baidu/sftp/smb/s3）";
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
    if(driver != nullptr)
        m_drivers[mount.id] = driver;
    return driver;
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
    if(dstMount.readOnly) {
        cb(false, "目标挂载为只读");
        return;
    }
    auto src = DriverFor(srcMount, error);
    auto dst = DriverFor(dstMount, error);
    if(src == nullptr || dst == nullptr) {
        cb(false, error);
        return;
    }
    src->Stat(srcPath, [src, dst, srcPath, dstPath, move, dstMountId, cb, this](
                            bool ok, const MountEntry& st, const std::string& err) {
        if(!ok) {
            cb(false, err);
            return;
        }
        if(st.isDir) {
            cb(false, "暂不支持目录复制/移动");
            return;
        }
        if(st.size > 1024ull * 1024 * 1024) {
            cb(false, "文件超过 1GB，暂不支持");
            return;
        }
        src->ReadRange(srcPath, 0, st.size,
            [this, src, dst, srcPath, dstPath, move, dstMountId, cb](
                bool readOk, const std::string& data, const std::string& readErr) {
            if(!readOk) {
                cb(false, readErr);
                return;
            }
            dst->Write(dstPath, data,
                [this, src, srcPath, move, dstMountId, cb](
                    bool writeOk, const std::string& writeErr) {
                if(!writeOk) {
                    cb(false, writeErr);
                    return;
                }
                if(!move) {
                    cb(true, "");
                    return;
                }
                src->Remove(srcPath, [cb](bool removeOk, const std::string& removeErr) {
                    cb(removeOk, removeOk ? "" : ("目标已写入，但删除源失败：" + removeErr));
                });
            });
        });
    });
}

void CMountManager::CopyFile(int mountId, const std::string& from, const std::string& to,
                             std::function<void(bool, const std::string&)> cb) {
    MountInfo mount;
    std::string srcPath, dstPath, error;
    if(!Resolve(mountId, from, mount, srcPath, error)
       || !Resolve(mountId, to, mount, dstPath, error)) {
        cb(false, error);
        return;
    }
    if(mount.readOnly) {
        cb(false, "挂载为只读");
        return;
    }
    auto driver = DriverFor(mount, error);
    if(driver == nullptr) {
        cb(false, error);
        return;
    }
    driver->Stat(srcPath, [driver, srcPath, dstPath, cb](
                              bool ok, const MountEntry& st, const std::string& err) {
        if(!ok) {
            cb(false, err);
            return;
        }
        if(st.isDir) {
            cb(false, "暂不支持目录复制");
            return;
        }
        if(st.size > 1024ull * 1024 * 1024) {
            cb(false, "文件超过 1GB，暂不支持复制");
            return;
        }
        driver->ReadRange(srcPath, 0, st.size,
            [driver, dstPath, cb](bool readOk, const std::string& data,
                                  const std::string& readErr) {
            if(!readOk) {
                cb(false, readErr);
                return;
            }
            driver->Write(dstPath, data, [cb](bool writeOk, const std::string& writeErr) {
                cb(writeOk, writeOk ? std::string() : writeErr);
            });
        });
    });
}

LINAS_REGISTER_MODULE("mount", CMountManager);

} // namespace linas

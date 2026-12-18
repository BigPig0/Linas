#include "app_args.h"
#include "linas.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <sys/stat.h>
#include <unistd.h>
#include <string>

#include "application.h"
#include "auth_manager.h"
#include "config.h"
#include "share_manager.h"
#include "ntlm_source.h"

namespace {

std::string ToHex(const std::string& raw) {
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.reserve(raw.size() * 2);
    for(unsigned char c : raw) {
        out.push_back(kHex[c >> 4]);
        out.push_back(kHex[c & 0x0F]);
    }
    return out;
}

/** 一次性迁移：把 Samba passdb 的系统账号 NT 哈希写入 Linas 用户表（需 root）。 */
int ImportSambaUsers(const linas::AppArgs& args) {
    if(::geteuid() != 0) {
        std::fprintf(stderr, "--import-samba-users 需要 root（读取 Samba passdb）\n");
        return 1;
    }
    if(!linas::CConfig::Load(args.config)) {
        std::fprintf(stderr, "读取配置失败: %s\n", args.config.c_str());
        return 1;
    }
    const std::string bin = linas::CConfig::Get("Smb", "pdbeditBin", "pdbedit");
    const std::string role = linas::CConfig::Get("Smb", "systemUserRole", "user");

    std::map<std::string, std::string> hashes;
    std::string error;
    if(!linas::LoadSambaNtHashes(bin, hashes, error)) {
        std::fprintf(stderr, "读取 Samba passdb 失败: %s\n", error.c_str());
        return 1;
    }
    if(hashes.empty()) {
        std::fprintf(stderr, "Samba passdb 中没有可用账号（pdbedit=%s）\n", bin.c_str());
        return 1;
    }

    linas::DbConfig db = linas::CApplication::DatabaseConfig();
    // 配置里的相对路径以「Linas 根目录」为基准（systemd 的 WorkingDirectory）。
    // CLI 可能从任意目录启动，这里按配置文件位置推导根目录并转成绝对路径。
    {
        std::error_code ec;
        const std::filesystem::path cfgPath = std::filesystem::absolute(args.config, ec);
        std::filesystem::path base = cfgPath.parent_path();
        if(base.filename() == "conf")
            base = base.parent_path();
        if(db.backend == linas::DbBackend::Sqlite
           && !std::filesystem::path(db.file).is_absolute()) {
            db.file = (base / db.file).lexically_normal().string();
        }
    }
    if(db.backend == linas::DbBackend::Sqlite && !std::filesystem::exists(db.file)) {
        std::fprintf(stderr, "数据库不存在: %s\n"
                             "（相对路径以 Linas 根目录为基准；请检查 [Database] file）\n",
                     db.file.c_str());
        return 1;
    }
    struct stat dbStat {};
    const bool haveDbStat = ::stat(db.file.c_str(), &dbStat) == 0;
    size_t ok = 0;
    {
    linas::CAuthManager auth;
    if(!auth.Open(db)) {
        std::fprintf(stderr, "打开数据库失败: %s（backend=%s）\n", db.file.c_str(),
                     db.backend == linas::DbBackend::Sqlite ? "sqlite" : "mysql");
        return 1;
    }
    for(const auto& kv : hashes) {
        std::string itemError;
        if(auth.UpsertNtlmUser(kv.first, ToHex(kv.second), role, itemError)) {
            ++ok;
            std::printf("  [ok]   %s（NT 哈希已导入，角色=%s）\n", kv.first.c_str(), role.c_str());
        } else {
            std::printf("  [skip] %s: %s\n", kv.first.c_str(), itemError.c_str());
        }
    }
    }
    // root 写入 SQLite 可能新建 -wal/-shm；把它们交还给原数据库属主，避免
    // 之后以服务账号运行的 web/share 无法写 WAL。
    if(haveDbStat) {
        for(const char* suffix : {"", "-wal", "-shm"}) {
            const std::string path = db.file + suffix;
            if(::chown(path.c_str(), dbStat.st_uid, dbStat.st_gid) != 0 && errno != ENOENT)
                std::fprintf(stderr, "警告：chown %s 失败: %s\n", path.c_str(),
                             std::strerror(errno));
        }
    }
    std::printf("完成：导入 %zu/%zu 个系统账号（角色=%s）。\n", ok, hashes.size(), role.c_str());
    std::printf("提示：这些账号的 Web/FTP 口令登录不可用，仅 SMB NTLM 使用其系统口令；\n"
                "      需要 Web/FTP 登录时请在管理页为同名账号设置口令。\n");
    return ok > 0 ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    linas_win_init_console();
    linas::AppArgs args;
    if(!linas::ParseArgs(argc, argv, args) || args.help) {
        linas::PrintUsage(argv[0], "文件共享服务（FTP + WebDAV + SFTP + SMB）");
        std::printf("      --service <列表>      仅运行指定协议（ftp,sftp,smb,webdav,all；默认 %s）\n",
                LINAS_SHARE_DEFAULT_SERVICE);
    std::printf("      --import-samba-users  从 Samba passdb 导入系统账号 NT 哈希（需 root，一次性）\n");
        return args.help ? 0 : 2;
    }
    if(args.importSambaUsers)
        return ImportSambaUsers(args);

    linas::CApplication app(LINAS_SHARE_APP_NAME);
    if(!app.Init(args.config, args.logConfig))
        return 1;

    app.AddModulesFromConfig("auth,share");
    if(auto* share = dynamic_cast<linas::CShareManager*>(app.FindModule("share")))
        share->SetServiceMask(args.service);
    return app.Run();
}

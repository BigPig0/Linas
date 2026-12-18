#include "priv_server.h"

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits.h>
#include <sstream>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#if !defined(_WIN32)
#include <grp.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "application.h"
#include "log.h"
#include "version.h"
#include "priv_path.h"

#include "cJSON.h"
#include "uvnetplus.h"

namespace linas {

namespace fs = std::filesystem;

namespace {

constexpr size_t kMaxLine = 64 * 1024;
constexpr size_t kMaxToolOutput = 32 * 1024;

bool StartsWith(const std::string& text, const char* prefix) {
    return text.rfind(prefix, 0) == 0;
}

bool IsDigits(const std::string& text) {
    if(text.empty())
        return false;
    for(char c : text) {
        if(!std::isdigit(static_cast<unsigned char>(c)))
            return false;
    }
    return true;
}

/** 系统关键目录本身不允许被挂载覆盖。 */
bool IsProtectedMountPoint(const std::string& normalized) {
    static const char* kProtected[] = {
        "/", "/etc", "/usr", "/boot", "/proc", "/sys", "/dev", "/bin", "/sbin",
        "/lib", "/lib32", "/lib64", "/libx32", "/root", "/run",
    };
    for(const char* p : kProtected) {
        if(normalized == p)
            return true;
    }
    return false;
}

/** 解析可执行文件：优先固定系统目录，避免受服务进程 PATH 影响。 */
std::string ResolveBinary(const std::string& name) {
#if defined(_WIN32)
    return name;
#else
    if(name.find('/') != std::string::npos)
        return name;
    static const char* kDirs[] = {
        "/usr/sbin", "/sbin", "/usr/bin", "/bin", "/usr/local/sbin", "/usr/local/bin",
    };
    for(const char* dir : kDirs) {
        const std::string candidate = std::string(dir) + "/" + name;
        if(::access(candidate.c_str(), X_OK) == 0)
            return candidate;
    }
    return name;
#endif
}

/** 执行命令，合并 stdout/stderr，最多保留 kMaxToolOutput 字节。 */
bool RunCapture(const std::vector<std::string>& args, std::string& output, int& exitCode) {
    output.clear();
    exitCode = -1;
    if(args.empty())
        return false;

#if defined(_WIN32)
    std::string cmd;
    for(const auto& a : args) {
        if(!cmd.empty())
            cmd.push_back(' ');
        cmd.push_back('"');
        cmd += a;
        cmd.push_back('"');
    }
    FILE* pipe = ::_popen(cmd.c_str(), "r");
    if(pipe == nullptr)
        return false;
    char buf[4096];
    while(true) {
        const size_t n = std::fread(buf, 1, sizeof(buf), pipe);
        if(n > 0) {
            if(output.size() < kMaxToolOutput) {
                const size_t room = kMaxToolOutput - output.size();
                output.append(buf, std::min(n, room));
            }
            continue;
        }
        break;
    }
    exitCode = ::_pclose(pipe);
    return true;
#else
    const std::string bin = ResolveBinary(args[0]);
    std::vector<char*> argv;
    argv.reserve(args.size() + 1);
    for(const auto& a : args)
        argv.push_back(const_cast<char*>(a.c_str()));
    argv.push_back(nullptr);

    int pipefd[2];
    if(::pipe(pipefd) != 0)
        return false;

    const pid_t pid = ::fork();
    if(pid < 0) {
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        return false;
    }
    if(pid == 0) {
        ::close(pipefd[0]);
        ::dup2(pipefd[1], STDOUT_FILENO);
        ::dup2(pipefd[1], STDERR_FILENO);
        ::close(pipefd[1]);
        if(bin.find('/') != std::string::npos)
            ::execv(bin.c_str(), argv.data());
        else
            ::execvp(bin.c_str(), argv.data());
        _exit(127);
    }

    ::close(pipefd[1]);
    char buf[4096];
    while(true) {
        const ssize_t n = ::read(pipefd[0], buf, sizeof(buf));
        if(n > 0) {
            if(output.size() < kMaxToolOutput) {
                const size_t room = kMaxToolOutput - output.size();
                output.append(buf, std::min(static_cast<size_t>(n), room));
            }
            continue;
        }
        if(n == 0)
            break;
        if(errno == EINTR)
            continue;
        break;
    }
    ::close(pipefd[0]);

    int status = 0;
    while(::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if(WIFEXITED(status))
        exitCode = WEXITSTATUS(status);
    else if(WIFSIGNALED(status))
        exitCode = 128 + WTERMSIG(status);
    return true;
#endif
}

std::string ReplyOk(const std::string& id, cJSON* data) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "id", id.c_str());
    cJSON_AddBoolToObject(root, "ok", true);
    if(data != nullptr)
        cJSON_AddItemToObject(root, "data", data);
    char* text = cJSON_PrintUnformatted(root);
    std::string out = text != nullptr ? text : "{}";
    if(text != nullptr)
        cJSON_free(text);
    cJSON_Delete(root);
    return out;
}

std::string ReplyError(const std::string& id, const std::string& error) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "id", id.c_str());
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", error.c_str());
    char* text = cJSON_PrintUnformatted(root);
    std::string out = text != nullptr ? text : "{}";
    if(text != nullptr)
        cJSON_free(text);
    cJSON_Delete(root);
    return out;
}

std::string JsonString(const cJSON* root, const char* key) {
    const cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
    return cJSON_IsString(item) ? std::string(item->valuestring) : std::string();
}

/** mount(2) 的常用选项位（其余作为 data 传给文件系统）。 */
#if !defined(_WIN32)
unsigned long ParseMountFlags(const std::string& options, std::string& data) {
    unsigned long flags = 0;
    data.clear();
    std::stringstream ss(options);
    std::string token;
    while(std::getline(ss, token, ',')) {
        if(token.empty())
            continue;
        if(token == "ro")            flags |= MS_RDONLY;
        else if(token == "rw")       flags &= ~MS_RDONLY;
        else if(token == "nosuid")   flags |= MS_NOSUID;
        else if(token == "suid")     flags &= ~MS_NOSUID;
        else if(token == "nodev")    flags |= MS_NODEV;
        else if(token == "dev")      flags &= ~MS_NODEV;
        else if(token == "noexec")   flags |= MS_NOEXEC;
        else if(token == "exec")     flags &= ~MS_NOEXEC;
        else if(token == "sync")     flags |= MS_SYNCHRONOUS;
        else if(token == "async")    flags &= ~MS_SYNCHRONOUS;
        else if(token == "remount")  flags |= MS_REMOUNT;
        else if(token == "bind")     flags |= MS_BIND;
        else {
            if(!data.empty())
                data += ",";
            data += token;
        }
    }
    return flags;
}
#endif // !_WIN32

} // namespace

struct CPrivServer::Job {
    uv_work_t                              req{};
    CPrivServer*                           self = nullptr;
    std::shared_ptr<uvNetPlus::CUnixSocket> client;
    std::string                            line;
    std::string                            result;
};

CPrivServer::CPrivServer(CApplication& app) : m_app(&app) {}

CPrivServer::~CPrivServer() {
    if(m_current != nullptr) {
        m_current->self = nullptr;
        uv_cancel(reinterpret_cast<uv_req_t*>(&m_current->req));
        m_current = nullptr;
    }
}

bool CPrivServer::Start(const Options& options, std::string& error) {
    error.clear();
    m_options = options;
    m_options.socketPath = NormalizePrivSocketPath(options.socketPath);
    m_stopped = false;

    if(::geteuid() != 0 && !m_options.allowNonRoot) {
        error = "linas-privd 必须以 root 运行（测试可用 --allow-nonroot）";
        return false;
    }
    if(m_options.socketPath.empty()) {
        error = "socket 路径不能为空";
        return false;
    }

#if !defined(_WIN32)
    if(!m_options.socketGroup.empty()) {
        struct group* gr = ::getgrnam(m_options.socketGroup.c_str());
        if(gr == nullptr) {
            error = "未知的用户组: " + m_options.socketGroup;
            return false;
        }
        m_socketGid = static_cast<int>(gr->gr_gid);
        if(std::find(m_options.allowGids.begin(), m_options.allowGids.end(), m_socketGid)
           == m_options.allowGids.end())
            m_options.allowGids.push_back(m_socketGid);
    }
#endif

    const fs::path sockPath(m_options.socketPath);
    if(sockPath.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(sockPath.parent_path(), ec);
        if(ec) {
            error = "创建套接字目录失败: " + ec.message();
            return false;
        }
    }

    m_server = m_app->Net()->CreateUnixServer();
    if(!m_server) {
        error = "创建 unix 服务端失败";
        return false;
    }
    m_server->OnListen = [this](uvNetPlus::CUnixServer& server, std::string_view err) {
        if(!err.empty()) {
            LINAS_ERROR("linas-privd 监听失败 %s: %s", m_options.socketPath.c_str(),
                        std::string(err).c_str());
            return;
        }
#if !defined(_WIN32)
        if(m_socketGid >= 0)
            ::chown(m_options.socketPath.c_str(), 0, static_cast<gid_t>(m_socketGid));
#endif
        LINAS_INFO("linas-privd 已监听 %s（mode=%o，uid=%d）", m_options.socketPath.c_str(),
                   static_cast<unsigned>(m_options.socketMode), static_cast<int>(::geteuid()));
        (void)server;
    };
    m_server->OnConnection = [this](uvNetPlus::CUnixServer&,
                                    std::shared_ptr<uvNetPlus::CUnixSocket> client) {
        HandleConnection(std::move(client));
    };

    if(!m_server->Listen(m_options.socketPath, m_options.socketMode)) {
        error = "无法监听 " + m_options.socketPath;
        m_server.reset();
        return false;
    }
    return true;
}

void CPrivServer::Stop() {
    m_stopped = true;
    if(m_server) {
        m_server->OnConnection = nullptr;
        m_server->OnListen = nullptr;
        m_server->Close();
        m_server.reset();
    }
    for(Job* job : m_queue)
        delete job;
    m_queue.clear();
    m_buffers.clear();
}

bool CPrivServer::Listening() const {
    return m_server && m_server->Listening();
}

void CPrivServer::HandleConnection(std::shared_ptr<uvNetPlus::CUnixSocket> client) {
    if(!client)
        return;
    if(!PeerAllowed(client->PeerUid(), client->PeerGid(), m_options, m_socketGid)) {
        LINAS_WARN("linas-privd 拒绝未授权连接：uid=%d gid=%d", client->PeerUid(),
                   client->PeerGid());
        client->Close();
        return;
    }

    auto buffer = std::make_shared<std::string>();
    m_buffers[client.get()] = buffer;

    // 用 weak_ptr 捕获连接：回调保存在连接自身里，强引用会形成环导致连接永不释放
    std::weak_ptr<uvNetPlus::CUnixSocket> weakClient = client;
    client->OnRecv = [this, weakClient, buffer](uvNetPlus::CUnixSocket&,
                                                std::string_view data) {
        auto alive = weakClient.lock();
        if(!alive)
            return;
        buffer->append(data.data(), data.size());
        size_t pos = 0;
        while(true) {
            const size_t nl = buffer->find('\n', pos);
            if(nl == std::string::npos)
                break;
            std::string line = buffer->substr(pos, nl - pos);
            pos = nl + 1;
            if(!line.empty())
                Enqueue(alive, line);
        }
        if(pos > 0)
            buffer->erase(0, pos);
        if(buffer->size() > kMaxLine) {
            LINAS_WARN("linas-privd 请求超长（%zu 字节），断开连接", buffer->size());
            buffer->clear();
            alive->Close();
        }
    };
    client->OnClose = [this, key = client.get()](uvNetPlus::CUnixSocket&) {
        m_buffers.erase(key);
    };
}

void CPrivServer::Enqueue(std::shared_ptr<uvNetPlus::CUnixSocket> client,
                          const std::string& line) {
    auto* job = new Job();
    job->req.data = job;
    job->self = this;
    job->client = std::move(client);
    job->line = line;

    if(m_current != nullptr) {
        m_queue.push_back(job);
        return;
    }
    m_current = job;
    uv_queue_work(m_app->Loop(), &job->req, OnWork, AfterWork);
}

void CPrivServer::StartNext() {
    if(m_stopped || m_current != nullptr || m_queue.empty())
        return;
    Job* job = m_queue.front();
    m_queue.pop_front();
    m_current = job;
    uv_queue_work(m_app->Loop(), &job->req, OnWork, AfterWork);
}

void CPrivServer::OnWork(uv_work_t* req) {
    auto* job = static_cast<Job*>(req->data);
    if(job == nullptr || job->self == nullptr)
        return;
    job->result = Execute(job->line, job->self->m_options);
}

void CPrivServer::AfterWork(uv_work_t* req, int status) {
    auto* job = static_cast<Job*>(req->data);
    if(job == nullptr)
        return;
    CPrivServer* self = job->self;
    if(self != nullptr) {
        self->m_current = nullptr;
        if(status == 0 && job->client)
            job->client->Send(job->result + "\n");
        self->StartNext();
    }
    delete job;
}

/*==================== 校验 ====================*/

bool CPrivServer::ValidateDevice(const std::string& device, std::string& error) {
    error.clear();
#if defined(_WIN32)
    (void)device;
    error = "Windows 不支持块设备操作（mount/mkfs/mdadm/smart/led）";
    return false;
#else
    if(!StartsWith(device, "/dev/")) {
        error = "设备路径必须以 /dev/ 开头";
        return false;
    }
    if(device.find("..") != std::string::npos) {
        error = "设备路径不允许包含 ..";
        return false;
    }
    const std::string name = device.substr(5);
    if(name.empty() || name.find('/') != std::string::npos) {
        error = "设备路径必须是 /dev/<设备名>";
        return false;
    }
    for(char c : name) {
        if(!(std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.')) {
            error = "设备名包含非法字符";
            return false;
        }
    }

    // /sys/block 白名单：整盘名，或整盘名 + 分区后缀（sda1 / nvme0n1p1 / mmcblk0p1）
    bool inSysBlock = false;
    std::error_code ec;
    const fs::path sysBlock("/sys/block");
    if(fs::is_directory(sysBlock, ec)) {
        for(const auto& entry : fs::directory_iterator(sysBlock, ec)) {
            const std::string base = entry.path().filename().string();
            if(name == base) {
                inSysBlock = true;
                break;
            }
            if(name.size() > base.size() && name.compare(0, base.size(), base) == 0) {
                std::string suffix = name.substr(base.size());
                if(!suffix.empty() && suffix[0] == 'p')
                    suffix.erase(0, 1);
                if(IsDigits(suffix)) {
                    inSysBlock = true;
                    break;
                }
            }
        }
    }
    if(!inSysBlock) {
        error = "设备不在 /sys/block 白名单中";
        return false;
    }

    struct stat st {};
    if(::stat(device.c_str(), &st) != 0) {
        error = "设备不存在: " + std::string(std::strerror(errno));
        return false;
    }
    if(!S_ISBLK(st.st_mode)) {
        error = "路径不是块设备";
        return false;
    }
    char resolved[PATH_MAX] = {0};
    if(::realpath(device.c_str(), resolved) != nullptr && !StartsWith(resolved, "/dev/")) {
        error = "设备真实路径不在 /dev 下";
        return false;
    }
    return true;
#endif
}

bool CPrivServer::ValidateMountPoint(const std::string& path, std::string& error) {
    error.clear();
#if defined(_WIN32)
    if(path.empty()) {
        error = "挂载点不能为空";
        return false;
    }
    const fs::path p(path);
    if(!p.is_absolute()) {
        error = "挂载点必须是绝对路径（如 D:\\\\data）";
        return false;
    }
    std::error_code ec;
    if(!fs::exists(p, ec)) {
        fs::create_directories(p, ec);
        if(ec) {
            error = "创建挂载点失败: " + ec.message();
            return false;
        }
    }
    if(!fs::is_directory(p, ec)) {
        error = "挂载点不是目录";
        return false;
    }
    return true;
#else
    if(path.empty() || path[0] != '/') {
        error = "挂载点必须是绝对路径";
        return false;
    }
    for(char c : path) {
        if(static_cast<unsigned char>(c) < 0x20) {
            error = "挂载点包含控制字符";
            return false;
        }
    }
    const fs::path p = fs::path(path).lexically_normal();
    const std::string normalized = p.string();
    if(normalized.find("..") != std::string::npos) {
        error = "挂载点不允许包含 ..";
        return false;
    }
    if(IsProtectedMountPoint(normalized)) {
        error = "不允许挂载到系统关键目录: " + normalized;
        return false;
    }
    if(!fs::exists(p)) {
        std::error_code ec;
        fs::create_directories(p, ec);
        if(ec) {
            error = "创建挂载点失败: " + ec.message();
            return false;
        }
    }
    if(!fs::is_directory(p)) {
        error = "挂载点不是目录";
        return false;
    }
    char resolved[PATH_MAX] = {0};
    if(::realpath(normalized.c_str(), resolved) != nullptr) {
        const std::string real(resolved);
        if(IsProtectedMountPoint(real)) {
            error = "挂载点真实路径是系统关键目录: " + real;
            return false;
        }
    }
    return true;
#endif
}

bool CPrivServer::ValidateFsType(const std::string& fstype, bool allowEmpty) {
    if(fstype.empty())
        return allowEmpty;
    for(char c : fstype) {
        if(!(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-'))
            return false;
    }
    return true;
}

bool CPrivServer::ValidateMountOptions(const std::string& options) {
    for(char c : options) {
        if(!(std::isalnum(static_cast<unsigned char>(c)) || c == '=' || c == ',' || c == '.'
             || c == '_' || c == ':' || c == '-'))
            return false;
    }
    return true;
}

bool CPrivServer::PeerAllowed(int uid, int gid, const Options& options, int socketGid) {
    if(uid == 0)
        return true;
    if(uid < 0)
        return false;
    if(std::find(options.allowUids.begin(), options.allowUids.end(), uid)
       != options.allowUids.end())
        return true;
    if(std::find(options.allowGids.begin(), options.allowGids.end(), gid)
       != options.allowGids.end())
        return true;
    if(socketGid >= 0 && gid == socketGid)
        return true;
    return false;
}

/*==================== 执行 ====================*/

std::string CPrivServer::Execute(const std::string& line, const Options& options) {
    cJSON* root = cJSON_Parse(line.c_str());
    if(root == nullptr)
        return ReplyError("", "非法 JSON 请求");

    cJSON* idJson = cJSON_GetObjectItemCaseSensitive(root, "id");
    std::string id;
    if(cJSON_IsString(idJson))
        id = idJson->valuestring;
    else if(cJSON_IsNumber(idJson))
        id = std::to_string(static_cast<long long>(idJson->valuedouble));

    const std::string op = JsonString(root, "op");
    if(op.empty()) {
        cJSON_Delete(root);
        return ReplyError(id, "缺少 op");
    }

    auto finish = [&](bool ok, cJSON* data, const std::string& error) {
        cJSON_Delete(root);
        return ok ? ReplyOk(id, data) : ReplyError(id, error);
    };

    if(op == "ping") {
        cJSON* data = cJSON_CreateObject();
        cJSON_AddStringToObject(data, "version", Version());
        cJSON_AddNumberToObject(data, "uid", static_cast<double>(::geteuid()));
        return finish(true, data, "");
    }

    if(op == "mount") {
#if defined(_WIN32)
        return finish(false, nullptr, "Windows 不支持 mount 命令（请用系统盘符/网络驱动器）");
#else
        const std::string device = JsonString(root, "device");
        const std::string target = JsonString(root, "target");
        const std::string fstype = JsonString(root, "fstype");
        const std::string optionsText = JsonString(root, "options");
        std::string error;
        if(!ValidateDevice(device, error) || !ValidateMountPoint(target, error)
           || !ValidateFsType(fstype, true) || !ValidateMountOptions(optionsText)) {
            if(error.empty())
                error = "非法的文件系统类型或挂载选项";
            return finish(false, nullptr, error);
        }
        std::string dataText;
        const unsigned long flags = ParseMountFlags(optionsText, dataText);
        const int rc = ::mount(device.c_str(), target.c_str(),
                               fstype.empty() ? nullptr : fstype.c_str(), flags,
                               dataText.empty() ? nullptr : dataText.c_str());
        if(rc != 0)
            return finish(false, nullptr, "mount: " + std::string(std::strerror(errno)));
        cJSON* data = cJSON_CreateObject();
        cJSON_AddStringToObject(data, "device", device.c_str());
        cJSON_AddStringToObject(data, "target", target.c_str());
        return finish(true, data, "");
#endif
    }

    if(op == "umount") {
#if defined(_WIN32)
        return finish(false, nullptr, "Windows 不支持 umount 命令");
#else
        const std::string target = JsonString(root, "target");
        std::string error;
        if(!ValidateMountPoint(target, error))
            return finish(false, nullptr, error);
        if(::umount2(target.c_str(), 0) != 0)
            return finish(false, nullptr, "umount: " + std::string(std::strerror(errno)));
        cJSON* data = cJSON_CreateObject();
        cJSON_AddStringToObject(data, "target", target.c_str());
        return finish(true, data, "");
#endif
    }

    if(op == "mkfs") {
        const std::string device = JsonString(root, "device");
        const std::string fstype = JsonString(root, "fstype");
        const std::string confirm = JsonString(root, "confirm");
        static const char* kFs[] = {"ext4", "xfs", "btrfs", "vfat", "exfat", "ntfs"};
        std::string error;
        if(!ValidateDevice(device, error))
            return finish(false, nullptr, error);
        if(std::find_if(std::begin(kFs), std::end(kFs), [&](const char* f) {
               return fstype == f;
           }) == std::end(kFs))
            return finish(false, nullptr, "不支持的 fstype（ext4/xfs/btrfs/vfat/exfat/ntfs）");
        if(confirm != device)
            return finish(false, nullptr, "确认令牌不匹配（confirm 必须等于 device）");

        std::vector<std::string> args{"mkfs." + fstype};
        if(fstype == "ext4" || fstype == "ntfs")
            args.push_back("-F");
        args.push_back(device);
        std::string output;
        int exitCode = -1;
        if(!RunCapture(args, output, exitCode))
            return finish(false, nullptr, "无法执行 mkfs." + fstype);
        cJSON* data = cJSON_CreateObject();
        cJSON_AddNumberToObject(data, "exitCode", exitCode);
        cJSON_AddStringToObject(data, "output", output.c_str());
        if(exitCode != 0)
            return finish(false, nullptr, "mkfs 失败（" + std::to_string(exitCode) + "）：" + output);
        return finish(true, data, "");
    }

    if(op == "mdadm") {
        const std::string action = JsonString(root, "action");
        const std::string device = JsonString(root, "device");
        const std::string uuid = JsonString(root, "uuid");
        const std::string level = JsonString(root, "level");
        std::string error;
        std::vector<std::string> args{options.mdadmBin};
        if(action == "assemble") {
            if(device.empty() && uuid.empty())
                return finish(false, nullptr, "assemble 需要 device 或 uuid");
            args.push_back("--assemble");
            if(!device.empty()) {
                if(!ValidateDevice(device, error))
                    return finish(false, nullptr, error);
                args.push_back(device);
            } else {
                if(uuid.find_first_not_of("0123456789abcdefABCDEF:-") != std::string::npos)
                    return finish(false, nullptr, "uuid 含非法字符");
                args.push_back("--uuid");
                args.push_back(uuid);
            }
            if(!level.empty()) {
                if(!ValidateFsType(level, false))
                    return finish(false, nullptr, "level 含非法字符");
                args.push_back("--level=" + level);
            }
            const cJSON* devices = cJSON_GetObjectItemCaseSensitive(root, "devices");
            if(cJSON_IsArray(devices)) {
                const cJSON* item = nullptr;
                cJSON_ArrayForEach(item, devices) {
                    if(!cJSON_IsString(item))
                        continue;
                    const std::string dev = item->valuestring;
                    if(!ValidateDevice(dev, error))
                        return finish(false, nullptr, error);
                    args.push_back(dev);
                }
            }
        } else if(action == "stop") {
            if(device.empty())
                return finish(false, nullptr, "stop 需要 device");
            if(!ValidateDevice(device, error))
                return finish(false, nullptr, error);
            args.push_back("--stop");
            args.push_back(device);
        } else {
            return finish(false, nullptr, "action 必须是 assemble 或 stop");
        }

        std::string output;
        int exitCode = -1;
        if(!RunCapture(args, output, exitCode))
            return finish(false, nullptr, "无法执行 mdadm");
        cJSON* data = cJSON_CreateObject();
        cJSON_AddNumberToObject(data, "exitCode", exitCode);
        cJSON_AddStringToObject(data, "output", output.c_str());
        if(exitCode != 0)
            return finish(false, nullptr, "mdadm 失败（" + std::to_string(exitCode) + "）：" + output);
        return finish(true, data, "");
    }

    if(op == "service") {
        // 只允许固定的 Linas 单协议共享服务；unit 名绝不来自请求。
        const std::string service = JsonString(root, "service");
        const std::string action = JsonString(root, "action");
        if(service != "ftp" && service != "sftp" && service != "smb")
            return finish(false, nullptr, "service 需为 ftp/sftp/smb");
        const std::string unit = "linas-share@" + service + ".service";
        std::vector<std::string> args{options.systemctlBin, "--quiet"};
        if(action == "enable")
            args.insert(args.end(), {"enable", "--now", unit});
        else if(action == "disable")
            args.insert(args.end(), {"disable", "--now", unit});
        else if(action == "start")
            args.insert(args.end(), {"start", unit});
        else if(action == "stop")
            args.insert(args.end(), {"stop", unit});
        else if(action == "restart")
            args.insert(args.end(), {"try-restart", unit});
        else if(action == "status")
            args.insert(args.end(), {"is-active", unit});
        else if(action == "enabled")
            args.insert(args.end(), {"is-enabled", unit});
        else
            return finish(false, nullptr,
                          "action 需为 enable/disable/start/stop/restart/status/enabled");

        std::string output;
        int exitCode = -1;
        if(!RunCapture(args, output, exitCode))
            return finish(false, nullptr, "无法执行 systemctl");
        cJSON* data = cJSON_CreateObject();
        cJSON_AddStringToObject(data, "service", service.c_str());
        cJSON_AddStringToObject(data, "unit", unit.c_str());
        cJSON_AddStringToObject(data, "action", action.c_str());
        cJSON_AddNumberToObject(data, "exitCode", exitCode);
        cJSON_AddStringToObject(data, "output", output.c_str());
        // systemctl 的 is-active/is-enabled 用退出码表达状态；其他命令 0 = 成功。
        return finish(exitCode == 0, data,
                      exitCode == 0 ? "" : ("systemctl " + action + " 失败：" + output));
    }

    if(op == "smart") {
        const std::string device = JsonString(root, "device");
        std::string error;
        if(!ValidateDevice(device, error))
            return finish(false, nullptr, error);
        std::string output;
        int exitCode = -1;
        if(!RunCapture({options.smartctlBin, "-n", "standby", "-H", "-A", device}, output, exitCode))
            return finish(false, nullptr, "无法执行 smartctl");
        cJSON* data = cJSON_CreateObject();
        cJSON_AddStringToObject(data, "device", device.c_str());
        cJSON_AddNumberToObject(data, "exitCode", exitCode);
        cJSON_AddStringToObject(data, "output", output.c_str());
        return finish(true, data, "");
    }

    if(op == "sleep") {
        const std::string device = JsonString(root, "device");
        std::string error;
        if(!ValidateDevice(device, error))
            return finish(false, nullptr, error);
        std::string output;
        int exitCode = -1;
        if(!RunCapture({options.hdparmBin, "-y", device}, output, exitCode))
            return finish(false, nullptr, "无法执行 hdparm");
        if(exitCode != 0)
            return finish(false, nullptr, "hdparm 失败（" + std::to_string(exitCode) + "）：" + output);
        cJSON* data = cJSON_CreateObject();
        cJSON_AddStringToObject(data, "device", device.c_str());
        return finish(true, data, "");
    }

    if(op == "led") {
        const std::string device = JsonString(root, "device");
        const cJSON* onJson = cJSON_GetObjectItemCaseSensitive(root, "on");
        std::string error;
        if(!ValidateDevice(device, error))
            return finish(false, nullptr, error);
        const std::string name = fs::path(device).filename().string();
        const fs::path base = fs::path("/sys/class/block") / name / "device";
        std::vector<fs::path> candidates;
        std::error_code ec;
        if(fs::is_directory(base, ec)) {
            for(const auto& entry : fs::directory_iterator(base, ec)) {
                const std::string fname = entry.path().filename().string();
                if(fname.rfind("enclosure_device", 0) == 0) {
                    const fs::path locate = entry.path() / "locate";
                    if(fs::exists(locate, ec))
                        candidates.push_back(locate);
                }
            }
        }
        if(candidates.empty())
            return finish(false, nullptr, "该设备不支持定位灯（未找到 sysfs locate）");
        const std::string value = cJSON_IsTrue(onJson) ? "1\n" : "0\n";
        for(const auto& path : candidates) {
            std::ofstream out(path);
            if(!out.is_open())
                return finish(false, nullptr, "写入 " + path.string() + " 失败");
            out << value;
        }
        cJSON* data = cJSON_CreateObject();
        cJSON_AddStringToObject(data, "device", device.c_str());
        cJSON_AddBoolToObject(data, "on", cJSON_IsTrue(onJson));
        return finish(true, data, "");
    }

    cJSON_Delete(root);
    return ReplyError(id, "未知操作: " + op);
}

} // namespace linas

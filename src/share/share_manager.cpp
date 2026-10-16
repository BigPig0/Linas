#include "share_manager.h"
#include "module_registry.h"

#include <filesystem>
#include <fstream>
#include <sstream>

#include "application.h"
#include "base64.h"
#include "config.h"
#include "log.h"
#include "share_path.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

std::vector<std::string> SplitList(const std::string& value) {
    std::vector<std::string> items;
    std::stringstream ss(value);
    std::string item;
    while(std::getline(ss, item, ',')) {
        while(!item.empty() && (item.front() == ' ' || item.front() == '\t'))
            item.erase(item.begin());
        while(!item.empty() && (item.back() == ' ' || item.back() == '\t'))
            item.pop_back();
        if(!item.empty())
            items.push_back(item);
    }
    return items;
}

std::string FirstSegment(const std::string& vpath, std::string& rest) {
    std::string body = vpath.size() > 1 ? vpath.substr(1) : "";
    size_t slash = body.find('/');
    if(slash == std::string::npos) {
        rest.clear();
        return body;
    }
    rest = body.substr(slash + 1);
    return body.substr(0, slash);
}

std::string DirLine(const std::string& name) {
    return "drwxr-xr-x 1 owner group 0 Jan 1 00:00 " + name + "\r\n";
}

std::string FileLine(const fs::directory_entry& entry) {
    std::error_code ec;
    bool isDir = entry.is_directory(ec);
    uintmax_t size = isDir ? 0 : entry.file_size(ec);
    std::string line = isDir ? "drwxr-xr-x 1 owner group " : "-rw-r--r-- 1 owner group ";
    line += std::to_string(size) + " Jan 1 00:00 " + entry.path().filename().string() + "\r\n";
    return line;
}

std::string GetHeader(const uvNetPlus::Http::CHttpMsg& msg, const std::string& name) {
    std::string lower;
    for(char c : name)
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    for(const auto& kv : msg.headers) {
        std::string key = kv.first;
        for(char& c : key)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if(key == lower)
            return kv.second;
    }
    return "";
}

} // namespace

struct FtpSession {
    User        user;
    bool        loggedIn = false;
    std::string pendingUser;
    std::string cwd = "/";
    std::string renameFrom;
};

// ============================ 生命周期 ============================

void CShareManager::LoadShares() {
    m_shares.clear();

    std::string list = CConfig::Get("Share", "shares", "");
    for(const auto& name : SplitList(list)) {
        ShareDef share;
        share.name = name;
        share.path = CConfig::Get("Share." + name, "path", "");
        if(share.path.empty())
            continue;
        share.writable = CConfig::GetBool("Share." + name, "writable", true);
        share.roles = SplitList(CConfig::Get("Share." + name, "roles", ""));
        m_shares.push_back(std::move(share));
    }

    if(m_shares.empty()) {
        // 兼容旧配置：单个共享根
        ShareDef share;
        share.name = "root";
        share.path = CConfig::Get("Share", "root", "./share");
        share.writable = CConfig::GetBool("Share", "writable", true);
        share.roles = SplitList(CConfig::Get("Share", "roles", ""));
        m_shares.push_back(std::move(share));
    }
}

bool CShareManager::Init(CApplication& app) {
    m_app = &app;
    m_auth = dynamic_cast<CAuthManager*>(app.FindModule("auth"));

    m_enable = CConfig::GetBool("Share", "enable", true);
    m_requireAuth = CConfig::GetBool("Share", "requireAuth", true);
    m_fallbackUser = CConfig::Get("Share", "user", "nas");
    m_fallbackPassword = CConfig::Get("Share", "password", "nas");
    m_ftpPort = CConfig::GetInt("Share", "ftpPort", 2121);
    m_davPort = CConfig::GetInt("Share", "webdavPort", 8081);
    m_tls = CConfig::GetBool("Share", "tls", false);
    m_tlsCert = CConfig::Get("Share", "tlsCert", "");
    m_tlsKey = CConfig::Get("Share", "tlsKey", "");
    m_tlsCa = CConfig::Get("Share", "tlsCa", "");

    LoadShares();

    std::error_code ec;
    for(const auto& share : m_shares)
        fs::create_directories(share.path, ec);

    LINAS_INFO("共享模块就绪：%zu 个共享，认证=%s",
               m_shares.size(), m_auth != nullptr ? "auth 模块" : "配置回退");
    return true;
}

void CShareManager::Start() {
    StartFtp();
    StartWebDav();
}

void CShareManager::Stop() {
    if(m_server) {
        m_server->Close();
        m_server.reset();
    }
    if(m_davServer) {
        m_davServer->Close();
        m_davServer.reset();
    }
    m_davShare.reset();
}

// ============================ 认证/授权 ============================

bool CShareManager::Authenticate(const std::string& name, const std::string& password, User& out) const {
    if(m_auth != nullptr) {
        if(m_auth->Verify(name, password) && m_auth->GetUser(name, out))
            return true;
        return false;
    }

    if(name == m_fallbackUser && password == m_fallbackPassword) {
        out.name = name;
        out.role = "admin";
        return true;
    }
    return false;
}

bool CShareManager::CanAccess(const User& user, const ShareDef& share) const {
    if(user.role == "admin")
        return true;
    if(share.roles.empty())
        return true;
    for(const auto& role : share.roles) {
        if(role == user.role)
            return true;
    }
    return false;
}

bool CShareManager::CanWrite(const User& user, const ShareDef& share) const {
    return share.writable && CanAccess(user, share);
}

const ShareDef* CShareManager::FindShare(const std::string& name) const {
    for(const auto& share : m_shares) {
        if(share.name == name)
            return &share;
    }
    return nullptr;
}

std::vector<const ShareDef*> CShareManager::SharesFor(const User& user) const {
    std::vector<const ShareDef*> shares;
    for(const auto& share : m_shares) {
        if(CanAccess(user, share))
            shares.push_back(&share);
    }
    return shares;
}

bool CShareManager::Resolve(const User& user, const std::string& vpath,
                            const ShareDef*& share, std::string& rest) const {
    std::string normalized = NormalizeVPath("/", vpath);
    if(normalized == "/") {
        share = nullptr;
        rest.clear();
        return true;
    }

    std::string name = FirstSegment(normalized, rest);
    const ShareDef* found = FindShare(name);
    if(found == nullptr || !CanAccess(user, *found))
        return false;

    share = found;
    return true;
}

// ============================ FTP ============================

void CShareManager::StartFtp() {
    if(!m_enable) {
        LINAS_INFO("FTP 共享未启用");
        return;
    }

    m_server = m_app->Net()->CreateFtpServer();
    m_server->OnRequest = [this](uvNetPlus::Ftp::CFtpServer& server,
                                 uvNetPlus::Ftp::CFtpMsg& msg,
                                 uvNetPlus::Ftp::CFtpResponse& response) {
        HandleFtp(server, msg, response);
    };
    m_server->OnListen = [](uvNetPlus::Ftp::CFtpServer&, std::string_view err) {
        if(err.empty())
            LINAS_INFO("FTP 服务已启动");
        else
            LINAS_ERROR("FTP 监听失败: %.*s", static_cast<int>(err.size()), err.data());
    };

#ifdef USE_TLS
    if(m_tls && !m_tlsCert.empty() && !m_tlsKey.empty()) {
        m_server->SetCrtFile(m_tlsCert);
        m_server->SetKeyFile(m_tlsKey);
        if(!m_tlsCa.empty())
            m_server->SetCAFile(m_tlsCa);
        m_server->EnableFtps();   // 显式 FTPS：AUTH TLS 后加密，数据通道随 PROT P
        LINAS_INFO("FTP 已启用显式 FTPS");
    }
#endif

    if(m_server->Listen("0.0.0.0", static_cast<uint32_t>(m_ftpPort)))
        LINAS_INFO("FTP 监听端口: %d", m_ftpPort);
}

void CShareManager::HandleFtp(uvNetPlus::Ftp::CFtpServer& server,
                              uvNetPlus::Ftp::CFtpMsg& msg,
                              uvNetPlus::Ftp::CFtpResponse& response) {
    (void)server;
    using Cmd = uvNetPlus::Ftp::FTP_CMD;

    if(!response.userData.has_value())
        response.userData = std::make_shared<FtpSession>();
    FtpSession& session = *std::any_cast<std::shared_ptr<FtpSession>>(response.userData);

    // 解析当前路径 -> 文件系统路径
    auto fsPathOf = [&](const std::string& vpath, const ShareDef*& share, std::string& rest) -> fs::path {
        if(!Resolve(session.user, vpath, share, rest))
            return {};
        if(share == nullptr)
            return {};
        return ToFsPath(share->path, rest.empty() ? "/" : ("/" + rest));
    };

    switch(msg.cmd) {
        case Cmd::USER:
            session.pendingUser = msg.cmdParam;
            response.Accept();
            break;

        case Cmd::PASS: {
            if(!m_requireAuth) {
                session.user.name = session.pendingUser.empty() ? "guest" : session.pendingUser;
                session.user.role = "admin";
                session.loggedIn = true;
                response.Accept(session.user.name);
            } else if(Authenticate(session.pendingUser, msg.cmdParam, session.user)) {
                session.loggedIn = true;
                response.Accept();
            } else {
                response.Reject("认证失败");
            }
            break;
        }

        case Cmd::PWD:
            response.Accept(session.cwd);
            break;

        case Cmd::CWD:
        case Cmd::CDUP: {
            std::string target = msg.cmd == Cmd::CDUP
                ? NormalizeVPath(session.cwd, "..")
                : NormalizeVPath(session.cwd, msg.cmdParam);

            const ShareDef* share = nullptr;
            std::string rest;
            if(!Resolve(session.user, target, share, rest)) {
                response.Reject("目录不存在");
                break;
            }
            if(share == nullptr) {
                session.cwd = "/";
                response.Accept("/");
                break;
            }
            std::error_code ec;
            if(fs::is_directory(ToFsPath(share->path, rest.empty() ? "/" : ("/" + rest)), ec)) {
                session.cwd = target;
                response.Accept(target);
            } else {
                response.Reject("目录不存在");
            }
            break;
        }

        case Cmd::LIST:
        case Cmd::NLST: {
            std::string target = msg.cmdParam.empty()
                ? session.cwd
                : NormalizeVPath(session.cwd, msg.cmdParam);
            const ShareDef* share = nullptr;
            std::string rest;
            if(!Resolve(session.user, target, share, rest)) {
                response.Reject("目录不存在");
                break;
            }

            std::string listing;
            if(share == nullptr) {
                for(const ShareDef* s : SharesFor(session.user))
                    listing += DirLine(s->name);
            } else {
                fs::path dir = ToFsPath(share->path, rest.empty() ? "/" : ("/" + rest));
                std::error_code ec;
                if(!fs::is_directory(dir, ec)) {
                    response.Reject("目录不存在");
                    break;
                }
                for(const auto& entry : fs::directory_iterator(dir, ec))
                    listing += FileLine(entry);
            }
            response.WriteData(listing);
            response.EndData();
            break;
        }

        case Cmd::SIZE: {
            const ShareDef* share = nullptr;
            std::string rest;
            fs::path file = fsPathOf(NormalizeVPath(session.cwd, msg.cmdParam), share, rest);
            std::error_code ec;
            if(!file.empty() && fs::is_regular_file(file, ec))
                response.Accept(std::to_string(fs::file_size(file, ec)));
            else
                response.Reject("文件不存在");
            break;
        }

        case Cmd::RETR: {
            const ShareDef* share = nullptr;
            std::string rest;
            fs::path file = fsPathOf(NormalizeVPath(session.cwd, msg.cmdParam), share, rest);
            std::ifstream in(file, std::ios::binary);
            if(file.empty() || !in) {
                response.Reject("无法打开文件");
                break;
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();
            response.WriteData(buffer.str());
            response.EndData();
            break;
        }

        case Cmd::STOR:
        case Cmd::APPE: {
            const ShareDef* share = nullptr;
            std::string rest;
            fs::path file = fsPathOf(NormalizeVPath(session.cwd, msg.cmdParam), share, rest);
            if(file.empty() || share == nullptr || !CanWrite(session.user, *share)) {
                response.Reject("无写入权限");
                break;
            }
            auto mode = msg.cmd == Cmd::APPE ? (std::ios::binary | std::ios::app)
                                             : (std::ios::binary | std::ios::trunc);
            auto out = std::make_shared<std::ofstream>(file, mode);
            if(!*out) {
                response.Reject("无法写入文件");
                break;
            }
            response.OnReceiveData = [out](const char* data, uint32_t len) { out->write(data, len); };
            response.OnReceiveComplete = [out]() { out->close(); };
            response.Accept();
            break;
        }

        case Cmd::DELE: {
            const ShareDef* share = nullptr;
            std::string rest;
            fs::path file = fsPathOf(NormalizeVPath(session.cwd, msg.cmdParam), share, rest);
            std::error_code ec;
            if(!file.empty() && share != nullptr && CanWrite(session.user, *share) && fs::remove(file, ec) && !ec)
                response.Accept();
            else
                response.Reject("删除失败");
            break;
        }

        case Cmd::MKD: {
            const ShareDef* share = nullptr;
            std::string rest;
            fs::path dir = fsPathOf(NormalizeVPath(session.cwd, msg.cmdParam), share, rest);
            std::error_code ec;
            if(!dir.empty() && share != nullptr && CanWrite(session.user, *share)
               && fs::create_directory(dir, ec))
                response.Accept(NormalizeVPath(session.cwd, msg.cmdParam));
            else
                response.Reject("创建目录失败");
            break;
        }

        case Cmd::RMD: {
            const ShareDef* share = nullptr;
            std::string rest;
            fs::path dir = fsPathOf(NormalizeVPath(session.cwd, msg.cmdParam), share, rest);
            std::error_code ec;
            if(!dir.empty() && share != nullptr && CanWrite(session.user, *share)
               && fs::remove(dir, ec) && !ec)
                response.Accept();
            else
                response.Reject("删除目录失败");
            break;
        }

        case Cmd::RNFR:
            session.renameFrom = NormalizeVPath(session.cwd, msg.cmdParam);
            response.Accept();
            break;

        case Cmd::RNTO: {
            const ShareDef* fromShare = nullptr;
            const ShareDef* toShare = nullptr;
            std::string fromRest, toRest;
            fs::path from = fsPathOf(session.renameFrom, fromShare, fromRest);
            fs::path to = fsPathOf(NormalizeVPath(session.cwd, msg.cmdParam), toShare, toRest);
            std::error_code ec;
            if(!from.empty() && !to.empty() && toShare != nullptr && CanWrite(session.user, *toShare)) {
                fs::rename(from, to, ec);
            }
            if(!ec)
                response.Accept();
            else
                response.Reject("重命名失败");
            break;
        }

        default:
            response.Reject("暂不支持的命令");
            break;
    }
}

// ============================ WebDAV ============================

bool CShareManager::BasicAuth(const uvNetPlus::Http::CHttpMsg& msg, User& user) const {
    std::string header = GetHeader(msg, "Authorization");
    if(header.rfind("Basic ", 0) != 0)
        return false;

    size_t outLen = 0;
    std::string decoded = crypto::Base64::Decode(header.c_str() + 6, header.size() - 6, outLen);
    size_t colon = decoded.find(':');
    if(colon == std::string::npos)
        return false;

    std::string name = decoded.substr(0, colon);
    std::string password = decoded.substr(colon + 1);
    return Authenticate(name, password, user);
}

void CShareManager::StartWebDav() {
    if(m_davPort <= 0) {
        LINAS_INFO("WebDAV 共享未启用");
        return;
    }

    m_davShare = std::make_unique<CWebDavShare>(*this);
    m_davServer = m_app->Net()->CreateHttpServer();

    uvNetPlus::WebDav::CDavServer::Attach(*m_davServer, *m_davShare,
        [this](const uvNetPlus::Http::CHttpMsg& msg, uvNetPlus::Http::CHttpResponse& res) -> bool {
            using uvNetPlus::Http::METHOD;

            User user;
            if(!m_requireAuth) {
                user.name = "guest";
                user.role = "admin";
            } else if(!BasicAuth(msg, user)) {
                res.WriteHead(401, "Unauthorized",
                    "WWW-Authenticate: Basic realm=\"Linas\"\r\nContent-Length: 0\r\n");
                res.End();
                return false;
            }

            // 预授权：解析虚拟路径（去掉查询串），读写都按共享权限判定
            std::string path = msg.path;
            size_t cut = path.find_first_of("?#");
            if(cut != std::string::npos)
                path = path.substr(0, cut);

            const ShareDef* share = nullptr;
            std::string rest;
            if(!Resolve(user, path, share, rest)) {
                res.WriteHead(404, "Not Found", "Content-Length: 0\r\n");
                res.End();
                return false;
            }

            bool write = (msg.method == METHOD::PUT || msg.method == METHOD::DEL
                          || msg.method == METHOD::MKCOL || msg.method == METHOD::COPY
                          || msg.method == METHOD::MOVE || msg.method == METHOD::PROPPATCH
                          || msg.method == METHOD::LOCK || msg.method == METHOD::UNLOCK);
            if(write && (share == nullptr || !CanWrite(user, *share))) {
                res.WriteHead(403, "Forbidden", "Content-Length: 0\r\n");
                res.End();
                return false;
            }

            m_davShare->SetUser(user);
            return true;
        });

    m_davServer->OnListen = [this](uvNetPlus::Http::CHttpServer&, std::string_view err) {
        if(err.empty())
            LINAS_INFO("WebDAV 监听端口: %d%s", m_davPort, m_tls ? " (HTTPS)" : "");
        else
            LINAS_ERROR("WebDAV 监听失败: %.*s", static_cast<int>(err.size()), err.data());
    };

#ifdef USE_TLS
    if(m_tls && !m_tlsCert.empty() && !m_tlsKey.empty()) {
        m_davServer->UseTls();
        m_davServer->SetCrtFile(m_tlsCert);
        m_davServer->SetKeyFile(m_tlsKey);
        if(!m_tlsCa.empty())
            m_davServer->SetCAFile(m_tlsCa);
    }
#endif

    if(!m_davServer->Listen("0.0.0.0", static_cast<uint32_t>(m_davPort)))
        LINAS_ERROR("WebDAV 启动失败: 端口 %d", m_davPort);
}

LINAS_REGISTER_MODULE("share", CShareManager);

} // namespace linas

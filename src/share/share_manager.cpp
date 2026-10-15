#include "share_manager.h"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

#include "application.h"
#include "config.h"
#include "log.h"
#include "share_path.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

std::string FormatListLine(const fs::directory_entry& entry) {
    std::error_code ec;
    bool isDir = entry.is_directory(ec);
    uintmax_t size = isDir ? 0 : entry.file_size(ec);

    std::string line = isDir ? "drwxr-xr-x 1 owner group " : "-rw-r--r-- 1 owner group ";
    line += std::to_string(size) + " Jan 1 00:00 ";
    line += entry.path().filename().string();
    line += "\r\n";
    return line;
}

} // namespace

struct CShareManager::Session {
    std::string cwd = "/";
    std::string renameFrom;
};

bool CShareManager::Init(CApplication& app) {
    m_app = &app;
    m_enable = CConfig::GetBool("Share", "enable", true);
    m_root = CConfig::Get("Share", "root", "./share");
    m_user = CConfig::Get("Share", "user", "nas");
    m_password = CConfig::Get("Share", "password", "nas");
    m_port = CConfig::GetInt("Share", "ftpPort", 2121);
    m_davPort = CConfig::GetInt("Share", "webdavPort", 8081);

    std::error_code ec;
    fs::create_directories(m_root, ec);
    return true;
}

void CShareManager::Start() {
    StartFtp();
    StartWebDav();
}

void CShareManager::StartFtp() {
    if(!m_enable) {
        LINAS_INFO("FTP 共享未启用");
        return;
    }

    m_server = m_app->Net()->CreateFtpServer();
    m_server->OnRequest = [this](uvNetPlus::Ftp::CFtpServer& server,
                                 uvNetPlus::Ftp::CFtpMsg& msg,
                                 uvNetPlus::Ftp::CFtpResponse& response) {
        OnRequest(server, msg, response);
    };
    m_server->OnListen = [](uvNetPlus::Ftp::CFtpServer&, std::string_view err) {
        if(err.empty())
            LINAS_INFO("FTP 服务已启动");
        else
            LINAS_ERROR("FTP 监听失败: %.*s", static_cast<int>(err.size()), err.data());
    };

    if(m_server->Listen("0.0.0.0", static_cast<uint32_t>(m_port)))
        LINAS_INFO("FTP 共享目录: %s 端口: %d", m_root.c_str(), m_port);
}

void CShareManager::StartWebDav() {
    if(m_davPort <= 0) {
        LINAS_INFO("WebDAV 共享未启用");
        return;
    }

    m_davShare = std::make_unique<CWebDavShare>(m_root);
    m_davServer = m_app->Net()->CreateHttpServer();
    uvNetPlus::WebDav::CDavServer::Attach(*m_davServer, *m_davShare);
    m_davServer->OnListen = [this](uvNetPlus::Http::CHttpServer&, std::string_view err) {
        if(err.empty())
            LINAS_INFO("WebDAV 共享目录: %s 端口: %d", m_root.c_str(), m_davPort);
        else
            LINAS_ERROR("WebDAV 监听失败: %.*s", static_cast<int>(err.size()), err.data());
    };

    if(!m_davServer->Listen("0.0.0.0", static_cast<uint32_t>(m_davPort)))
        LINAS_ERROR("WebDAV 启动失败: 端口 %d", m_davPort);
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

void CShareManager::OnRequest(uvNetPlus::Ftp::CFtpServer& server,
                              uvNetPlus::Ftp::CFtpMsg& msg,
                              uvNetPlus::Ftp::CFtpResponse& response) {
    (void)server;

    using Cmd = uvNetPlus::Ftp::FTP_CMD;

    if(!response.userData.has_value())
        response.userData = std::make_shared<Session>();
    Session& session = *std::any_cast<std::shared_ptr<Session>>(response.userData);

    switch(msg.cmd) {
        case Cmd::USER:
            response.Accept();
            break;

        case Cmd::PASS:
            if(msg.cmdParam == m_password)
                response.Accept(m_user);
            else
                response.Reject("密码错误");
            break;

        case Cmd::PWD:
            response.Accept(session.cwd);
            break;

        case Cmd::CWD:
        case Cmd::CDUP: {
            std::string target = msg.cmd == Cmd::CDUP
                ? NormalizeVPath(session.cwd, "..")
                : NormalizeVPath(session.cwd, msg.cmdParam);
            fs::path dir = fs::path(m_root) / target.substr(1);
            std::error_code ec;
            if(fs::is_directory(dir, ec)) {
                session.cwd = target;
                response.Accept(target);
            } else {
                response.Reject("目录不存在");
            }
            break;
        }

        case Cmd::SIZE: {
            fs::path file = fs::path(m_root) / NormalizeVPath(session.cwd, msg.cmdParam).substr(1);
            std::error_code ec;
            if(fs::is_regular_file(file, ec))
                response.Accept(std::to_string(fs::file_size(file, ec)));
            else
                response.Reject("文件不存在");
            break;
        }

        case Cmd::RETR: {
            fs::path file = fs::path(m_root) / NormalizeVPath(session.cwd, msg.cmdParam).substr(1);
            std::ifstream in(file, std::ios::binary);
            if(!in) {
                response.Reject("无法打开文件");
                break;
            }
            std::ostringstream buffer;
            buffer << in.rdbuf();
            response.WriteData(buffer.str());
            response.EndData();
            break;
        }

        case Cmd::LIST:
        case Cmd::NLST: {
            fs::path dir = fs::path(m_root) / NormalizeVPath(session.cwd, msg.cmdParam).substr(1);
            std::error_code ec;
            if(!fs::is_directory(dir, ec)) {
                response.Reject("目录不存在");
                break;
            }
            std::string listing;
            for(const auto& entry : fs::directory_iterator(dir, ec))
                listing += FormatListLine(entry);
            response.WriteData(listing);
            response.EndData();
            break;
        }

        case Cmd::STOR:
        case Cmd::APPE: {
            fs::path file = fs::path(m_root) / NormalizeVPath(session.cwd, msg.cmdParam).substr(1);
            auto mode = msg.cmd == Cmd::APPE ? (std::ios::binary | std::ios::app)
                                             : (std::ios::binary | std::ios::trunc);
            auto out = std::make_shared<std::ofstream>(file, mode);
            if(!*out) {
                response.Reject("无法写入文件");
                break;
            }
            response.OnReceiveData = [out](const char* data, uint32_t len) {
                out->write(data, len);
            };
            response.OnReceiveComplete = [out]() {
                out->close();
            };
            response.Accept();
            break;
        }

        case Cmd::DELE: {
            fs::path file = fs::path(m_root) / NormalizeVPath(session.cwd, msg.cmdParam).substr(1);
            std::error_code ec;
            if(fs::remove(file, ec) && !ec)
                response.Accept();
            else
                response.Reject("删除失败");
            break;
        }

        case Cmd::MKD: {
            fs::path dir = fs::path(m_root) / NormalizeVPath(session.cwd, msg.cmdParam).substr(1);
            std::error_code ec;
            if(fs::create_directory(dir, ec))
                response.Accept(NormalizeVPath(session.cwd, msg.cmdParam));
            else
                response.Reject("创建目录失败");
            break;
        }

        case Cmd::RMD: {
            fs::path dir = fs::path(m_root) / NormalizeVPath(session.cwd, msg.cmdParam).substr(1);
            std::error_code ec;
            if(fs::remove(dir, ec) && !ec)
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
            fs::path from = fs::path(m_root) / session.renameFrom.substr(1);
            fs::path to = fs::path(m_root) / NormalizeVPath(session.cwd, msg.cmdParam).substr(1);
            std::error_code ec;
            fs::rename(from, to, ec);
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

} // namespace linas

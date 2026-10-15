#include "share_manager.h"

#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>

#include "application.h"
#include "config.h"
#include "log.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

/** 将 FTP 路径（可含 . / ..）归一化为以 '/' 开头的虚拟路径。 */
std::string NormalizeVPath(const std::string& base, const std::string& param) {
    std::string combined;
    if(param.empty())
        combined = base;
    else if(param.front() == '/')
        combined = param;
    else
        combined = (base == "/") ? ("/" + param) : (base + "/" + param);

    std::vector<std::string> parts;
    std::stringstream ss(combined);
    std::string seg;
    while(std::getline(ss, seg, '/')) {
        if(seg.empty() || seg == ".")
            continue;
        if(seg == "..") {
            if(!parts.empty())
                parts.pop_back();
            continue;
        }
        parts.push_back(seg);
    }

    std::string out = "/";
    for(size_t i = 0; i < parts.size(); ++i) {
        out += parts[i];
        if(i + 1 < parts.size())
            out += '/';
    }
    return out;
}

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

    std::error_code ec;
    fs::create_directories(m_root, ec);
    return true;
}

void CShareManager::Start() {
    if(!m_enable) {
        LINAS_INFO("文件共享未启用");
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

void CShareManager::Stop() {
    if(m_server) {
        m_server->Close();
        m_server.reset();
    }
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

#include "http_engine.h"

#include <strings.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>

#include "i_http.h"
#include "log.h"
#include "uvnetplus.h"

namespace fs = std::filesystem;

namespace linas {

namespace {

uint64_t HeaderValue(const uvNetPlus::Http::CHttpMsg& msg, const char* name,
                     uint64_t fallback = 0) {
    for(const auto& kv : msg.headers) {
        if(strcasecmp(kv.first.c_str(), name) == 0)
            return std::strtoull(kv.second.c_str(), nullptr, 10);
    }
    return fallback;
}

/** 从 `Content-Range: bytes 100-199/2000` 解析总长度；解析失败返回 0。 */
uint64_t ParseContentRangeTotal(const uvNetPlus::Http::CHttpMsg& msg) {
    for(const auto& kv : msg.headers) {
        if(strcasecmp(kv.first.c_str(), "Content-Range") != 0)
            continue;
        const size_t slash = kv.second.find('/');
        if(slash == std::string::npos)
            return 0;
        return std::strtoull(kv.second.c_str() + slash + 1, nullptr, 10);
    }
    return 0;
}

} // namespace

struct CHttpEngine::Transfer {
    int64_t      id = 0;
    std::string  url;
    std::string  partPath;
    std::shared_ptr<std::ofstream> out;
    uvNetPlus::Http::CHttpRequest* request = nullptr;
    uint64_t     downloaded = 0;
    uint64_t     total = 0;
    uint64_t     resumeFrom = 0;
    bool         done = false;      // 已结束（成功/失败/用户停止），后续回调忽略
    bool         headerSeen = false;
};

CHttpEngine::~CHttpEngine() {
    Shutdown();
}

void CHttpEngine::SetCallbacks(Callbacks callbacks) {
    m_callbacks = std::move(callbacks);
}

bool CHttpEngine::Init(uvNetPlus::CNet& net) {
    if(m_client)
        return true;
    m_client = net.CreateHttpClient(8, 8, 60, 0);
    if(!m_client) {
        LINAS_ERROR("离线下载：创建 HTTP 客户端失败");
        return false;
    }
    m_client->SetFollowRedirects(true, 5);
    m_client->SetTimeout(30000);      // 30 秒无数据视为中断
    return true;
}

void CHttpEngine::Shutdown() {
    for(auto& kv : m_transfers) {
        auto transfer = kv.second;
        transfer->done = true;
        if(transfer->out) {
            transfer->out->close();
            transfer->out.reset();
        }
        if(transfer->request != nullptr) {
            auto* request = transfer->request;
            transfer->request = nullptr;
            request->Abort();
        }
    }
    m_transfers.clear();
    m_client.reset();
}

bool CHttpEngine::Start(int64_t id, const std::string& url, const std::string& partPath,
                        uint64_t bytesPerSec, const std::string& userAgent,
                        const std::string& referer, std::string& error) {
    error.clear();
    if(!m_client) {
        error = "HTTP 引擎未初始化";
        return false;
    }
    if(url.empty() || partPath.empty()) {
        error = "下载地址或临时文件路径为空";
        return false;
    }
    if(m_transfers.find(id) != m_transfers.end()) {
        error = "任务正在下载";
        return false;
    }

    std::error_code ec;
    fs::create_directories(fs::path(partPath).parent_path(), ec);
    uint64_t offset = 0;
    if(fs::exists(partPath, ec) && !ec)
        offset = fs::file_size(partPath, ec);
    if(ec)
        offset = 0;

    auto transfer = std::make_shared<Transfer>();
    transfer->id = id;
    transfer->url = url;
    transfer->partPath = partPath;
    transfer->downloaded = offset;
    transfer->resumeFrom = offset;
    m_transfers[id] = transfer;

    const bool ok = m_client->Request(url, std::any{id},
        [this, transfer, bytesPerSec, userAgent, referer](
            uvNetPlus::Http::CHttpRequest& req,
                                      const std::any&, std::string_view err) {
            if(transfer->done)
                return;
            if(!err.empty()) {
                Finish(transfer, std::string(err));
                return;
            }
            transfer->request = &req;
            req.method = uvNetPlus::Http::METHOD::GET;
            req.keepAlive = true;
            req.SetReceiveRate(bytesPerSec);
            if(!userAgent.empty())
                req.SetHeader("User-Agent", userAgent);
            if(!referer.empty())
                req.SetHeader("Referer", referer);
            if(transfer->resumeFrom > 0) {
                req.SetHeader("Range",
                              "bytes=" + std::to_string(transfer->resumeFrom) + "-");
            }

            req.OnHeaders = [this, transfer](uvNetPlus::Http::CHttpRequest&,
                                             uvNetPlus::Http::CHttpMsg& res) {
                if(transfer->done || transfer->headerSeen)
                    return;
                const int status = res.statusCode;
                if(status >= 300 && status < 400)
                    return;                    // 交给 uvnetplus 自动跟随
                transfer->headerSeen = true;

                std::ios::openmode mode = std::ios::binary | std::ios::trunc;
                if(status == 206) {
                    transfer->total = ParseContentRangeTotal(res);
                    if(transfer->total == 0)
                        transfer->total = transfer->resumeFrom + HeaderValue(res, "Content-Length");
                    if(transfer->resumeFrom > 0)
                        mode = std::ios::binary | std::ios::app;   // 接着 .part 写
                } else if(status == 200) {
                    // 服务器忽略 Range（或本来就没有断点）：从 0 重下
                    transfer->resumeFrom = 0;
                    transfer->downloaded = 0;
                    transfer->total = HeaderValue(res, "Content-Length");
                } else if(status == 416) {
                    Finish(transfer, "断点续传被拒绝（HTTP 416）");
                    return;
                } else if(status < 200 || status >= 300) {
                    Finish(transfer, "HTTP " + std::to_string(status));
                    return;
                }

                transfer->out = std::make_shared<std::ofstream>(
                    transfer->partPath, mode);
                if(!*transfer->out || !transfer->out->good()) {
                    transfer->out.reset();
                    Finish(transfer, "无法创建下载临时文件");
                }
            };

            req.OnResponse = [this, transfer](uvNetPlus::Http::CHttpRequest&,
                                              uvNetPlus::Http::CHttpMsg& res) {
                if(transfer->done || !res.complete)
                    return;
                if(res.statusCode < 200 || res.statusCode >= 300) {
                    Finish(transfer, "HTTP " + std::to_string(res.statusCode));
                    return;
                }
                if(transfer->total == 0)
                    transfer->total = transfer->downloaded;   // 无长度响应
                Finish(transfer, std::string());
            };

            req.OnError = [this, transfer](uvNetPlus::Http::CHttpRequest&,
                                           uvNetPlus::ErrorCode,
                                           std::string_view err) {
                if(transfer->done)
                    return;
                Finish(transfer, err.empty() ? "传输中断" : std::string(err));
            };

            req.bodySink = [this, transfer](const char* data, size_t len) {
                if(transfer->done)
                    return false;
                if(!transfer->out || !transfer->out->good()) {
                    Finish(transfer, "无法写入下载临时文件");
                    return false;
                }
                transfer->out->write(data, static_cast<std::streamsize>(len));
                if(!transfer->out->good()) {
                    Finish(transfer, "写入下载临时文件失败");
                    return false;
                }
                transfer->downloaded += len;
                if(m_callbacks.progress)
                    m_callbacks.progress(transfer->id, transfer->downloaded,
                                         transfer->total);
                return true;
            };

            req.End();
        });
    if(!ok) {
        m_transfers.erase(id);
        error = "无法发起 HTTP 请求";
        return false;
    }
    return true;
}

void CHttpEngine::Stop(int64_t id) {
    auto it = m_transfers.find(id);
    if(it == m_transfers.end())
        return;
    auto transfer = it->second;
    transfer->done = true;                // Abort 触发的 OnError 不再回调
    if(transfer->out) {
        transfer->out->flush();
        transfer->out->close();
        transfer->out.reset();
    }
    auto* request = transfer->request;
    transfer->request = nullptr;
    m_transfers.erase(it);
    if(request != nullptr)
        request->Abort();
}

void CHttpEngine::SetLimit(int64_t id, uint64_t bytesPerSec) {
    auto it = m_transfers.find(id);
    if(it == m_transfers.end())
        return;
    if(it->second->request != nullptr)
        it->second->request->SetReceiveRate(bytesPerSec);
}

bool CHttpEngine::Active(int64_t id) const {
    return m_transfers.find(id) != m_transfers.end();
}

uint64_t CHttpEngine::Downloaded(int64_t id) const {
    auto it = m_transfers.find(id);
    return it == m_transfers.end() ? 0 : it->second->downloaded;
}

uint64_t CHttpEngine::Total(int64_t id) const {
    auto it = m_transfers.find(id);
    return it == m_transfers.end() ? 0 : it->second->total;
}

void CHttpEngine::Finish(const std::shared_ptr<Transfer>& transfer,
                         const std::string& error) {
    if(transfer == nullptr || transfer->done)
        return;
    transfer->done = true;
    if(transfer->out) {
        transfer->out->flush();
        transfer->out->close();
        transfer->out.reset();
    }
    transfer->request = nullptr;
    m_transfers.erase(transfer->id);
    if(m_callbacks.finished)
        m_callbacks.finished(transfer->id, error);
}

} // namespace linas

/**
 * @file player.cpp
 * @brief 内置视频播放器：本地 HTTPS 中继 + 客户端 FFmpeg 解码 + WASAPI 音频 + GDI 呈现
 *
 * 为什么要本地中继：服务端部署常为自签证书（隧道只放行 OpenSSL 指纹），
 * FFmpeg/系统网络栈默认会校验证书；这里在 127.0.0.1 起一个极简单线程 HTTP 服务，
 * 把播放器的 Range 请求转发到上游 HTTPS（跳过证书校验），再把响应原样回传
 * （含 Content-Range / Transfer-Encoding），FFmpeg 按普通本地 HTTP 流播放。
 *
 * 解码全部在客户端完成（ffplayer.cpp）：MKV/MP4/TS、H.264/HEVC/AV1、
 * AAC/AC3/EAC3/DTS/TrueHD/FLAC/Opus、内嵌多音轨与文本/位图字幕（idx/sub、PGS）。
 */
#ifdef _WIN32

#include "player.h"

// MediaEngine 头文件用 WINVER >= Windows 8 做整体开关；客户端整体按 Win7 目标编译，
// 这里单独把本文件的 WINVER/_WIN32_WINNT 提到 Win10（只影响本编译单元）。
#ifdef _WIN32_WINNT
#undef _WIN32_WINNT
#endif
#define _WIN32_WINNT 0x0A00
#ifdef WINVER
#undef WINVER
#endif
#define WINVER 0x0A00

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <windowsx.h>
#include <objbase.h>

#include "ffplayer.h"

#include <openssl/err.h>
#include <openssl/ssl.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <rdcore/log.h>
#include <rdcore/path_util.h>

namespace linas {
namespace {

// ============================ 小工具 ============================

std::wstring W(const std::string& utf8) { return lrd::PathToWide(utf8); }

float DpiScaleOf(HWND hwnd) {
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    static GetDpiForWindowFn fn = [] {
        return reinterpret_cast<GetDpiForWindowFn>(
            GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
    }();
    UINT dpi = 96;
    if (fn != nullptr && hwnd != nullptr) dpi = fn(hwnd);
    return static_cast<float>(dpi) / 96.0f;
}

int S(int px, float scale) { return static_cast<int>(px * scale + 0.5f); }

std::string FormatTime(long long ms) {
    if (ms < 0) ms = 0;
    const long long total = ms / 1000;
    const long long h = total / 3600;
    const long long m = (total % 3600) / 60;
    const long long s = total % 60;
    char buf[32];
    if (h > 0)
        std::snprintf(buf, sizeof(buf), "%lld:%02lld:%02lld", h, m, s);
    else
        std::snprintf(buf, sizeof(buf), "%02lld:%02lld", m, s);
    return buf;
}

std::string Trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string StripVttMarkup(const std::string& line) {
    std::string out;
    out.reserve(line.size());
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '<') {                       // <c>/<i>/<v ...> 标签
            const size_t end = line.find('>', i);
            if (end == std::string::npos) break;
            i = end;
            continue;
        }
        if (c == '{') {                       // {\an8} 之类 ASS 覆盖块
            const size_t end = line.find('}', i);
            if (end == std::string::npos) break;
            i = end;
            continue;
        }
        if (c == '\\' && i + 1 < line.size() &&
            (line[i + 1] == 'N' || line[i + 1] == 'n')) {
            out.push_back('\n');
            ++i;
            continue;
        }
        out.push_back(c);
    }
    // 常见实体
    static const std::pair<const char*, const char*> kEnts[] = {
        {"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""},
        {"&#39;", "'"}, {"&nbsp;", " "}};
    for (const auto& e : kEnts) {
        size_t pos = 0;
        while ((pos = out.find(e.first, pos)) != std::string::npos) {
            out.replace(pos, std::strlen(e.first), e.second);
            pos += std::strlen(e.second);
        }
    }
    return out;
}

long long ParseVttTimestamp(const std::string& text) {
    // 支持 HH:MM:SS.mmm / MM:SS.mmm / SS.mmm
    std::string main = text;
    std::string fraction;
    const size_t dot = text.find_first_of(".,");
    if (dot != std::string::npos) {
        main = text.substr(0, dot);
        fraction = text.substr(dot + 1);
    }
    long long ms = 0;
    {
        std::string digits;
        for (char c : fraction)
            if (std::isdigit(static_cast<unsigned char>(c))) digits.push_back(c);
        if (!digits.empty()) {
            ms = std::atoll(digits.c_str());
            size_t len = digits.size();
            while (len < 3) {
                ms *= 10;
                ++len;
            }
            while (len > 3) {
                ms /= 10;
                --len;
            }
        }
    }
    std::vector<long long> values;
    std::string part;
    for (size_t i = 0; i <= main.size(); ++i) {
        const char c = i < main.size() ? main[i] : ':';
        if (c == ':') {
            values.push_back(std::atoll(part.c_str()));
            part.clear();
        } else if (std::isdigit(static_cast<unsigned char>(c))) {
            part.push_back(c);
        }
    }
    long long total = 0;
    if (values.size() == 3)
        total = values[0] * 3600 + values[1] * 60 + values[2];
    else if (values.size() == 2)
        total = values[0] * 60 + values[1];
    else if (values.size() == 1)
        total = values[0];
    return total * 1000 + ms;
}

struct Cue {
    long long startMs = 0;
    long long endMs = 0;
    std::string text;
};

std::vector<Cue> ParseVtt(const std::string& vtt) {
    std::vector<Cue> cues;
    size_t pos = 0;
    Cue current;
    bool inCue = false;
    while (pos <= vtt.size()) {
        const size_t nl = vtt.find('\n', pos);
        std::string line = vtt.substr(
            pos, nl == std::string::npos ? std::string::npos : nl - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::string trimmed = Trim(line);
        const size_t arrow = trimmed.find("-->");
        if (arrow != std::string::npos) {
            const std::string left = Trim(trimmed.substr(0, arrow));
            std::string right = Trim(trimmed.substr(arrow + 3));
            const size_t sp = right.find_first_of(" \t");
            if (sp != std::string::npos) right = right.substr(0, sp);
            current = Cue{};
            current.startMs = ParseVttTimestamp(left);
            current.endMs = ParseVttTimestamp(right);
            inCue = true;
        } else if (trimmed.empty()) {
            if (inCue && !current.text.empty()) cues.push_back(current);
            current = Cue{};
            inCue = false;
        } else if (inCue) {
            if (trimmed.rfind("NOTE", 0) == 0 || trimmed.rfind("STYLE", 0) == 0) continue;
            const std::string text = StripVttMarkup(line);
            if (!text.empty()) {
                if (!current.text.empty()) current.text += "\n";
                current.text += text;
            }
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    if (inCue && !current.text.empty()) cues.push_back(current);
    return cues;
}

// ============================ 本地中继 ============================

struct ParsedUrl {
    bool tls = true;
    std::string host, path = "/";
    uint16_t port = 443;
};

bool ParseUrl(const std::string& url, ParsedUrl& out) {
    size_t scheme = url.find("://");
    if (scheme == std::string::npos) return false;
    const std::string proto = url.substr(0, scheme);
    out.tls = proto != "http";
    out.port = out.tls ? 443 : 80;
    const size_t hostStart = scheme + 3;
    const size_t slash = url.find('/', hostStart);
    std::string hostPort =
        url.substr(hostStart, slash == std::string::npos ? std::string::npos : slash - hostStart);
    out.path = slash == std::string::npos ? "/" : url.substr(slash);
    const size_t colon = hostPort.rfind(':');
    if (colon != std::string::npos && hostPort.find(']') == std::string::npos) {
        out.port = static_cast<uint16_t>(std::atoi(hostPort.substr(colon + 1).c_str()));
        hostPort = hostPort.substr(0, colon);
    }
    out.host = hostPort;
    return !out.host.empty();
}

SSL_CTX* SharedSslCtx() {
    static SSL_CTX* ctx = [] {
        SSL_CTX* c = SSL_CTX_new(TLS_client_method());
        if (c != nullptr) {
            SSL_CTX_set_verify(c, SSL_VERIFY_NONE, nullptr);
            SSL_CTX_set_min_proto_version(c, TLS1_2_VERSION);
        }
        return c;
    }();
    return ctx;
}

void EnsureWinsock() {
    static std::once_flag flag;
    std::call_once(flag, [] {
        WSADATA data{};
        WSAStartup(MAKEWORD(2, 2), &data);
    });
}

SOCKET ConnectTcp(const std::string& host, uint16_t port) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* result = nullptr;
    const std::string portText = std::to_string(port);
    if (getaddrinfo(host.c_str(), portText.c_str(), &hints, &result) != 0) {
        return INVALID_SOCKET;
    }
    SOCKET sock = INVALID_SOCKET;
    for (addrinfo* p = result; p != nullptr; p = p->ai_next) {
        sock = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (sock == INVALID_SOCKET) continue;
        DWORD timeout = 20000;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout),
                   sizeof(timeout));
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout),
                   sizeof(timeout));
        if (connect(sock, p->ai_addr, static_cast<int>(p->ai_addrlen)) == 0) break;
        closesocket(sock);
        sock = INVALID_SOCKET;
    }
    freeaddrinfo(result);
    return sock;
}

bool SendAll(SOCKET sock, SSL* ssl, const char* data, size_t size) {
    size_t sent = 0;
    while (sent < size) {
        int n = 0;
        if (ssl != nullptr) {
            n = SSL_write(ssl, data + sent, static_cast<int>(size - sent));
            if (n <= 0) return false;
        } else {
            n = send(sock, data + sent, static_cast<int>(size - sent), 0);
            if (n <= 0) return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

int ReadSome(SOCKET sock, SSL* ssl, char* buffer, int size) {
    if (ssl != nullptr) {
        const int n = SSL_read(ssl, buffer, size);
        if (n > 0) return n;
        const int err = SSL_get_error(ssl, n);
        if (err == SSL_ERROR_ZERO_RETURN) return 0;
        return -1;
    }
    const int n = recv(sock, buffer, size, 0);
    return n;
}

/** 读取 HTTP 响应头（含结尾空行）；overread 返回多读到的响应体前缀 */
bool ReadHead(SOCKET sock, SSL* ssl, std::string& head, std::string& overread) {
    std::string buffer;
    char buf[2048];
    const size_t boundary = std::string::npos;
    size_t pos = boundary;
    while (pos == std::string::npos) {
        if (buffer.size() > 65536) return false;
        const int n = ReadSome(sock, ssl, buf, sizeof(buf));
        if (n <= 0) return false;
        buffer.append(buf, static_cast<size_t>(n));
        pos = buffer.find("\r\n\r\n");
    }
    pos += 4;
    head = buffer.substr(0, pos);
    overread = buffer.substr(pos);
    return true;
}

/** 转发上游响应：去掉 Connection 行，其余（含 Transfer-Encoding）原样保留 */
std::string RewriteHead(const std::string& head) {
    std::string out;
    size_t pos = 0;
    while (pos < head.size()) {
        const size_t nl = head.find("\r\n", pos);
        if (nl == std::string::npos) break;
        const std::string line = head.substr(pos, nl - pos);
        pos = nl + 2;
        if (line.empty()) break;
        std::string lower = line;
        for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (lower.rfind("connection:", 0) == 0 || lower.rfind("keep-alive:", 0) == 0) continue;
        out += line;
        out += "\r\n";
    }
    out += "Connection: close\r\n\r\n";
    return out;
}

void SendHttpError(SOCKET client, int code, const char* reason) {
    std::string msg = "HTTP/1.1 " + std::to_string(code) + " " + reason + "\r\n"
                      "Content-Length: 0\r\nConnection: close\r\n\r\n";
    SendAll(client, nullptr, msg.data(), msg.size());
}

class StreamProxy {
public:
    ~StreamProxy() { stop(); }

    bool start(const std::string& upstreamUrl) {
        EnsureWinsock();
        if (!ParseUrl(upstreamUrl, upstream_)) {
            LRE("player: 非法流地址 %s", upstreamUrl.c_str());
            return false;
        }
        listen_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listen_ == INVALID_SOCKET) return false;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(listen_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            listen(listen_, 8) != 0) {
            closesocket(listen_);
            listen_ = INVALID_SOCKET;
            return false;
        }
        int len = sizeof(addr);
        if (getsockname(listen_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
            closesocket(listen_);
            listen_ = INVALID_SOCKET;
            return false;
        }
        port_ = ntohs(addr.sin_port);
        running_ = true;
        acceptThread_ = std::thread([this] { acceptLoop(); });
        return true;
    }

    std::string localUrl() const {
        return "http://127.0.0.1:" + std::to_string(port_) + "/video.mp4";
    }

    void stop() {
        if (!running_.exchange(false)) return;
        if (listen_ != INVALID_SOCKET) {
            closesocket(listen_);
            listen_ = INVALID_SOCKET;
        }
        if (acceptThread_.joinable()) acceptThread_.join();
    }

private:
    void acceptLoop() {
        while (running_) {
            SOCKET client = accept(listen_, nullptr, nullptr);
            if (client == INVALID_SOCKET) break;
            std::thread([this, client] { serve(client); }).detach();
        }
    }

    void serve(SOCKET client) {
        std::string request;
        char buf[4096];
        while (request.find("\r\n\r\n") == std::string::npos && request.size() < 65536) {
            const int n = recv(client, buf, sizeof(buf), 0);
            if (n <= 0) {
                closesocket(client);
                return;
            }
            request.append(buf, static_cast<size_t>(n));
        }
        // 请求行：METHOD path HTTP/1.1
        std::string method = "GET";
        std::string requestLine = request.substr(0, request.find("\r\n"));
        size_t sp = request.find(' ');
        if (sp != std::string::npos) method = request.substr(0, sp);
        LRDI("player proxy: %s", requestLine.c_str());

        std::string range;
        {
            std::string lower = request;
            for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            const size_t pos = lower.find("\r\nrange:");
            if (pos != std::string::npos) {
                size_t valueStart = pos + 8;
                while (valueStart < request.size() &&
                       (request[valueStart] == ' ' || request[valueStart] == '\t'))
                    ++valueStart;
                size_t valueEnd = request.find("\r\n", valueStart);
                if (valueEnd == std::string::npos) valueEnd = request.size();
                range = request.substr(valueStart, valueEnd - valueStart);
            }
        }

        SOCKET up = ConnectTcp(upstream_.host, upstream_.port);
        if (up == INVALID_SOCKET) {
            SendHttpError(client, 502, "Bad Gateway");
            closesocket(client);
            return;
        }
        SSL* ssl = nullptr;
        bool ok = true;
        if (upstream_.tls) {
            SSL_CTX* ctx = SharedSslCtx();
            ssl = ctx != nullptr ? SSL_new(ctx) : nullptr;
            if (ssl == nullptr) {
                ok = false;
            } else {
                SSL_set_tlsext_host_name(ssl, upstream_.host.c_str());
                SSL_set_fd(ssl, static_cast<int>(up));
                if (SSL_connect(ssl) != 1) ok = false;
            }
        }
        if (!ok) {
            if (ssl != nullptr) SSL_free(ssl);
            closesocket(up);
            SendHttpError(client, 502, "Bad Gateway");
            closesocket(client);
            return;
        }

        std::string hostHeader = upstream_.host;
        const bool defaultPort = (upstream_.tls && upstream_.port == 443) ||
                                 (!upstream_.tls && upstream_.port == 80);
        if (!defaultPort) hostHeader += ":" + std::to_string(upstream_.port);
        std::string upstreamRequest =
            method + " " + upstream_.path + " HTTP/1.1\r\n" +
            "Host: " + hostHeader + "\r\n" +
            "User-Agent: LinasPlayer/1.0\r\n" +
            "Accept: */*\r\n" +
            "Accept-Encoding: identity\r\n";
        if (!range.empty()) upstreamRequest += "Range: " + range + "\r\n";
        upstreamRequest += "Connection: close\r\n\r\n";

        std::string responseHead;
        std::string overread;
        const bool headOk = SendAll(up, ssl, upstreamRequest.data(), upstreamRequest.size()) &&
                            ReadHead(up, ssl, responseHead, overread);
        if (!headOk || responseHead.empty()) {
            LRE("player proxy: 上游响应为空（%s）", upstream_.path.c_str());
            SendHttpError(client, 502, "Bad Gateway");
        } else {
            const std::string statusLine = responseHead.substr(0, responseHead.find("\r\n"));
            LRDI("player proxy: 上游 %s（头 %zu 字节，预读 %zu）", statusLine.c_str(),
                 responseHead.size(), overread.size());
            const std::string head = RewriteHead(responseHead);
            if (SendAll(client, nullptr, head.data(), head.size())) {
                // 响应体原样中继直到上游关闭（Content-Length / chunked 均按帧透传）
                long long total = 0;
                bool sendFailed = false;
                if (!overread.empty()) {
                    total += static_cast<long long>(overread.size());
                    if (!SendAll(client, nullptr, overread.data(), overread.size()))
                        sendFailed = true;
                }
                while (!sendFailed) {
                    const int n = ReadSome(up, ssl, buf, sizeof(buf));
                    if (n <= 0) break;
                    total += n;
                    if (!SendAll(client, nullptr, buf, static_cast<size_t>(n))) {
                        sendFailed = true;
                        break;
                    }
                }
                LRDI("player proxy: 已中继 %lld 字节（%s）", total,
                     sendFailed ? "客户端关闭" : "上游结束");
            }
        }
        if (ssl != nullptr) {
            SSL_shutdown(ssl);
            SSL_free(ssl);
        }
        closesocket(up);
        closesocket(client);
    }

    ParsedUrl upstream_;
    SOCKET listen_ = INVALID_SOCKET;
    uint16_t port_ = 0;
    std::atomic<bool> running_{false};
    std::thread acceptThread_;
};

// ============================ 播放器窗口 ============================

constexpr wchar_t kWindowClass[] = L"LinasPlayerWindow";
constexpr wchar_t kOverlayClass[] = L"LinasPlayerOverlay";
constexpr wchar_t kVideoClass[] = L"LinasPlayerVideo";
constexpr int kTimerId = 1;
constexpr int kClickTimerId = 3;   // 视频区单击/双击判定

constexpr COLORREF kBarBg = RGB(0x15, 0x17, 0x1D);
constexpr COLORREF kBarLine = RGB(0x2B, 0x2F, 0x3A);
constexpr COLORREF kAccent = RGB(0x2E, 0x7C, 0xF6);
constexpr COLORREF kText = RGB(0xE5, 0xE7, 0xEB);
constexpr COLORREF kTextDim = RGB(0x9C, 0xA3, 0xAF);
constexpr COLORREF kTrack = RGB(0x3A, 0x40, 0x4C);
constexpr COLORREF kHover = RGB(0x2A, 0x2F, 0x3A);
constexpr COLORREF kKeyColor = RGB(255, 0, 255);

enum class Hit {
    None, Play, Track, Volume, Mute, Rate, Subtitle, Audio, Fullscreen, Back, Forward,
    Quality, AutoNext, Next, Restart, NextPlay, NextCancel
};

struct PlayerState {
    HWND hwnd = nullptr;
    HWND videoHost = nullptr;
    HWND overlay = nullptr;
    std::unique_ptr<FfPlayer> ff;

    PlayerRequest request;
    PlayerStatusFn onStatus;
    StreamProxy proxy;

    std::vector<Cue> cues;                 // 外挂 VTT 字幕
    bool subtitleOn = true;

    std::vector<FfPlayer::Track> audioTracks_;
    std::vector<FfPlayer::Track> subtitleTracks_;
    int audioIndex = -1;
    int subtitleIndex = -1;
    int qualityHeight = 0;

    // web 同款交互状态
    bool autoNext = true;
    bool hasNext = false;
    bool nextCard = false;        // 播完显示「下一集」卡片
    int nextCountdown = -1;       // 连播倒计时（秒）；-1 = 不倒计时
    int nextCountdownMs = 0;
    bool controlsHidden = false;  // 播放中鼠标静止自动隐藏控制条
    ULONGLONG lastMouseTick = 0;
    bool resumeHint = false;      // 续播提示（显示几秒）
    long long resumeMs = 0;
    RECT nextPlayRect{};          // 「立即播放」热区（overlay 坐标）
    RECT nextCancelRect{};        // 「取消」热区
    RECT resumeRect{};            // 「从头播放」热区
    bool clickPendingToggle = false;
    bool volumeDragging = false;

    bool started = false;         // 已开始播放
    std::string loadingText;      // 加载提示
    long long durationMs = 0;
    long long positionMs = 0;
    float volume = 100.0f;
    bool muted = false;
    float rate = 1.0f;
    bool playing = false;
    bool mediaReady = false;
    bool ended = false;
    bool closedReported = false;
    bool fullscreen = false;
    WINDOWPLACEMENT placeBeforeFullscreen{};
    bool dragging = false;
    long long dragMs = 0;
    Hit hover = Hit::None;
    int tick = 0;
    long long lastReportMs = -100000;
    ULONGLONG loadStartTick = 0;
    std::string errorText;
};

void ApplySubtitleVisibility(PlayerState* st);
void LayoutChildren(PlayerState* st);

struct HeaderRects {
    RECT bar{};
};

// 顶部标题条（画质/连播/下一集已集成进可隐藏控制条）
HeaderRects ComputeHeader(const PlayerState& st) {
    HeaderRects out;
    RECT client{};
    GetClientRect(st.hwnd, &client);
    const float scale = DpiScaleOf(st.hwnd);
    out.bar = RECT{0, 0, client.right, S(44, scale)};
    return out;
}

struct BarRects {
    RECT play{};
    RECT back10{};
    RECT fwd10{};
    RECT mute{};
    RECT volume{};      // 音量滑条
    RECT rate{};
    RECT subtitle{};
    RECT audio{};
    RECT quality{};
    RECT autonext{};
    RECT next{};
    RECT hintText{};    // 续播提示文字
    RECT restart{};     // 「从头播放」按钮
    RECT fullscreen{};
    RECT bar{};          // 整个控制条区域
    RECT seekTrack{};    // 进度条
    RECT curText{};
    RECT durText{};
};

bool BarNeedsWrap(const RECT& client, float scale) {
    // 左组 484 + 右组 280 + 间距/边距；窄窗口时右侧工具组换行
    return client.right < S(810, scale);
}

int BarHeightFor(const PlayerState& st, const RECT& client, float scale) {
    int h = S(78, scale);
    if (st.resumeHint) h += S(26, scale);
    if (BarNeedsWrap(client, scale)) h += S(40, scale);
    return h;
}

// 控制条（进度 + 按钮 + 画质/连播/下一集 + 续播从头播放），整体随鼠标静止自动隐藏
void ComputeBar(const PlayerState& st, const RECT& client, BarRects& out) {
    const float scale = DpiScaleOf(st.hwnd);
    const int pad = S(16, scale);
    const int btn = S(34, scale);
    const int hintH = st.resumeHint ? S(26, scale) : 0;
    const bool wrap = BarNeedsWrap(client, scale);
    const int barHeight = BarHeightFor(st, client, scale);
    out.bar = RECT{0, client.bottom - barHeight, client.right, client.bottom};
    if (st.resumeHint) {
        out.hintText = RECT{pad, out.bar.top + S(4, scale), pad + S(132, scale),
                            out.bar.top + S(26, scale)};
        out.restart = RECT{pad + S(138, scale), out.bar.top + S(3, scale),
                           pad + S(214, scale), out.bar.top + S(27, scale)};
    }
    const int seekY = out.bar.top + hintH + S(14, scale);
    const int cy = out.bar.top + hintH + S(48, scale);

    out.curText = RECT{pad, seekY - S(10, scale), pad + S(52, scale), seekY + S(12, scale)};
    const int durW = S(52, scale);
    out.durText = RECT{client.right - pad - durW, seekY - S(10, scale),
                       client.right - pad, seekY + S(12, scale)};
    out.seekTrack = RECT{out.curText.right + S(10, scale), seekY - S(3, scale),
                         out.durText.left - S(10, scale), seekY + S(3, scale)};
    if (out.seekTrack.right < out.seekTrack.left) out.seekTrack.right = out.seekTrack.left;

    out.play = RECT{pad, cy - btn / 2, pad + btn, cy + btn / 2};
    int left = out.play.right + S(10, scale);
    auto placeLeft = [&](int width) {
        RECT r{left, cy - btn / 2, left + width, cy + btn / 2};
        left += width + S(8, scale);
        return r;
    };
    out.back10 = placeLeft(S(52, scale));
    out.fwd10 = placeLeft(S(52, scale));
    out.mute = placeLeft(btn);
    out.volume = placeLeft(S(90, scale));
    out.rate = placeLeft(S(44, scale));
    out.audio = placeLeft(S(64, scale));
    out.subtitle = placeLeft(S(56, scale));

    int right = client.right - pad;
    out.fullscreen = RECT{right - btn, cy - btn / 2, right, cy + btn / 2};
    right -= btn + S(8, scale);
    if (!wrap) {
        out.next = RECT{right - S(64, scale), cy - btn / 2, right, cy + btn / 2};
        right -= S(64, scale) + S(8, scale);
        out.autonext = RECT{right - S(64, scale), cy - btn / 2, right, cy + btn / 2};
        right -= S(64, scale) + S(8, scale);
        out.quality = RECT{right - S(94, scale), cy - btn / 2, right, cy + btn / 2};
    } else {
        const int cy2 = cy + S(40, scale);
        int right2 = client.right - pad;
        auto placeRow2 = [&](int width) {
            RECT r{right2 - width, cy2 - btn / 2, right2, cy2 + btn / 2};
            right2 -= width + S(8, scale);
            return r;
        };
        out.next = placeRow2(S(64, scale));
        out.autonext = placeRow2(S(64, scale));
        out.quality = placeRow2(S(94, scale));
    }
}

Hit HitTest(const PlayerState& st, int x, int y) {
    if (st.controlsHidden) return Hit::None;
    RECT client{};
    GetClientRect(st.hwnd, &client);
    BarRects bar;
    ComputeBar(st, client, bar);
    auto inside = [&](const RECT& r) {
        return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
    };
    if (!inside(bar.bar)) return Hit::None;
    if (st.resumeHint && inside(bar.restart)) return Hit::Restart;
    if (inside(bar.play)) return Hit::Play;
    if (inside(bar.back10)) return Hit::Back;
    if (inside(bar.fwd10)) return Hit::Forward;
    if (inside(bar.mute)) return Hit::Mute;
    if (inside(bar.volume)) return Hit::Volume;
    if (inside(bar.rate)) return Hit::Rate;
    if (inside(bar.subtitle)) return Hit::Subtitle;
    if (inside(bar.audio)) return Hit::Audio;
    if (inside(bar.quality)) return Hit::Quality;
    if (inside(bar.autonext)) return Hit::AutoNext;
    if (inside(bar.next)) return Hit::Next;
    if (inside(bar.fullscreen)) return Hit::Fullscreen;
    RECT trackHit = bar.seekTrack;
    const float scale = DpiScaleOf(st.hwnd);
    trackHit.top -= S(10, scale);
    trackHit.bottom += S(10, scale);
    if (inside(trackHit)) return Hit::Track;
    return Hit::None;
}

void SeekTo(PlayerState* st, long long ms) {
    if (ms < 0) ms = 0;
    if (st->durationMs > 0 && ms > st->durationMs) ms = st->durationMs;
    if (st->ff) st->ff->Seek(ms);
    st->positionMs = ms;
    st->ended = false;
}

void CycleAudio(PlayerState* st) {
    if (!st->ff || st->audioTracks_.size() < 2) return;
    size_t current = 0;
    for (size_t i = 0; i < st->audioTracks_.size(); ++i)
        if (st->audioTracks_[i].streamIndex == st->audioIndex) current = i;
    const size_t next = (current + 1) % st->audioTracks_.size();
    st->audioIndex = st->audioTracks_[next].streamIndex;
    st->ff->SelectAudio(st->audioIndex);
}

void CycleQuality(PlayerState* st) {
    static const int kHeights[] = {0, 1080, 720, 480};
    int current = 0;
    for (int i = 0; i < 4; ++i)
        if (kHeights[i] == st->qualityHeight) current = i;
    st->qualityHeight = kHeights[(current + 1) % 4];
    if (st->ff) st->ff->SetMaxHeight(st->qualityHeight);
}

void CycleSubtitle(PlayerState* st) {
    if (!st->request.subtitleVtt.empty()) {
        st->subtitleOn = !st->subtitleOn;
        ApplySubtitleVisibility(st);
        return;
    }
    if (!st->ff || st->subtitleTracks_.empty()) {
        st->subtitleOn = !st->subtitleOn;
        ApplySubtitleVisibility(st);
        return;
    }
    int current = -1;
    for (size_t i = 0; i < st->subtitleTracks_.size(); ++i)
        if (st->subtitleTracks_[i].streamIndex == st->subtitleIndex)
            current = static_cast<int>(i);
    ++current;
    st->subtitleIndex = current < static_cast<int>(st->subtitleTracks_.size())
                            ? st->subtitleTracks_[static_cast<size_t>(current)].streamIndex
                            : -1;
    st->subtitleOn = st->subtitleIndex >= 0;
    st->ff->SelectSubtitle(st->subtitleIndex);
    ApplySubtitleVisibility(st);
}

void TogglePlay(PlayerState* st) {
    if (!st->ff) return;
    if (st->playing) {
        st->ff->Pause();
        st->playing = false;
    } else {
        st->ff->Play();
        st->playing = true;
    }
}

void SetRate(PlayerState* st, double rate) {
    st->rate = static_cast<float>(std::clamp(rate, 0.25, 4.0));
    if (st->ff) st->ff->SetRate(st->rate);
}

void CycleRate(PlayerState* st) {
    static const double kRates[] = {1.0, 1.25, 1.5, 2.0, 0.75};
    double next = 1.0;
    for (double r : kRates) {
        if (r > st->rate + 0.01) {
            next = r;
            break;
        }
    }
    if (st->rate >= 1.9) next = 0.75;
    SetRate(st, next);
}

void ApplyVolume(PlayerState* st, float delta) {
    if (!st->ff) return;
    st->volume = std::clamp(st->volume + delta, 0.0f, 100.0f);
    st->ff->SetVolume(st->volume / 100.0f);
    if (st->muted && st->volume > 0) {
        st->muted = false;
        st->ff->SetMuted(false);
    }
    if (st->volume <= 0) {
        st->muted = true;
        st->ff->SetMuted(true);
    }
}

void ToggleMute(PlayerState* st) {
    if (!st->ff) return;
    st->muted = !st->muted;
    st->ff->SetMuted(st->muted);
}

void ApplySubtitleVisibility(PlayerState* st) {
    if (st->overlay == nullptr) return;
    if (st->subtitleOn && st->mediaReady) {
        ShowWindow(st->overlay, SW_SHOWNA);
    } else {
        ShowWindow(st->overlay, SW_HIDE);
    }
    InvalidateRect(st->overlay, nullptr, FALSE);
}

/** 让字幕叠加窗跟随视频区域（屏幕坐标 + 压在播放器窗口之上） */
void UpdateOverlayWindow(PlayerState* st) {
    if (st->overlay == nullptr || st->videoHost == nullptr) return;
    RECT rc{};
    GetWindowRect(st->videoHost, &rc);
    const int width = rc.right - rc.left;
    const int height = rc.bottom - rc.top;
    if (width <= 0 || height <= 0) return;
    SetWindowPos(st->overlay, nullptr, rc.left, rc.top, width, height,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

void ToggleFullscreen(PlayerState* st) {
    if (st->hwnd == nullptr) return;
    if (!st->fullscreen) {
        st->placeBeforeFullscreen.length = sizeof(WINDOWPLACEMENT);
        GetWindowPlacement(st->hwnd, &st->placeBeforeFullscreen);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        GetMonitorInfo(MonitorFromWindow(st->hwnd, MONITOR_DEFAULTTONEAREST), &mi);
        SetWindowLongPtrW(st->hwnd, GWL_STYLE,
                          static_cast<LONG_PTR>(WS_POPUP | WS_VISIBLE | WS_CLIPCHILDREN));
        SetWindowPos(st->hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                     mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top,
                     SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
        st->fullscreen = true;
        ShowCursor(FALSE);
    } else {
        SetWindowLongPtrW(st->hwnd, GWL_STYLE,
                          static_cast<LONG_PTR>(WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN));
        SetWindowPlacement(st->hwnd, &st->placeBeforeFullscreen);
        SetWindowPos(st->hwnd, nullptr, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER |
                         SWP_FRAMECHANGED);
        st->fullscreen = false;
        ShowCursor(TRUE);
    }
    RECT client{};
    GetClientRect(st->hwnd, &client);
    const float scale = DpiScaleOf(st->hwnd);
    const int bar = st->fullscreen ? 0 : S(64, scale);
    const int videoHeight = std::max(0, static_cast<int>(client.bottom) - bar);
    SetWindowPos(st->videoHost, nullptr, 0, 0, client.right, videoHeight,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowPos(st->overlay, nullptr, 0, 0, client.right, videoHeight,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    InvalidateRect(st->hwnd, nullptr, FALSE);
}

void Report(PlayerState* st, bool ended, bool closed) {
    if (!st->onStatus) return;
    PlayerStatus status;
    status.positionMs = st->positionMs;
    status.durationMs = st->durationMs;
    status.ended = ended;
    status.closed = closed;
    try {
        st->onStatus(status);
    } catch (...) {
        // 回调不参与播放器生命周期
    }
}

void PaintButtonBackground(HDC dc, const RECT& rect, bool hovered) {
    if (!hovered) return;
    HBRUSH brush = CreateSolidBrush(kHover);
    HGDIOBJ old = SelectObject(dc, brush);
    HPEN pen = CreatePen(PS_NULL, 0, kHover);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    RoundRect(dc, rect.left, rect.top, rect.right, rect.bottom, 8, 8);
    SelectObject(dc, oldPen);
    SelectObject(dc, old);
    DeleteObject(pen);
    DeleteObject(brush);
}

void DrawPlayIcon(HDC dc, const RECT& rect, bool playing) {
    const int cx = (rect.left + rect.right) / 2;
    const int cy = (rect.top + rect.bottom) / 2;
    const float scale = (rect.bottom - rect.top) / 34.0f;
    const int size = S(8, scale);
    HBRUSH brush = CreateSolidBrush(kText);
    HGDIOBJ old = SelectObject(dc, brush);
    if (playing) {
        const int w = S(4, scale);
        Rectangle(dc, cx - size, cy - size, cx - size + w, cy + size);
        Rectangle(dc, cx + size - w, cy - size, cx + size, cy + size);
    } else {
        POINT pts[3] = {{cx - size + S(1, scale), cy - size},
                        {cx - size + S(1, scale), cy + size},
                        {cx + size, cy}};
        Polygon(dc, pts, 3);
    }
    SelectObject(dc, old);
    DeleteObject(brush);
}

void DrawVolumeIcon(HDC dc, const RECT& rect, bool muted) {
    const int cx = (rect.left + rect.right) / 2;
    const int cy = (rect.top + rect.bottom) / 2;
    const float scale = (rect.bottom - rect.top) / 34.0f;
    POINT pts[6] = {{cx - S(9, scale), cy - S(4, scale)},
                    {cx - S(4, scale), cy - S(4, scale)},
                    {cx + S(2, scale), cy - S(9, scale)},
                    {cx + S(2, scale), cy + S(9, scale)},
                    {cx - S(4, scale), cy + S(4, scale)},
                    {cx - S(9, scale), cy + S(4, scale)}};
    HBRUSH brush = CreateSolidBrush(kText);
    HGDIOBJ old = SelectObject(dc, brush);
    Polygon(dc, pts, 6);
    SelectObject(dc, old);
    DeleteObject(brush);
    if (!muted) {
        HPEN pen = CreatePen(PS_SOLID, S(2, scale), kText);
        HGDIOBJ oldPen = SelectObject(dc, pen);
        Arc(dc, cx + S(0, scale), cy - S(9, scale), cx + S(12, scale), cy + S(9, scale),
            cx + S(3, scale), cy - S(5, scale), cx + S(3, scale), cy + S(5, scale));
        SelectObject(dc, oldPen);
        DeleteObject(pen);
    } else {
        HPEN pen = CreatePen(PS_SOLID, S(2, scale), RGB(0xEF, 0x44, 0x44));
        HGDIOBJ oldPen = SelectObject(dc, pen);
        MoveToEx(dc, cx + S(1, scale), cy - S(6, scale), nullptr);
        LineTo(dc, cx + S(10, scale), cy + S(5, scale));
        SelectObject(dc, oldPen);
        DeleteObject(pen);
    }
}

void DrawFullscreenIcon(HDC dc, const RECT& rect) {
    const int cx = (rect.left + rect.right) / 2;
    const int cy = (rect.top + rect.bottom) / 2;
    const float scale = (rect.bottom - rect.top) / 34.0f;
    const int d = S(7, scale);
    HPEN pen = CreatePen(PS_SOLID, S(2, scale), kText);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    MoveToEx(dc, cx - d, cy - d / 2, nullptr);
    LineTo(dc, cx - d, cy - d);
    LineTo(dc, cx - d / 2, cy - d);
    MoveToEx(dc, cx + d, cy - d / 2, nullptr);
    LineTo(dc, cx + d, cy - d);
    LineTo(dc, cx + d / 2, cy - d);
    MoveToEx(dc, cx - d, cy + d / 2, nullptr);
    LineTo(dc, cx - d, cy + d);
    LineTo(dc, cx - d / 2, cy + d);
    MoveToEx(dc, cx + d, cy + d / 2, nullptr);
    LineTo(dc, cx + d, cy + d);
    LineTo(dc, cx + d / 2, cy + d);
    SelectObject(dc, oldPen);
    DeleteObject(pen);
}

void DrawTextCentered(HDC dc, const RECT& rect, const std::wstring& text,
                      COLORREF color, int size) {
    HFONT font = CreateFontW(-size, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                             L"Segoe UI");
    HGDIOBJ oldFont = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, color);
    RECT r = rect;
    DrawTextW(dc, text.c_str(), -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, oldFont);
    DeleteObject(font);
}

void PaintHeader(PlayerState* st, HDC dc, const RECT& client) {
    const float scale = DpiScaleOf(st->hwnd);
    const HeaderRects header = ComputeHeader(*st);

    HBRUSH bg = CreateSolidBrush(RGB(0x1B, 0x1E, 0x27));
    FillRect(dc, &header.bar, bg);
    DeleteObject(bg);

    SetBkMode(dc, TRANSPARENT);
    std::string title = st->request.title;
    if (title.size() > 80) title = title.substr(0, 80) + "…";
    HFONT font = CreateFontW(-S(15, scale), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                             L"Microsoft YaHei");
    HGDIOBJ oldFont = SelectObject(dc, font);
    SetTextColor(dc, kText);
    RECT r{S(14, scale), header.bar.top, client.right - S(14, scale), header.bar.bottom};
    DrawTextW(dc, W(title).c_str(), -1, &r,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(dc, oldFont);
    DeleteObject(font);
}

void PaintBar(PlayerState* st, HDC dc, const RECT& client) {
    const float scale = DpiScaleOf(st->hwnd);
    BarRects bar;
    ComputeBar(*st, client, bar);

    HBRUSH bg = CreateSolidBrush(kBarBg);
    FillRect(dc, &bar.bar, bg);
    DeleteObject(bg);
    HPEN line = CreatePen(PS_SOLID, 1, kBarLine);
    HGDIOBJ oldPen = SelectObject(dc, line);
    MoveToEx(dc, bar.bar.left, bar.bar.top, nullptr);
    LineTo(dc, bar.bar.right, bar.bar.top);
    SelectObject(dc, oldPen);
    DeleteObject(line);

    SetBkMode(dc, TRANSPARENT);
    // ---- 续播提示：已从上次位置继续 + 从头播放（随控制条一起隐藏）----
    if (st->resumeHint) {
        HFONT hintFont = CreateFontW(-S(12, scale), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                     DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                     ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                                     L"Microsoft YaHei");
        HGDIOBJ oldHintFont = SelectObject(dc, hintFont);
        SetTextColor(dc, RGB(0xD6, 0xDA, 0xE0));
        RECT tr = bar.hintText;
        DrawTextW(dc, L"已从上次位置继续", -1, &tr,
                  DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(dc, oldHintFont);
        DeleteObject(hintFont);
        HBRUSH rbg = CreateSolidBrush(RGB(0x33, 0x38, 0x44));
        HGDIOBJ oldR = SelectObject(dc, rbg);
        HPEN rpen = CreatePen(PS_NULL, 0, RGB(0, 0, 0));
        HGDIOBJ oldRPen = SelectObject(dc, rpen);
        RoundRect(dc, bar.restart.left, bar.restart.top, bar.restart.right, bar.restart.bottom,
                  10, 10);
        SelectObject(dc, oldRPen);
        SelectObject(dc, oldR);
        DeleteObject(rpen);
        DeleteObject(rbg);
        DrawTextCentered(dc, bar.restart, L"从头播放", kText, S(12, scale));
    }
    // ---- 上排：时间 + 进度 ----
    DrawTextCentered(dc, bar.curText,
                     W(FormatTime(st->dragging ? st->dragMs : st->positionMs)),
                     kTextDim, S(13, scale));
    DrawTextCentered(dc, bar.durText, W(FormatTime(st->durationMs)), kTextDim,
                     S(13, scale));
    {
        const int knob = S(6, scale);
        RECT track = bar.seekTrack;
        HBRUSH trackBrush = CreateSolidBrush(kTrack);
        HGDIOBJ old = SelectObject(dc, trackBrush);
        HPEN nullPen = CreatePen(PS_NULL, 0, kTrack);
        HGDIOBJ oldPen2 = SelectObject(dc, nullPen);
        RoundRect(dc, track.left, track.top, track.right, track.bottom, 6, 6);
        const long long shown = st->dragging ? st->dragMs : st->positionMs;
        double frac = st->durationMs > 0
                          ? static_cast<double>(shown) / static_cast<double>(st->durationMs)
                          : 0.0;
        frac = std::clamp(frac, 0.0, 1.0);
        const int fillRight =
            track.left + static_cast<int>((track.right - track.left) * frac);
        if (fillRight > track.left) {
            HBRUSH accent = CreateSolidBrush(kAccent);
            SelectObject(dc, accent);
            RoundRect(dc, track.left, track.top, fillRight, track.bottom, 6, 6);
            DeleteObject(accent);
        }
        SelectObject(dc, oldPen2);
        SelectObject(dc, old);
        DeleteObject(nullPen);
        DeleteObject(trackBrush);
        HBRUSH knobBrush = CreateSolidBrush(kText);
        HGDIOBJ oldKnob = SelectObject(dc, knobBrush);
        HPEN knobPen = CreatePen(PS_NULL, 0, kText);
        HGDIOBJ oldKnobPen = SelectObject(dc, knobPen);
        const int cy = (track.top + track.bottom) / 2;
        Ellipse(dc, fillRight - knob, cy - knob, fillRight + knob, cy + knob);
        SelectObject(dc, oldKnobPen);
        SelectObject(dc, oldKnob);
        DeleteObject(knobPen);
        DeleteObject(knobBrush);
    }

    // ---- 下排：按钮 ----
    PaintButtonBackground(dc, bar.play, st->hover == Hit::Play);
    DrawPlayIcon(dc, bar.play, st->playing);
    PaintButtonBackground(dc, bar.back10, st->hover == Hit::Back);
    DrawTextCentered(dc, bar.back10, L"−10s", kTextDim, S(12, scale));
    PaintButtonBackground(dc, bar.fwd10, st->hover == Hit::Forward);
    DrawTextCentered(dc, bar.fwd10, L"+10s", kTextDim, S(12, scale));
    PaintButtonBackground(dc, bar.mute, st->hover == Hit::Mute);
    DrawVolumeIcon(dc, bar.mute, st->muted || st->volume <= 0.5f);

    // 音量滑条
    {
        RECT slider = bar.volume;
        const int cy = (slider.top + slider.bottom) / 2;
        RECT groove{slider.left, cy - S(3, scale), slider.right, cy + S(3, scale)};
        HBRUSH grooveBrush = CreateSolidBrush(kTrack);
        HGDIOBJ old = SelectObject(dc, grooveBrush);
        HPEN nullPen = CreatePen(PS_NULL, 0, kTrack);
        HGDIOBJ oldPen = SelectObject(dc, nullPen);
        RoundRect(dc, groove.left, groove.top, groove.right, groove.bottom, 4, 4);
        const int fillRight =
            groove.left +
            static_cast<int>((groove.right - groove.left) * st->volume / 100.0f);
        if (fillRight > groove.left) {
            HBRUSH accent = CreateSolidBrush(kText);
            SelectObject(dc, accent);
            RoundRect(dc, groove.left, groove.top, fillRight, groove.bottom, 4, 4);
            DeleteObject(accent);
        }
        SelectObject(dc, oldPen);
        SelectObject(dc, old);
        DeleteObject(nullPen);
        DeleteObject(grooveBrush);
        HBRUSH knobBrush = CreateSolidBrush(kText);
        HGDIOBJ oldKnob = SelectObject(dc, knobBrush);
        HPEN knobPen = CreatePen(PS_NULL, 0, kText);
        HGDIOBJ oldKnobPen = SelectObject(dc, knobPen);
        Ellipse(dc, fillRight - S(5, scale), cy - S(5, scale), fillRight + S(5, scale),
                cy + S(5, scale));
        SelectObject(dc, oldKnobPen);
        SelectObject(dc, oldKnob);
        DeleteObject(knobPen);
        DeleteObject(knobBrush);
    }

    PaintButtonBackground(dc, bar.rate, st->hover == Hit::Rate);
    {
        char rateText[16];
        std::snprintf(rateText, sizeof(rateText), "%.2gx", st->rate);
        DrawTextCentered(dc, bar.rate, W(rateText), kText, S(12, scale));
    }

    // 音轨
    PaintButtonBackground(dc, bar.audio, st->hover == Hit::Audio);
    {
        std::string label = "音轨";
        if (!st->audioTracks_.empty()) {
            int index = 0;
            for (size_t i = 0; i < st->audioTracks_.size(); ++i)
                if (st->audioTracks_[i].streamIndex == st->audioIndex) index =
                    static_cast<int>(i);
            label += " " + std::to_string(index + 1) + "/" +
                     std::to_string(st->audioTracks_.size());
        }
        DrawTextCentered(dc, bar.audio, W(label),
                         st->audioTracks_.size() > 1 ? kText : kTextDim, S(11, scale));
    }

    // 字幕
    PaintButtonBackground(dc, bar.subtitle, st->hover == Hit::Subtitle);
    {
        std::string label = "字幕关";
        bool enabled = false;
        if (!st->request.subtitleVtt.empty()) {
            label = st->subtitleOn ? "外挂" : "字幕关";
            enabled = st->subtitleOn;
        } else if (st->subtitleIndex >= 0) {
            int index = 0;
            for (size_t i = 0; i < st->subtitleTracks_.size(); ++i)
                if (st->subtitleTracks_[i].streamIndex == st->subtitleIndex) index =
                    static_cast<int>(i);
            label = "字" + std::to_string(index + 1) + "/" +
                    std::to_string(st->subtitleTracks_.size());
            enabled = st->subtitleOn;
        }
        DrawTextCentered(dc, bar.subtitle, W(label), enabled ? kText : kTextDim,
                         S(11, scale));
    }

    // 画质 / 连播 / 下一集（集成在可隐藏控制条）
    PaintButtonBackground(dc, bar.quality, st->hover == Hit::Quality);
    {
        std::string qualityLabel =
            st->qualityHeight <= 0 ? "画质：原画"
                                   : "画质：" + std::to_string(st->qualityHeight) + "p";
        DrawTextCentered(dc, bar.quality, W(qualityLabel), kText, S(11, scale));
    }
    PaintButtonBackground(dc, bar.autonext, st->hover == Hit::AutoNext);
    DrawTextCentered(dc, bar.autonext, st->autoNext ? L"连播 ✓" : L"连播",
                     st->autoNext ? kText : kTextDim, S(11, scale));
    PaintButtonBackground(dc, bar.next, st->hasNext && st->hover == Hit::Next);
    DrawTextCentered(dc, bar.next, L"下一集", st->hasNext ? kText : kTextDim, S(11, scale));

    PaintButtonBackground(dc, bar.fullscreen, st->hover == Hit::Fullscreen);
    DrawFullscreenIcon(dc, bar.fullscreen);
}

std::string CurrentSubtitleText(const PlayerState& st) {
    if (!st.subtitleOn || st.cues.empty() || !st.mediaReady) return {};
    std::string text;
    const long long pos = st.positionMs;
    for (const auto& cue : st.cues) {
        if (pos < cue.startMs || pos >= cue.endMs) continue;
        if (!text.empty()) text += "\n";
        text += cue.text;
    }
    return text;
}

void PaintOverlay(PlayerState* st, HDC dc) {
    RECT client{};
    GetClientRect(st->overlay, &client);
    if (std::getenv("LINAS_PLAYER_OVERLAY_DEBUG") != nullptr) {
        HBRUSH debugBrush = CreateSolidBrush(RGB(180, 30, 30));
        FillRect(dc, &client, debugBrush);
        DeleteObject(debugBrush);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        DrawTextW(dc, L"OVERLAY", -1, &client, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        return;
    }
    // 色键背景：洋红全透明
    HBRUSH keyBrush = CreateSolidBrush(kKeyColor);
    FillRect(dc, &client, keyBrush);
    DeleteObject(keyBrush);

    if (!st->mediaReady) {
        std::string message = !st->errorText.empty()
                                  ? st->errorText
                                  : (st->loadingText.empty() ? "正在加载…"
                                                             : st->loadingText);
        const float scale = DpiScaleOf(st->hwnd);
        HFONT font = CreateFontW(-S(20, scale), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                                 L"Microsoft YaHei");
        HGDIOBJ oldFont = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, st->errorText.empty() ? kTextDim : RGB(0xF0, 0x71, 0x71));
        RECT r = client;
        r.left += S(40, scale);
        r.right -= S(40, scale);
        DrawTextW(dc, W(message).c_str(), -1, &r,
                  DT_CENTER | DT_VCENTER | DT_WORDBREAK | DT_NOPREFIX);
        SelectObject(dc, oldFont);
        DeleteObject(font);
        return;
    }

    std::string text;
    std::vector<FfPlayer::BitmapCue> bitmaps;
    if (!st->request.subtitleVtt.empty()) {
        text = CurrentSubtitleText(*st);
    } else if (st->ff != nullptr) {
        st->ff->SnapshotSubtitles(st->positionMs, text, bitmaps);
    }
    if (!st->subtitleOn && st->request.subtitleVtt.empty()) {
        text.clear();
        bitmaps.clear();
    }
    if (!bitmaps.empty() && st->ff != nullptr) {
        const int vw = std::max(1, st->ff->VideoWidth());
        const int vh = std::max(1, st->ff->VideoHeight());
        const int cw = static_cast<int>(client.right);
        const int ch = static_cast<int>(client.bottom);
        int tw = cw;
        int th = static_cast<int>(static_cast<long long>(cw) * vh / vw);
        if (th > ch) {
            th = ch;
            tw = static_cast<int>(static_cast<long long>(ch) * vw / vh);
        }
        if (st->qualityHeight > 0 && th > st->qualityHeight) {
            th = st->qualityHeight;
            tw = static_cast<int>(static_cast<long long>(th) * vw / vh);
        }
        const int ox = (cw - tw) / 2;
        const int oy = (ch - th) / 2;
        for (const auto& cue : bitmaps) {
            if (cue.w <= 0 || cue.h <= 0 ||
                cue.argb.size() != static_cast<size_t>(cue.w) * cue.h)
                continue;
            BITMAPINFO info{};
            info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            info.bmiHeader.biWidth = cue.w;
            info.bmiHeader.biHeight = -cue.h;
            info.bmiHeader.biPlanes = 1;
            info.bmiHeader.biBitCount = 32;
            info.bmiHeader.biCompression = BI_RGB;
            void* bits = nullptr;
            HDC memoryDc = CreateCompatibleDC(dc);
            HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
            if (memoryDc != nullptr && bitmap != nullptr && bits != nullptr) {
                std::memcpy(bits, cue.argb.data(), cue.argb.size() * 4);
                HGDIOBJ oldBitmap = SelectObject(memoryDc, bitmap);
                const int dx = ox + static_cast<int>(static_cast<long long>(cue.x) * tw / vw);
                const int dy = oy + static_cast<int>(static_cast<long long>(cue.y) * th / vh);
                const int dw = static_cast<int>(static_cast<long long>(cue.w) * tw / vw);
                const int dh = static_cast<int>(static_cast<long long>(cue.h) * th / vh);
                BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
                AlphaBlend(dc, dx, dy, dw, dh, memoryDc, 0, 0, cue.w, cue.h, blend);
                SelectObject(memoryDc, oldBitmap);
            }
            if (bitmap != nullptr) DeleteObject(bitmap);
            if (memoryDc != nullptr) DeleteDC(memoryDc);
        }
    }
    if (text.empty() && bitmaps.empty() && !st->nextCard) return;

    // 「下一集」卡片（居中）
    if (st->nextCard) {
        const float scale = DpiScaleOf(st->hwnd);
        const int cardW = S(340, scale);
        const int cardH = S(150, scale);
        const int cx = (client.right - cardW) / 2;
        const int cy = (client.bottom - cardH) / 2;
        RECT card{cx, cy, cx + cardW, cy + cardH};
        HBRUSH bg = CreateSolidBrush(RGB(0x1B, 0x1E, 0x27));
        HGDIOBJ old = SelectObject(dc, bg);
        HPEN pen = CreatePen(PS_NULL, 0, RGB(0, 0, 0));
        HGDIOBJ oldPen = SelectObject(dc, pen);
        RoundRect(dc, card.left, card.top, card.right, card.bottom, 12, 12);
        SelectObject(dc, oldPen);
        SelectObject(dc, old);
        DeleteObject(pen);
        DeleteObject(bg);

        SetBkMode(dc, TRANSPARENT);
        std::wstring titleText = L"下一集";
        if (st->nextCountdown > 0)
            titleText += L"（" + std::to_wstring(st->nextCountdown) + L"s 后自动播放）";
        {
            HFONT font = CreateFontW(-S(15, scale), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE,
                                     FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                     CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                     DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei");
            HGDIOBJ oldFont = SelectObject(dc, font);
            SetTextColor(dc, kText);
            RECT r{card.left + S(18, scale), card.top + S(14, scale),
                   card.right - S(18, scale), card.top + S(44, scale)};
            DrawTextW(dc, titleText.c_str(), -1, &r,
                      DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(dc, oldFont);
            DeleteObject(font);
        }
        const int btnH = S(32, scale);
        const int btnY = card.bottom - S(18, scale) - btnH;
        RECT playRect{card.left + S(18, scale), btnY, card.left + S(148, scale),
                      btnY + btnH};
        RECT cancelRect{card.right - S(108, scale), btnY, card.right - S(18, scale),
                        btnY + btnH};
        st->nextPlayRect = playRect;
        st->nextCancelRect = cancelRect;
        auto drawBtn = [&](const RECT& rect, const wchar_t* label, bool accent) {
            HBRUSH brush =
                CreateSolidBrush(accent ? RGB(0x2E, 0x7C, 0xF6) : RGB(0x39, 0x3F, 0x4B));
            HGDIOBJ old = SelectObject(dc, brush);
            HPEN pen = CreatePen(PS_NULL, 0, RGB(0, 0, 0));
            HGDIOBJ oldPen = SelectObject(dc, pen);
            RoundRect(dc, rect.left, rect.top, rect.right, rect.bottom, 8, 8);
            SelectObject(dc, oldPen);
            SelectObject(dc, old);
            DeleteObject(pen);
            DeleteObject(brush);
            HFONT font = CreateFontW(-S(13, scale), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                     DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                     CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                     DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei");
            HGDIOBJ oldFont = SelectObject(dc, font);
            SetTextColor(dc, RGB(0xFF, 0xFF, 0xFF));
            DrawTextW(dc, label, -1, const_cast<LPRECT>(&rect),
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            SelectObject(dc, oldFont);
            DeleteObject(font);
        };
        drawBtn(playRect, L"立即播放", true);
        drawBtn(cancelRect, L"取消", false);
    }

    const float scale = DpiScaleOf(st->hwnd);
    const int fontSize = std::max(S(18, scale), static_cast<int>(client.bottom) / 26);
    HFONT font = CreateFontW(-fontSize, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                             L"Microsoft YaHei");
    HGDIOBJ oldFont = SelectObject(dc, font);
    SetBkMode(dc, TRANSPARENT);

    RECT area = client;
    area.left += client.right / 10;
    area.right -= client.right / 10;
    area.top = client.bottom - (client.bottom / 5);
    area.bottom -= S(8, scale);
    const std::wstring wide = W(text);
    // 先量高度，保证多行字幕都容纳
    RECT measure = area;
    DrawTextW(dc, wide.c_str(), -1, &measure,
              DT_CENTER | DT_WORDBREAK | DT_CALCRECT | DT_NOPREFIX);
    const int height = measure.bottom - measure.top;
    RECT drawRect = area;
    drawRect.top = area.bottom - height;
    if (drawRect.top < 0) drawRect.top = 0;

    // 黑描边（8 向偏移）再画白字，保证亮画面上也清楚
    SetTextColor(dc, RGB(0, 0, 0));
    for (int dx = -2; dx <= 2; dx += 2) {
        for (int dy = -2; dy <= 2; dy += 2) {
            if (dx == 0 && dy == 0) continue;
            RECT r = drawRect;
            OffsetRect(&r, dx, dy);
            DrawTextW(dc, wide.c_str(), -1, &r,
                      DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
        }
    }
    SetTextColor(dc, RGB(0xFF, 0xFF, 0xFF));
    DrawTextW(dc, wide.c_str(), -1, &drawRect, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);

    SelectObject(dc, oldFont);
    DeleteObject(font);
}

void UpdateMediaState(PlayerState* st) {
    if (!st->ff) return;
    if (!st->dragging) {
        const long long pos = st->ff->PositionMs();
        if (pos >= 0) st->positionMs = pos;
    }
    const long long duration = st->ff->DurationMs();
    if (duration > 0) st->durationMs = duration;
    if (st->ff->Failed()) {
        st->errorText = st->ff->Error().empty() ? "播放失败" : st->ff->Error();
    }
}

void OnEnded(PlayerState* st) {
    if (st->ended) return;
    st->ended = true;
    st->playing = false;
    if (st->durationMs > 0) st->positionMs = st->durationMs;
    Report(st, true, false);
    st->tick = 0;
    if (st->hasNext) {
        // web 同款「下一集」卡片（连播时 5 秒倒计时）
        st->nextCard = true;
        st->nextCountdown = st->autoNext ? 5 : -1;
        st->nextCountdownMs = 0;
    }
    InvalidateRect(st->hwnd, nullptr, FALSE);
    if (st->overlay != nullptr) InvalidateRect(st->overlay, nullptr, FALSE);
}

void TriggerNext(PlayerState* st) {
    st->nextCard = false;
    if (st->request.onNextEpisode) st->request.onNextEpisode();
    PostMessageW(st->hwnd, WM_CLOSE, 0, 0);
}

void HandleTimer(PlayerState* st) {
    if (!st->ff) return;
    UpdateMediaState(st);
    ++st->tick;
    if (st->tick == 1) {
        LRI("player: 引擎启动 duration=%lldms video=%dx%d audioTracks=%zu subTracks=%zu",
            st->ff->DurationMs(), st->ff->VideoWidth(), st->ff->VideoHeight(),
            st->audioTracks_.size(), st->subtitleTracks_.size());
    }
    if (st->tick % 4 == 0 && st->overlay != nullptr && st->mediaReady) {
        UpdateOverlayWindow(st);
    }
    if (!st->ended && st->ff->Ended()) {
        OnEnded(st);
    }
    st->positionMs = st->ff->PositionMs();
    if (st->positionMs > 0) st->mediaReady = true;
    if (!st->mediaReady && st->errorText.empty() &&
        GetTickCount64() - st->loadStartTick > 30000) {
        st->errorText = "加载超时：无法从服务器获取视频流";
    }
    if (st->mediaReady && !st->ended) {
        const long long diff = st->positionMs - st->lastReportMs;
        if (st->playing && (diff >= 4000 || diff <= -4000)) {
            st->lastReportMs = st->positionMs;
            Report(st, false, false);
        }
    }
    // 连播倒计时
    if (st->nextCard && st->nextCountdown > 0) {
        st->nextCountdownMs += 250;
        if (st->nextCountdownMs >= 1000) {
            st->nextCountdownMs -= 1000;
            --st->nextCountdown;
            if (st->nextCountdown <= 0) {
                TriggerNext(st);
                return;
            }
        }
    }
    // 控制条自动隐藏（播放中鼠标静止 2.6s）
    const bool hidden = st->playing && !st->dragging && !st->ended &&
                        GetTickCount64() - st->lastMouseTick > 2600;
    if (hidden != st->controlsHidden) {
        st->controlsHidden = hidden;
        LayoutChildren(st);
    }
    InvalidateRect(st->hwnd, nullptr, FALSE);
    if (st->overlay != nullptr) InvalidateRect(st->overlay, nullptr, FALSE);
}

void LayoutChildren(PlayerState* st) {
    RECT client{};
    GetClientRect(st->hwnd, &client);
    const float scale = DpiScaleOf(st->hwnd);
    const int headerH = st->fullscreen ? 0 : S(44, scale);
    const int barHeight = (st->fullscreen || st->controlsHidden)
                              ? 0 : BarHeightFor(*st, client, scale);
    const int top = st->fullscreen ? 0 : headerH;
    const int videoHeight =
        std::max(0, static_cast<int>(client.bottom) - top - barHeight);
    SetWindowPos(st->videoHost, nullptr, 0, top, client.right, videoHeight,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    UpdateOverlayWindow(st);
}
PlayerState* StateOf(HWND hwnd) {
    return reinterpret_cast<PlayerState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
}

LRESULT CALLBACK VideoHostProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    PlayerState* st = StateOf(hwnd);
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_SETCURSOR:
        if (LOWORD(lparam) == HTCLIENT) {
            SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32512)));
            return TRUE;
        }
        break;
    case WM_LBUTTONDOWN:
        if (st == nullptr) return 0;
        SetFocus(GetParent(hwnd));
        if (st->nextCard) {
            const POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
            auto in = [&](const RECT& r) {
                return pt.x >= r.left && pt.x <= r.right && pt.y >= r.top &&
                       pt.y <= r.bottom;
            };
            if (in(st->nextPlayRect)) {
                TriggerNext(st);
                return 0;
            }
            if (in(st->nextCancelRect)) {
                st->nextCard = false;
                st->nextCountdown = -1;
                if (st->overlay != nullptr) InvalidateRect(st->overlay, nullptr, FALSE);
                return 0;
            }
        }
        // 单击延迟判定（区分双击全屏）
        if (!st->clickPendingToggle) {
            st->clickPendingToggle = true;
            SetTimer(hwnd, kClickTimerId, 220, nullptr);
        }
        return 0;
    case WM_LBUTTONDBLCLK:
        if (st == nullptr) return 0;
        if (st->clickPendingToggle) {
            st->clickPendingToggle = false;
            KillTimer(hwnd, kClickTimerId);
        }
        ToggleFullscreen(st);
        return 0;
    case WM_TIMER:
        if (st != nullptr && wparam == kClickTimerId && st->clickPendingToggle) {
            st->clickPendingToggle = false;
            KillTimer(hwnd, kClickTimerId);
            TogglePlay(st);
        }
        return 0;
    case WM_MOUSEMOVE:
        if (st != nullptr) {
            st->lastMouseTick = GetTickCount64();
            if (st->controlsHidden) {
                st->controlsHidden = false;
                LayoutChildren(st);
                InvalidateRect(st->hwnd, nullptr, FALSE);
            }
        }
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

LRESULT CALLBACK OverlayProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == WM_NCCREATE) return TRUE;
    PlayerState* st = StateOf(GetParent(hwnd));
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        if (st != nullptr) PaintOverlay(st, dc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

LRESULT CALLBACK PlayerProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    PlayerState* st = StateOf(hwnd);
    switch (msg) {
    case WM_NCCREATE: {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                          reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        return TRUE;
    }
    case WM_CREATE:
        return 0;
    case WM_SIZE:
        if (st != nullptr && st->videoHost != nullptr) LayoutChildren(st);
        return 0;
    case WM_MOVE:
        if (st != nullptr) UpdateOverlayWindow(st);
        return 0;
    case WM_SHOWWINDOW:
        if (st != nullptr && wparam != 0) ApplySubtitleVisibility(st);
        return 0;
    case WM_GETMINMAXINFO: {
        auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
        const float scale = DpiScaleOf(hwnd);
        info->ptMinTrackSize.x = S(560, scale);
        info->ptMinTrackSize.y = S(360, scale);
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        RECT client{};
        GetClientRect(hwnd, &client);
        HBRUSH black = CreateSolidBrush(RGB(9, 10, 13));
        FillRect(dc, &client, black);
        DeleteObject(black);
        if (st != nullptr) {
            PaintHeader(st, dc, client);
            if (!st->controlsHidden) PaintBar(st, dc, client);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_TIMER:
        if (st == nullptr) return 0;
        if (wparam == kTimerId) {
            HandleTimer(st);
        }
        return 0;
    case WM_MOUSEMOVE: {
        if (st == nullptr) return 0;
        const int x = GET_X_LPARAM(lparam);
        const int y = GET_Y_LPARAM(lparam);
        st->lastMouseTick = GetTickCount64();
        if (st->volumeDragging) {
            RECT client{};
            GetClientRect(hwnd, &client);
            BarRects bar;
            ComputeBar(*st, client, bar);
            const int width =
                std::max(1, static_cast<int>(bar.volume.right - bar.volume.left));
            const float ratio = std::clamp(
                static_cast<float>(x - bar.volume.left) / width, 0.0f, 1.0f);
            st->volume = ratio * 100.0f;
            if (st->ff) st->ff->SetVolume(st->volume / 100.0f);
            if (st->muted && st->volume > 0) {
                st->muted = false;
                if (st->ff) st->ff->SetMuted(false);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (st->dragging) {
            RECT client{};
            GetClientRect(hwnd, &client);
            BarRects bar;
            ComputeBar(*st, client, bar);
            const int width = std::max(1, static_cast<int>(bar.seekTrack.right - bar.seekTrack.left));
            double frac = static_cast<double>(x - bar.seekTrack.left) / width;
            frac = std::clamp(frac, 0.0, 1.0);
            st->dragMs = static_cast<long long>(frac * static_cast<double>(st->durationMs));
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        const Hit hit = HitTest(*st, x, y);
        if (hit != st->hover) {
            st->hover = hit;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        // 全屏时短暂显示光标
        if (st->fullscreen) ShowCursor(TRUE);
        return 0;
    }
    case WM_SETCURSOR:
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    case WM_LBUTTONDOWN: {
        if (st == nullptr) return 0;
        SetFocus(hwnd);
        st->lastMouseTick = GetTickCount64();
        const int x = GET_X_LPARAM(lparam);
        const int y = GET_Y_LPARAM(lparam);
        const Hit hit = HitTest(*st, x, y);
        switch (hit) {
        case Hit::Play:
            TogglePlay(st);
            break;
        case Hit::Mute:
            ToggleMute(st);
            break;
        case Hit::Rate:
            CycleRate(st);
            break;
        case Hit::Subtitle:
            CycleSubtitle(st);
            break;
        case Hit::Audio:
            CycleAudio(st);
            break;
        case Hit::Quality:
            CycleQuality(st);
            break;
        case Hit::AutoNext:
            st->autoNext = !st->autoNext;
            break;
        case Hit::Next:
            if (st->hasNext) TriggerNext(st);
            break;
        case Hit::Restart:
            if (st->resumeHint) {
                SeekTo(st, 0);
                st->resumeHint = false;
                LayoutChildren(st);
                if (st->overlay != nullptr) InvalidateRect(st->overlay, nullptr, FALSE);
            }
            break;
        case Hit::Fullscreen:
            ToggleFullscreen(st);
            break;
        case Hit::Back:
            SeekTo(st, st->positionMs - 10000);
            break;
        case Hit::Forward:
            SeekTo(st, st->positionMs + 10000);
            break;
        case Hit::Volume:
            st->volumeDragging = true;
            SetCapture(hwnd);
            SendMessageW(hwnd, WM_MOUSEMOVE, 0, lparam);
            break;
        case Hit::Track: {
            st->dragging = true;
            SetCapture(hwnd);
            RECT client{};
            GetClientRect(hwnd, &client);
            BarRects bar;
            ComputeBar(*st, client, bar);
            const int width =
                std::max(1, static_cast<int>(bar.seekTrack.right - bar.seekTrack.left));
            double frac = static_cast<double>(x - bar.seekTrack.left) / width;
            frac = std::clamp(frac, 0.0, 1.0);
            st->dragMs = static_cast<long long>(frac * static_cast<double>(st->durationMs));
            break;
        }
        default:
            break;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    case WM_LBUTTONUP:
        if (st != nullptr && st->dragging) {
            st->dragging = false;
            ReleaseCapture();
            SeekTo(st, st->dragMs);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        if (st != nullptr && st->volumeDragging) {
            st->volumeDragging = false;
            ReleaseCapture();
        }
        return 0;
    case WM_LBUTTONDBLCLK:
        if (st != nullptr) ToggleFullscreen(st);
        return 0;
    case WM_KEYDOWN: {
        if (st == nullptr) return 0;
        const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        const long long step = shift ? 60000 : 10000;
        switch (wparam) {
        case VK_SPACE:
            TogglePlay(st);
            break;
        case VK_LEFT:
            SeekTo(st, st->positionMs - step);
            break;
        case VK_RIGHT:
            SeekTo(st, st->positionMs + step);
            break;
        case VK_UP:
            ApplyVolume(st, 5.0f);
            break;
        case VK_DOWN:
            ApplyVolume(st, -5.0f);
            break;
        case 'M':
            ToggleMute(st);
            break;
        case 'F':
        case VK_RETURN:
            ToggleFullscreen(st);
            break;
        case 'S':
            CycleSubtitle(st);
            break;
        case 'A':
            CycleAudio(st);
            break;
        case 'Q':
            CycleQuality(st);
            break;
        case 'N':
            if (st->hasNext) TriggerNext(st);
            break;
        case 'R':
            SeekTo(st, 0);
            if (st->resumeHint) {
                st->resumeHint = false;
                LayoutChildren(st);
            }
            break;
        case VK_OEM_PLUS:
            SetRate(st, st->rate + 0.25f);
            break;
        case VK_OEM_MINUS:
            SetRate(st, st->rate - 0.25f);
            break;
        case VK_ESCAPE:
            if (st->fullscreen)
                ToggleFullscreen(st);
            else
                PostMessageW(hwnd, WM_CLOSE, 0, 0);
            break;
        default:
            return 0;
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        if (st->overlay != nullptr) InvalidateRect(st->overlay, nullptr, FALSE);
        return 0;
    }
    case WM_CLOSE: {
        if (st != nullptr) {
            KillTimer(hwnd, kTimerId);
            UpdateMediaState(st);
            if (!st->closedReported) {
                st->closedReported = true;
                Report(st, st->ended, true);
            }
        }
        DestroyWindow(hwnd);
        return 0;
    }
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

void RegisterClasses() {
    static std::once_flag flag;
    std::call_once(flag, [] {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
        wc.lpfnWndProc = PlayerProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        wc.hbrBackground = nullptr;
        wc.lpszClassName = kWindowClass;
        const ATOM playerAtom = RegisterClassExW(&wc);

        WNDCLASSEXW oc{};
        oc.cbSize = sizeof(oc);
        oc.style = CS_HREDRAW | CS_VREDRAW;
        oc.lpfnWndProc = OverlayProc;
        oc.hInstance = GetModuleHandleW(nullptr);
        oc.hbrBackground = nullptr;
        oc.lpszClassName = kOverlayClass;
        const ATOM overlayAtom = RegisterClassExW(&oc);

        WNDCLASSEXW vc{};
        vc.cbSize = sizeof(vc);
        vc.style = CS_HREDRAW | CS_VREDRAW;
        vc.lpfnWndProc = [](HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) -> LRESULT {
            if (msg == WM_ERASEBKGND) return 1;
            if (msg == WM_PAINT) {
                PAINTSTRUCT ps;
                BeginPaint(hwnd, &ps);
                EndPaint(hwnd, &ps);
                return 0;
            }
            return DefWindowProcW(hwnd, msg, wparam, lparam);
        };
        vc.hInstance = GetModuleHandleW(nullptr);
        vc.hbrBackground = nullptr;
        vc.lpszClassName = kVideoClass;
        const ATOM videoAtom = RegisterClassExW(&vc);
        if (playerAtom == 0 || overlayAtom == 0)
            LRE("player: RegisterClass 失败 player=%u overlay=%u err=%lu", playerAtom,
                overlayAtom, static_cast<unsigned long>(GetLastError()));
        (void)videoAtom;
    });
}

void PlayerThread(PlayerRequest request, PlayerStatusFn onStatus) {
    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    auto state = std::make_shared<PlayerState>();
    state->request = std::move(request);
    state->onStatus = std::move(onStatus);
    state->durationMs = state->request.durationMs;
    state->cues = ParseVtt(state->request.subtitleVtt);
    LRI("player: 字幕轨 %zu 条（原始 %zu 字节）", state->cues.size(),
        state->request.subtitleVtt.size());
    state->loadStartTick = GetTickCount64();

    RegisterClasses();
    const std::wstring title = W(state->request.title) + L" — Linas 播放器";
    HWND hwnd = CreateWindowExW(0, kWindowClass, title.c_str(),
                                WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT,
                                CW_USEDEFAULT, 1280, 720, nullptr, nullptr,
                                GetModuleHandleW(nullptr), state.get());
    if (hwnd == nullptr) {
        if (state->onStatus) {
            PlayerStatus status;
            status.closed = true;
            state->onStatus(status);
        }
        if (SUCCEEDED(co)) CoUninitialize();
        return;
    }
    state->hwnd = hwnd;

    // 视频承载窗口（MediaEngine 渲染模式直接画到这个 HWND）
    state->videoHost = CreateWindowExW(0, kVideoClass, L"",
                                       WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN, 0, 0, 0,
                                       0, hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    SetWindowLongPtrW(state->videoHost, GWLP_USERDATA,
                      reinterpret_cast<LONG_PTR>(state.get()));
    // 字幕叠加窗口：独立的分层弹出窗（MediaEngine 视频面由 DWM 合成，
    // GDI 子窗口会被盖住；弹出窗按所有权压在播放器上方，随窗口移动）。
    state->overlay = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        kOverlayClass, L"", WS_POPUP, 0, 0, 0, 0, hwnd, nullptr, GetModuleHandleW(nullptr),
        nullptr);
    const DWORD overlayError = GetLastError();
    if (state->overlay == nullptr) {
        LRE("player: 字幕叠加窗口创建失败 err=%lu", static_cast<unsigned long>(overlayError));
    }
    SetLayeredWindowAttributes(state->overlay, kKeyColor, 255, LWA_COLORKEY);
    LRI("player: videoHost=%p overlay=%p lastErr=%lu", state->videoHost, state->overlay,
        static_cast<unsigned long>(GetLastError()));
    LayoutChildren(state.get());

    // 优先让 FFmpeg 直连 http(s)（自签证书在 ffplayer 中跳过校验）；
    // LINAS_PLAYER_RELAY=1 或直连失败时退回本地中继。
    const bool forceRelay = std::getenv("LINAS_PLAYER_RELAY") != nullptr;
    bool usingRelay = false;
    if (forceRelay) {
        usingRelay = state->proxy.start(state->request.streamUrl);
        if (!usingRelay) LRE("player: 本地中继启动失败");
    }

    state->ff = std::make_unique<FfPlayer>();
    std::string ffError;
    std::string mediaUrl =
        usingRelay ? state->proxy.localUrl() : state->request.streamUrl;
    LRI("player: 媒体地址 %s（%s）", mediaUrl.c_str(), usingRelay ? "中继" : "直连");
    bool opened = state->ff->Open(mediaUrl, state->videoHost, ffError);
    if (!opened && !usingRelay) {
        // 直连失败（TLS/网关不支持持久连接等）→ 本地中继再试一次
        state->ff->Close();
        if (state->proxy.start(state->request.streamUrl)) {
            usingRelay = true;
            mediaUrl = state->proxy.localUrl();
            LRI("player: 直连失败，改用中继 %s（原因：%s）", mediaUrl.c_str(),
                ffError.c_str());
            opened = state->ff->Open(mediaUrl, state->videoHost, ffError);
        }
    }
    if (!opened) {
        state->errorText = ffError.empty() ? "打开视频流失败" : ffError;
        LRE("player: FFmpeg 打开失败：%s", state->errorText.c_str());
    } else {
        state->audioTracks_ = state->ff->AudioTracks();
        state->subtitleTracks_ = state->ff->SubtitleTracks();
        state->audioIndex = state->request.audioStream >= 0
                                ? state->request.audioStream
                                : (state->audioTracks_.empty()
                                       ? -1
                                       : state->audioTracks_.front().streamIndex);
        if (state->request.audioStream >= 0)
            state->ff->SelectAudio(state->request.audioStream);

        int subtitleStream = state->request.subtitleStream;
        if (subtitleStream < 0 && state->request.subtitleVtt.empty()) {
            for (const auto& track : state->subtitleTracks_) {
                std::string label = track.label;
                for (char& c : label)
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (label.find("chi") != std::string::npos ||
                    label.find("zho") != std::string::npos ||
                    label.find("zh") != std::string::npos ||
                    label.find("中文") != std::string::npos ||
                    label.find("简") != std::string::npos ||
                    label.find("繁") != std::string::npos) {
                    subtitleStream = track.streamIndex;
                    break;
                }
            }
        }
        state->subtitleIndex = subtitleStream;
        state->subtitleOn = subtitleStream >= 0 || !state->request.subtitleVtt.empty();
        state->ff->SelectSubtitle(subtitleStream);
        state->ff->SetVolume(state->volume / 100.0f);
        state->ff->SetMuted(state->muted);
        state->ff->SetMaxHeight(state->request.maxHeight);
        state->qualityHeight = state->request.maxHeight;
        if (state->request.startMs > 0) {
            state->ff->Seek(state->request.startMs);
            state->resumeHint = true;
            state->resumeMs = state->request.startMs;
        }
        state->autoNext = state->request.autoNext;
        state->hasNext = state->request.hasNext;
        state->lastMouseTick = GetTickCount64();
        state->ff->Play();
        state->playing = true;
        state->started = true;
        const long long duration = state->ff->DurationMs();
        if (duration > 0)
            state->durationMs = duration;
        else if (state->request.durationMs > 0)
            state->durationMs = state->request.durationMs;
        state->mediaReady = state->durationMs > 0;
        ApplySubtitleVisibility(state.get());
        LayoutChildren(state.get());
        LRI("player: 引擎就绪 duration=%lldms video=%dx%d audio=%zu sub=%zu", duration,
            state->ff->VideoWidth(), state->ff->VideoHeight(), state->audioTracks_.size(),
            state->subtitleTracks_.size());
    }

    SetTimer(hwnd, kTimerId, 250, nullptr);
    SetWindowTextW(hwnd, title.c_str());
    ShowWindow(hwnd, SW_SHOW);
    SetFocus(hwnd);
    LRI("player: 窗口已显示（标题长度 %d）", GetWindowTextLengthW(hwnd));

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // 清理
    if (state->ff) {
        state->ff->Close();
        state->ff.reset();
    }
    state->proxy.stop();
    if (SUCCEEDED(co)) CoUninitialize();
}

} // namespace

void PlayVideo(const PlayerRequest& req, PlayerStatusFn onStatus) {
    PlayerRequest copy = req;
    std::thread([req = std::move(copy), onStatus = std::move(onStatus)]() mutable {
        PlayerThread(std::move(req), std::move(onStatus));
    }).detach();
}

struct MediaRelay::Impl {
    StreamProxy proxy;
};

MediaRelay::MediaRelay() : impl_(std::make_unique<Impl>()) {}
MediaRelay::~MediaRelay() { if (impl_) impl_->proxy.stop(); }
bool MediaRelay::start(const std::string& upstreamUrl) {
    return impl_ && impl_->proxy.start(upstreamUrl);
}
std::string MediaRelay::localUrl() const {
    return impl_ ? impl_->proxy.localUrl() : std::string();
}
void MediaRelay::stop() {
    if (impl_) impl_->proxy.stop();
}

} // namespace linas

#else // !_WIN32

#include "player.h"

namespace linas {
void PlayVideo(const PlayerRequest&, PlayerStatusFn onStatus) {
    if (onStatus) {
        PlayerStatus status;
        status.closed = true;
        onStatus(status);
    }
}
struct MediaRelay::Impl {};
MediaRelay::MediaRelay() : impl_(std::make_unique<Impl>()) {}
MediaRelay::~MediaRelay() = default;
bool MediaRelay::start(const std::string&) { return false; }
std::string MediaRelay::localUrl() const { return {}; }
void MediaRelay::stop() {}
} // namespace linas

#endif

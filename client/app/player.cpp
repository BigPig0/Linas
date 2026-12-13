/**
 * @file player.cpp
 * @brief 内置视频播放器：本地 HTTPS 中继 + Media Foundation（MediaEngine 渲染模式）
 *
 * 为什么要本地中继：服务端部署常用自签证书（隧道只放行 OpenSSL 指纹），
 * Media Foundation 的网络源会校验证书并直接失败；这里在 127.0.0.1 起一个
 * 极简单线程 HTTP 服务，把播放器的 Range 请求转发到上游 HTTPS（跳过证书校验），
 * 再把响应原样回传（含 Content-Range / Transfer-Encoding），MediaEngine 即按
 * 普通本地 HTTP 流播放，拖动进度条也能正常 Range 请求。
 *
 * 渲染用 MediaEngine 的 PLAYBACK_HWND 模式（DWM 合成视频面，自带音频输出），
 * 字幕用独立的分层弹出窗压在视频上方（GDI 子窗口会被视频面盖住）。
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

#include <mfapi.h>
#include <mfmediaengine.h>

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
constexpr int kTimerId = 1;
constexpr int kEndCloseTimerId = 2;
constexpr UINT kMsgState = WM_APP + 5;
constexpr UINT kMsgEnded = WM_APP + 3;
constexpr UINT kMsgError = WM_APP + 4;

constexpr COLORREF kBarBg = RGB(0x15, 0x17, 0x1D);
constexpr COLORREF kBarLine = RGB(0x2B, 0x2F, 0x3A);
constexpr COLORREF kAccent = RGB(0x2E, 0x7C, 0xF6);
constexpr COLORREF kText = RGB(0xE5, 0xE7, 0xEB);
constexpr COLORREF kTextDim = RGB(0x9C, 0xA3, 0xAF);
constexpr COLORREF kTrack = RGB(0x3A, 0x40, 0x4C);
constexpr COLORREF kHover = RGB(0x2A, 0x2F, 0x3A);
constexpr COLORREF kKeyColor = RGB(255, 0, 255);

enum class Hit { None, Play, Track, Mute, Rate, Subtitle, Fullscreen };
struct PlayerState {
    HWND hwnd = nullptr;
    HWND videoHost = nullptr;
    HWND overlay = nullptr;
    IMFMediaEngine* engine = nullptr;
    IMFMediaEngineEx* engineEx = nullptr;

    PlayerRequest request;
    PlayerStatusFn onStatus;
    StreamProxy proxy;

    std::vector<Cue> cues;
    bool subtitleOn = true;

    bool started = false;         // 已应用续播位置并开始播放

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

void StartPlaybackIfReady(PlayerState* st);
void LayoutChildren(PlayerState* st);

struct BarRects {
    RECT play{};
    RECT track{};
    RECT mute{};
    RECT rate{};
    RECT subtitle{};
    RECT fullscreen{};
    RECT bar{};
    RECT durationText{};
};

void ComputeBar(const PlayerState& st, const RECT& client, BarRects& out) {
    const float scale = DpiScaleOf(st.hwnd);
    const int pad = S(14, scale);
    const int btn = S(34, scale);
    const int barHeight = S(64, scale);
    const int cy = client.bottom - barHeight / 2;
    out.bar = RECT{0, client.bottom - barHeight, client.right, client.bottom};

    out.play = RECT{pad, cy - btn / 2, pad + btn, cy + btn / 2};
    int right = client.right - pad;
    auto placeRight = [&](int width) {
        RECT r{right - width, cy - btn / 2, right, cy + btn / 2};
        right -= width + S(8, scale);
        return r;
    };
    out.fullscreen = placeRight(btn);
    out.subtitle = placeRight(btn);
    out.rate = placeRight(S(52, scale));
    out.mute = placeRight(btn);
    out.durationText =
        RECT{right - S(58, scale), cy - btn / 2, right, cy + btn / 2};
    right -= S(58, scale) + S(10, scale);
    const int trackLeft = out.play.right + S(12, scale);
    out.track = RECT{trackLeft, cy - S(3, scale), right, cy + S(3, scale)};
    if (out.track.right < out.track.left) out.track.right = out.track.left;
}

Hit HitTest(const PlayerState& st, int x, int y) {
    RECT client{};
    GetClientRect(st.hwnd, &client);
    BarRects bar;
    ComputeBar(st, client, bar);
    auto inside = [&](const RECT& r) {
        return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
    };
    if (!inside(bar.bar)) return Hit::None;
    if (inside(bar.play)) return Hit::Play;
    if (inside(bar.mute)) return Hit::Mute;
    if (inside(bar.rate)) return Hit::Rate;
    if (inside(bar.subtitle)) return Hit::Subtitle;
    if (inside(bar.fullscreen)) return Hit::Fullscreen;
    RECT trackHit = bar.track;
    const float scale = DpiScaleOf(st.hwnd);
    trackHit.top -= S(10, scale);
    trackHit.bottom += S(10, scale);
    if (inside(trackHit)) return Hit::Track;
    return Hit::None;
}

void SeekTo(PlayerState* st, long long ms) {
    if (ms < 0) ms = 0;
    if (st->durationMs > 0 && ms > st->durationMs) ms = st->durationMs;
    if (st->engine != nullptr) st->engine->SetCurrentTime(static_cast<double>(ms) / 1000.0);
    st->positionMs = ms;
}

void TogglePlay(PlayerState* st) {
    if (st->engine == nullptr) return;
    if (st->playing) {
        st->engine->Pause();
        st->playing = false;
    } else {
        if (!st->started) {
            StartPlaybackIfReady(st);
        } else {
            st->engine->Play();
            st->playing = true;
        }
    }
}

void SetRate(PlayerState* st, float rate) {
    if (st->engine == nullptr) return;
    rate = std::clamp(rate, 0.25f, 4.0f);
    if (SUCCEEDED(st->engine->SetPlaybackRate(static_cast<double>(rate)))) st->rate = rate;
}

void CycleRate(PlayerState* st) {
    static const float kRates[] = {1.0f, 1.25f, 1.5f, 2.0f, 0.75f};
    float next = 1.0f;
    for (float r : kRates) {
        if (r > st->rate + 0.01f) {
            next = r;
            break;
        }
    }
    if (st->rate >= 1.9f) next = 0.75f;
    SetRate(st, next);
}

void ApplyVolume(PlayerState* st, float delta) {
    if (st->engine == nullptr) return;
    st->volume = std::clamp(st->volume + delta, 0.0f, 100.0f);
    st->engine->SetVolume(static_cast<double>(st->volume) / 100.0);
    if (st->muted && st->volume > 0) {
        st->muted = false;
        st->engine->SetMuted(FALSE);
    }
    if (st->volume <= 0) {
        st->muted = true;
        st->engine->SetMuted(TRUE);
    }
}

void ToggleMute(PlayerState* st) {
    if (st->engine == nullptr) return;
    st->muted = !st->muted;
    st->engine->SetMuted(st->muted ? TRUE : FALSE);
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

    PaintButtonBackground(dc, bar.play, st->hover == Hit::Play);
    DrawPlayIcon(dc, bar.play, st->playing);
    PaintButtonBackground(dc, bar.mute, st->hover == Hit::Mute);
    DrawVolumeIcon(dc, bar.mute, st->muted);
    PaintButtonBackground(dc, bar.rate, st->hover == Hit::Rate);
    {
        char rateText[16];
        std::snprintf(rateText, sizeof(rateText), "%.2gx", st->rate);
        DrawTextCentered(dc, bar.rate, W(rateText), kTextDim, S(13, scale));
    }
    PaintButtonBackground(dc, bar.subtitle, st->hover == Hit::Subtitle);
    {
        HFONT font = CreateFontW(-S(12, scale), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE,
                                 L"Segoe UI");
        HGDIOBJ oldFont = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, st->subtitleOn && !st->cues.empty() ? kText : kTextDim);
        RECT r = bar.subtitle;
        DrawTextW(dc, L"CC", -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(dc, oldFont);
        DeleteObject(font);
    }
    PaintButtonBackground(dc, bar.fullscreen, st->hover == Hit::Fullscreen);
    DrawFullscreenIcon(dc, bar.fullscreen);

    SetBkMode(dc, TRANSPARENT);
    // 已播时间
    {
        RECT r{bar.play.right + S(10, scale), bar.bar.top,
               bar.track.left - S(6, scale), bar.bar.bottom};
        DrawTextCentered(dc, r, W(FormatTime(st->dragging ? st->dragMs : st->positionMs)),
                         kTextDim, S(13, scale));
    }
    // 总时长
    DrawTextCentered(dc, bar.durationText, W(FormatTime(st->durationMs)), kTextDim,
                     S(13, scale));

    // 进度条
    const int knob = S(6, scale);
    RECT track = bar.track;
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
    const int fillRight = track.left + static_cast<int>((track.right - track.left) * frac);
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
    Ellipse(dc, fillRight - knob, bar.bar.top + (bar.bar.bottom - bar.bar.top) / 2 - knob,
            fillRight + knob, bar.bar.top + (bar.bar.bottom - bar.bar.top) / 2 + knob);
    SelectObject(dc, oldKnobPen);
    SelectObject(dc, oldKnob);
    DeleteObject(knobPen);
    DeleteObject(knobBrush);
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
        std::string message = st->errorText.empty() ? "正在加载…" : st->errorText;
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

    const std::string text = CurrentSubtitleText(*st);
    if (text.empty()) return;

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

class MediaCallback final : public IMFMediaEngineNotify {
public:
    explicit MediaCallback(HWND hwnd) : hwnd_(hwnd) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (ppv == nullptr) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(IMFMediaEngineNotify)) {
            *ppv = static_cast<IMFMediaEngineNotify*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&ref_); }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG value = InterlockedDecrement(&ref_);
        if (value == 0) delete this;
        return value;
    }

    HRESULT STDMETHODCALLTYPE EventNotify(DWORD event, DWORD_PTR param1,
                                          DWORD param2) override {
        if (hwnd_ == nullptr) return S_OK;
        switch (event) {
        case MF_MEDIA_ENGINE_EVENT_ENDED:
            PostMessageW(hwnd_, kMsgEnded, 0, 0);
            break;
        case MF_MEDIA_ENGINE_EVENT_ERROR:
            PostMessageW(hwnd_, kMsgError, param1,
                         static_cast<LPARAM>(param2));
            break;
        case MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA:
        case MF_MEDIA_ENGINE_EVENT_CANPLAY:
        case MF_MEDIA_ENGINE_EVENT_CANPLAYTHROUGH:
        case MF_MEDIA_ENGINE_EVENT_PLAYING:
        case MF_MEDIA_ENGINE_EVENT_PLAY:
        case MF_MEDIA_ENGINE_EVENT_PAUSE:
        case MF_MEDIA_ENGINE_EVENT_RATECHANGE:
        case MF_MEDIA_ENGINE_EVENT_TIMEUPDATE:
        case MF_MEDIA_ENGINE_EVENT_DURATIONCHANGE:
        case MF_MEDIA_ENGINE_EVENT_SEEKING:
        case MF_MEDIA_ENGINE_EVENT_SEEKED:
        case MF_MEDIA_ENGINE_EVENT_WAITING:
        case MF_MEDIA_ENGINE_EVENT_STALLED:
            PostMessageW(hwnd_, kMsgState, event, 0);
            break;
        default:
            break;
        }
        return S_OK;
    }

private:
    LONG ref_ = 1;
    HWND hwnd_ = nullptr;
};

void UpdateMediaState(PlayerState* st) {
    if (st->engine == nullptr) return;
    if (!st->dragging) {
        const double seconds = st->engine->GetCurrentTime();
        if (seconds >= 0.0) st->positionMs = static_cast<long long>(seconds * 1000.0);
    }
    const double duration = st->engine->GetDuration();
    if (duration > 0.0 && duration < 1e9)
        st->durationMs = static_cast<long long>(duration * 1000.0);
}

/** 首次可播放：应用续播位置并开播 */
void StartPlaybackIfReady(PlayerState* st) {
    if (st->engine == nullptr || st->started || st->ended) return;
    if (st->engine->GetReadyState() < MF_MEDIA_ENGINE_READY_HAVE_CURRENT_DATA) return;
    st->started = true;
    st->mediaReady = true;
    st->playing = true;
    if (st->request.startMs > 0) SeekTo(st, st->request.startMs);
    st->engine->SetVolume(static_cast<double>(st->volume) / 100.0);
    st->engine->SetMuted(st->muted ? TRUE : FALSE);
    st->engine->Play();
    ApplySubtitleVisibility(st);
    LayoutChildren(st);          // 播放器渲染窗口可能晚于叠加层创建，重新置顶
    InvalidateRect(st->hwnd, nullptr, FALSE);
    if (st->overlay != nullptr) InvalidateRect(st->overlay, nullptr, FALSE);
}

void OnEnded(PlayerState* st) {
    if (st->ended) return;
    st->ended = true;
    st->playing = false;
    if (st->durationMs > 0) st->positionMs = st->durationMs;
    Report(st, true, false);
    st->tick = 0;
    SetTimer(st->hwnd, kEndCloseTimerId, 1200, nullptr);
}

void HandleTimer(PlayerState* st) {
    if (st->engine == nullptr) return;
    UpdateMediaState(st);
    if (st->tick == 0)
        LRI("player: 定时器启动 readyState=%u duration=%.1fs", st->engine->GetReadyState(),
            st->engine->GetDuration());
    if (st->tick % 4 == 0 && st->overlay != nullptr && st->mediaReady) {
        UpdateOverlayWindow(st);
    }
    if (st->tick == 8) {
        DWORD width = 0, height = 0;
        st->engine->GetNativeVideoSize(&width, &height);
        LRI("player: 视频信息 hasVideo=%d %ux%u pos=%lldms", st->engine->HasVideo(),
            width, height, st->positionMs);
        const std::string sub = CurrentSubtitleText(*st);
        LRI("player: 字幕状态 on=%d cues=%zu 当前=%zu 字节 pos=%lld overlayVisible=%d",
            st->subtitleOn ? 1 : 0, st->cues.size(), sub.size(), st->positionMs,
            st->overlay != nullptr && IsWindowVisible(st->overlay) ? 1 : 0);
    }
    if (!st->started && !st->ended && st->errorText.empty()) {
        const USHORT ready = st->engine->GetReadyState();
        if (ready >= MF_MEDIA_ENGINE_READY_HAVE_CURRENT_DATA ||
            ready == MF_MEDIA_ENGINE_READY_HAVE_METADATA)
            StartPlaybackIfReady(st);
    }
    ++st->tick;
    if (st->mediaReady && !st->ended) {
        const long long diff = st->positionMs - st->lastReportMs;
        if (st->playing && (diff >= 4000 || diff <= -4000)) {
            st->lastReportMs = st->positionMs;
            Report(st, false, false);
        }
    }
    if (!st->mediaReady && st->errorText.empty() &&
        GetTickCount64() - st->loadStartTick > 30000) {
        st->errorText = "加载超时：无法从服务器获取视频流";
    }
    InvalidateRect(st->hwnd, nullptr, FALSE);
    if (st->overlay != nullptr) InvalidateRect(st->overlay, nullptr, FALSE);
}

void LayoutChildren(PlayerState* st) {
    RECT client{};
    GetClientRect(st->hwnd, &client);
    const float scale = DpiScaleOf(st->hwnd);
    const int barHeight = st->fullscreen ? 0 : S(64, scale);
    const int videoHeight = std::max(0, static_cast<int>(client.bottom) - barHeight);
    SetWindowPos(st->videoHost, nullptr, 0, 0, client.right, videoHeight,
                 SWP_NOZORDER | SWP_NOACTIVATE);
    UpdateOverlayWindow(st);
    // 渲染模式下让 MediaEngine 跟随承载窗口尺寸（保持宽高比）
    if (st->engineEx != nullptr) {
        RECT rc{};
        GetClientRect(st->videoHost, &rc);
        MFARGB background{0, 0, 0, 0};
        st->engineEx->UpdateVideoStream(nullptr, &rc, &background);
    }
}

PlayerState* StateOf(HWND hwnd) {
    return reinterpret_cast<PlayerState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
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
        if (st != nullptr) PaintBar(st, dc, client);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_TIMER:
        if (st == nullptr) return 0;
        if (wparam == kTimerId) {
            HandleTimer(st);
        } else if (wparam == kEndCloseTimerId) {
            KillTimer(hwnd, kEndCloseTimerId);
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
        }
        return 0;
    case WM_MOUSEMOVE: {
        if (st == nullptr) return 0;
        const int x = GET_X_LPARAM(lparam);
        const int y = GET_Y_LPARAM(lparam);
        if (st->dragging) {
            RECT client{};
            GetClientRect(hwnd, &client);
            BarRects bar;
            ComputeBar(*st, client, bar);
            const int width = std::max(1, static_cast<int>(bar.track.right - bar.track.left));
            double frac = static_cast<double>(x - bar.track.left) / width;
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
            st->subtitleOn = !st->subtitleOn;
            ApplySubtitleVisibility(st);
            break;
        case Hit::Fullscreen:
            ToggleFullscreen(st);
            break;
        case Hit::Track: {
            st->dragging = true;
            SetCapture(hwnd);
            RECT client{};
            GetClientRect(hwnd, &client);
            BarRects bar;
            ComputeBar(*st, client, bar);
            const int width = std::max(1, static_cast<int>(bar.track.right - bar.track.left));
            double frac = static_cast<double>(x - bar.track.left) / width;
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
            st->subtitleOn = !st->subtitleOn;
            ApplySubtitleVisibility(st);
            break;
        case VK_OEM_PLUS:
            CycleRate(st);
            break;
        case VK_OEM_MINUS:
            SetRate(st, 1.0f);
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
    case kMsgState:
        if (st != nullptr) {
            const DWORD event = static_cast<DWORD>(wparam);
            if (st->tick < 40 && event != MF_MEDIA_ENGINE_EVENT_TIMEUPDATE)
                LRI("player: 引擎事件 %lu readyState=%u", static_cast<unsigned long>(event),
                    st->engine != nullptr ? st->engine->GetReadyState() : 0);
            if (event == MF_MEDIA_ENGINE_EVENT_PLAY ||
                event == MF_MEDIA_ENGINE_EVENT_PLAYING)
                st->playing = true;
            else if (event == MF_MEDIA_ENGINE_EVENT_PAUSE)
                st->playing = false;
            UpdateMediaState(st);
            if (!st->started && st->engine != nullptr &&
                st->engine->GetReadyState() >= MF_MEDIA_ENGINE_READY_HAVE_CURRENT_DATA) {
                StartPlaybackIfReady(st);
            }
            if (st->durationMs <= 0 && st->request.durationMs > 0 &&
                st->engine != nullptr &&
                st->engine->GetReadyState() >= MF_MEDIA_ENGINE_READY_HAVE_METADATA)
                st->durationMs = st->request.durationMs;
            InvalidateRect(hwnd, nullptr, FALSE);
            if (st->overlay != nullptr) InvalidateRect(st->overlay, nullptr, FALSE);
        }
        return 0;
    case kMsgEnded:
        if (st != nullptr) {
            UpdateMediaState(st);
            OnEnded(st);
            InvalidateRect(hwnd, nullptr, FALSE);
            if (st->overlay != nullptr) InvalidateRect(st->overlay, nullptr, FALSE);
        }
        return 0;
    case kMsgError: {
        if (st == nullptr) return 0;
        // param1：MF_MEDIA_ENGINE_ERR_*；param2：HRESULT
        const DWORD code = static_cast<DWORD>(wparam);
        const HRESULT hr = static_cast<HRESULT>(lparam);
        std::string text = "播放失败";
        switch (code) {
        case MF_MEDIA_ENGINE_ERR_ABORTED: text = "播放已中止"; break;
        case MF_MEDIA_ENGINE_ERR_NETWORK: text = "网络错误：无法读取视频流"; break;
        case MF_MEDIA_ENGINE_ERR_DECODE: text = "解码失败：格式或编码不受支持"; break;
        case MF_MEDIA_ENGINE_ERR_SRC_NOT_SUPPORTED: text = "无法播放：服务器流格式不受支持"; break;
        case MF_MEDIA_ENGINE_ERR_ENCRYPTED: text = "内容已加密，无法播放"; break;
        default: break;
        }
        if (st->engine != nullptr) {
            IMFMediaError* error = nullptr;
            if (SUCCEEDED(st->engine->GetError(&error)) && error != nullptr) {
                const HRESULT detail = error->GetExtendedErrorCode();
                if (detail != hr && FAILED(detail)) {
                    char buf[64];
                    std::snprintf(buf, sizeof(buf), "（0x%08lX）",
                                  static_cast<unsigned long>(detail));
                    text += buf;
                }
                error->Release();
            }
        }
        LRE("player: %s (engine err=%lu hr=0x%08lX)", text.c_str(),
            static_cast<unsigned long>(code), static_cast<unsigned long>(hr));
        st->errorText = text;
        InvalidateRect(hwnd, nullptr, FALSE);
        if (st->overlay != nullptr) {
            ShowWindow(st->overlay, SW_SHOW);
            InvalidateRect(st->overlay, nullptr, FALSE);
        }
        return 0;
    }
    case WM_CLOSE: {
        if (st != nullptr) {
            KillTimer(hwnd, kTimerId);
            KillTimer(hwnd, kEndCloseTimerId);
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
        if (playerAtom == 0 || overlayAtom == 0)
            LRE("player: RegisterClass 失败 player=%u overlay=%u err=%lu", playerAtom,
                overlayAtom, static_cast<unsigned long>(GetLastError()));
    });
}

void PlayerThread(PlayerRequest request, PlayerStatusFn onStatus) {
    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_FULL))) {
        if (onStatus) {
            PlayerStatus status;
            status.closed = true;
            onStatus(status);
        }
        if (SUCCEEDED(co)) CoUninitialize();
        return;
    }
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
        MFShutdown();
        if (SUCCEEDED(co)) CoUninitialize();
        return;
    }
    state->hwnd = hwnd;

    // 视频承载窗口（MediaEngine 渲染模式直接画到这个 HWND）
    state->videoHost = CreateWindowExW(0, L"STATIC", L"",
                                       WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN, 0, 0, 0,
                                       0, hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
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

    if (!state->proxy.start(state->request.streamUrl)) {
        state->errorText = "无法连接服务器：视频流代理启动失败";
        LRE("player: proxy start failed");
    }

    // 诊断开关：跳过本地中继，让 MediaEngine 直接打开原始 URL
    const bool direct = std::getenv("LINAS_PLAYER_DIRECT") != nullptr;
    const std::string mediaUrl = direct ? state->request.streamUrl : state->proxy.localUrl();

    auto* callback = new MediaCallback(hwnd);
    IUnknown* callbackUnknown = nullptr;
    callback->QueryInterface(IID_IUnknown, reinterpret_cast<void**>(&callbackUnknown));

    IMFMediaEngineClassFactory* factory = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_MFMediaEngineClassFactory, nullptr,
                                  CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    IMFAttributes* attributes = nullptr;
    if (SUCCEEDED(hr)) hr = MFCreateAttributes(&attributes, 4);
    if (SUCCEEDED(hr))
        hr = attributes->SetUnknown(MF_MEDIA_ENGINE_CALLBACK, callbackUnknown);
    if (SUCCEEDED(hr))
        hr = attributes->SetUINT64(MF_MEDIA_ENGINE_PLAYBACK_HWND,
                                   reinterpret_cast<UINT64>(state->videoHost));
    if (SUCCEEDED(hr))
        hr = factory->CreateInstance(MF_MEDIA_ENGINE_REAL_TIME_MODE, attributes,
                                     &state->engine);
    if (SUCCEEDED(hr) && state->engine != nullptr)
        state->engine->QueryInterface(IID_PPV_ARGS(&state->engineEx));
    if (attributes != nullptr) attributes->Release();
    if (factory != nullptr) factory->Release();
    if (callbackUnknown != nullptr) callbackUnknown->Release();

    if (FAILED(hr) || state->engine == nullptr) {
        state->errorText = "播放器初始化失败（Media Foundation）";
        LRE("player: MediaEngine 创建失败 hr=0x%08lX", static_cast<unsigned long>(hr));
    } else if (!mediaUrl.empty()) {
        LRI("player: 媒体地址 %s（%s）", mediaUrl.c_str(), direct ? "直连" : "中继");
        state->engine->SetAutoPlay(FALSE);
        state->engine->SetVolume(static_cast<double>(state->volume) / 100.0);
        const std::wstring url = W(mediaUrl);
        BSTR source = SysAllocString(url.c_str());
        hr = source != nullptr ? state->engine->SetSource(source) : E_OUTOFMEMORY;
        if (source != nullptr) SysFreeString(source);
        if (FAILED(hr)) {
            state->errorText = "无法打开视频流（服务器不可达或地址无效）";
            LRE("player: SetSource 失败 hr=0x%08lX", static_cast<unsigned long>(hr));
        } else {
            LRI("player: SetSource OK，等待元数据");
        }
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
    if (state->engineEx != nullptr) {
        state->engineEx->Release();
        state->engineEx = nullptr;
    }
    if (state->engine != nullptr) {
        state->engine->Pause();
        state->engine->Release();
        state->engine = nullptr;
    }
    state->proxy.stop();
    callback->Release();
    if (SUCCEEDED(co)) CoUninitialize();
    MFShutdown();
}

} // namespace

void PlayVideo(const PlayerRequest& req, PlayerStatusFn onStatus) {
    PlayerRequest copy = req;
    std::thread([req = std::move(copy), onStatus = std::move(onStatus)]() mutable {
        PlayerThread(std::move(req), std::move(onStatus));
    }).detach();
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
} // namespace linas

#endif

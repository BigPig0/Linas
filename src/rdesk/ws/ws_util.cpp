#include "ws_util.h"

#include <cctype>
#include <cstring>
#include <pb_decode.h>

#include <uvnetplus/websocket/websocket.h>

#include "log.h"

namespace linas::rdesk {

namespace {

std::string ExtractHeader(const std::string& http, const std::string& name) {
    std::string lower;
    lower.reserve(http.size());
    for (char c : http)
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    std::string needle = name;
    for (auto& c : needle) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    needle += ":";
    const size_t p = lower.find(needle);
    if (p == std::string::npos) return {};
    size_t start = p + needle.size();
    while (start < http.size() && (http[start] == ' ' || http[start] == '\t')) ++start;
    size_t end = http.find('\r', start);
    if (end == std::string::npos) end = http.find('\n', start);
    if (end == std::string::npos || end <= start) return {};
    return http.substr(start, end - start);
}

} // namespace

int WsServerHandshake(std::string& buf, uvNetPlus::CTcpSocket& conn, std::string& leftover) {
    const size_t headerEnd = buf.find("\r\n\r\n");
    if (headerEnd == std::string::npos) return 0;

    // 必须是 GET + Upgrade: websocket（防止普通 HTTP 请求误升级）
    const std::string upgrade = ExtractHeader(buf, "Upgrade");
    if (upgrade.empty() ||
        std::tolower(static_cast<unsigned char>(buf[0])) != 'g') {   // "GET"
        LINAS_WARN("[rdesk/ws] 非协议升级请求，拒绝");
        conn.Send("HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n",
                  static_cast<uint32_t>(std::strlen("HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n")));
        return -1;
    }

    const std::string wsKey = ExtractHeader(buf, "Sec-WebSocket-Key");
    if (wsKey.empty()) {
        LINAS_WARN("[rdesk/ws] 升级请求缺少 Sec-WebSocket-Key");
        conn.Send("HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n",
                  static_cast<uint32_t>(std::strlen("HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n")));
        return -1;
    }

    // RFC 6455: Sec-WebSocket-Accept（uvnetplus 提供现成实现）
    const std::string accept =
        uvNetPlus::WebSocket::ws_generate_accept_key(wsKey);

    std::string resp =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: " + accept + "\r\n\r\n";
    // 注意：TCP Send(string_view) 不拷贝、异步 flush——必须用拷贝重载
    conn.Send(resp.data(), static_cast<uint32_t>(resp.size()));

    leftover = buf.substr(headerEnd + 4);
    // 保留 buf 供 HandleUpgrade 解析 X-Real-IP/X-Forwarded-For；升级后不再走
    // 明文 HTTP 分支，不会重复处理。
    return 1;
}

bool DecodeRendezvous(const char* data, size_t len, hbb_RendezvousMessage& msg) {
    pb_istream_t in = pb_istream_from_buffer(
        reinterpret_cast<const pb_byte_t*>(data), len);
    if (!pb_decode(&in, hbb_RendezvousMessage_fields, &msg)) return false;
    return true;
}

} // namespace linas::rdesk

#include "file_signature.h"

#include <cstring>

namespace linas {

namespace {

bool StartsWith(const char* data, int length, const char* sig, int sigLen) {
    return length >= sigLen && std::memcmp(data, sig, sigLen) == 0;
}

bool IsJpeg(const char* d, int n) {
    // FF D8 FF
    return n >= 3 && (unsigned char)d[0] == 0xFF && (unsigned char)d[1] == 0xD8
        && (unsigned char)d[2] == 0xFF;
}

bool IsBmp(const char* d, int n) {
    // 'BM' + 4 字节文件大小占位 + 4 字节保留（0）
    return n >= 10 && d[0] == 'B' && d[1] == 'M' && d[6] == 0 && d[7] == 0 && d[8] == 0 && d[9] == 0;
}

bool IsTiff(const char* d, int n) {
    return n >= 4
        && ((d[0] == 'I' && d[1] == 'I' && d[2] == 0x2A && d[3] == 0x00)
            || (d[0] == 'M' && d[1] == 'M' && d[2] == 0x00 && d[3] == 0x2A));
}

bool IsGif(const char* d, int n) {
    return n >= 6 && std::memcmp(d, "GIF", 3) == 0;
}

bool IsWebp(const char* d, int n) {
    return n >= 12 && std::memcmp(d, "RIFF", 4) == 0 && std::memcmp(d + 8, "WEBP", 4) == 0;
}

bool IsAvi(const char* d, int n) {
    return n >= 12 && std::memcmp(d, "RIFF", 4) == 0 && std::memcmp(d + 8, "AVI ", 4) == 0;
}

// ISO BMFF（mp4/mov 等）：偏移 4 处为 "ftyp"，其后 4 字节为品牌。
bool IsIsoBmff(const char* d, int n, std::string& brand) {
    if(n < 12 || std::memcmp(d + 4, "ftyp", 4) != 0)
        return false;
    brand.assign(d + 8, 4);
    return true;
}

bool IsMkvOrWebm(const char* d, int n, bool& webm) {
    // EBML 头 1A 45 DF A3；DocType 在头部字符串中（"webm" 或 "matroska"）
    if(n < 4 || (unsigned char)d[0] != 0x1A || (unsigned char)d[1] != 0x45
       || (unsigned char)d[2] != 0xDF || (unsigned char)d[3] != 0xA3)
        return false;
    webm = false;
    for(int i = 0; i + 4 <= n && i < 4096; ++i) {
        if(std::memcmp(d + i, "webm", 4) == 0) {
            webm = true;
            return true;
        }
        if(i + 8 <= n && std::memcmp(d + i, "matroska", 8) == 0)
            return true;
    }
    return true;                      // 识别为 mkv（不细分）
}

bool IsFlv(const char* d, int n) {
    return n >= 3 && std::memcmp(d, "FLV", 3) == 0;
}

bool IsFlac(const char* d, int n) {
    return n >= 4 && std::memcmp(d, "fLaC", 4) == 0;
}

bool IsOgg(const char* d, int n) {
    return n >= 4 && std::memcmp(d, "OggS", 4) == 0;
}

bool IsWav(const char* d, int n) {
    return n >= 12 && std::memcmp(d, "RIFF", 4) == 0 && std::memcmp(d + 8, "WAVE", 4) == 0;
}

bool IsMp3(const char* d, int n) {
    if(n >= 3 && std::memcmp(d, "ID3", 3) == 0)
        return true;                  // ID3v2 标签
    // 帧同步：FF Ex（MPEG 音频帧）
    return n >= 2 && (unsigned char)d[0] == 0xFF && ((unsigned char)d[1] & 0xE0) == 0xE0
        && ((unsigned char)d[1] & 0x06) != 0;   // layer != reserved
}

bool IsAacAdts(const char* d, int n) {
    return n >= 2 && (unsigned char)d[0] == 0xFF && ((unsigned char)d[1] & 0xF6) == 0xF0;
}

bool IsMpeg(const char* d, int n) {
    return n >= 4 && (unsigned char)d[0] == 0x00 && (unsigned char)d[1] == 0x00
        && (unsigned char)d[2] == 0x01 && (unsigned char)d[3] >= 0xB0 && (unsigned char)d[3] <= 0xBF;
}

} // namespace

std::string CFileSignature::Detect(const char* data, int length, MediaKind& kind) {
    kind = MediaKind::Unknown;
    if(data == nullptr || length <= 0)
        return "";

    if(IsJpeg(data, length)) { kind = MediaKind::Image; return "jpg"; }
    if(StartsWith(data, length, "\x89PNG\r\n\x1a\n", 8)) { kind = MediaKind::Image; return "png"; }
    if(IsBmp(data, length)) { kind = MediaKind::Image; return "bmp"; }
    if(IsTiff(data, length)) { kind = MediaKind::Image; return "tif"; }
    if(IsGif(data, length)) { kind = MediaKind::Image; return "gif"; }
    if(IsWebp(data, length)) { kind = MediaKind::Image; return "webp"; }

    if(IsAvi(data, length)) { kind = MediaKind::Video; return "avi"; }
    if(IsMpeg(data, length)) { kind = MediaKind::Video; return "mpeg"; }
    if(IsFlv(data, length)) { kind = MediaKind::Video; return "flv"; }

    bool webm = false;
    if(IsMkvOrWebm(data, length, webm)) {
        kind = MediaKind::Video;
        return webm ? "webm" : "mkv";
    }

    // 音频：无损/容器/有损
    if(IsFlac(data, length)) { kind = MediaKind::Audio; return "flac"; }
    if(IsWav(data, length)) { kind = MediaKind::Audio; return "wav"; }
    if(IsMp3(data, length)) { kind = MediaKind::Audio; return "mp3"; }
    if(IsAacAdts(data, length)) { kind = MediaKind::Audio; return "aac"; }
    if(IsOgg(data, length)) { kind = MediaKind::Audio; return "ogg"; }

    std::string brand;
    if(IsIsoBmff(data, length, brand)) {
        if(brand == "M4A " || brand == "M4B ") {
            kind = MediaKind::Audio;
            return "m4a";
        }
        // HEIF/AVIF 图片（苹果/安卓常见）
        if(brand == "heic" || brand == "heix" || brand == "hevc" || brand == "hevx"
           || brand == "mif1" || brand == "msf1") {
            kind = MediaKind::Image;
            return "heic";
        }
        if(brand == "avif" || brand == "avis") {
            kind = MediaKind::Image;
            return "avif";
        }
        if(brand.rfind("3gp", 0) == 0) {
            kind = MediaKind::Video;
            return "3gp";
        }
        kind = MediaKind::Video;
        // qt 系列品牌按 mov 归类，其余按 mp4 归类
        if(brand == "qt  ")
            return "mov";
        return "mp4";
    }

    return "";
}

} // namespace linas

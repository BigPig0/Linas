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

    std::string brand;
    if(IsIsoBmff(data, length, brand)) {
        if(brand == "M4A " || brand == "M4B ") {
            kind = MediaKind::Audio;
            return "m4a";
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

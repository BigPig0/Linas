/**
 * 媒体相关单元测试：文件签名识别（纯函数，内存缓冲区）、离线地理索引。
 */
#include "test_framework.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "file_signature.h"
#include "geo_index.h"
#include "media_types.h"

namespace fs = std::filesystem;
using namespace linas;

namespace {

/** 用一段内存内容识别格式与类别 */
std::string DetectBuffer(const std::string& data, MediaKind& kind) {
    return CFileSignature::Detect(data.data(), static_cast<int>(data.size()), kind);
}

std::string FtypBox(const std::string& brand) {
    // 注意：C++ 的 \x 转义会吞掉后续十六进制字符（\x18f 会被当成一个转义），
    // 因此 size 字段单独构造，避免 \x18 与 "ftyp" 的 f 连读。
    std::string data("\x00\x00\x00\x18", 4);
    data += "ftyp";
    data += brand;
    data += std::string(4, '\0');
    return data;
}

std::string MakeTextFile(const std::string& name, const std::string& content) {
    const std::string path = "/tmp/linas_test_geo_" + name;
    std::ofstream out(path);
    out << content;
    return path;
}

} // namespace

/*==================== 文件签名识别 ====================*/

TEST_CASE(Media_Signature_Jpeg) {
    const std::string data = std::string("\xFF\xD8\xFF\xE0", 4) + std::string("\x00\x10JFIF\x00\x01", 8);
    MediaKind kind = MediaKind::Unknown;
    CHECK_EQ(DetectBuffer(data, kind), std::string("jpg"));
    CHECK_EQ(static_cast<int>(kind), static_cast<int>(MediaKind::Image));
}

TEST_CASE(Media_Signature_Png) {
    const std::string data = std::string("\x89PNG\r\n\x1A\n", 8) + std::string(8, '\0');
    MediaKind kind = MediaKind::Unknown;
    CHECK_EQ(DetectBuffer(data, kind), std::string("png"));
    CHECK_EQ(static_cast<int>(kind), static_cast<int>(MediaKind::Image));
}

TEST_CASE(Media_Signature_BmpGifWebp) {
    MediaKind kind = MediaKind::Unknown;
    CHECK_EQ(DetectBuffer(std::string("BM", 2) + std::string(32, '\0'), kind), std::string("bmp"));
    CHECK_EQ(DetectBuffer(std::string("GIF89a", 6) + std::string(16, '\0'), kind), std::string("gif"));
    // RIFF....WEBP
    std::string webp("RIFF", 4);
    webp += std::string("\x24\x00\x00\x00", 4);
    webp += "WEBP";
    webp += std::string(16, '\0');
    kind = MediaKind::Unknown;
    CHECK_EQ(DetectBuffer(webp, kind), std::string("webp"));
}

TEST_CASE(Media_Signature_HeicAvif) {
    MediaKind heicKind = MediaKind::Unknown, avifKind = MediaKind::Unknown;
    CHECK_EQ(DetectBuffer(FtypBox("heic"), heicKind), std::string("heic"));
    CHECK_EQ(DetectBuffer(FtypBox("avif"), avifKind), std::string("avif"));
    CHECK_EQ(static_cast<int>(heicKind), static_cast<int>(MediaKind::Image));
    CHECK_EQ(static_cast<int>(avifKind), static_cast<int>(MediaKind::Image));
}

TEST_CASE(Media_Signature_VideoMp4AndAvi) {
    MediaKind kind = MediaKind::Unknown;
    CHECK_EQ(DetectBuffer(FtypBox("isom"), kind), std::string("mp4"));
    CHECK_EQ(static_cast<int>(kind), static_cast<int>(MediaKind::Video));

    std::string avi("RIFF", 4);
    avi += std::string("\x24\x00\x00\x00", 4);
    avi += "AVI ";
    avi += std::string(16, '\0');
    kind = MediaKind::Unknown;
    CHECK_EQ(DetectBuffer(avi, kind), std::string("avi"));
    CHECK_EQ(static_cast<int>(kind), static_cast<int>(MediaKind::Video));
}

TEST_CASE(Media_Signature_MkvEbml) {
    const std::string data = std::string("\x1A\x45\xDF\xA3", 4) + std::string(32, '\0');
    MediaKind kind = MediaKind::Unknown;
    const std::string format = DetectBuffer(data, kind);
    CHECK(!format.empty());                            // EBML 家族（mkv/webm）
    CHECK_EQ(static_cast<int>(kind), static_cast<int>(MediaKind::Video));
}

TEST_CASE(Media_Signature_AudioMp3FlacOggWav) {
    MediaKind kind = MediaKind::Unknown;
    CHECK_EQ(DetectBuffer(std::string("ID3\x03\x00\x00\x00", 7) + std::string(16, '\0'), kind),
             std::string("mp3"));
    CHECK_EQ(static_cast<int>(kind), static_cast<int>(MediaKind::Audio));

    kind = MediaKind::Unknown;
    CHECK_EQ(DetectBuffer(std::string("fLaC", 4) + std::string(32, '\0'), kind), std::string("flac"));

    kind = MediaKind::Unknown;
    CHECK_EQ(DetectBuffer(std::string("OggS", 4) + std::string(32, '\0'), kind), std::string("ogg"));

    std::string wav("RIFF", 4);
    wav += std::string("\x24\x00\x00\x00", 4);
    wav += "WAVE";
    wav += std::string(16, '\0');
    kind = MediaKind::Unknown;
    CHECK_EQ(DetectBuffer(wav, kind), std::string("wav"));
}

TEST_CASE(Media_Signature_UnknownRejected) {
    MediaKind kind = MediaKind::Image;
    CHECK(DetectBuffer("this is not media at all", kind).empty());
    CHECK_EQ(static_cast<int>(kind), static_cast<int>(MediaKind::Unknown));
    // 空缓冲 / 超短缓冲不崩溃
    CHECK(DetectBuffer(std::string(), kind).empty());
    CHECK(DetectBuffer(std::string("M", 1), kind).empty());
}

TEST_CASE(Media_Signature_FakeExtensionIgnored) {
    // 内容不是媒体（文本），即使调用方给的是 .jpg 也不会被识别
    MediaKind kind = MediaKind::Image;
    CHECK(DetectBuffer("plain text pretending to be a jpeg", kind).empty());
    CHECK_EQ(static_cast<int>(kind), static_cast<int>(MediaKind::Unknown));
}

/*==================== 离线地理索引 ====================*/

TEST_CASE(Geo_LoadAndNearest) {
    const std::string csv = MakeTextFile(
        "places.csv",
        "# 纬度,经度,名称\n"
        "39.9042,116.4074,北京\n"
        "31.2304,121.4737,上海\n"
        "22.5431,114.0579,深圳\n");
    CGeoIndex geo;
    std::string error;
    CHECK(geo.Load(csv, error));
    CHECK(geo.Loaded());
    CHECK_EQ(geo.Size(), static_cast<size_t>(3));
    CHECK_EQ(geo.Nearest(39.91, 116.41, 50.0), std::string("北京"));
    CHECK_EQ(geo.Nearest(31.23, 121.48, 50.0), std::string("上海"));
    CHECK(geo.Nearest(35.0, -120.0, 50.0).empty());   // 半径外
    fs::remove(csv);
}

TEST_CASE(Geo_SkipsInvalidLines) {
    const std::string csv = MakeTextFile(
        "bad.csv",
        "# comment\n"
        "not,a,place\n"
        "39.9,116.4,北京\n"
        "999,999,越界\n"
        "31.2,121.5\n");                       // 缺名称
    CGeoIndex geo;
    std::string error;
    CHECK(geo.Load(csv, error));
    CHECK_EQ(geo.Size(), static_cast<size_t>(1));
    CHECK_EQ(geo.Nearest(39.9, 116.4, 10.0), std::string("北京"));
    fs::remove(csv);
}

TEST_CASE(Geo_EmptyFileFails) {
    const std::string csv = MakeTextFile("empty.csv", "# only comments\n");
    CGeoIndex geo;
    std::string error;
    CHECK(!geo.Load(csv, error));
    CHECK(!error.empty());
    CHECK(!geo.Loaded());
    fs::remove(csv);
}

TEST_CASE(Geo_MissingFileFails) {
    CGeoIndex geo;
    std::string error;
    CHECK(!geo.Load("/tmp/linas_test_geo_not_exist.csv", error));
    CHECK_CONTAINS(error, "无法读取");
}

TEST_CASE(Geo_PicksClosestAmongSeveral) {
    const std::string csv = MakeTextFile(
        "near.csv",
        "39.9000,116.4000,A\n"
        "39.9100,116.4100,B\n"
        "39.9200,116.4200,C\n");
    CGeoIndex geo;
    std::string error;
    CHECK(geo.Load(csv, error));
    CHECK_EQ(geo.Nearest(39.9110, 116.4110, 5.0), std::string("B"));
    fs::remove(csv);
}

TEST_CASE(Geo_TabSeparated) {
    const std::string csv = MakeTextFile("tab.csv", "39.9\t116.4\tTabCity\n");
    CGeoIndex geo;
    std::string error;
    CHECK(geo.Load(csv, error));
    CHECK_EQ(geo.Nearest(39.9, 116.4, 1.0), std::string("TabCity"));
    fs::remove(csv);
}

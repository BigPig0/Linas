/**
 * 存储挂载：路径规范化与本地驱动基本操作。
 */
#include "test_framework.h"

#include <cctype>
#include <filesystem>
#include <fstream>
#include <string>

#include "i_driver.h"
#include "local_driver.h"
#include "mount_sha256.h"
#include "sha1.h"

namespace fs = std::filesystem;
using namespace linas;

namespace {

std::string MakeMountDir(const std::string& name) {
    const std::string path = "/tmp/linas_test_mount_" + name;
    std::error_code ec;
    fs::remove_all(path, ec);
    fs::create_directories(path, ec);
    return path;
}

void WriteText(const std::string& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary);
    out << text;
}

} // namespace

TEST_CASE(Mount_PathNormalize) {
    CHECK_EQ(NormalizeDriverPath("/"), std::string("/"));
    CHECK_EQ(NormalizeDriverPath("a/b"), std::string("/a/b"));
    CHECK_EQ(NormalizeDriverPath("/a//b/./c"), std::string("/a/b/c"));
    CHECK_EQ(NormalizeDriverPath("/a/../b"), std::string("/b"));
    CHECK(NormalizeDriverPath("/../etc").empty());          // 越界拒绝
    CHECK(NormalizeDriverPath("../../x").empty());
    CHECK_EQ(NormalizeDriverPath("C:\\a\\b"), std::string("/C:/a/b"));
}

TEST_CASE(Mount_Sha256Streaming) {
    const std::string data = std::string("abc") + std::string(1000, 'x')
                             + std::string(300, '\0');
    linas::Sha256Ctx ctx;
    ctx.Update(data.data(), 3);
    ctx.Update(data.data() + 3, 1000);
    ctx.Update(data.data() + 1003, data.size() - 1003);
    CHECK_EQ(ctx.FinalHex(), linas::Sha256Hex(data));
    linas::Sha256Ctx empty;
    CHECK_EQ(empty.FinalHex(), linas::Sha256Hex(std::string()));
}

TEST_CASE(Mount_LocalDriver_WriteFile) {
    const std::string root = MakeMountDir("writefile");
    const std::string tmp = root + "/.tmp-src";
    const std::string payload = std::string(300000, 'z');   // 触发多块写入
    WriteText(tmp, payload);

    CLocalMountDriver driver(root);
    CHECK(driver.SupportsFileWrite());
    bool ok = false;
    driver.WriteFile("/copied.bin", tmp, payload.size(),
        [&](bool good, const std::string&) { ok = good; });
    CHECK(ok);
    std::ifstream in(root + "/copied.bin", std::ios::binary);
    const std::string got((std::istreambuf_iterator<char>(in)),
                          std::istreambuf_iterator<char>());
    CHECK_EQ(got.size(), payload.size());
    CHECK(got == payload);
    in.close();                                        // Windows 无法删除仍被打开的文件
    fs::remove_all(root);
}

TEST_CASE(Mount_FileHashAndRange) {
    const std::string root = MakeMountDir("hashfile");
    const std::string tmp = root + "/.tmp-src";
    std::string payload;
    for(int i = 0; i < 700000; ++i)                 // 跨多个 256KB 块
        payload.push_back(static_cast<char>((i * 131) % 251));
    WriteText(tmp, payload);

    std::string sha256, error;
    CHECK(Sha256FileHex(tmp, sha256, error));
    CHECK_EQ(sha256, Sha256Hex(payload));

    std::string sha1, md5;
    CHECK(Sha1FileHexUpper(tmp, sha1, error));
    CHECK_EQ(sha1.size(), static_cast<size_t>(40));
    std::string expect = crypto::SHA1::ComputeHex(
        reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
    for(char& c : expect)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    CHECK_EQ(sha1, expect);
    CHECK(Md5FileHex(tmp, md5, error));
    CHECK_EQ(md5.size(), static_cast<size_t>(32));

    std::string range;
    CHECK(ReadFileRange(tmp, 1000, 2048, range, error));
    CHECK_EQ(range, payload.substr(1000, 2048));

    fs::remove_all(root);
}

TEST_CASE(Mount_LocalDriver_ReadToFile) {
    const std::string root = MakeMountDir("readtofile");
    const std::string payload = std::string(400000, 'r');
    WriteText(root + "/src.bin", payload);

    CLocalMountDriver driver(root);
    bool ok = false;
    uint64_t done = 0, total = 0;
    const std::string dst = root + "/dst.bin";
    CHECK(driver.ReadToFile("/src.bin", dst,
        [&](uint64_t d, uint64_t t) { done = d; total = t; },
        [&](bool good, const std::string&) { ok = good; }));
    CHECK(ok);
    CHECK_EQ(done, static_cast<uint64_t>(payload.size()));
    CHECK_EQ(total, static_cast<uint64_t>(payload.size()));
    std::ifstream in(dst, std::ios::binary);
    const std::string got((std::istreambuf_iterator<char>(in)),
                          std::istreambuf_iterator<char>());
    CHECK(got == payload);
    in.close();                                        // Windows 无法删除仍被打开的文件
    fs::remove_all(root);
}

TEST_CASE(Mount_DriverConfigParse) {
    std::map<std::string, std::string> cfg;
    std::string error;
    CHECK(ParseDriverConfig(R"({"root":"/mnt/x","port":2121,"tls":true})", cfg, error));
    CHECK(error.empty());
    CHECK_EQ(DriverConfigValue(cfg, "root"), std::string("/mnt/x"));
    CHECK_EQ(DriverConfigValue(cfg, "port"), std::string("2121"));
    CHECK_EQ(DriverConfigValue(cfg, "tls"), std::string("true"));
    CHECK(!ParseDriverConfig("not-json", cfg, error));
    CHECK(!error.empty());
}

TEST_CASE(Mount_LocalDriver_BasicOps) {
    const std::string root = MakeMountDir("local");
    WriteText(root + "/a.txt", "hello");
    fs::create_directories(root + "/sub");

    CLocalMountDriver driver(root);
    bool ok = false;
    std::vector<MountEntry> entries;
    driver.List("/", [&](bool good, const std::vector<MountEntry>& list,
                         const std::string&) {
        ok = good;
        entries = list;
    });
    CHECK(ok);
    CHECK_EQ(entries.size(), static_cast<size_t>(2));
    CHECK(entries[0].isDir);                       // 目录在前
    CHECK_EQ(entries[0].name, std::string("sub"));
    CHECK_EQ(entries[1].name, std::string("a.txt"));
    CHECK_EQ(entries[1].size, static_cast<uint64_t>(5));

    MountEntry st;
    driver.Stat("/a.txt", [&](bool good, const MountEntry& e, const std::string&) {
        ok = good;
        st = e;
    });
    CHECK(ok);
    CHECK_EQ(st.size, static_cast<uint64_t>(5));

    std::string data;
    driver.ReadRange("/a.txt", 1, 3, [&](bool good, const std::string& d,
                                         const std::string&) {
        ok = good;
        data = d;
    });
    CHECK(ok);
    CHECK_EQ(data, std::string("ell"));

    // 越界路径被拒绝
    data = "x";
    driver.ReadRange("/../a.txt", 0, 1, [&](bool good, const std::string&,
                                            const std::string&) { ok = good; });
    CHECK(!ok);

    driver.Write("/b.txt", "world", [&](bool good, const std::string&) { ok = good; });
    CHECK(ok);
    CHECK(fs::exists(root + "/b.txt"));

    driver.Mkdir("/newdir", [&](bool good, const std::string&) { ok = good; });
    CHECK(ok);
    CHECK(fs::is_directory(root + "/newdir"));

    driver.Rename("/b.txt", "/c.txt", [&](bool good, const std::string&) { ok = good; });
    CHECK(ok);
    CHECK(fs::exists(root + "/c.txt"));

    driver.Remove("/c.txt", [&](bool good, const std::string&) { ok = good; });
    CHECK(ok);
    CHECK(!fs::exists(root + "/c.txt"));

    fs::remove_all(root);
}

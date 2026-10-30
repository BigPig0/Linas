/**
 * 存储挂载：路径规范化与本地驱动基本操作。
 */
#include "test_framework.h"

#include <filesystem>
#include <fstream>
#include <string>

#include "i_driver.h"
#include "local_driver.h"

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

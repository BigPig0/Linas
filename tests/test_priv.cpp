/**
 * 特权助手（linas-privd）单元测试：白名单校验与协议执行。
 *
 * 只测试纯函数与 Execute（不启动事件循环/套接字，避免与全局日志/配置互相影响）；
 * unix socket 传输本身由 uvnetplus 的 Unix_Socket_Echo 用例覆盖。
 */
#include "test_framework.h"

#include <filesystem>
#include <string>

#include "cJSON.h"
#include "priv_server.h"

namespace fs = std::filesystem;
using namespace linas;

namespace {

CPrivServer::Options TestOptions() {
    CPrivServer::Options options;
    options.allowNonRoot = true;
    options.allowUids = {1000};
    return options;
}

/** 解析应答并取字符串字段 */
std::string ReplyField(const std::string& reply, const char* key) {
    cJSON* root = cJSON_Parse(reply.c_str());
    if(root == nullptr)
        return {};
    cJSON* item = cJSON_GetObjectItemCaseSensitive(root, key);
    std::string out;
    if(cJSON_IsString(item))
        out = item->valuestring;
    cJSON_Delete(root);
    return out;
}

bool ReplyOk(const std::string& reply) {
    cJSON* root = cJSON_Parse(reply.c_str());
    if(root == nullptr)
        return false;
    const bool ok = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "ok"));
    cJSON_Delete(root);
    return ok;
}

} // namespace

TEST_CASE(Priv_Validate_Device) {
    std::string error;

    // 非 /dev、目录穿越、非块设备、不存在的盘一律拒绝
    CHECK(!CPrivServer::ValidateDevice("/etc/passwd", error));
    CHECK(!CPrivServer::ValidateDevice("/dev/../etc/passwd", error));
    CHECK(!CPrivServer::ValidateDevice("/dev/null", error));
    CHECK(!CPrivServer::ValidateDevice("/dev/sdz999", error));
    CHECK(!CPrivServer::ValidateDevice("sda", error));
    CHECK(!CPrivServer::ValidateDevice("/dev/sda/../sdb", error));

    // 合法块设备（本机没有则跳过正向断言）
    if(fs::exists("/dev/sda")) {
        error.clear();
        CHECK(CPrivServer::ValidateDevice("/dev/sda", error));
    }
}

TEST_CASE(Priv_Validate_MountPoint) {
    std::string error;
    CHECK(!CPrivServer::ValidateMountPoint("", error));
    CHECK(!CPrivServer::ValidateMountPoint("tmp/x", error));
    CHECK(!CPrivServer::ValidateMountPoint("/", error));
    CHECK(!CPrivServer::ValidateMountPoint("/etc", error));
    CHECK(!CPrivServer::ValidateMountPoint("/usr", error));
    CHECK(!CPrivServer::ValidateMountPoint("/tmp/../etc", error));

    // 有效挂载点必须是本平台的绝对路径（Windows 需要盘符；用系统临时目录）
    const std::string okPath = (fs::temp_directory_path() / "linas_test_priv_mnt").string();
    std::error_code ec;
    fs::remove_all(okPath, ec);
    error.clear();
    CHECK(CPrivServer::ValidateMountPoint(okPath, error));
    CHECK(fs::is_directory(okPath));
    fs::remove_all(okPath, ec);
}

TEST_CASE(Priv_Validate_Options) {
    CHECK(CPrivServer::ValidateFsType("", true));
    CHECK(CPrivServer::ValidateFsType("ext4", false));
    CHECK(CPrivServer::ValidateFsType("ntfs-3g", false));
    CHECK(!CPrivServer::ValidateFsType("ext4;rm -rf /", false));
    CHECK(!CPrivServer::ValidateFsType("ext4 ", false));

    CHECK(CPrivServer::ValidateMountOptions(""));
    CHECK(CPrivServer::ValidateMountOptions("ro,noexec,uid=1000"));
    CHECK(!CPrivServer::ValidateMountOptions("ro;reboot"));
    CHECK(!CPrivServer::ValidateMountOptions("ro $(id)"));
}

TEST_CASE(Priv_Peer_Allowed) {
    CPrivServer::Options options = TestOptions();
    options.allowGids = {2000};

    CHECK(CPrivServer::PeerAllowed(0, 0, options, -1));          // root 始终允许
    CHECK(CPrivServer::PeerAllowed(1000, 1000, options, -1));    // 白名单 uid
    CHECK(CPrivServer::PeerAllowed(1001, 2000, options, -1));    // 白名单 gid
    CHECK(CPrivServer::PeerAllowed(1002, 3000, options, 3000));  // 套接字组
    CHECK(!CPrivServer::PeerAllowed(1003, 3001, options, 3000));
    CHECK(!CPrivServer::PeerAllowed(-1, -1, options, -1));
}

TEST_CASE(Priv_Execute_Protocol) {
    const CPrivServer::Options options = TestOptions();

    // ping
    const std::string ping = CPrivServer::Execute("{\"id\":\"7\",\"op\":\"ping\"}", options);
    CHECK(ReplyOk(ping));
    CHECK_EQ(ReplyField(ping, "id"), std::string("7"));

    // 未知动词
    const std::string unknown =
        CPrivServer::Execute("{\"id\":\"8\",\"op\":\"reboot\"}", options);
    CHECK(!ReplyOk(unknown));
    CHECK(ReplyField(unknown, "error").find("未知操作") != std::string::npos);

    // 非法 JSON
    const std::string bad = CPrivServer::Execute("not-json", options);
    CHECK(!ReplyOk(bad));

    // 非法设备：mount 在参数校验阶段就拒绝，不会执行系统调用
    const std::string mount = CPrivServer::Execute(
        "{\"id\":\"9\",\"op\":\"mount\",\"device\":\"/dev/../etc/passwd\","
        "\"target\":\"/tmp/linas_test_priv_mnt\"}", options);
    CHECK(!ReplyOk(mount));

    // mkfs 缺确认令牌：拒绝且不执行
    const std::string mkfs = CPrivServer::Execute(
        "{\"id\":\"10\",\"op\":\"mkfs\",\"device\":\"/dev/sda\",\"fstype\":\"ext4\"}", options);
    CHECK(!ReplyOk(mkfs));

    // service 白名单：非法值在参数校验阶段拒绝，不会调用 systemctl
    const std::string badService = CPrivServer::Execute(
        "{\"id\":\"11\",\"op\":\"service\",\"service\":\"reboot\",\"action\":\"start\"}", options);
    CHECK(!ReplyOk(badService));
    CHECK(ReplyField(badService, "error").find("service 需为") != std::string::npos);

    const std::string badAction = CPrivServer::Execute(
        "{\"id\":\"12\",\"op\":\"service\",\"service\":\"ftp\",\"action\":\"reboot\"}", options);
    CHECK(!ReplyOk(badAction));
    CHECK(ReplyField(badAction, "error").find("action 需为") != std::string::npos);
}

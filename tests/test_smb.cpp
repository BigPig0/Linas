/**
 * SMB 独立进程相关单测：Samba passdb 解析、访客共享策略。
 */
#include "test_framework.h"

#include <string>

#include "auth_manager.h"
#include "ntlm_source.h"
#include "share.h"
#include "share_access.h"

using namespace linas;

TEST_CASE(Smb_Parse_Pdbedit) {
    const std::string dump =
        "wll:1000:0123456789ABCDEF0123456789ABCDEF:"
        "0123456789abcdef0123456789abcdef:[U]:LCT-00000000\n"
        "disabled:1001:XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX:"
        "XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX:[DU]:LCT-00000000\n"
        "broken:1002:abc\n"
        "\n";
    const auto hashes = ParsePdbeditDump(dump);
    CHECK_EQ(hashes.size(), static_cast<size_t>(1));
    CHECK(hashes.find("wll") != hashes.end());
    CHECK_EQ(hashes.at("wll").size(), static_cast<size_t>(16));
    CHECK_EQ(static_cast<unsigned char>(hashes.at("wll")[0]), 0x01);
    CHECK_EQ(static_cast<unsigned char>(hashes.at("wll")[15]), 0xef);
    CHECK(hashes.find("disabled") == hashes.end());
    CHECK(hashes.find("broken") == hashes.end());
}

TEST_CASE(Smb_Guest_Share_Policy) {
    User guest;
    guest.name = "guest";
    guest.role = "guest";

    ShareDef share;
    share.name = "videos";
    share.path = "/media/wll/videos";
    share.protocol = "smb";
    share.guestOk = true;
    CHECK(ShareAllows(guest, share, "smb"));
    CHECK(!ShareAllowsWrite(guest, share, "smb"));   // 默认访客只读

    share.guestWrite = true;
    CHECK(ShareAllowsWrite(guest, share, "smb"));

    share.guestOk = false;
    CHECK(!ShareAllows(guest, share, "smb"));
    CHECK(!ShareAllowsWrite(guest, share, "smb"));

    // 非访客用户仍按显式 ACL 判定
    User user;
    user.name = "wll";
    user.role = "user";
    share.guestOk = true;
    share.guestWrite = true;
    CHECK(!ShareAllows(user, share, "smb"));
    share.readGroups = {"user"};
    CHECK(ShareAllows(user, share, "smb"));
    CHECK(!ShareAllowsWrite(user, share, "smb"));
    share.writeGroups = {"user"};
    CHECK(ShareAllowsWrite(user, share, "smb"));
}

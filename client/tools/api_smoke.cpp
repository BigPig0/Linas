/**
 * @file api_smoke.cpp
 * @brief 客户端核心 API 冒烟：登录 / 文件 / 共享 / 回收站 / 上传下载（含进度）
 *
 * 不依赖 GUI；用于合并服务端后快速核对 LinasApi 与 REST 契约。
 * 用法：api_smoke [baseUrl] [user] [password]
 */
#include <rdcore/linas_api.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace {

int g_failed = 0;

void Check(bool ok, const char* what, const std::string& detail = {}) {
    std::printf("[%s] %s%s%s\n", ok ? " OK " : "FAIL", what,
                detail.empty() ? "" : "：", detail.c_str());
    if (!ok) ++g_failed;
}

std::string MakeTempFile(size_t bytes) {
    std::string path = "api_smoke_upload.bin";
    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (f == nullptr) return {};
    std::string block(64 * 1024, 'A');
    size_t left = bytes;
    while (left > 0) {
        const size_t n = left < block.size() ? left : block.size();
        if (std::fwrite(block.data(), 1, n, f) != n) break;
        left -= n;
    }
    std::fclose(f);
    return path;
}

} // namespace

int main(int argc, char** argv) {
    const std::string base = argc > 1 ? argv[1] : "http://127.0.0.1:18080";
    const std::string user = argc > 2 ? argv[2] : "admin";
    const std::string pass = argc > 3 ? argv[3] : "test1234";

    lrd::LinasApi api(base);
    {
        const lrd::HttpResponse probe = api.get("/");
        std::printf("连通性 GET /：HTTP %d%s%s\n", probe.status,
                    probe.error.empty() ? "" : " ", probe.error.c_str());
    }
    const lrd::LoginResult login = api.login(user, pass);
    Check(login.ok, "login", login.ok ? login.username + "/" + login.role : login.error);
    if (!login.ok) return 1;
    api.setToken(login.token);

    std::string ticket;
    Check(api.ticket(ticket) && !ticket.empty(), "ticket");

    std::vector<lrd::LinasApi::FileRoot> roots;
    const bool rootsOk = api.fileRoots(roots);
    Check(rootsOk, "files/roots", std::to_string(roots.size()) + " 个");
    std::string rootKey;
    for (const auto& r : roots) {
        std::printf("       root key=%s kind=%s label=%s\n", r.key.c_str(), r.kind.c_str(),
                    r.label.c_str());
        if (rootKey.empty()) rootKey = r.key;
    }
    if (rootKey.empty()) rootKey = "@private";

    std::vector<lrd::LinasApi::FileEntry> entries;
    bool writable = false;
    std::string err;
    const bool listOk = api.fileList(rootKey, "", entries, writable, err);
    Check(listOk, "files/list",
          std::to_string(entries.size()) + " 项" + (writable ? "（可写）" : "（只读）"));

    // 共享：create → list → delete（服务端为空目录自动创建）
    const std::string shareName = "api_smoke_share";
    err.clear();
    const bool created = api.shareCreate(shareName, "webdav", "api_smoke_share_dir", err);
    Check(created, "shares/create", err);
    std::vector<lrd::LinasApi::ShareInfo> shares;
    api.shares(shares);
    bool found = false;
    for (const auto& s : shares) found = found || s.name == shareName;
    Check(found, "shares/list 含新建项");
    err.clear();
    Check(api.shareDelete(shareName, err), "shares/delete", err);

    // 上传 → 下载（进度回调）→ 删除
    const size_t kBytes = 2 * 1024 * 1024;
    const std::string local = MakeTempFile(kBytes);
    if (!local.empty()) {
        size_t uploaded = 0;
        int lastPct = -1;
        err.clear();
        const bool up = api.fileUpload(rootKey, "api_smoke_upload.bin", local, &uploaded, err,
            [&lastPct](size_t done, size_t total) {
                const int pct = total > 0 ? static_cast<int>(done * 100 / total) : 0;
                if (pct / 25 != lastPct / 25) {   // 每 25% 打一行
                    lastPct = pct;
                    std::printf("       上传进度 %d%%（%zu/%zu）\n", pct, done, total);
                }
            });
        Check(up && uploaded == kBytes, "files/upload", err);

        size_t downloaded = 0;
        lastPct = -1;
        err.clear();
        const bool down = api.fileDownload(rootKey, "api_smoke_upload.bin", "api_smoke_download.bin",
                                           &downloaded, err,
            [&lastPct](size_t done, size_t total) {
                const int pct = total > 0 ? static_cast<int>(done * 100 / total) : 0;
                if (pct / 25 != lastPct / 25) {
                    lastPct = pct;
                    std::printf("       下载进度 %d%%（%zu/%zu）\n", pct, done, total);
                }
            });
        Check(down && downloaded == kBytes, "files/download", err);

        std::remove("api_smoke_download.bin");
        std::remove(local.c_str());
        Check(api.fileDelete(rootKey, "api_smoke_upload.bin"), "files/delete");
    }

    // 回收站：≥2 项时一项还原、另一项永久删除；仅 1 项时只测永久删除
    std::vector<std::map<std::string, std::string>> trashRows;
    bool enabled = false;
    if (api.trashRows(trashRows, enabled) && !trashRows.empty()) {
        const auto& first = trashRows.front();
        const std::string share = first.count("share") ? first.at("share") : rootKey;
        if (trashRows.size() >= 2) {
            err.clear();
            Check(api.trashRestore(share, first.at("id"), err), "trash/restore", err);
            const auto& last = trashRows.back();
            const std::string lshare = last.count("share") ? last.at("share") : share;
            err.clear();
            Check(api.trashPurgeOne(lshare, last.at("id"), err), "trash/purge", err);
        } else {
            err.clear();
            Check(api.trashPurgeOne(share, first.at("id"), err), "trash/purge", err);
            std::printf("[SKIP] trash/restore（仅一项，已用于 purge）\n");
        }
    } else {
        std::printf("[SKIP] trash/restore（回收站为空）\n");
    }

    std::printf("结果：%s（失败 %d 项）\n", g_failed == 0 ? "PASS" : "FAIL", g_failed);
    return g_failed == 0 ? 0 : 1;
}

#pragma once

#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "auth_manager.h"
#include "share.h"
#include "webdav/webdav.h"

namespace linas {

class CShareManager;

/**
 * WebDAV 资源后端：把共享定义的根目录暴露为 WebDAV 资源。
 *
 * 虚拟路径形如 `/<share>/...`；`/` 为共享列表。协议层由
 * uvNetPlus::WebDav 提供，鉴权由 CShareManager 在请求进入时注入当前用户。
 */
class CWebDavShare : public uvNetPlus::WebDav::IDavHandler {
public:
    explicit CWebDavShare(CShareManager& manager);

    /** 由鉴权回调在每次请求前设置当前用户。 */
    void SetUser(const User& user) { m_user = user; }

    bool Stat(const std::string& path, uvNetPlus::WebDav::CDavResource& out) override;
    bool List(const std::string& path, std::vector<uvNetPlus::WebDav::CDavResource>& out) override;
    bool Read(const std::string& path, std::string& out) override;
    /** Range 请求：只读所需区间，避免大文件整读入内存 */
    bool ReadRange(const std::string& path, uint64_t offset, uint64_t length,
                   std::string& out) override;
    bool Write(const std::string& path, std::string_view data) override;

    /*---------- 流式 PUT（大文件；不经内存整体缓冲）----------*/
    bool BeginPut(const std::string& path, uint64_t contentLength, std::string& error) override;
    bool WritePut(const std::string& path, const char* data, size_t len) override;
    void EndPut(const std::string& path, bool ok) override;
    bool MkCol(const std::string& path) override;
    bool Remove(const std::string& path) override;
    bool Copy(const std::string& src, const std::string& dst, bool overwrite) override;
    bool Move(const std::string& src, const std::string& dst, bool overwrite) override;

private:
    void Fill(const std::filesystem::path& fp, const std::string& vpath,
              uvNetPlus::WebDav::CDavResource& out);

    CShareManager& m_manager;
    User           m_user;

    /** 进行中的流式 PUT：虚拟路径 -> 输出流与真实路径 */
    struct PutState {
        std::shared_ptr<std::ofstream> out;
        std::string                    fsPath;   // 正在写的临时文件（失败时清理）
        std::string                    target;   // 最终目标路径
    };
    std::map<std::string, PutState> m_puts;
    std::string m_lastError;      // 最近一次失败原因（回收站/删除等）
};

} // namespace linas

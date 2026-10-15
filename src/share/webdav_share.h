#pragma once

#include <filesystem>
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
    bool Write(const std::string& path, std::string_view data) override;
    bool MkCol(const std::string& path) override;
    bool Remove(const std::string& path) override;
    bool Copy(const std::string& src, const std::string& dst, bool overwrite) override;
    bool Move(const std::string& src, const std::string& dst, bool overwrite) override;

private:
    void Fill(const std::filesystem::path& fp, const std::string& vpath,
              uvNetPlus::WebDav::CDavResource& out);

    CShareManager& m_manager;
    User           m_user;
};

} // namespace linas

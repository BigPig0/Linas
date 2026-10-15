#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "webdav/webdav.h"

namespace linas {

/**
 * WebDAV 资源后端：把共享根目录暴露为 WebDAV 资源。
 *
 * 协议层由 uvNetPlus::WebDav 提供，本类只负责文件系统语义。
 */
class CWebDavShare : public uvNetPlus::WebDav::IDavHandler {
public:
    explicit CWebDavShare(std::string root);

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

    std::string m_root;
};

} // namespace linas

#pragma once

#include <string>

namespace linas {

struct ShareDef;
struct User;

/**
 * 共享访问判定的公共实现（与 CShareManager 使用同一套规则）。
 *
 * 抽成自由函数的原因：Web 管理面（linas-web）通常不加载 share 模块，
 * 但仍需按共享的 protocol/read/write 白名单判定访问与写入。
 */
bool ShareServiceAllowed(const ShareDef& share, const std::string& service);

/** 是否允许该用户按服务读取共享（service 为空 = 不校验协议） */
bool ShareAllows(const User& user, const ShareDef& share,
                 const std::string& service = std::string());

/** 是否允许写入（必须显式出现在 writeUsers/writeGroups 中） */
bool ShareAllowsWrite(const User& user, const ShareDef& share,
                      const std::string& service = std::string());

/**
 * 细粒度权限：配置了 acl_entries 时按 5 位权限判定；未配置时回退到
 * 旧的 read/write 列表（读 → 查看/下载，写 → 上传/删除/分享）。
 */
bool ShareAllowsPerm(const User& user, const ShareDef& share,
                     const std::string& service, int permission);

} // namespace linas

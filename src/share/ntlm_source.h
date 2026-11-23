#pragma once

#include <map>
#include <string>

namespace linas {

/**
 * 解析 `pdbedit -L -w`（smbpasswd 格式）输出，返回 username → 16 字节 NT 哈希。
 *
 * 每行形如：
 *   user:uid:LMHASH:NTHASH:[U]:LCT-xxxxx
 * NT 哈希为 32 位十六进制；被禁用/无口令的账号（NO PASSWORD...）跳过。
 */
std::map<std::string, std::string> ParsePdbeditDump(const std::string& text);

/**
 * 执行 `pdbedit -L -w` 并解析。需要 root（读取 /var/lib/samba/private/passdb.tdb）。
 * @param pdbeditBin 可配置路径（默认 pdbedit）
 */
bool LoadSambaNtHashes(const std::string& pdbeditBin,
                       std::map<std::string, std::string>& out, std::string& error);

} // namespace linas

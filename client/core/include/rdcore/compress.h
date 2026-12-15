#pragma once

#include <string>

namespace lrd {

/**
 * zstd 解压。官方被控端剪贴板 `Clipboard.compress=true` 时内容用 zstd 压缩
 * （hbb_common::compress，见 client_proto.md §2.4）；解压失败、输入为空或
 * 超过 16MB 上限返回 false（out 清空）。
 */
bool ZstdDecompress(const std::string& in, std::string& out);

} // namespace lrd

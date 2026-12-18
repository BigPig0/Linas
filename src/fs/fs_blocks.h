#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace linas {

/** 逐块哈希（S3 块级同步）：块尺寸 128 KiB–16 MiB 2 的幂。 */
struct FsBlock {
    int         idx = 0;
    int64_t     offset = 0;
    int         size = 0;
    std::string hash;   // SHA-256 小写 hex
};

/** 最大块数（对齐 Syncthing DesiredPerFileBlocks，16 MiB × 65536 = 1 TiB 封顶）。 */
constexpr int kMaxBlocks = 65536;

/**
 * 文件块尺寸：选最小的 2 的幂使每文件 ≤ 2000 块（对齐 Syncthing
 * protocol.BlockSize）。oldSize > 0 时按扫描保留规则（新旧相差 ≤ 2× 沿用旧档）
 * 避免块尺寸抖动。
 */
int BlockSizeFor(int64_t fileSize, int64_t oldSize = 0);

/**
 * 流式计算逐块与整文件 SHA-256（只读一遍文件）。
 * @param wholeHash 返回整文件哈希（小写 hex）
 */
bool ComputeBlocks(const std::filesystem::path& file, int blockSize,
                   std::vector<FsBlock>& out, std::string& wholeHash,
                   std::string& error);

/**
 * 按目标块清单组装新文件：basis 命中的块从旧文件拷贝，其余按 idx 顺序
 * 从上传流读取；逐块与整文件哈希校验，全部通过后写出 out 并落盘。
 * 任一校验失败即返回 false（调用方应退回整文件上传）。
 */
bool AssembleDelta(const std::filesystem::path& basisFile,
                   const std::vector<FsBlock>& basisBlocks,
                   const std::vector<FsBlock>& targetBlocks,
                   const std::filesystem::path& streamFile,
                   const std::filesystem::path& outFile,
                   const std::string& targetHash, std::string& error);

} // namespace linas

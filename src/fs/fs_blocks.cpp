#include "fs_blocks.h"

#include <algorithm>
#include <cstdio>
#include <map>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#include "crypto/sha256.h"

namespace linas {

int BlockSizeFor(int64_t fileSize, int64_t oldSize) {
    int blockSize = 128 * 1024;
    while(fileSize >= 2000LL * blockSize && blockSize < 16 * 1024 * 1024)
        blockSize *= 2;
    if(oldSize > 0 && oldSize != fileSize) {
        // 新旧档相差 ≤ 2× 时保留旧档（对齐 walker 的块尺寸保留规则）
        int old = static_cast<int>(oldSize);
        if(blockSize > old && blockSize / old <= 2)
            blockSize = old;
        else if(old > blockSize && old / blockSize <= 2)
            blockSize = old;
    }
    return blockSize;
}

namespace {

/** 32 字节摘要 → 小写 hex（注意：SHA256::ComputeHex 是"对输入再哈希"，不是格式化）。 */
std::string HexOfDigest(const uint8_t digest[32]) {
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for(size_t i = 0; i < 32; ++i) {
        out += kHex[digest[i] >> 4];
        out += kHex[digest[i] & 0x0f];
    }
    return out;
}

bool SyncAndClose(std::FILE* file, std::string& error) {
    bool ok = true;
    if(std::fflush(file) != 0) {
        error = "刷盘失败";
        ok = false;
    }
#ifdef _WIN32
    if(ok && _commit(_fileno(file)) != 0) {
        error = "落盘失败";
        ok = false;
    }
#else
    if(ok && ::fsync(::fileno(file)) != 0) {
        error = "落盘失败";
        ok = false;
    }
#endif
    if(std::fclose(file) != 0 && ok) {
        error = "关闭文件失败";
        ok = false;
    }
    return ok;
}

} // namespace

bool ComputeBlocks(const std::filesystem::path& file, int blockSize,
                   std::vector<FsBlock>& out, std::string& wholeHash,
                   std::string& error) {
    out.clear();
    wholeHash.clear();
    if(blockSize < 128 * 1024 || blockSize > 16 * 1024 * 1024) {
        error = "块尺寸非法";
        return false;
    }
    std::FILE* f = std::fopen(file.string().c_str(), "rb");
    if(f == nullptr) {
        error = "打开文件失败";
        return false;
    }
    std::vector<char> buf(blockSize);
    crypto::SHA256 whole;
    whole.Init();
    int idx = 0;
    while(true) {
        const size_t n = std::fread(buf.data(), 1, buf.size(), f);
        if(n == 0)
            break;
        whole.Update(reinterpret_cast<const uint8_t*>(buf.data()), n);
        uint8_t digest[32];
        crypto::SHA256 block;
        block.Init();
        block.Update(reinterpret_cast<const uint8_t*>(buf.data()), n);
        block.Finalize();
        block.Result(digest);
        FsBlock item;
        item.idx = idx;
        item.offset = static_cast<int64_t>(idx) * blockSize;
        item.size = static_cast<int>(n);
        item.hash = HexOfDigest(digest);
        ++idx;
        out.push_back(std::move(item));
        if(n < buf.size())
            break;
        if(out.size() > static_cast<size_t>(kMaxBlocks)) {
            std::fclose(f);
            error = "块数超出上限";
            return false;
        }
    }
    std::fclose(f);
    whole.Finalize();
    uint8_t digest[32];
    whole.Result(digest);
    wholeHash = HexOfDigest(digest);
    return true;
}

bool AssembleDelta(const std::filesystem::path& basisFile,
                   const std::vector<FsBlock>& basisBlocks,
                   const std::vector<FsBlock>& targetBlocks,
                   const std::filesystem::path& streamFile,
                   const std::filesystem::path& outFile,
                   const std::string& targetHash, std::string& error) {
    // basis 块按哈希索引（同哈希取第一条）
    std::map<std::string, const FsBlock*> basis;
    for(const auto& b : basisBlocks)
        basis.emplace(b.hash, &b);

    std::FILE* in = std::fopen(basisFile.string().c_str(), "rb");
    if(in == nullptr) {
        error = "打开基准文件失败";
        return false;
    }
    std::FILE* stream = std::fopen(streamFile.string().c_str(), "rb");
    if(stream == nullptr) {
        std::fclose(in);
        error = "上传数据缺失";
        return false;
    }
    std::FILE* out = std::fopen(outFile.string().c_str(), "wb");
    if(out == nullptr) {
        std::fclose(in);
        std::fclose(stream);
        error = "创建组装文件失败";
        return false;
    }

    crypto::SHA256 whole;
    whole.Init();
    bool ok = true;
    std::vector<char> buf;
    const auto fail = [&](const char* msg) {
        error = msg;
        ok = false;
    };

    for(const auto& t : targetBlocks) {
        const FsBlock* src = nullptr;
        auto it = basis.find(t.hash);
        if(it != basis.end() && it->second->size == t.size)
            src = it->second;
        buf.resize(static_cast<size_t>(t.size));
        size_t n;
        if(src != nullptr) {
            if(std::fseek(in, src->offset, SEEK_SET) != 0) {
                fail("定位基准块失败");
                break;
            }
            n = std::fread(buf.data(), 1, buf.size(), in);
        } else {
            n = std::fread(buf.data(), 1, buf.size(), stream);
        }
        if(n != buf.size()) {
            fail(src != nullptr ? "基准块读取失败" : "增量流不完整（客户端应整传）");
            break;
        }
        uint8_t digest[32];
        crypto::SHA256 block;
        block.Init();
        block.Update(reinterpret_cast<const uint8_t*>(buf.data()), n);
        block.Finalize();
        block.Result(digest);
        if(HexOfDigest(digest) != t.hash) {
            fail("块哈希不匹配（基准已变化，客户端应整传）");
            break;
        }
        whole.Update(reinterpret_cast<const uint8_t*>(buf.data()), n);
        if(std::fwrite(buf.data(), 1, n, out) != n) {
            fail("写出组装文件失败");
            break;
        }
    }

    std::fclose(in);
    std::fclose(stream);
    if(!ok) {
        std::fclose(out);
        return false;
    }
    whole.Finalize();
    uint8_t digest[32];
    whole.Result(digest);
    if(HexOfDigest(digest) != targetHash) {
        std::fclose(out);
        error = "整文件哈希不匹配（基准已变化，客户端应整传）";
        return false;
    }
    if(!SyncAndClose(out, error))
        return false;
    return true;
}

} // namespace linas

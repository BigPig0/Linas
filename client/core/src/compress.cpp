#include "rdcore/compress.h"

#include <cstddef>
#include <cstdint>

// 单文件 zstd 解压器（thirdparty/zstddeclib.c，v1.5 系列，BSD/GPLv2 双许可）。
// 这里只声明用到的流式解压 API，避免把整份 zstd 头文件带进客户端。
extern "C" {
typedef struct ZSTD_DCtx_s ZSTD_DCtx;
typedef ZSTD_DCtx ZSTD_DStream;
typedef struct ZSTD_inBuffer_s {
    const void* src;
    size_t size;
    size_t pos;
} ZSTD_inBuffer;
typedef struct ZSTD_outBuffer_s {
    void* dst;
    size_t size;
    size_t pos;
} ZSTD_outBuffer;

ZSTD_DStream* ZSTD_createDStream(void);
size_t ZSTD_freeDStream(ZSTD_DStream* zds);
size_t ZSTD_initDStream(ZSTD_DStream* zds);
size_t ZSTD_decompressStream(ZSTD_DStream* zds, ZSTD_outBuffer* output, ZSTD_inBuffer* input);
unsigned ZSTD_isError(size_t code);
}

namespace lrd {

bool ZstdDecompress(const std::string& in, std::string& out) {
    out.clear();
    if (in.empty()) return false;
    constexpr size_t kMaxOut = 16u << 20;   // 剪贴板解压上限（防异常帧）
    ZSTD_DStream* ds = ZSTD_createDStream();
    if (ds == nullptr) return false;
    if (ZSTD_isError(ZSTD_initDStream(ds))) {
        ZSTD_freeDStream(ds);
        return false;
    }

    ZSTD_inBuffer ib{in.data(), in.size(), 0};
    char chunk[16384];
    bool ok = false;
    while (true) {
        ZSTD_outBuffer ob{chunk, sizeof(chunk), 0};
        const size_t rc = ZSTD_decompressStream(ds, &ob, &ib);
        if (ZSTD_isError(rc)) break;
        if (ob.pos > 0) {
            if (out.size() + ob.pos > kMaxOut) break;
            out.append(chunk, ob.pos);
        }
        if (rc == 0) {                      // 当前帧解完
            ok = true;
            break;
        }
        // 输入已耗尽但帧还没解完：输出没满说明是截断帧，直接失败
        if (ib.pos >= ib.size && ob.pos < sizeof(chunk)) break;
    }
    ZSTD_freeDStream(ds);
    if (!ok) out.clear();
    return ok;
}

} // namespace lrd

#include "memctrl.h"

#include <thread>

#if defined(__GLIBC__)
#include <malloc.h>
#elif defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <malloc/malloc.h>
#endif

namespace linas {
namespace memctrl {

unsigned EffectiveArenaMax(int configured) {
#if defined(__GLIBC__)
    if(configured > 0)
        return static_cast<unsigned>(configured);
    // 自动：arena 数 ≈ 核心数，兼顾 worker 并发吞吐与空闲占用（含主 arena）
    const unsigned cores = std::thread::hardware_concurrency();
    const unsigned autoMax = cores == 0 ? 2u : (cores < 4u ? cores : 4u);
    return autoMax;
#else
    (void)configured;
    return 0;                                 // 非 glibc：无需限制
#endif
}

void Configure(unsigned arenaMax) {
#if defined(__GLIBC__)
    if(arenaMax > 0)
        mallopt(M_ARENA_MAX, static_cast<int>(arenaMax));
#else
    (void)arenaMax;                           // Windows/musl/macOS：无需配置
#endif
}

bool Trim() {
#if defined(__GLIBC__)
    return malloc_trim(0) != 0;
#elif defined(_WIN32)
    // 堆碎片整理（UCRT 堆顶空闲区会自动反提交，Compact 合并中间空洞）
    return HeapCompact(GetProcessHeap(), 0) != 0;
#elif defined(__APPLE__)
    return malloc_zone_pressure_relief(malloc_default_zone(), 0, 0) != 0;
#else
    return false;                             // musl mallocng：free 已积极归还，无需 trim
#endif
}

bool TrimSupported() {
#if defined(__GLIBC__) || defined(_WIN32) || defined(__APPLE__)
    return true;
#else
    return false;
#endif
}

} // namespace memctrl
} // namespace linas

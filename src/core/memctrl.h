#pragma once

#include <cstddef>

namespace linas {

/**
 * 分配器内存控制（跨平台抽象）。
 *
 * 背景：glibc 每线程 malloc arena 一旦分配不归还内核，多线程服务进程
 * （libuv worker、ffmpeg 等）会各囤 30~60M 空闲页，RSS+Swap 长期虚高。
 * Windows（堆管理器）/musl（mallocng，free 即积极归还）/macOS（malloc zone）
 * 均无此问题，相关调用在这些平台为安全空操作。
 *
 * 配置语义：[Core] mallocArenaMax
 *   0 = 自动（推荐）：glibc 上取 min(4, CPU 核数)，兼顾并发吞吐与占用；
 *       非 glibc 平台 = 不限制（无需限制）。
 *   >0 = 固定上限（glibc 专属语义；其它平台忽略）。
 */
namespace memctrl {

/** 解析 mallocArenaMax 的有效值（0 → 自动；非 glibc 平台返回 0 = 不限制） */
unsigned EffectiveArenaMax(int configured);

/** 启动时配置分配器（每进程一次，须在创建工作线程前调用） */
void Configure(unsigned arenaMax);

/** 归还分配器空闲页给内核。返回是否执行了平台相关动作（无动作为 false）。 */
bool Trim();

/** 本平台是否支持 Trim()（不支持时调用方可不注册定时器） */
bool TrimSupported();

} // namespace memctrl
} // namespace linas

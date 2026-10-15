#pragma once

/**
 * Linas —— NAS 系统功能合集的总入口头文件。
 *
 * 设计目标：以“核心框架 + 功能模块 + 独立守护进程”的方式，
 * 承载一个私有 NAS 系统所需的各类能力（媒体库、存储、共享、用户、
 * 元数据、Web API、备份等）。各功能既可被独立进程使用，也可被组合。
 */

#include "version.h"
#include "log.h"
#include "config.h"
#include "module.h"
#include "scheduler.h"
#include "database.h"
#include "event_bus.h"
#include "application.h"

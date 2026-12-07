#pragma once
/** Windows 下的 <strings.h> 替身：只提供大小写不敏感比较。 */
#if !defined(_WIN32)
#error "本文件仅用于 Windows"
#endif
#include <string.h>
#include "../win_compat.h"

#pragma once

#include "spiffs_config.h"

// 鱼缸的大型只读造景很少重写。默认年龄权重在接近满盘时会连续选中完整的老块，
// 用尽一轮 GC 的次数却没有释放任何页。先按可回收页数排序，页数相同时仍用
// SDK 的擦除年龄和活跃页开销打分。IDF 5.5.3 的年龄为 16 位，4 KiB 块最多
// 有 15 个数据页，这一分值覆盖整个年龄范围，总分仍在有符号 32 位范围内。
#undef SPIFFS_GC_HEUR_W_DELET
#define SPIFFS_GC_HEUR_W_DELET (65536 * SPIFFS_GC_HEUR_W_ERASE_AGE)

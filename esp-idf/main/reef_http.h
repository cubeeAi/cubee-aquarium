#pragma once

#include "esp_err.h"

// 以 STA 启动无线电，配网热点和网页由网络任务按需开启。
esp_err_t reefStartNetwork();

// 由网络任务在公共配网服务的生命周期外切换 AP，不持有状态锁。
esp_err_t reefSetHotspot(bool open);

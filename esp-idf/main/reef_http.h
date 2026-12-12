#pragma once

#include "esp_err.h"

// 以 STA 启动无线电，配网热点和网页由网络任务按需开启。
esp_err_t reefStartNetwork();

// 由网络任务操作 AP 和 HTTP 生命周期。不得持有配网状态锁。
esp_err_t reefSetSetupPortal(bool open);

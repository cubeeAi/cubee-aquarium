#pragma once

#include <string>

#include "esp_err.h"

enum class ReefRoute { State, Portal, Seam, Transfer };

/** 已限制总长度的浏览器请求，读取参数时完成 URL 解码。 */
struct ReefRequest {
  ReefRoute route;
  std::string form;
  int rssi = -127;
  bool get(const char *name, std::string &value) const;
  std::string arg(const char *name) const;
};

/** 应用在状态锁内填好响应，HTTP 任务在释放锁后发送。 */
struct ReefReply {
  int status = 200;
  std::string json;
};

using ReefHandler = void (*)(const ReefRequest &, ReefReply &);

// AP 沿用现有鱼缸网络，服务端注册原有网页和状态路由。
esp_err_t reefStartNetwork(ReefHandler handler);

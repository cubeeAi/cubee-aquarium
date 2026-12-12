#include "reef_http.h"
#include "reef_network.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

#include "esp_app_desc.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/sockets.h"

extern const uint8_t wifiPageStart[] asm("_binary_wifi_setup_html_start");
extern const uint8_t wifiPageEnd[] asm("_binary_wifi_setup_html_end");

namespace {
// 沿用上游原型设备的公开本地热点设置。没有配置外部网络。
constexpr char kSsid[] = "PocketReef";
constexpr char kPassword[] = "Reef-258614";
constexpr size_t kFormLimit = 512;
constexpr char kTag[] = "reef_http";
esp_netif_t *ap = nullptr;
esp_netif_t *sta = nullptr;
bool driverInitialized = false;
httpd_handle_t portal = nullptr;

int hexValue(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

/** 从 DeskBuddy 移植 AP 接口限制及 IPv4-mapped IPv6 处理。 */
bool socketLocalIPv4(int socket, uint32_t &ip) {
  sockaddr_storage address{};
  socklen_t size = sizeof address;
  if (getsockname(socket, reinterpret_cast<sockaddr *>(&address), &size) != 0) return false;
  if (address.ss_family == AF_INET) {
    ip = reinterpret_cast<const sockaddr_in &>(address).sin_addr.s_addr;
    return true;
  }
#if CONFIG_LWIP_IPV6
  if (address.ss_family == AF_INET6) {
    const auto &v6 = reinterpret_cast<const sockaddr_in6 &>(address).sin6_addr;
    if (IN6_IS_ADDR_V4MAPPED(&v6)) {
      std::memcpy(&ip, v6.s6_addr + 12, sizeof ip);
      return true;
    }
  }
#endif
  return false;
}

esp_err_t apOnly(httpd_handle_t, int socket) {
  esp_netif_ip_info_t info{};
  uint32_t destination = 0;
  return ap && esp_netif_get_ip_info(ap, &info) == ESP_OK &&
         socketLocalIPv4(socket, destination) && destination == info.ip.addr ? ESP_OK : ESP_FAIL;
}

/** 请求行和正文最多分别占 512 字节；慢请求由 HTTP 任务的 socket 超时收口。 */
bool readForm(httpd_req_t *request, std::string &form) {
  const size_t querySize = httpd_req_get_url_query_len(request);
  const size_t bodySize = request->content_len;
  const size_t join = querySize && bodySize ? 1 : 0;
  if (querySize > kFormLimit || bodySize > kFormLimit || querySize + join + bodySize > kFormLimit)
    return false;

  std::array<char, kFormLimit + 1> buffer{};
  if (querySize &&
      httpd_req_get_url_query_str(request, buffer.data(), querySize + 1) != ESP_OK) return false;
  if (join) buffer[querySize] = '&';
  size_t offset = querySize + join;
  const size_t end = offset + bodySize;
  const int64_t deadline = esp_timer_get_time() + 1000000;
  while (offset < end) {
    if (esp_timer_get_time() >= deadline) return false;
    int read = httpd_req_recv(request, buffer.data() + offset, end - offset);
    if (read <= 0) return false;
    offset += read;
  }
  form.assign(buffer.data(), end);
  return true;
}

esp_err_t health(httpd_req_t *request) {
  httpd_resp_set_type(request, "application/json");
  char json[96];
  std::snprintf(json, sizeof json, "{\"ok\":true,\"version\":\"%s\",\"framework\":\"esp-idf\"}",
                esp_app_get_description()->version);
  return httpd_resp_sendstr(request, json);
}

/** 热点首页和 /wifi 均展示配网表单，保存动作只在配网窗口受理。 */
esp_err_t setupPage(httpd_req_t *request) {
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  httpd_resp_set_type(request, "text/html; charset=utf-8");
  return httpd_resp_send(request, reinterpret_cast<const char *>(wifiPageStart),
                         wifiPageEnd - wifiPageStart);
}

esp_err_t wifiStatus(httpd_req_t *request) {
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  httpd_resp_set_type(request, "application/json; charset=utf-8");
  const auto state = reefNetworkStatus();
  return httpd_resp_send(request, state.data(), state.size());
}

esp_err_t scanWifi(httpd_req_t *request) {
  if (!reefProvisioningOpen())
    return httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Wi-Fi setup is closed");
  std::string query;
  if (!readForm(request, query))
    return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid request");
  if (query == "start=1") {
    char intent[4]{};
    if (httpd_req_get_hdr_value_str(request, "X-Reef-Provision", intent, sizeof intent) != ESP_OK ||
        std::strcmp(intent, "1") != 0)
      return httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Missing scan intent");
    if (reefRequestScan() != ESP_OK) {
      httpd_resp_set_status(request, "409 Conflict");
      return httpd_resp_sendstr(request, "Wi-Fi setup busy");
    }
  }
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  httpd_resp_set_type(request, "application/json; charset=utf-8");
  const auto scan = reefScanJson();
  return httpd_resp_send(request, scan.data(), scan.size());
}

bool formValue(const std::string &form, const char *name, std::string &value) {
  // 配网字段名固定为 ASCII，解码字段值时拒绝无效转义和 NUL。
  value.clear();
  std::string_view remainder(form);
  while (!remainder.empty()) {
    auto amp = remainder.find('&');
    auto field = remainder.substr(0, amp);
    auto equal = field.find('=');
    if (equal != std::string_view::npos && field.substr(0, equal) == name) {
      auto encoded = field.substr(equal + 1);
      for (size_t i = 0; i < encoded.size(); ++i) {
        char c = encoded[i];
        if (c == '+') c = ' ';
        else if (c == '%') {
          if (i + 2 >= encoded.size()) { value.clear(); return false; }
          int hi = hexValue(encoded[i + 1]), lo = hexValue(encoded[i + 2]);
          if (hi < 0 || lo < 0) { value.clear(); return false; }
          c = static_cast<char>((hi << 4) | lo);
          i += 2;
        }
        if (c == '\0') { value.clear(); return false; }
        value += c;
      }
      return true;
    }
    if (amp == std::string_view::npos) break;
    remainder.remove_prefix(amp + 1);
  }
  return false;
}

esp_err_t saveWifi(httpd_req_t *request) {
  // 自定义请求头依赖同源 fetch。浏览器跨站表单不能附加此头。
  char intent[4]{};
  if (!reefProvisioningOpen() ||
      httpd_req_get_hdr_value_str(request, "X-Reef-Provision", intent, sizeof intent) != ESP_OK ||
      std::strcmp(intent, "1") != 0)
    return httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Wi-Fi setup is closed");
  std::string form, ssid, pass;
  if (httpd_req_get_url_query_len(request) || !readForm(request, form) ||
      std::count(form.begin(), form.end(), '&') != 1 ||
      !formValue(form, "ssid", ssid) || !formValue(form, "pass", pass))
    return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Expected ssid and pass");
  const esp_err_t status = reefSubmitWifi(ssid, pass);
  if (status == ESP_ERR_INVALID_ARG)
    return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid SSID or password");
  if (status != ESP_OK) {
    httpd_resp_set_status(request, "409 Conflict");
    return httpd_resp_sendstr(request, "Wi-Fi setup busy");
  }
  httpd_resp_set_status(request, "202 Accepted");
  return wifiStatus(request);
}

/** HTTP 任务有独立的栈和连接上限，慢客户端不会占用 LCD 绘制任务。 */
esp_err_t startHttp() {
  if (portal) return ESP_OK;
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.max_open_sockets = 4;
  config.max_uri_handlers = 6;
  config.open_fn = apOnly;
  config.stack_size = 6144;
  config.recv_wait_timeout = 1;
  config.send_wait_timeout = 2;
  config.lru_purge_enable = true;
  httpd_handle_t server = nullptr;
  esp_err_t err = httpd_start(&server, &config);
  if (err != ESP_OK) return err;

  const httpd_uri_t routes[] = {
      {"/", HTTP_GET, setupPage, nullptr},
      {"/health", HTTP_GET, health, nullptr},
      {"/wifi", HTTP_GET, setupPage, nullptr},
      {"/wifi/status", HTTP_GET, wifiStatus, nullptr},
      {"/scan", HTTP_GET, scanWifi, nullptr},
      {"/save", HTTP_POST, saveWifi, nullptr},
  };
  for (const auto &route : routes) {
    err = httpd_register_uri_handler(server, &route);
    if (err != ESP_OK) {
      httpd_stop(server);
      return err;
    }
  }
  portal = server;
  return ESP_OK;
}
} // namespace

esp_err_t reefSetSetupPortal(bool open) {
  wifi_mode_t mode = WIFI_MODE_NULL;
  esp_err_t err = esp_wifi_get_mode(&mode);
  if (err != ESP_OK) return err;
  const auto wanted = open ? WIFI_MODE_APSTA : WIFI_MODE_STA;
  if (mode != wanted) {
    // 正常开关只改变 AP，STA 保持启动和已关联状态。
    err = esp_wifi_set_mode(wanted);
    if (err != ESP_OK) return err;
  }
  if (open) {
    err = startHttp();
    if (err != ESP_OK && esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK)
      ESP_LOGW(kTag, "could not close hotspot after HTTP startup failure");
    if (err == ESP_OK) {
      esp_netif_ip_info_t ip{};
      if (esp_netif_get_ip_info(ap, &ip) == ESP_OK)
        std::printf("PHONE_HOTSPOT_READY ssid=%s ip=" IPSTR "\n", kSsid, IP2STR(&ip.ip));
    }
  } else if (portal) {
    // 先停止无线广播，再释放 HTTP 连接和服务器任务。失败时保留句柄供下次重试。
    err = httpd_stop(portal);
    if (err == ESP_OK) {
      portal = nullptr;
      std::printf("PHONE_HOTSPOT_STOPPED\n");
    }
  }
  return err;
}

esp_err_t reefStartNetwork() {
  // 网络初始化失败可由 BOOT 长按重试。已建的接口和驱动复用。
  esp_err_t err = ESP_OK;
  if (!ap) {
    err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
    ap = esp_netif_create_default_wifi_ap();
    if (!ap) return ESP_ERR_NO_MEM;
  }
  if (!sta) sta = esp_netif_create_default_wifi_sta();
  if (!sta) return ESP_ERR_NO_MEM;
  if (!driverInitialized) {
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    init.nvs_enable = 0;
    err = esp_wifi_init(&init);
    if (err != ESP_OK) return err;
    driverInitialized = true;
  }
  err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
  if (err == ESP_OK) err = reefPrepareStation();
  // 无线电启动前写入 AP 参数，给后续手动配网使用。实际启动只启用 STA。
  if (err == ESP_OK) err = esp_wifi_set_mode(WIFI_MODE_APSTA);
  if (err != ESP_OK) return err;

  wifi_config_t config = {};
  std::memcpy(config.ap.ssid, kSsid, sizeof kSsid);
  std::memcpy(config.ap.password, kPassword, sizeof kPassword);
  config.ap.ssid_len = sizeof kSsid - 1;
  config.ap.channel = 1;
  config.ap.max_connection = 2;
  config.ap.authmode = WIFI_AUTH_WPA2_PSK;
  err = esp_wifi_set_config(WIFI_IF_AP, &config);
  if (err == ESP_OK) err = esp_wifi_set_mode(WIFI_MODE_STA);
  if (err == ESP_OK) err = esp_wifi_start();
  if (err != ESP_OK) return err;

  err = esp_wifi_set_max_tx_power(kReefWifiTxPower);
  if (err == ESP_OK) err = reefRunStation();
  if (err != ESP_OK) {
    const auto stopped = esp_wifi_stop();
    if (stopped != ESP_OK) ESP_LOGW(kTag, "Wi-Fi startup cleanup: %s", esp_err_to_name(stopped));
  }
  return err;
}

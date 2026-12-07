#include "reef_http.h"
#include "reef_network.h"

#include <algorithm>

#include <array>
#include <cstdio>
#include <cstring>
#include <string_view>

#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wifi_ap_get_sta_list.h"
#include "lwip/sockets.h"

extern const uint8_t pageStart[] asm("_binary_index_html_start");
extern const uint8_t pageEnd[] asm("_binary_index_html_end");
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
ReefHandler appHandler = nullptr;

int hexValue(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

/** 从 DeskBuddy 移植 AP 接口限制及 IPv4-mapped IPv6 处理。 */
bool socketIPv4(int socket, bool local, uint32_t &ip) {
  sockaddr_storage address{};
  socklen_t size = sizeof address;
  const int result = local
      ? getsockname(socket, reinterpret_cast<sockaddr *>(&address), &size)
      : getpeername(socket, reinterpret_cast<sockaddr *>(&address), &size);
  if (result != 0) return false;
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
         socketIPv4(socket, true, destination) && destination == info.ip.addr ? ESP_OK : ESP_FAIL;
}

/** 使用实际连接 IP 找到请求手机；单终端时允许 DHCP 尚未同步的原有回退。 */
int peerRssi(httpd_req_t *request) {
  wifi_sta_list_t stations = {};
  if (esp_wifi_ap_get_sta_list(&stations) != ESP_OK) return -127;

  uint32_t peer = 0;
  wifi_sta_mac_ip_list_t addresses = {};
  if (socketIPv4(httpd_req_to_sockfd(request), false, peer) &&
      esp_wifi_ap_get_sta_list_with_ip(&stations, &addresses) == ESP_OK) {
    for (int i = 0; i < addresses.num; ++i) {
      if (addresses.sta[i].ip.addr != peer) continue;
      for (int j = 0; j < stations.num; ++j) {
        if (!std::memcmp(addresses.sta[i].mac, stations.sta[j].mac, 6)) return stations.sta[j].rssi;
      }
    }
  }
  return stations.num == 1 ? stations.sta[0].rssi : -127;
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

/** 上游网页按 HTTP 状态识别跨屏争用、租约过期和无效请求。 */
const char *httpStatus(int status) {
  switch (status) {
    case 400: return "400 Bad Request";
    case 409: return "409 Conflict";
    case 412: return "412 Precondition Failed";
    case 423: return "423 Locked";
    default: return "200 OK";
  }
}

esp_err_t servePage(httpd_req_t *request) {
  httpd_resp_set_hdr(request, "Cache-Control", "no-cache");
  httpd_resp_set_type(request, "text/html; charset=utf-8");
  return httpd_resp_send(request, reinterpret_cast<const char *>(pageStart), pageEnd - pageStart);
}

esp_err_t health(httpd_req_t *request) {
  httpd_resp_set_type(request, "application/json");
  return httpd_resp_sendstr(request, "{\"ok\":true,\"version\":\"REEF_LINK_STABLE_V30\",\"framework\":\"esp-idf\"}");
}

/** 网络读取和发送在 HTTP 任务中运行，应用回调只生成这次请求的快照。 */
esp_err_t serveApi(httpd_req_t *request) {
  ReefRequest input{*static_cast<const ReefRoute *>(request->user_ctx), {}, -127};
  if (!readForm(request, input.form)) {
    httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid or oversized form");
    return ESP_FAIL;
  }
  input.rssi = peerRssi(request);
  ReefReply reply;
  appHandler(input, reply);
  httpd_resp_set_status(request, httpStatus(reply.status));
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  httpd_resp_set_type(request, "application/json; charset=utf-8");
  return httpd_resp_send(request, reply.json.data(), reply.json.size());
}

/** 配网页与鱼缸共用热点端口，保存动作只能在配网窗口提交。 */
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

esp_err_t saveWifi(httpd_req_t *request) {
  // 自定义请求头依赖同源 fetch。浏览器跨站表单不能附加此头。
  char intent[4]{};
  if (!reefProvisioningOpen() ||
      httpd_req_get_hdr_value_str(request, "X-Reef-Provision", intent, sizeof intent) != ESP_OK ||
      std::strcmp(intent, "1") != 0)
    return httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Wi-Fi setup is closed");
  ReefRequest form{ReefRoute::State, {}, -127};
  std::string ssid, pass;
  if (httpd_req_get_url_query_len(request) || !readForm(request, form.form) ||
      std::count(form.form.begin(), form.form.end(), '&') != 1 ||
      !form.get("ssid", ssid) || !form.get("pass", pass))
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
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.max_open_sockets = 4;
  config.max_uri_handlers = 12;
  config.open_fn = apOnly;
  config.stack_size = 6144;
  config.recv_wait_timeout = 1;
  config.send_wait_timeout = 2;
  config.lru_purge_enable = true;
  httpd_handle_t server = nullptr;
  esp_err_t err = httpd_start(&server, &config);
  if (err != ESP_OK) return err;

  static ReefRoute state = ReefRoute::State, portal = ReefRoute::Portal;
  static ReefRoute seam = ReefRoute::Seam, transfer = ReefRoute::Transfer;
  const httpd_uri_t routes[] = {
      {"/", HTTP_GET, servePage, nullptr},
      {"/health", HTTP_GET, health, nullptr},
      {"/wifi", HTTP_GET, setupPage, nullptr},
      {"/wifi/status", HTTP_GET, wifiStatus, nullptr},
      {"/scan", HTTP_GET, scanWifi, nullptr},
      {"/save", HTTP_POST, saveWifi, nullptr},
      {"/api/state", HTTP_GET, serveApi, &state},
      {"/api/portal", HTTP_POST, serveApi, &portal},
      {"/api/seam", HTTP_POST, serveApi, &seam},
      {"/api/transfer", HTTP_POST, serveApi, &transfer},
  };
  for (const auto &route : routes) {
    err = httpd_register_uri_handler(server, &route);
    if (err != ESP_OK) {
      httpd_stop(server);
      return err;
    }
  }
  return ESP_OK;
}
} // namespace

bool ReefRequest::get(const char *name, std::string &value) const {
  // 表单字段名来自上游固定的 ASCII 参数，只对匹配字段的值做 URL 解码。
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

std::string ReefRequest::arg(const char *name) const {
  std::string value;
  get(name, value);
  return value;
}

esp_err_t reefStartNetwork(ReefHandler handler) {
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
  if (!driverInitialized) {
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    init.nvs_enable = 0;
    err = esp_wifi_init(&init);
    if (err != ESP_OK) return err;
    driverInitialized = true;
  }
  err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
  if (err != ESP_OK) return err;
  const bool stationReady = sta && reefPrepareStation() == ESP_OK;
  err = esp_wifi_set_mode(stationReady ? WIFI_MODE_APSTA : WIFI_MODE_AP);
  if (err != ESP_OK) return err;

  wifi_config_t config = {};
  std::memcpy(config.ap.ssid, kSsid, sizeof kSsid);
  std::memcpy(config.ap.password, kPassword, sizeof kPassword);
  config.ap.ssid_len = sizeof kSsid - 1;
  config.ap.channel = 1;
  config.ap.max_connection = 2;
  config.ap.authmode = WIFI_AUTH_WPA2_PSK;
  err = esp_wifi_set_config(WIFI_IF_AP, &config);
  if (err != ESP_OK) return err;
  err = esp_wifi_start();
  if (err != ESP_OK) return err;
  err = esp_wifi_set_max_tx_power(34); // 以 0.25 dBm 为单位，沿用 8.5 dBm。
  if (err == ESP_OK) {
    appHandler = handler;
    err = startHttp();
  }
  if (err != ESP_OK) {
    esp_wifi_stop();
    return err;
  }

  if (stationReady && reefRunStation() != ESP_OK)
    ESP_LOGW(kTag, "Wi-Fi setup worker unavailable; local aquarium remains available");

  esp_netif_ip_info_t ip = {};
  if (esp_netif_get_ip_info(ap, &ip) == ESP_OK)
    std::printf("PHONE_HOTSPOT_READY ssid=%s ip=" IPSTR "\n", kSsid, IP2STR(&ip.ip));
  else
    ESP_LOGW(kTag, "Hotspot started, address not available");
  return ESP_OK;
}

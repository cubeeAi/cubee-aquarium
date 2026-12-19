#include "reef_network.h"
#include "reef_http.h"
#include "reef_mqtt.h"
#include "services/mqtt_protocol.h"
#include "services/network_recovery.h"

#include "cubee_provisioning.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs.h"

namespace {
using namespace deskbuddy_network;
using mqtt_protocol::Json;
constexpr char kTag[] = "reef_network";
constexpr char kSpace[] = "reef_net";
constexpr char kWifiKey[] = "wifi_v1";
constexpr uint64_t kSetupWindow = 180000;
constexpr uint64_t kSetupSuccessGrace = 3500;
constexpr EventBits_t kStopped = BIT2;

// 与 DeskBuddy 的 wifi_v1 同一格式。只保存在鱼缸自己的命名空间。
struct Credentials {
  char ssid[33]{};
  char pass[65]{};
};
std::mutex lock;
ConnectionState connection;
Recovery recovery;
EventGroupHandle_t events = nullptr;
TaskHandle_t worker = nullptr;
Credentials active;
bool prepared = false, configured = false, hotspot = false, portalReady = false;
bool scanQueued = false;
uint64_t provisionUntil = 0, portalCloseAfter = 0;

uint64_t nowMs() { return esp_timer_get_time() / 1000; }

// 从 DeskBuddy 移植 SSID、开放网络、WPA 密码和原始 PSK 校验。
bool makeCredentials(const std::string &ssid, const std::string &pass, Credentials &out) {
  const bool hex = pass.size() == 64 && std::all_of(pass.begin(), pass.end(), [](unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
  });
  if (ssid.empty() || ssid.size() > 32 || ssid.find('\0') != std::string::npos ||
      pass.find('\0') != std::string::npos ||
      (!pass.empty() && !hex && (pass.size() < 8 || pass.size() > 63))) return false;
  out = {};
  ssid.copy(out.ssid, sizeof(out.ssid) - 1);
  pass.copy(out.pass, sizeof(out.pass) - 1);
  return true;
}

bool provisioningOpen(uint64_t now) { return !configured || now < provisionUntil; }

bool load(Credentials &value) {
  nvs_handle_t nvs;
  if (nvs_open(kSpace, NVS_READONLY, &nvs) != ESP_OK) return false;
  Credentials record{};
  size_t size = sizeof record;
  const esp_err_t status = nvs_get_blob(nvs, kWifiKey, &record, &size);
  nvs_close(nvs);
  return status == ESP_OK && size == sizeof record &&
         std::memchr(record.ssid, 0, sizeof record.ssid) && std::memchr(record.pass, 0, sizeof record.pass) &&
         makeCredentials(record.ssid, record.pass, value);
}

esp_err_t save(const Credentials &value) {
  nvs_handle_t nvs;
  esp_err_t status = nvs_open(kSpace, NVS_READWRITE, &nvs);
  if (status != ESP_OK) return status;
  // 单次 blob 提交同时保存 SSID 和密码，掉电时不会读到混搭配置。
  status = nvs_set_blob(nvs, kWifiKey, &value, sizeof value);
  if (status == ESP_OK) status = nvs_commit(nvs);
  nvs_close(nvs);
  return status;
}

esp_err_t setStation(const Credentials &value) {
  wifi_config_t config{};
  std::memcpy(config.sta.ssid, value.ssid, strnlen(value.ssid, sizeof config.sta.ssid));
  std::memcpy(config.sta.password, value.pass, strnlen(value.pass, sizeof config.sta.password));
  config.sta.threshold.authmode = value.pass[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
  config.sta.pmf_cfg.capable = true;
  return esp_wifi_set_config(WIFI_IF_STA, &config);
}

// 事件任务只交接状态。配网组件独占扫描和试连，普通联网由网络任务接管。
void wifiEvent(void *, esp_event_base_t base, int32_t id, void *) {
  EventBits_t set = 0;
  {
    std::lock_guard<std::mutex> guard(lock);
    if (base == WIFI_EVENT) {
      switch (id) {
        case WIFI_EVENT_STA_START:
          if (!connection.wifi_recovering) connection.signals.wifi_started = true;
          break;
        case WIFI_EVENT_STA_STOP:
          connection.signals.wifi_started = false;
          connection.signals.wifi_associated = false;
          connection.lost_ip();
          set = kStopped;
          break;
        case WIFI_EVENT_STA_CONNECTED:
          connection.associated();
          break;
        case WIFI_EVENT_STA_DISCONNECTED:
          connection.signals.wifi_associated = false;
          connection.lost_ip();
          if (!connection.wifi_recovering) {
            ++connection.signals.wifi_failures;
          }
          break;
        case WIFI_EVENT_AP_START: hotspot = true; break;
        case WIFI_EVENT_AP_STOP: hotspot = false; break;
      }
    } else if (base == IP_EVENT) {
      if (id == IP_EVENT_STA_GOT_IP) connection.got_ip();
      if (id == IP_EVENT_STA_LOST_IP) {
        connection.lost_ip();
      }
    }
  }
  if (set) xEventGroupSetBits(events, set);
}

// 配网时只重置 STA，AP 与网页继续工作。正常联网恢复不启动 AP。
esp_err_t replaceStation(const Credentials &value, bool rebuild = false) {
  {
    std::lock_guard<std::mutex> guard(lock);
    connection.lost_ip();
    connection.signals.enabled = true;
    connection.begin_wifi_recovery(rebuild);
  }
  xEventGroupClearBits(events, kStopped);
  wifi_mode_t mode = WIFI_MODE_NULL;
  esp_err_t status = esp_wifi_get_mode(&mode);
  const bool stationOnly = mode == WIFI_MODE_STA;
  bool waitForStop = mode == WIFI_MODE_APSTA;
  if (status == ESP_OK && stationOnly) {
    // 与 DeskBuddy 一样，部分失败后的恢复不能等待已停止的 STA 再发 STOP。
    int8_t power = 0;
    waitForStop = esp_wifi_get_max_tx_power(&power) == ESP_OK;
    status = esp_wifi_stop();
    if (status == ESP_ERR_WIFI_NOT_STARTED) {
      waitForStop = false;
      status = ESP_OK;
    }
  } else if (status == ESP_OK && mode == WIFI_MODE_APSTA) {
    status = esp_wifi_set_mode(WIFI_MODE_AP);
  }
  if (status == ESP_OK && waitForStop &&
      !(xEventGroupWaitBits(events, kStopped, pdTRUE, pdFALSE, pdMS_TO_TICKS(1500)) & kStopped))
    status = ESP_ERR_TIMEOUT;

  if (status == ESP_OK && !stationOnly) status = esp_wifi_set_mode(WIFI_MODE_APSTA);
  if (status == ESP_OK && value.ssid[0]) status = setStation(value);
  if (status == ESP_OK && stationOnly) {
    status = esp_wifi_start();
    if (status == ESP_OK) {
      const auto power = esp_wifi_set_max_tx_power(kReefWifiTxPower);
      if (power != ESP_OK) ESP_LOGW(kTag, "restore Wi-Fi tx power: %s", esp_err_to_name(power));
    }
  }
  {
    std::lock_guard<std::mutex> guard(lock);
    connection.finish_wifi_recovery(status == ESP_OK);
    connection.signals.enabled = value.ssid[0] != '\0';
  }
  return status;
}

// 公共组件在核对本轮关联、拿到 IP 并清理试连现场后调用。只写鱼缸自己的
// wifi_v1；更新内存与截止时间在同一把锁下完成，存盘失败保留原网络。
bool saveVerified(void *, const char *ssid, const char *password) {
  Credentials value;
  if (!makeCredentials(ssid, password, value) || save(value) != ESP_OK) return false;
  std::lock_guard<std::mutex> guard(lock);
  active = value;
  configured = true;
  provisionUntil = 0;
  portalCloseAfter = nowMs() + kSetupSuccessGrace;
  return true;
}

// 窗口切换只在网络任务内执行。先让正常重连和 MQTT 让出 STA，
// 再交给 SDK 做限时试连。不能持锁等待事件、HTTP 任务退出或 NVS 写入。
esp_err_t startPortal() {
  recovery.poll(Signals{}, nowMs(), 0);
  reefMqttTick(false);
  esp_err_t status = reefSetHotspot(true);
  if (status == ESP_OK) status = replaceStation({});
  cubee_provisioning_config_t cfg{};
  cfg.save = saveVerified;
  if (status == ESP_OK) status = cubee_provisioning_start(&cfg);
  if (status == ESP_OK) {
    std::lock_guard<std::mutex> guard(lock);
    portalReady = true;
  }
  return status;
}

// stop 在试连期间拒绝关停。成功后才允许操作 STA，超时或试连失败时
// active 仍是原来的凭据，保存成功时才换成新网络。
esp_err_t stopPortal() {
  esp_err_t status = cubee_provisioning_stop();
  if (status != ESP_OK) return status;
  {
    std::lock_guard<std::mutex> guard(lock);
    portalReady = false;
    scanQueued = false;
    portalCloseAfter = 0;
  }
  status = reefSetHotspot(false);
  if (status != ESP_OK) return status;
  return replaceStation(active);
}

// 串口 WIFI_SCAN 也走公共网页的扫描入口，避免另起扫描与手机争用驱动。
// 只访问自身 AP 地址，禁止跳转，不缓存或打印周边网络名称。
void scanPortal() {
  esp_netif_ip_info_t info{};
  auto *ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
  if (!ap || esp_netif_get_ip_info(ap, &info) != ESP_OK || !info.ip.addr) {
    ESP_LOGW(kTag, "scan: AP unavailable");
    return;
  }
  char url[40];
  std::snprintf(url, sizeof(url), "http://" IPSTR "/scan", IP2STR(&info.ip));
  esp_http_client_config_t cfg{};
  cfg.url = url;
  cfg.timeout_ms = 5000;
  cfg.disable_auto_redirect = true;
  auto client = esp_http_client_init(&cfg);
  if (!client) {
    ESP_LOGW(kTag, "scan: client unavailable");
    return;
  }
  esp_err_t err = esp_http_client_set_header(client, "X-Cubee-Provision", "1");
  if (err == ESP_OK) err = esp_http_client_perform(client);
  ESP_LOGI(kTag, "portal scan http=%d result=%s", esp_http_client_get_status_code(client), esp_err_to_name(err));
  esp_http_client_cleanup(client);
}

// 将 DeskBuddy 的恢复动作映射到 STA，配网期间暂停普通联网。
void recoverWifi() {
  Signals snapshot;
  {
    std::lock_guard<std::mutex> guard(lock);
    snapshot = connection.signals;
  }
  const uint64_t now = nowMs();
  const auto action = recovery.poll(snapshot, now, esp_random()).action;
  if (action == Action::ConnectWifi) {
    const auto status = esp_wifi_connect();
    if (status != ESP_OK) recovery.failed(action, now, esp_random());
  }
  if (action == Action::RestartWifi || action == Action::RebuildWifi) {
    reefMqttTick(false);
    const auto status = replaceStation(active, action == Action::RebuildWifi);
    if (status != ESP_OK) ESP_LOGW(kTag, "station recovery: %s", esp_err_to_name(status));
  }
  reefMqttTick(snapshot.ip_ready && action != Action::RestartWifi && action != Action::RebuildWifi);
}

void run(void *) {
  if (active.ssid[0]) {
    const auto status = setStation(active);
    if (status != ESP_OK) {
      std::lock_guard<std::mutex> guard(lock);
      connection.signals.enabled = false;
      provisionUntil = nowMs() + kSetupWindow;
      ESP_LOGW(kTag, "stored station config rejected: %s", esp_err_to_name(status));
    }
  }
  // 首次配网持续开放。已配网设备仅在明确请求后开放，失败时先收尾再重试。
  enum class Portal { Off, Serving, Closing };
  Portal portal = Portal::Off;
  uint64_t retryAt = 0;
  for (;;) {
    const uint64_t now = nowMs();
    bool requested, scan;
    {
      std::lock_guard<std::mutex> guard(lock);
      requested = provisioningOpen(now) || now < portalCloseAfter;
      scan = scanQueued;
      scanQueued = false;
    }
    if (portal == Portal::Serving && requested && scan) scanPortal();
    if (portal == Portal::Serving && !requested &&
        cubee_provisioning_state() != CUBEE_WIFI_CONNECTING) portal = Portal::Closing;
    if (portal == Portal::Closing && now >= retryAt) {
      const auto err = stopPortal();
      if (err == ESP_OK) {
        portal = Portal::Off;
        std::printf("PHONE_HOTSPOT_STOPPED\n");
      } else {
        ESP_LOGW(kTag, "setup close: %s", esp_err_to_name(err));
        retryAt = now + 1000;
      }
    } else if (portal == Portal::Off && requested && now >= retryAt) {
      const auto err = startPortal();
      if (err == ESP_OK) {
        portal = Portal::Serving;
        std::printf("PHONE_HOTSPOT_READY provider=cubee_provisioning\n");
      } else {
        ESP_LOGW(kTag, "setup open: %s", esp_err_to_name(err));
        portal = Portal::Closing;
        retryAt = now + 1000;
      }
    }
    if (portal == Portal::Off) recoverWifi();
    else reefMqttTick(false);
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

std::string jsonText(const cJSON *value) {
  char *raw = cJSON_PrintUnformatted(value);
  std::string result = raw ? raw : "{}";
  cJSON_free(raw);
  return result;
}
} // namespace

esp_err_t reefPrepareStation() {
  if (prepared) return ESP_OK;
  events = xEventGroupCreate();
  if (!events) return ESP_ERR_NO_MEM;
  esp_event_handler_instance_t wifiHandle = nullptr;
  esp_err_t err = esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifiEvent, nullptr, &wifiHandle);
  if (err == ESP_OK) {
    err = esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, wifiEvent, nullptr);
    if (err != ESP_OK) esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, wifiHandle);
  }
  if (err != ESP_OK) {
    vEventGroupDelete(events);
    events = nullptr;
    return err;
  }
  configured = load(active);
  connection.signals.enabled = configured;
  reefMqttPrepare();
  prepared = true;
  return ESP_OK;
}

esp_err_t reefRunStation() {
  std::lock_guard<std::mutex> guard(lock);
  if (worker) return ESP_OK;
  return xTaskCreate(run, "reef_network", 8192, nullptr, 4, &worker) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t reefOpenProvisioning() {
  std::lock_guard<std::mutex> control(reefControlMutex);
  if (reefUpdating()) return ESP_ERR_INVALID_STATE;
  std::lock_guard<std::mutex> guard(lock);
  if (!worker) return ESP_ERR_INVALID_STATE;
  if (portalReady || portalCloseAfter) return ESP_OK;
  provisionUntil = nowMs() + kSetupWindow;
  return ESP_OK;
}

bool reefProvisioningOpen() {
  std::lock_guard<std::mutex> guard(lock);
  return worker && provisioningOpen(nowMs());
}

// AP 广播和公共页面都就绪后才显示操作步骤。组件在自己的工作任务里试连，
// 画面任务只读非阻塞状态。首次配网没有倒计时，成功页保留到窗口真正关闭。
m2::SetupScreen reefProvisioningScreen() {
  using m2::SetupHint;
  std::lock_guard<std::mutex> guard(lock);
  if (!hotspot || !portalReady) return {};
  const auto state = cubee_provisioning_state();
  if (state == CUBEE_WIFI_CONNECTING) return {SetupHint::Connecting};
  if (state == CUBEE_WIFI_SAVED) return {SetupHint::Saved};
  const auto now = nowMs();
  const auto remaining = provisionUntil > now ? (provisionUntil - now + 999) / 1000 : 0;
  if (configured && !remaining) return {};
  const bool failed = state == CUBEE_WIFI_FAILED || state == CUBEE_WIFI_SAVE_FAILED;
  return {failed ? SetupHint::Failed : SetupHint::Hotspot, uint16_t(remaining)};
}

// 仅排队一次，真正的 I/O 不在画面线程内执行。
esp_err_t reefRequestScan() {
  std::lock_guard<std::mutex> guard(lock);
  if (!portalReady || !hotspot || !provisioningOpen(nowMs()) ||
      cubee_provisioning_state() == CUBEE_WIFI_CONNECTING) return ESP_ERR_INVALID_STATE;
  scanQueued = true;
  return ESP_OK;
}

std::string reefNetworkStatus() {
  constexpr const char *phases[] = {"idle","connecting","failed","save_failed","saved","closed"};
  std::lock_guard<std::mutex> guard(lock);
  Json json(cJSON_CreateObject(), cJSON_Delete);
  if (!json) return "{}";
  cJSON_AddBoolToObject(json.get(), "configured", configured);
  cJSON_AddBoolToObject(json.get(), "provisioning", worker && provisioningOpen(nowMs()));
  cJSON_AddBoolToObject(json.get(), "hotspot", hotspot);
  cJSON_AddBoolToObject(json.get(), "sta", connection.signals.ip_ready);
  cJSON_AddBoolToObject(json.get(), "mqtt", reefMqttReady());
  cJSON_AddStringToObject(json.get(), "trial", portalReady ? phases[cubee_provisioning_state()] : "idle");
  return jsonText(json.get());
}

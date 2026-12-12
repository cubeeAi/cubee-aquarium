#include "reef_network.h"
#include "reef_http.h"
#include "reef_mqtt.h"
#include "services/mqtt_protocol.h"
#include "services/network_recovery.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <optional>

#include "esp_event.h"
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
constexpr EventBits_t kIp = BIT0, kDisconnected = BIT1, kStopped = BIT2, kScanDone = BIT3;
constexpr size_t kScanLimit = 16;

// 与 DeskBuddy 的 wifi_v1 同一格式。只保存在鱼缸自己的命名空间。
struct Credentials {
  char ssid[33]{};
  char pass[65]{};
};
struct ScanRow {
  char ssid[33]{};
  int rssi = 0;
  bool secured = false;
};
enum class Trial { Idle, Connecting, Saved, Failed, SaveFailed };

std::mutex lock;
ConnectionState connection;
Recovery recovery;
EventGroupHandle_t events = nullptr;
TaskHandle_t worker = nullptr;
Credentials active, pending;
bool prepared = false, queued = false, configured = false;
uint64_t provisionUntil = 0, portalCloseAfter = 0;
bool hotspot = false;
Trial trial = Trial::Idle;
bool scanQueued = false, scanning = false, scanFailed = false;
uint64_t scanUntil = 0;
std::array<ScanRow, kScanLimit> scanRows{};
size_t scanCount = 0;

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

// 默认事件任务只交接状态，连接、扫描和 flash 操作由唯一的网络任务执行。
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
            set = kDisconnected;
          }
          break;
        case WIFI_EVENT_AP_START: hotspot = true; break;
        case WIFI_EVENT_AP_STOP: hotspot = false; break;
        case WIFI_EVENT_SCAN_DONE: set = kScanDone; break;
      }
    } else if (base == IP_EVENT) {
      if (id == IP_EVENT_STA_GOT_IP && connection.got_ip()) set = kIp;
      if (id == IP_EVENT_STA_LOST_IP) {
        connection.lost_ip();
        set = kDisconnected;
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
  xEventGroupClearBits(events, kStopped | kIp | kDisconnected);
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

  xEventGroupClearBits(events, kIp | kDisconnected);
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

// 复用 DeskBuddy 的试连后保存。失败时恢复上一组已验证的凭据。
void testCredentials(const Credentials &candidate) {
  // 试连独占连接尝试。结束后由恢复策略接续，避免同时发起两次 STA 连接。
  recovery.poll(Signals{}, nowMs(), 0);
  reefMqttTick(false);
  esp_err_t status = replaceStation(candidate);
  if (status == ESP_OK) status = esp_wifi_connect();
  bool joined = false;
  if (status == ESP_OK) {
    const EventBits_t result = xEventGroupWaitBits(events, kIp | kDisconnected, pdTRUE,
                                                  pdFALSE, pdMS_TO_TICKS(15000));
    wifi_ap_record_t station{};
    joined = (result & (kIp | kDisconnected)) == kIp &&
             esp_wifi_sta_get_ap_info(&station) == ESP_OK &&
             std::strncmp(reinterpret_cast<const char *>(station.ssid), candidate.ssid, 32) == 0;
  }
  if (joined) status = save(candidate);
  if (!joined || status != ESP_OK) {
    const esp_err_t restored = replaceStation(active);
    if (restored != ESP_OK) ESP_LOGW(kTag, "restore station: %s", esp_err_to_name(restored));
  }
  std::lock_guard<std::mutex> guard(lock);
  if (joined && status == ESP_OK) {
    active = candidate;
    configured = true;
    provisionUntil = 0;
    // 配网页每秒轮询。给手机读到保存成功的时间，再切回 STA。
    portalCloseAfter = nowMs() + kSetupSuccessGrace;
    trial = Trial::Saved;
    ESP_LOGI(kTag, "Wi-Fi verified and saved");
  } else {
    trial = joined ? Trial::SaveFailed : Trial::Failed;
    ESP_LOGW(kTag, "Wi-Fi setup did not save credentials");
  }
}

void finishScan(bool done) {
  std::array<wifi_ap_record_t, kScanLimit> records{};
  uint16_t count = records.size();
  const bool ok = done && esp_wifi_scan_get_ap_records(&count, records.data()) == ESP_OK;
  if (!ok) {
    esp_wifi_scan_stop();
    esp_wifi_clear_ap_list();
    count = 0;
  }
  std::sort(records.begin(), records.begin() + count,
            [](const auto &left, const auto &right) { return left.rssi > right.rssi; });
  std::lock_guard<std::mutex> guard(lock);
  scanning = false;
  scanFailed = !ok;
  scanCount = 0;
  for (size_t i = 0; i < count; ++i) {
    const char *name = reinterpret_cast<const char *>(records[i].ssid);
    if (!name[0] || std::strncmp(name, "PocketReef", 32) == 0 ||
        std::any_of(scanRows.begin(), scanRows.begin() + scanCount, [&](const ScanRow &row) {
          return std::strncmp(row.ssid, name, 32) == 0;
        })) continue;
    ScanRow &row = scanRows[scanCount++];
    std::memcpy(row.ssid, name, 32);
    row.rssi = records[i].rssi;
    row.secured = records[i].authmode != WIFI_AUTH_OPEN;
  }
  ESP_LOGI(kTag, "Wi-Fi scan finished: ok=%d networks=%u", ok, static_cast<unsigned>(scanCount));
}

// 将 DeskBuddy 的恢复动作映射到 STA，保留配网窗口当前的 AP 状态。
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
  std::optional<bool> portalState{false};  // 无线电以 STA 启动。
  uint64_t nextPortalAttempt = 0;
  for (;;) {
    Credentials candidate;
    bool setup = false, startScan = false, scanActive = false;
    {
      std::lock_guard<std::mutex> guard(lock);
      setup = queued;
      if (setup) {
        candidate = pending;
        pending = {};
        queued = false;
      }
      startScan = scanQueued;
      scanQueued = false;
      if (startScan) {
        scanning = true;
        scanFailed = false;
        scanUntil = nowMs() + 12000;
      }
      scanActive = scanning;
    }
    if (setup) testCredentials(candidate);
    if (startScan) {
      xEventGroupClearBits(events, kScanDone);
      wifi_scan_config_t config{};
      config.scan_time.active.min = 60;
      config.scan_time.active.max = 120;
      if (esp_wifi_scan_start(&config, false) != ESP_OK) finishScan(false);
    }
    if (scanActive) {
      const bool done = xEventGroupWaitBits(events, kScanDone, pdTRUE, pdFALSE, 0) & kScanDone;
      if (done || nowMs() >= scanUntil) finishScan(done);
    }
    // HTTP 停止会等待处理中的请求。锁外操作，避免 HTTP 状态查询和网络任务互等。
    const uint64_t now = nowMs();
    bool wantPortal;
    {
      std::lock_guard<std::mutex> guard(lock);
      wantPortal = provisioningOpen(now) || now < portalCloseAfter || scanning;
    }
    if ((!portalState || *portalState != wantPortal) && now >= nextPortalAttempt) {
      const auto status = reefSetSetupPortal(wantPortal);
      if (status == ESP_OK) {
        portalState = wantPortal;
        nextPortalAttempt = 0;
      } else {
        portalState.reset();
        nextPortalAttempt = now + 1000;
        ESP_LOGW(kTag, "setup portal %s failed: %s", wantPortal ? "open" : "close",
                 esp_err_to_name(status));
      }
    }
    if (!scanActive) recoverWifi();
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
  std::lock_guard<std::mutex> guard(lock);
  if (!worker) return ESP_ERR_INVALID_STATE;
  if (trial != Trial::Connecting) trial = Trial::Idle;
  provisionUntil = nowMs() + kSetupWindow;
  return ESP_OK;
}

bool reefProvisioningOpen() {
  std::lock_guard<std::mutex> guard(lock);
  return worker && provisioningOpen(nowMs());
}

esp_err_t reefSubmitWifi(const std::string &ssid, const std::string &password) {
  Credentials value;
  if (!makeCredentials(ssid, password, value)) return ESP_ERR_INVALID_ARG;
  std::lock_guard<std::mutex> guard(lock);
  if (!worker || !provisioningOpen(nowMs()) || trial == Trial::Connecting || scanning || scanQueued)
    return ESP_ERR_INVALID_STATE;
  pending = value;
  queued = true;
  trial = Trial::Connecting;
  return ESP_OK;
}

esp_err_t reefRequestScan() {
  std::lock_guard<std::mutex> guard(lock);
  if (!worker || !provisioningOpen(nowMs()) || trial == Trial::Connecting) return ESP_ERR_INVALID_STATE;
  if (!scanning) scanQueued = true;
  return ESP_OK;
}

std::string reefScanJson() {
  std::array<ScanRow, kScanLimit> snapshot;
  size_t count;
  bool busy, failed;
  {
    std::lock_guard<std::mutex> guard(lock);
    snapshot = scanRows;
    count = scanCount;
    busy = scanning || scanQueued;
    failed = scanFailed;
  }
  Json json(cJSON_CreateObject(), cJSON_Delete);
  if (!json) return "{}";
  cJSON_AddBoolToObject(json.get(), "scanning", busy);
  cJSON_AddBoolToObject(json.get(), "failed", failed);
  cJSON *networks = cJSON_AddArrayToObject(json.get(), "networks");
  for (size_t i = 0; networks && i < count; ++i) {
    const ScanRow &row = snapshot[i];
    cJSON *item = cJSON_CreateObject();
    if (!item) break;
    cJSON_AddStringToObject(item, "ssid", row.ssid);
    cJSON_AddNumberToObject(item, "rssi", row.rssi);
    cJSON_AddNumberToObject(item, "signalLevel", row.rssi >= -50 ? 5 : row.rssi >= -60 ? 4 :
                             row.rssi >= -70 ? 3 : row.rssi >= -80 ? 2 : 1);
    cJSON_AddBoolToObject(item, "secured", row.secured);
    cJSON_AddItemToArray(networks, item);
  }
  return jsonText(json.get());
}

std::string reefNetworkStatus() {
  constexpr const char *phases[] = {"idle","connecting","saved","failed","save_failed"};
  std::lock_guard<std::mutex> guard(lock);
  Json json(cJSON_CreateObject(), cJSON_Delete);
  if (!json) return "{}";
  cJSON_AddBoolToObject(json.get(), "configured", configured);
  cJSON_AddBoolToObject(json.get(), "provisioning", worker && provisioningOpen(nowMs()));
  cJSON_AddBoolToObject(json.get(), "hotspot", hotspot);
  cJSON_AddBoolToObject(json.get(), "sta", connection.signals.ip_ready);
  cJSON_AddBoolToObject(json.get(), "mqtt", reefMqttReady());
  cJSON_AddStringToObject(json.get(), "trial", phases[static_cast<unsigned>(trial)]);
  return jsonText(json.get());
}

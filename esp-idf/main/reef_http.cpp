#include "reef_http.h"
#include "reef_network.h"

#include <cstring>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"

namespace {
// 热点名称同时用于配网字模，修改后需运行 generate_setup_text.ps1。
constexpr char kSsid[] = "Cubee Aquarium";
constexpr char kPassword[] = "Reef-258614";
constexpr char kTag[] = "reef_http";
esp_netif_t *ap = nullptr;
esp_netif_t *sta = nullptr;
bool driverInitialized = false;
} // namespace

// 产品只控制受保护的热点。HTTP、扫描和试连全部由 cubee_provisioning 负责。
esp_err_t reefSetHotspot(bool open) {
  wifi_mode_t mode = WIFI_MODE_NULL;
  const esp_err_t err = esp_wifi_get_mode(&mode);
  if (err != ESP_OK) return err;
  const auto wanted = open ? WIFI_MODE_APSTA : WIFI_MODE_STA;
  return mode == wanted ? ESP_OK : esp_wifi_set_mode(wanted);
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

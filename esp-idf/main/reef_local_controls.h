// 屏幕任务负责 BOOT 按键、无线电启动保护与本地 UART 诊断。
nvs_handle_t reefStorage = 0;
uint32_t radioStarted = 0, buttonSince = 0;
bool networkReady = false, networkWanted = false, radioTrial = false;
bool uartReady = false;
std::string serialCommand;

bool saveFlag(const char *key, bool value) {
  esp_err_t err = nvs_set_u8(reefStorage, key, value ? 1 : 0);
  if (err == ESP_OK) err = nvs_commit(reefStorage);
  if (err != ESP_OK) std::printf("PHONE_FLAG_WRITE_FAILED %s %s\n", key, esp_err_to_name(err));
  return err == ESP_OK;
}

bool readFlag(const char *key, bool fallback) {
  uint8_t value = 0;
  return nvs_get_u8(reefStorage, key, &value) == ESP_OK ? value != 0 : fallback;
}

/** 先记录启动试验标记，使意外复位后可以退回为离线鱼缸。 */
void beginRadio() {
  networkWanted = false;
  if (networkReady || !reefStorage) return;
  if (!saveFlag("radioTrial", true)) return;
  saveFlag("wifiEnabled", true);
  radioTrial = true;
  std::printf("PHONE_RADIO_START brownout_protection=enabled\n");
  const esp_err_t err = reefStartNetwork();
  if (err != ESP_OK) {
    saveFlag("wifiEnabled", false);
    saveFlag("radioTrial", false);
    radioTrial = false;
    std::printf("PHONE_RADIO_FAILED aquarium_only=1 %s\n", esp_err_to_name(err));
    return;
  }
  networkReady = true;
  radioStarted = nowMs();
}

/** 初始化本地控制和 NVS，恢复无线电开关与上次启动试验状态。 */
void setupLocalControls() {
  gpio_config_t boot = {};
  boot.pin_bit_mask = 1ULL << GPIO_NUM_0;
  boot.mode = GPIO_MODE_INPUT;
  boot.pull_up_en = GPIO_PULLUP_ENABLE;
  ESP_ERROR_CHECK(gpio_config(&boot));
  uartReady = uart_driver_install(UART_NUM_0, 256, 0, 0, nullptr, 0) == ESP_OK;
  if (!uartReady) std::printf("PHONE_UART_DIAGNOSTICS_UNAVAILABLE\n");

  esp_err_t err = nvs_flash_init();
  if (err == ESP_OK) err = nvs_open("pocketreef", NVS_READWRITE, &reefStorage);
  if (err != ESP_OK) {
    std::printf("PHONE_STORAGE_UNAVAILABLE aquarium_only=1 %s\n", esp_err_to_name(err));
    return;
  }
  if (readFlag("radioTrial", false)) {
    saveFlag("wifiEnabled", false);
    saveFlag("radioTrial", false);
    std::printf("PHONE_SAFE_FALLBACK aquarium_only=1 hold_BOOT_2_seconds_to_retry\n");
  }
  networkWanted = readFlag("wifiEnabled", true);
}

/** 保留原来可用于实板定位的 UART 命令，每帧最多处理 120 个字符。 */
void handleUart() {
  if (!uartReady) return;
  uint8_t input[120];
  const int bytes = uart_read_bytes(UART_NUM_0, input, sizeof input, 0);
  for (int i = 0; i < bytes; ++i) {
    const char c = input[i];
    if (c != '\n') {
      if (c != '\r' && serialCommand.size() < 150) serialCommand += c;
      continue;
    }
    const auto start = serialCommand.find_first_not_of(" \t");
    const auto end = serialCommand.find_last_not_of(" \t");
    const auto command = start == std::string::npos ? std::string{} : serialCommand.substr(start, end - start + 1);
    serialCommand.clear();
    if (command == "WIFI_ON") networkWanted = true;
    else if (command == "NET_STATE" || command == "STATE")
      std::printf("PHONE_NETWORK %s\n", reefNetworkStatus().c_str());
    else if (command == "WIFI_SCAN") {
      const auto status = reefRequestScan();
      std::printf("PHONE_SCAN_REQUEST %s\n", esp_err_to_name(status));
    } else if (command.compare(0, 12, "ASSET_PROBE ") == 0 ||
               command.compare(0, 12, "SCENE_PROBE ") == 0) {
      const size_t sep = command.find(' ', 12);
      const char *error = sep == std::string::npos ? "BAD_PAYLOAD" :
          reef::probeResource({command.substr(12, sep - 12), command.substr(sep + 1)}, command[0] == 'S');
      std::printf("PHONE_ASSET_PROBE %s\n", error ? error : "STARTED");
    } else if (command == "COMPACT_FISH") {
      const char *error = reef::compactFishCache();
      std::printf("PHONE_COMPACT_FISH %s\n", error ? error : "STARTED");
    } else if (command == "REBOOT") {
      if (networkReady) {
        reefRequestLocalReboot();
      } else {
        // 纯离线模式没有网络任务，直接保存并重启。
        reef::farm::checkpoint();
        esp_restart();
      }
    } else if (command == "RSSI" && networkReady) {
      wifi_sta_list_t stations = {};
      if (esp_wifi_ap_get_sta_list(&stations) != ESP_OK) continue;
      for (int j = 0; j < stations.num; ++j)
        std::printf("PHONE_SIGNAL station=%d rssi=%d\n", j, stations.sta[j].rssi);
    }
  }
}

/** 无线电稳定 20 秒后解除启动保护，BOOT 长按可打开配网窗口。 */
void tickLocalControls(uint32_t now) {
  if (networkWanted && now > 2500) beginRadio();
  if (networkReady && radioTrial && nowMs() - radioStarted > 20000) {
    if (saveFlag("radioTrial", false)) std::printf("PHONE_RADIO_STABLE trial_complete=1\n");
    radioTrial = false;
  }
  if (gpio_get_level(GPIO_NUM_0) == 0) {
    if (!buttonSince) buttonSince = now;
    if (now - buttonSince > 2000) {
      if (!networkReady) networkWanted = true;
      else if (reefOpenProvisioning() == ESP_OK) std::printf("PHONE_WIFI_SETUP_OPEN\n");
      buttonSince = now;
    }
  } else buttonSince = 0;
  handleUart();
}

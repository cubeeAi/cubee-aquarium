// 两个版本共用串口收发。无线电状态、BOOT 配网和平台诊断只编入 Cubee 版。
bool uartReady = false;
std::string serialCommand;
#if REEF_LOCAL
reef::local::Tank tank;
bool serialFeed = false;
#if REEF_WEB
bool usbFeed = false;
#endif
#else
nvs_handle_t reefStorage = 0;
// 0 为正常冷启动，1 兼容旧固件的试启动标记。只有真正尝试启动时才提高退避档位。
constexpr uint32_t kRadioWaitMs[] = {2500, 30000, 60000, 120000, 300000};
constexpr uint8_t kLastRadioTrial = sizeof(kRadioWaitMs) / sizeof(kRadioWaitMs[0]) - 1;
constexpr uint32_t kRadioStableMs = 20000;
uint8_t radioTrial = 0;
uint32_t radioSince = 0, buttonSince = 0;
bool networkReady = false, networkWanted = false;
bool setupRequested = false, buttonHandled = false;

// 在打开无线电前持久化本次档位，保护期内复位后按同一档位等待。
bool saveRadioValue(const char *key, uint8_t value) {
  esp_err_t err = nvs_set_u8(reefStorage, key, value);
  if (err == ESP_OK) err = nvs_commit(reefStorage);
  if (err != ESP_OK) std::printf("PHONE_FLAG_WRITE_FAILED %s %s\n", key, esp_err_to_name(err));
  return err == ESP_OK;
}

// 新板没有标记，读取异常时按保护模式延后启动。
uint8_t readRadioValue(const char *key, uint8_t fallback) {
  uint8_t value = 0;
  const esp_err_t err = nvs_get_u8(reefStorage, key, &value);
  if (err == ESP_OK) return value;
  if (err == ESP_ERR_NVS_NOT_FOUND) return fallback;
  std::printf("PHONE_FLAG_READ_FAILED %s %s\n", key, esp_err_to_name(err));
  return 1;
}

/** 仅驱动初始化阶段在这里重试。任务创建后，STA 和 MQTT 交给现有网络任务恢复。 */
void beginRadio() {
  networkWanted = false;
  if (radioTrial < kLastRadioTrial) ++radioTrial;
  radioSince = nowMs();
  if (!saveRadioValue("radioTrial", radioTrial)) return;
  std::printf("PHONE_RADIO_START brownout_protection=enabled trial=%u\n", unsigned(radioTrial));
  const esp_err_t err = reefStartNetwork();
  radioSince = nowMs();
  if (err != ESP_OK) {
    std::printf("PHONE_RADIO_FAILED aquarium_only=1 %s retry_ms=%lu\n", esp_err_to_name(err),
                static_cast<unsigned long>(kRadioWaitMs[radioTrial]));
    return;
  }
  networkReady = true;
}

#endif

/** 本地版只初始化控制台，联网版同时恢复 BOOT 和无线电启动保护。 */
void setupLocalControls() {
#if !REEF_LOCAL
  gpio_config_t boot = {};
  boot.pin_bit_mask = 1ULL << GPIO_NUM_0;
  boot.mode = GPIO_MODE_INPUT;
  boot.pull_up_en = GPIO_PULLUP_ENABLE;
  ESP_ERROR_CHECK(gpio_config(&boot));
#endif
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
  // USB 非阻塞接收依赖驱动的 RX 环形缓冲，发送和接收共享同一驱动。
  usb_serial_jtag_driver_config_t cfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
#if REEF_WEB
  cfg.rx_buffer_size = 4096;
  cfg.tx_buffer_size = 4096;
#else
  cfg.tx_buffer_size = 2048;
#endif
  uartReady = usb_serial_jtag_driver_install(&cfg) == ESP_OK;
  if (uartReady) usb_serial_jtag_vfs_use_driver();
#else
  uartReady = uart_driver_install(UART_NUM_0, 256, 0, 0, nullptr, 0) == ESP_OK;
#endif
  if (!uartReady) std::printf("PHONE_UART_DIAGNOSTICS_UNAVAILABLE\n");

#if !REEF_LOCAL
  esp_err_t err = nvs_flash_init();
  if (err == ESP_OK) err = nvs_open("pocketreef", NVS_READWRITE, &reefStorage);
  if (err != ESP_OK) {
    std::printf("PHONE_STORAGE_UNAVAILABLE aquarium_only=1 %s\n", esp_err_to_name(err));
    return;
  }
  radioTrial = std::min(readRadioValue("radioTrial", 0), kLastRadioTrial);
  // 旧版只有启动失败和保护复位会写 wifiEnabled=0。
  if (!radioTrial && !readRadioValue("wifiEnabled", 1)) radioTrial = 1;
  if (radioTrial) {
    radioSince = nowMs();
    std::printf("PHONE_SAFE_FALLBACK aquarium_only=1 retry_ms=%lu reset_reason=%d\n",
                static_cast<unsigned long>(kRadioWaitMs[radioTrial]), int(esp_reset_reason()));
  }
#endif
}

/** 保留原来可用于实板定位的 UART 命令，每帧最多处理 120 个字符。 */
void handleUart(uint64_t frameMs) {
  if (!uartReady) return;
#if REEF_WEB
  // 停等协议一次最多一行。整行溢出后丢弃至换行，不执行截断的搭配。
  static uint8_t input[2560];
  constexpr size_t limit = 2320;
#else
  uint8_t input[120];
  constexpr size_t limit = 150;
#endif
  static bool overflow = false;
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
  const int bytes = usb_serial_jtag_read_bytes(input, sizeof input, 0);
#else
  const int bytes = uart_read_bytes(UART_NUM_0, input, sizeof input, 0);
#endif
  for (int i = 0; i < bytes; ++i) {
    const char c = input[i];
    if (c != '\n') {
      if (c != '\r') {
        if (!c || serialCommand.size() >= limit) overflow = true;
        else serialCommand += c;
      }
      continue;
    }
    if (overflow) {
      serialCommand.clear();
      overflow = false;
      std::printf("REEF_SERIAL line_too_long\n");
      continue;
    }
    const auto start = serialCommand.find_first_not_of(" \t");
    const auto end = serialCommand.find_last_not_of(" \t");
    const auto command = start == std::string::npos ? std::string{} : serialCommand.substr(start, end - start + 1);
    serialCommand.clear();
#if REEF_LOCAL
#if REEF_WEB
    if (command.rfind("AQ1 ", 0) == 0) {
      // 没装六轴也能用官网喂食，复用同一帧的鱼食和成长检查。
      if (command == "AQ1 FEED") {
        serialFeed = true;
        usbFeed = true;
        continue;
      }
      const auto reply = tank.usb(command.substr(4), frameMs);
      std::printf("AQ1 %s\n", reply.c_str());
      continue;
    }
#endif
    // 串口与双击只合并为本帧的一次喂食请求。先保存再重启，失败时继续运行。
    if (command == "FEED") serialFeed = true;
    else if (command == "STATE") tank.report(frameMs);
    else if (command == "REBOOT") {
      if (tank.checkpoint(frameMs)) esp_restart();
      else std::printf("REEF_LOCAL reboot_cancelled=save_failed\n");
    }
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32C3
    else if (command == "IMU_STATE") reportMotion();
#endif
    else std::printf("REEF_LOCAL unknown_command\n");
#else
    if (command == "WIFI_ON") networkWanted = true;
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32C3
    else if (command == "IMU_STATE") reportMotion();
#endif
    else if (command == "NET_STATE" || command == "STATE")
      std::printf("PHONE_NETWORK %s\n", reefNetworkStatus().c_str());
    else if (command == "WIFI_SCAN") {
      const auto status = reefRequestScan();
      std::printf("PHONE_SCAN_REQUEST %s\n", esp_err_to_name(status));
    } else if (command.compare(0, 12, "ASSET_PROBE ") == 0 ||
               command.compare(0, 12, "SCENE_PROBE ") == 0) {
      std::lock_guard<std::mutex> control(reefControlMutex);
      if (reefUpdating()) { std::printf("PHONE_ASSET_PROBE BUSY\n"); continue; }
      const size_t sep = command.find(' ', 12);
      const char *error = sep == std::string::npos ? "BAD_PAYLOAD" :
          reef::probeResource({command.substr(12, sep - 12), command.substr(sep + 1)}, command[0] == 'S');
      std::printf("PHONE_ASSET_PROBE %s\n", error ? error : "STARTED");
    } else if (command == "COMPACT_FISH") {
      std::lock_guard<std::mutex> control(reefControlMutex);
      const char *error = reefUpdating() ? "BUSY" : reef::compactFishCache();
      std::printf("PHONE_COMPACT_FISH %s\n", error ? error : "STARTED");
    } else if (command == "REBOOT") {
      if (reefUpdating()) { std::printf("PHONE_REBOOT BUSY\n"); continue; }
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
#endif
  }
}

#if !REEF_LOCAL
// 保护等待期间先唤醒无线电，等网络任务就绪后再交付本次明确的配网请求。
void requestSetup() {
  setupRequested = true;
  if (!networkReady) networkWanted = true;
}

/** 无线电稳定 20 秒后解除启动保护，BOOT 长按与五连敲共享配网入口。 */
void tickLocalControls(uint32_t now) {
  // 屏幕循环只检查到期时间。无符号差值兼容毫秒计数回绕，手动请求可跳过退避。
  const uint32_t elapsed = now - radioSince;
  if (!networkReady) {
    if (reefStorage && (elapsed >= kRadioWaitMs[radioTrial] || (networkWanted && now >= kRadioWaitMs[0])))
      beginRadio();
  } else if (radioTrial && elapsed >= kRadioStableMs) {
    // 两次写入都成功才退出保护。写入失败时隔一个稳定窗口再试，避免每帧写 NVS。
    radioSince = now;
    if (saveRadioValue("wifiEnabled", 1) && saveRadioValue("radioTrial", 0)) {
      radioTrial = 0;
      std::printf("PHONE_RADIO_STABLE trial_complete=1\n");
    }
  }
  if (gpio_get_level(GPIO_NUM_0) == 0) {
    if (!buttonSince) buttonSince = now;
    if (!buttonHandled && now - buttonSince >= 2000) {
      buttonHandled = true;
      requestSetup();
    }
  } else {
    buttonSince = 0;
    buttonHandled = false;
  }
  if (networkReady && setupRequested) {
    setupRequested = false;
    const auto status = reefOpenProvisioning();
    std::printf("PHONE_WIFI_SETUP_REQUEST %s\n",esp_err_to_name(status));
  }
  handleUart(now);
}
#endif

#pragma once

#include <string>
#include "esp_err.h"

// 以 0.25 dBm 为单位，启动和 STA 恢复沿用同一功率。
inline constexpr int kReefWifiTxPower = 34;

/** 注册事件并加载已验证的 Wi-Fi 配置，之后由后台任务管理 STA。 */
esp_err_t reefPrepareStation();
esp_err_t reefRunStation();

/** 网络任务已启动时接收串口重启请求，避免在显示线程操作 MQTT。 */
void reefRequestLocalReboot();

/** 已配置设备通过按键或平台指令短时开放配网。 */
esp_err_t reefOpenProvisioning();
bool reefProvisioningOpen();

/** HTTP 只提交工作，后台任务先试连并获得 IP，再原子保存凭据。 */
esp_err_t reefSubmitWifi(const std::string &ssid, const std::string &password);
esp_err_t reefRequestScan();
std::string reefScanJson();
std::string reefNetworkStatus();

#pragma once

#include <string>
#include <mutex>

// 新动作在此锁内检查升级状态并占用各自的执行位置。不可跨异步任务持锁。
extern std::mutex reefControlMutex;
bool reefUpdating();
// 首次画面提交结束即检查待确认固件，无需连上 Wi-Fi。
void reefDevicePrepare(bool displayed);
#include "esp_err.h"
#include "reef_setup_screen.h"

// 以 0.25 dBm 为单位，启动和 STA 恢复沿用同一功率。
inline constexpr int kReefWifiTxPower = 34;

/** 注册事件并加载已验证的 Wi-Fi 配置，之后由后台任务管理 STA。 */
esp_err_t reefPrepareStation();
esp_err_t reefRunStation();

/** 网络任务已启动时接收串口重启请求，避免在显示线程操作 MQTT。 */
void reefRequestLocalReboot();

/** 五连敲、按键和平台指令共用同一配网窗口。 */
esp_err_t reefOpenProvisioning();
bool reefProvisioningOpen();

// 屏幕只取配网阶段与剩余秒数，家庭网络名和凭据不离开网络模块。
m2::SetupScreen reefProvisioningScreen();
esp_err_t reefRequestScan();
std::string reefNetworkStatus();

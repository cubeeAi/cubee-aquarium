# Pocket Reef 原生 ESP-IDF 固件

Cubee 样机使用经典 ESP32 4 MB 和 ST7789 240 × 240。固件由 ESP-IDF 5.5.3 构建，直接使用其 SPI LCD、FreeRTOS、SoftAP、HTTP 和 NVS 组件。鱼群场景来自上游，手机端使用同一份网页。

## 接线

| ST7789 | ESP32 |
| --- | --- |
| SCL | GPIO18 |
| SDA | GPIO23 |
| CS | GPIO27 |
| DC | GPIO25 |
| RES | GPIO26 |
| VCC 和高电平点亮的 BLK | 3.3 V |
| GND | GND |

## 构建并烧录

在已激活 ESP-IDF 5.5.3、已安装 ESP32 工具链的终端内，从仓库根目录运行以下命令。将 `PORT` 换成设备串口。

```sh
cd esp-idf
idf.py -B build-network -D SDKCONFIG=build-network/sdkconfig build
idf.py -B build-network -D SDKCONFIG=build-network/sdkconfig -p PORT flash
idf.py -B build-network -p PORT monitor
```

从 Arduino 4 MB 版升级时沿用分区布局，分段烧录保留 NVS 中的鱼群归属。手机连接原来的 `PocketReef` 热点，打开 [鱼缸控制页](http://192.168.4.1/)。热点凭据与 [上游使用说明](../FLASHING.md#首次启动)一致。

网页由 `AquariumHome/index.html` 嵌入。修改 JavaScript 后，在仓库根目录运行 `python3 AquariumHome/bundle_page.py`，再构建固件。字符字形许可保留在 [Adafruit 字体声明](../AquariumHome/Adafruit-GFX-font-license.txt)。

## 手机热点配网

连接现有 PocketReef 热点，打开 [Wi-Fi 配网页](http://192.168.4.1/wifi)。首次启动可直接配网。已保存 Wi-Fi 时，长按鱼缸 BOOT 两秒可重新打开 3 分钟配网窗口。

选择或手输 2.4 GHz 网络。设备在后台试连，拿到 IP 后才保存凭据。失败时恢复之前的配置。本地鱼缸网页、配网页和跨屏接口从热点进入，家庭 Wi-Fi 用于设备出站连接。AP+STA 共用同一无线电，切换路由器信道时手机可能需要重连热点。

## Cubee 接入基础

平台身份沿用 DeskBuddy 的只读 NVS 分区和命名空间，鱼缸的 factory_nvs 预留在 0x3EE000，大小 0x2000，命名空间为 factory_cfg。分区移植只缩短了原鱼缸未挂载的 SPIFFS，原有 NVS 和应用槽地址保持兼容。

| 字段 | 用途 |
| --- | --- |
| mqtt_host、mqtt_port | MQTT TLS 入口，端口字段为 U32，默认 8883 |
| mqtt_device_id、mqtt_secret | 一机一码，设备 ID 同时作为 ClientId 和 Username |
| product_key | 鱼缸产品身份，用于校验 getConfig 回包 |
| ntp_host | 可选的授时地址。省略时使用路由器 DHCP 下发的 NTP |

身份完整、STA 获取 IP 且设备时钟有效后才建立 TLS 连接。cmd 和 resp 均获 SUBACK 后发送 getConfig。已实现分片组包、reqId 重投时的回执重放，以及 reboot 和 enterConfigMode 的接单与结果回执。鱼缸物模型和产品遥测等产品定义确定后接入。

UART0 监听使用 115200。NET_STATE 可查询配网、STA 和 MQTT 状态。WIFI_SCAN 可在配网窗口内发起扫描，串口只记录状态和数量。

通用恢复策略、MQTT 协议和严格 JSON 校验移植自 DeskBuddy 工作区，基线提交为 32038bb。相关代码使用 [Apache-2.0](licenses/DeskBuddy-Apache-2.0.txt)。

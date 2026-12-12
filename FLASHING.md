# 烧录说明

使用 ESP-IDF 5.5.3 和经典 ESP32 4 MB 样机。ST7789 屏幕接线见 [ESP-IDF 固件](esp-idf/README.md#接线)。

## 构建

进入已激活 ESP-IDF 的终端，在仓库根目录运行：

```sh
python3 scripts/build.py
```

构建输出位于 esp-idf/build-network。先确认串口对应目标板，再将下列命令的 PORT 替换为实际名称，例如 COM12 或 /dev/ttyUSB0。

## 已部署样机更新

如果串口启动日志确认样机从 app0（0x10000）启动，且使用本项目的分区表，可仅刷写应用，保留配网、设备身份、成长存档及已安装素材。

```sh
cd esp-idf
idf.py -B build-network -D SDKCONFIG=build-network/sdkconfig -p PORT app-flash
idf.py -B build-network -p PORT monitor
```

从旧像素版或联调试样切换时，需同时安装默认包里的 9 个 ZIP，并清理退役素材。SPIFFS 同时有养成存档，已有设备应逐文件迁移，保留非资源文件及其元数据。请勿将空白板的整分区镜像写入已有存档的设备。

如设备在 OTA 槽运行，先核实活动槽和更新方式。串口被占用时，先退出监视器再烧录。

## 新板初始化

首次写入空白板需要同时烧录引导和分区表。新板上云还需要写入独立的 Cubee 设备身份，见 [MQTT 接入说明](esp-idf/README.md#cubee-mqtt-接入)。

```sh
cd esp-idf
idf.py -B build-network -D SDKCONFIG=build-network/sdkconfig -p PORT flash
idf.py -B build-network -p PORT spiffs-flash
```

## 首次启动

手机连接 PocketReef 热点（密码 Reef-258614），打开 [Wi-Fi 配网页](http://192.168.4.1/wifi)。已有配网的设备可长按 BOOT 两秒重新打开配网窗口。串口监视器使用 115200，发送 NET_STATE 可查看连接状态。

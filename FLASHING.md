# 烧录说明

使用 ESP-IDF 5.5.3，支持经典 ESP32 4 MB 和 ESP32-S3 SuperMini LC3 4 MB。ST7789 屏幕接线见 [ESP-IDF 固件](esp-idf/README.md#接线)。

## 构建

启用 ESP-IDF 5.5.3 的组件管理器。首次构建需能读取 [Cubee 固件公共组件](https://github.com/cubeeAi/cubee-device-esp-idf/tree/v0.4.0/components)。清单固定 v0.4.0 的提交，两个目标各自使用 `esp-idf/dependencies.lock.<芯片型号>`。在已激活的终端进入仓库根目录运行以下命令。

```sh
python3 scripts/build.py
```

默认生成经典 ESP32 版本，输出位于 `esp-idf/build-network`。LC3 版本使用独立目录 `esp-idf/build-lc3`，在仓库根目录执行以下命令。

```sh
python3 scripts/build.py --target esp32s3-lc3
```

旧构建目录可能缓存了关闭回滚的配置。复用时通过对应目标的 `idf.py menuconfig` 启用 `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` 和 `CONFIG_MBEDTLS_CERTIFICATE_BUNDLE`，或用新构建目录读取仓库默认配置。

下方示例面向经典 ESP32。LC3 请将示例中的 `build-network` 全部替换为 `build-lc3`，使用板载 USB-C。引导偏移以对应目录的 `flasher_args.json` 为准，S3 从 0x0 开始，不可混刷。先确认串口对应目标板，再将下列命令的 PORT 替换为实际名称，例如 COM12 或 /dev/ttyUSB0。

## 已部署样机更新

如果串口启动日志确认样机从 app0（0x10000）启动，且使用本项目的分区表，可仅刷写应用，保留配网、设备身份、成长存档及已安装素材。

```sh
cd esp-idf
idf.py -B build-network -D SDKCONFIG=build-network/sdkconfig -p PORT app-flash
idf.py -B build-network -p PORT monitor
```

从旧像素版或联调试样切换时，需同时安装默认包里的 1 个深蓝礁区 RZP 和 8 个 ZIP，并清理退役素材。SPIFFS 同时有养成存档，已有设备应逐文件迁移，保留非资源文件及其元数据。请勿将空白板的整分区镜像写入已有存档的设备。

如设备在 OTA 槽运行，先核实活动槽和更新方式。串口被占用时，先退出监视器再烧录。

## 首次启用公共 OTA

旧板只刷应用无法启用回滚和 OTA 状态存储。确认板型、活动槽和原分区表后，使用同一目标构建的回滚引导、分区表和应用进行首次有线迁移。原末尾 64 KiB 的崩溃转储分区改为 `ota_state`，原有两个应用槽、`otadata`、SPIFFS、系统 NVS 与 `factory_nvs` 地址保持不变。若末尾有旧数据，先核对内容和迁移范围，组件不会自动擦除异常分区。迁移时保留已有设备身份和鱼场，禁止套用空白板整片写入流程。后续 OTA 仅更新应用，已安装素材与存档保留。

## 新板初始化

首次写入空白板需要同时烧录引导和分区表。新板上云还需要写入独立的 Cubee 设备身份，见 [MQTT 接入说明](esp-idf/README.md#cubee-mqtt-接入)。

```sh
cd esp-idf
idf.py -B build-network -D SDKCONFIG=build-network/sdkconfig -p PORT flash
idf.py -B build-network -p PORT spiffs-flash
```

若 LC3 烧录校验成功但原生 USB 日志仍显示 `waiting for download`，松开 BOOT 并短按 RESET，确认出现 `SPI_FAST_FLASH_BOOT` 后再检查应用日志。不要重复写入身份或素材。

## 首次启动

手机连接 Cubee Aquarium 热点（密码 Reef-258614），打开 [Wi-Fi 配网页](http://192.168.4.1/)。已有配网的设备可长按 BOOT 两秒重新打开配网窗口。LC3 可保持平放，连续轻敲五下或更多，建议每下间隔 0.2～0.3 秒，第五下即开启配网。出现「手机连接热点」后按屏幕指引操作。已配网时，3 分钟内未提交新网络会自动恢复原连接和鱼缸画面。串口监视器使用 115200，发送 NET_STATE 可查看连接状态。

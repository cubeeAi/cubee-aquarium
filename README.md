# Cubee 赛博鱼缸

基于 [Pocket Reef](https://github.com/gmchenn-sys/pocket-reef) 的透明桌面鱼缸，支持经典 ESP32 和 LC3 ESP32-S3 SuperMini（4 MB Flash），使用 ST7789 240 × 240 SPI 屏，搭配 25.4 mm 棱镜。固件通过 Cubee MQTT 接收投放、喂养、捞鱼和造景命令。鱼群在设备上计时成长，离线时也可继续，重连后补报变化。

首次开机显示六条展示鱼。绑定并收到 Core 授权后，改为一条可捕捞的成熟小丑鱼，原造景和摆件保留。设备首次开机可用 Cubee Aquarium 热点配置 2.4 GHz Wi-Fi，养成和造景操作在 Cubee 端完成。LC3 支持轻敲棱镜两下让鱼群追食，持续摇晃让鱼群受惊散开，两种互动都可离线使用。重新配网时保持 LC3 平放，连续轻敲至少五下，详见[手机热点配网](esp-idf/README.md#手机热点配网)。

| 内容 | 入口 |
| --- | --- |
| 接线、模块说明与 MQTT 联调 | [ESP-IDF 固件](esp-idf/README.md) |
| 构建、烧录和串口 | [烧录说明](FLASHING.md) |
| SPI 屏纯色循环测试 | [点屏测试工程](hardware/esp32-lcd-color-test) |
| 30 mm 屏幕托盘和 25.4 mm 棱镜压框 | [3D 打印试装件](hardware/print-fit-30mm) |
| 造景、鱼苗、动画和许可 | [素材清单](asset-research/catalog.json) · [素材图册](asset-research/preview.html) |

## 开发验证

激活 ESP-IDF 5.5.3 后，在仓库根目录运行：

```sh
python3 scripts/build.py
python3 tests/starter_test.py
c++ -std=c++17 -Iesp-idf/main tests/ota_receipts_test.cpp -o /tmp/reef-ota-test
/tmp/reef-ota-test
python3 tests/archive_test.py
c++ -std=c++17 -O2 -Iesp-idf/main tests/shake_test.cpp esp-idf/main/reef_ocean.cpp -o /tmp/reef-shake-test
/tmp/reef-shake-test
```

素材测试默认使用 9 个出厂包，可在命令后追加发布包目录，验证压缩、跨块读取、损坏和容量边界。

写实版首绑测试使用出厂包模拟断电、回执重放、摆件移动和捞空重启。OTA 票据测试覆盖普通 PUBACK、提前到达的确认和断线换代。

## 开源许可

本项目沿用上游 Pocket Reef 的 [MIT 许可](LICENSE)。移植代码、素材和历史上游版本的许可见 [第三方说明](THIRD_PARTY_NOTICES.md)。

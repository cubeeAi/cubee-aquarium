# Cubee 赛博鱼缸

基于 [Pocket Reef](https://github.com/gmchenn-sys/pocket-reef) 的透明桌面鱼缸，运行在经典 ESP32 4 MB 和 ST7789 240 × 240 SPI 屏上，搭配 25.4 mm 棱镜。固件通过 Cubee MQTT 接收投放、喂养、捞鱼和造景命令。鱼群在设备上计时成长，离线时也可继续，重连后补报变化。

设备首次开机可用 PocketReef 热点配置 2.4 GHz Wi-Fi，鱼缸操作在 Cubee 端完成。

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
python3 tests/farm_runtime_test.py
python3 tests/archive_test.py
```

素材测试默认使用 9 个出厂包，可在命令后追加发布包目录，验证压缩、跨块读取、损坏和容量边界。

主机测试使用 C/C++ 编译器，覆盖鱼场成长、重复命令、重连补报、重启和素材安装失败。固件构建和主机测试也在 [CI](.github/workflows/tests.yml) 运行。

## 开源许可

本项目沿用上游 Pocket Reef 的 [MIT 许可](LICENSE)。移植代码、素材和历史上游版本的许可见 [第三方说明](THIRD_PARTY_NOTICES.md)。

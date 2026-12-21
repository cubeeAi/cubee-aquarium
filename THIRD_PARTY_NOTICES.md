# 第三方许可

- 本仓库继承 [Pocket Reef](https://github.com/gmchenn-sys/pocket-reef) 的代码和文档。原作者版权声明及许可见 [MIT 许可证](LICENSE)。
- 当前固件以 [ESP-IDF 5.5.3](https://github.com/espressif/esp-idf/tree/v5.5.3) 构建。框架、组件和随附的库适用其各自的许可。
- Cubee 联网版的配网服务、离线页面、OTA 与版本上报来自 [Cubee ESP-IDF SDK v0.4.0](https://github.com/cubeeAi/cubee-device-esp-idf/tree/v0.4.0/components)，遵循 [Apache-2.0](https://github.com/cubeeAi/cubee-device-esp-idf/blob/v0.4.0/LICENSE)。
- 配网屏幕的固定文字使用 Noto Sans SC 渲染。固件只包含文字位图，不分发字体文件。
- 联网恢复、MQTT 协议和 JSON 校验移植自 DeskBuddy，基线为 32038bb，适用 [Apache-2.0](esp-idf/licenses/DeskBuddy-Apache-2.0.txt)。
- [写实版素材库](assets/reef-v2/README.md)收录 200 种鱼、60 个摆件、24 个造景。Cubee 的 24 个造景和 `reef-v2-coral-hideout` 采用 [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/)，署名 Cubee。其余 259 项按来源标注为 [CC0 1.0](https://creativecommons.org/publicdomain/zero/1.0/)。参阅[逐项来源](assets/reef-v2/catalog.json)与[署名说明](assets/reef-v2/LICENSE.md)。
- [出厂包](esp-idf/factory)和首页渲染动图取材于写实库。
- [LC3 的四份 STL](hardware/lc3)、装配方向图与桌面托盘示意图来自 [Cubee Aquarium Hardware 的 lc3-v1.0 发布包](https://github.com/cubeeAi/cubee-aquarium-hardware/releases/tag/lc3-v1.0)。装配和插接示意图来自 Cubee 的 LC3 硬件设计资料。
- [旧版像素素材清单](asset-research/catalog.json)、[图册](asset-research/preview.html)及[原始许可](asset-research/licenses)仅对应 `asset-research/`。

## 历史上游版本

旧版源码与发布包可在上游仓库和 Git 历史中查阅。Arduino-ESP32 3.3.10 适用 [LGPL 2.1 或更高版本](licenses/LGPL-2.1.txt)。Adafruit 字形与驱动相关声明见 [GFX](licenses/Adafruit-GFX-BSD.txt)、[ST7735/ST7789](licenses/Adafruit-ST7735-ST7789.txt)及 [BusIO](licenses/Adafruit-BusIO-MIT.txt)。旧版网页安装器使用 [ESP Web Tools 10.5.2](https://github.com/esphome/esp-web-tools/tree/10.5.2)（Apache-2.0）。

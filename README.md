# Cubee Aquarium · 赛博鱼缸

[English](README_EN.md) · [快速开始](docs/getting-started.md) · [换鱼与养成](docs/local.md) · [硬件清单](docs/hardware.md) · [烧录](FLASHING.md) · [常见问题](docs/faq.md)

把一块 240 × 240 的小屏幕放到分光棱镜下面，就能在桌面上看鱼。鱼会游近、转身、钻过珊瑚洞，远处的鱼会逐渐融入水色。巡游、水光、气泡和摆件都由 ESP32 在本地合成。

**默认是本地版。** 在空白板上写入应用和素材，通电就能养鱼。无需配网、账号或 Cubee 设备身份。要接入 Cubee 手机端，构建时加 `--mode cubee`。

| 深蓝礁区 · 出厂演示 | LC3 · 装配结构 |
| :---: | :---: |
| ![六条展示鱼在深蓝礁区巡游，底部有珊瑚洞和扇贝壳](docs/images/deep-reef.png) | <img src="docs/images/lc3-assembly.png" width="330" alt="LC3 底壳、屏幕托架、屏幕、上盖和棱镜的装配示意"> |

左图用固件渲染代码和九个出厂包在主机上录制，循环播放 6 秒。实机每次巡游的路线会变化。右图是结构示意，棱镜里的实际亮度和反射取决于安装与环境光。

**[LC3 打印与装配](docs/assembly.md)** · 主机用底壳、屏幕托架、上盖各一件，另配一个 15° 桌面托盘。[四份 STL](hardware/lc3) · [官网教程与视频](https://www.cubee.chat/site/docs/aquarium/hardware/)

## 284 项写实素材

[200 种鱼](assets/reef-v2/fish.md) · [60 个摆件](assets/reef-v2/objects.md) · [24 个造景](assets/reef-v2/scenes.md) · [下载与署名](assets/reef-v2/README.md)

| 深蓝礁区 | 巨藻林 | 蓝洞入口 |
| :---: | :---: | :---: |
| ![深蓝礁区](assets/reef-v2/covers/reef-v2-deep-reef.png) | ![巨藻林](assets/reef-v2/covers/reef-v2-kelp-cathedral.png) | ![蓝洞入口](assets/reef-v2/covers/reef-v2-blue-hole.png) |

图册包含 GLB、透明帧图、原图和可单独下载的固件包。整套图库与出厂镜像分开存放。仅编译固件时可[按需检出](FLASHING.md#仅下载固件)。

## 第一次做鱼缸

[核对接线](docs/hardware.md)，激活 [ESP-IDF 5.5.3](FLASHING.md#准备环境)，在仓库根目录任选一个目标编译。

```sh
# 带体感的 ESP32-S3 LC3
python3 scripts/build.py --target esp32s3-lc3

# 经典 ESP32 4 MB
python3 scripts/build.py --target esp32-4mb
```

空白板按[新板初始化](FLASHING.md#新板初始化)写入应用和 SPIFFS。开机后，六条幼鱼会在深蓝礁区巡游。发送串口命令 `FEED` 或在 LC3 上轻敲两下，就能看到鱼群追食。已有鱼场的设备先看[更新说明](FLASHING.md#已有设备更新)。

想换造景或搭配不同的鱼？从 [local.json](esp-idf/local.json) 开始，也可以直接编译[巨藻林示例](docs/local.md#先试一组巨藻林)。

## 两种运行模式

| 功能 | 本地版（默认） | Cubee 联网版（`--mode cubee`） |
| --- | --- | --- |
| 开机 | 直接显示鱼缸，无热点 | 首次配网，平台绑定另需设备身份 |
| 鱼群与成长 | 按通电时间成长，独立保存进度 | 未开场时展示六条鱼，开场后按平台规则养成 |
| 喂食 | 串口 `FEED` 或 LC3 双击，幼鱼获得成长加速 | LC3 双击只在已开场且有鱼时播放动画，正式喂养从手机发起 |
| LC3 轻摇 | 鱼群受惊散开 | 同样可用 |
| 鱼、造景和摆件 | [搭配文件](docs/local.md)选材，构建后写入 | 手机投放、捕捞、换景，联网下载所需包 |
| 配网与升级 | 有线更新 | LC3 五连敲或长按 BOOT 重新配网，支持平台 OTA |

联网版首次构建需要下载公开的 [Cubee 设备 SDK v0.4.0](https://github.com/cubeeAi/cubee-device-esp-idf/tree/v0.4.0)。详见[联网版接入](docs/cubee.md)。

## 继续阅读

| 想做什么 | 文档 |
| --- | --- |
| 复刻一台 | [备料和接线](docs/hardware.md) · [装配](docs/assembly.md) · [编译和烧录](FLASHING.md) |
| 排查问题 | [手势与串口](docs/interaction.md) · [常见问题](docs/faq.md) |
| 修改固件 | [架构与源码](docs/architecture.md) · [写实资源](docs/resources.md) · [OTA](docs/ota.md) |
| 参与项目 | [贡献指南](CONTRIBUTING.md) · [安全反馈](SECURITY.md) · [更新记录](CHANGELOG.md) |

## 来源和许可

本项目基于 [Pocket Reef](https://github.com/gmchenn-sys/pocket-reef)。代码沿用 [MIT 许可](LICENSE)，移植模块和素材各有来源及许可，详见[第三方说明](THIRD_PARTY_NOTICES.md)和[出厂素材清单](docs/resources.md#出厂素材)。

# 硬件清单与接线

[快速开始](getting-started.md) · [装配与验收](assembly.md) · [烧录说明](../FLASHING.md)

| 项目 | 经典 ESP32 | LC3 |
| --- | --- | --- |
| 主控 | ESP32，4 MB Flash | ESP32-S3 SuperMini，4 MB Flash，2 MB 四线 PSRAM |
| 构建目标 | `esp32-4mb` | `esp32s3-lc3` |
| 控制台 | UART0，经 USB 转串口 | 原生 USB Serial/JTAG，GPIO43、44 为 UART0 测试点 |
| Cubee 版配网入口 | 首次自动打开，长按 BOOT 两秒 | 同左，另支持连续轻敲至少五下 |
| 体感控制 | 无 | QMI8658C，使用三轴加速度 |
| 屏幕 | ST7789，240 × 240，SPI | 参考模块为 1.54 英寸 ST7789V，8 针 SPI |

两种方案都需要 25.4 mm 立方分光棱镜、屏幕连接线、底座和能传输数据的 USB 线。购买前对照模块的丝印和排针位置。LC3 的[主机外壳](assembly.md#打印清单)由底壳、屏幕托架和上盖组成。另有独立的 15° 桌面托盘。

## 官网本地版接线

ESP32-C3 Mini（4 MB Flash）与 ESP32-S3 SuperMini（4 MB Flash、2 MB 四线 PSRAM）均使用下表的 LC3 信号引脚和原生 USB Serial/JTAG。S3 与联网版使用同款主控板，无需 LC3 载板。C3 的 GPIO9 同时是 BOOT 引脚，复位时屏幕 DIN 不能把它拉低。可选 QMI8658C 接 SDA 2、SCL 8，未装时不启用体感操作。

## 屏幕接线

LC3 载板俯视，USB-C 朝上。J3 靠 USB-C 一端的方焊盘为 1 脚，朝前数到 8 脚。插头从正面和背面观察时左右会互换。断电后按针号和信号核对线束。

| J3 | 屏幕丝印 | 功能 | 经典 ESP32 | LC3 |
| --- | --- | --- | --- | --- |
| 1 | GND | 地 | GND | GND |
| 2 | VCC | 供电 | 3.3 V | 3.3 V |
| 3 | SCL / SCK | SPI 时钟 | GPIO18 | GPIO7 |
| 4 | SDA / DIN | SPI MOSI | GPIO23 | GPIO9 |
| 5 | RST / RES | 复位 | GPIO26 | GPIO4 |
| 6 | DC | 数据选择 | GPIO25 | GPIO5 |
| 7 | CS | 片选 | GPIO27 | GPIO6 |
| 8 | BL / BLK | 高电平点亮的模块背光 | 3.3 V | 3.3 V |

这张表适用于上述模块。屏幕丝印 SDA、SCL 在这里走 SPI。传感器使用另一组 I²C 引脚。两板的扫描方向和行偏移由[屏幕初始化代码](../esp-idf/main/reef_panel.inc)分别处理。仓库的[纯色点屏工程](../hardware/esp32-lcd-color-test)只配置了经典 ESP32 引脚。

## LC3 插接载板

<img src="images/lc3-board.png" width="520" alt="SuperMini 与 LC3 两排排母、左侧 J3 屏幕座和右侧 QMI8658C">

下表供复刻 LC3 插接版时核料。已有完整载板的用户只需核对主控和线束。[官网制作教程](https://www.cubee.chat/site/docs/aquarium/hardware/#files)提供制板文件和[单台 BOM](https://github.com/cubeeAi/cubee-aquarium-hardware/releases/download/lc3-v1.0/LC3-BOM.csv)。

| 位号 | 数量 | 参考规格 |
| --- | ---: | --- |
| M1 | 1 | ESP32-S3 SuperMini，双排各 9 针，直排针，原生 USB-C |
| J1、J2 | 2 | 1 × 9 排母，间距 2.54 mm，高 8.5 mm，PM254-1-09-Z-8.5 |
| J3 | 1 | JST PH，8 针，间距 2.0 mm，B8B-PH-K-S(LF)(SN) |
| U1 | 1 | QMI8658C，LGA-14，3.0 × 2.5 mm |
| R1、R2 | 2 | 0603，2.2 kΩ，1% |
| C1、C3 | 2 | 0603，100 nF，靠近 U1 供电脚 |
| C2 | 1 | 0603，2.2 µF，靠近屏幕供电接口 |
| 显示线束 | 1 | 载板端 JST PH 8 针，屏幕端间距 2.54 mm |

### LC3 紧固件

| 安装位置 | 规格 | 数量 |
| --- | --- | --- |
| 底壳至载板 | M3 × 8 mm 内六角圆头螺钉 | 4 颗 |
| 载板与托架之间 | M3 双内牙铜柱，柱身长 16 mm | 4 根 |
| 屏幕至托架 | M2 × 8 mm 内六角圆柱头螺钉和 M2 六角螺母 | 各 4 颗 |
| 上盖经托架至铜柱 | M3 × 12 mm 内六角圆头螺钉 | 4 颗 |

两种 M3 螺钉均用 ISO 7380-1 圆头，头径不超过 5.7 mm，头高不超过 1.65 mm。屏幕托架按 32 × 43.7 mm 屏板设计，孔距约 26.95 × 38.70 mm。打印前请量手里的屏板，核对外形和孔距。

### QMI8658C

[采样任务](../esp-idf/main/reef_motion.cpp)使用 I²C 地址 `0x6A`、400 kHz。SDA 接 GPIO2，SCL 接 GPIO8，各由 2.2 kΩ 上拉至 3.3 V。INT1 接 GPIO10，当前采样逻辑不依赖中断。完成装配后用 [IMU_STATE](interaction.md#串口检查) 确认采样。

板型配置见 [sdkconfig.defaults](../esp-idf/sdkconfig.defaults) 与 [sdkconfig.defaults.esp32s3](../esp-idf/sdkconfig.defaults.esp32s3)。

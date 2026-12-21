# Cubee Aquarium 固件

[项目首页](../README.md) · [架构与源码](../docs/architecture.md) · [常见问题](../docs/faq.md)

本目录是 ESP-IDF 5.5.3 工程。当前入口是 [reef_view.cpp](main/reef_view.cpp)，构建清单见 [main/CMakeLists.txt](main/CMakeLists.txt)。从仓库根目录使用 [build.py](../scripts/build.py) 选择板型。默认使用[本地版](../docs/local.md)，从 [local.json](local.json) 读取搭配。加 `--mode cubee` 启用配网、MQTT、手机养成和 OTA。

## 接线

参阅[两种主控与 ST7789 接线表](../docs/hardware.md#屏幕接线)。LC3 使用 4 MB Flash、2 MB 四线 PSRAM 和板载 QMI8658C。

## 构建并烧录

[新板和存量设备的写入范围](../FLASHING.md)不同。复用旧构建目录时，核对回滚、证书包、主任务栈 8192 字节和系统事件任务栈 4096 字节与 [sdkconfig.defaults](sdkconfig.defaults) 一致。

## 操作和配网

[动作、离线限制与配网](../docs/interaction.md)包含双击、连续摇晃、五连敲、配网窗口和串口诊断。0.1.5 增加传感器冻结检测和自动恢复。

## 资源商店与初始资源

参阅[出厂素材、包格式与安装流程](../docs/resources.md)以及[全套写实图册](../assets/reef-v2/README.md)。

## 成长鱼群

本地版由 [reef_local.cpp](main/reef_local.cpp) 保存各鱼种的年龄。联网版参阅[首次绑定、批次成长、喂养与结果补报](../docs/cubee.md#成长鱼群)。

## OTA 升级

[签名和升级流程](../docs/ota.md)说明了公钥、应用槽及回滚条件。

## Cubee MQTT 接入

[平台接入说明](../docs/cubee.md)列出只读身份字段、时钟、订阅与首包确认方式。

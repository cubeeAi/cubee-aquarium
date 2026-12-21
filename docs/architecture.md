# 固件架构

[工程入口](../esp-idf/README.md) · [开发验证](../CONTRIBUTING.md) · [资源规格](resources.md)

## 先选运行模式

[工程配置](../esp-idf/CMakeLists.txt)默认选择 `local`。[组件清单](../esp-idf/main/CMakeLists.txt)在构建期选择源文件。板型只决定引脚、工具链和传感器支持，运行模式独立选择。入口 [reef_view.cpp](../esp-idf/main/reef_view.cpp) 负责初始化屏幕和启动 LC3 采样。

### 本地版

1. [local_assets.py](../scripts/local_assets.py)读取搭配表，生成 `reef-local/local_layout.h` 和同目录的 `packages/`。应用使用前者，SPIFFS 镜像使用后者。
2. [Tank::prepare](../esp-idf/main/reef_local.cpp)校验素材并组装 `Frame` 和 `farm::Visual`。同种鱼共享成长进度，姿态和轨迹独立。加载失败时保留原分区并输出串口错误。
3. 屏幕任务独占 `Tank`。每帧通过 `Batch::widthAt` 计算体长。每分钟结算通电时间并检查是否需要写入 `reef_local/growth_v1`，有效喂食会额外增加成长时间。没有后台网络任务。
4. 两个版本共用 `selectWorld`、[Ocean](../esp-idf/main/reef_ocean.cpp) 和条带渲染。成长只更新体长，避免打断当前巡游。

### Cubee 联网版

1. [reef_view.cpp](../esp-idf/main/reef_view.cpp) 的 `app_main` 映射 SPIFFS，初始化屏幕和本地控制，准备布局，恢复鱼场及未完成的开缸提交。LC3 还会启动独立采样任务。
2. [reef_scene.cpp](../esp-idf/main/reef_scene.cpp) 加载已保存布局或[出厂属性](../esp-idf/factory-attributes.json)。[reef_raq.cpp](../esp-idf/main/reef_raq.cpp) 解析写实包，[reef_archive.cpp](../esp-idf/main/reef_archive.cpp) 提供原始 ZIP 与压缩 RZP 的统一读取。
3. 渲染任务优先读取已开通的鱼场快照。没有快照时使用布局展示鱼。已建场但没有鱼仍显示空缸。
4. [reef_ocean.cpp](../esp-idf/main/reef_ocean.cpp) 推进游动、景深、食物和气泡。渲染器按 16 行条带合成背景、摆件、鱼和水光，再用双缓冲提交局部变化。`rendered` 确认已显示的布局。
5. [reef_mqtt.cpp](../esp-idf/main/reef_mqtt.cpp) 检查设备身份与 OTA 状态。网络就绪、校时并订阅完成后发起平台握手。首次配网时全屏指引临时接管显示，采样和成长计时仍在运行。

## 按任务查找源码

| 要改的内容 | 从这里开始 | 相关验证 |
| --- | --- | --- |
| 本地开缸、喂养、存档 | [reef_local.cpp](../esp-idf/main/reef_local.cpp) · [local.json](../esp-idf/local.json) | [本地版回归](../tests/local_test.py) |
| 接线、偏移、扫描方向 | [reef_panel.inc](../esp-idf/main/reef_panel.inc) | 分板编译，再用对应板型实测 |
| 敲击和摇晃 | [reef_motion.cpp](../esp-idf/main/reef_motion.cpp) · [reef_shake.h](../esp-idf/main/reef_shake.h) | [动作与海洋模拟](../tests/shake_test.cpp) |
| 热点、重连、配网页 | [reef_network.cpp](../esp-idf/main/reef_network.cpp) · [reef_setup_screen.cpp](../esp-idf/main/reef_setup_screen.cpp) | [配网验收](interaction.md#手机热点配网) |
| 首绑、投放和结算 | [reef_farm.cpp](../esp-idf/main/reef_farm.cpp) · [状态机](../esp-idf/main/reef_farm_state.cpp) · [存档](../esp-idf/main/reef_farm_codec.cpp) | [首绑](../tests/starter_test.py) · [鱼场回归](../tests/farm_runtime_test.py) |
| 资源下载、缓存和切换 | [reef_scene.cpp](../esp-idf/main/reef_scene.cpp) · [页表](../esp-idf/main/reef_pages.c) | [归档](../tests/archive_test.py) · [清单](../tests/catalog_test.py) |
| OTA 回执和恢复 | [OTA 票据](../esp-idf/main/services/ota_receipts.h) · [SDK 依赖](../esp-idf/main/idf_component.yml) | [回执测试](../tests/ota_receipts_test.cpp) |

## 修改边界

- LCD 读取已提交的画面和批次快照。网络下载或持久化失败时，应保留当前画面。
- 本地双击和平台喂养都能播放追食动画。本地版双击给幼鱼加速。联网版只有平台业务操作会改变成长记录。
- [分区表](../esp-idf/partitions.csv) 中 SPIFFS 保存资源和联网版鱼场，本地版把成长进度留在 NVS。`factory_nvs` 保存设备身份，`ota_state` 保存 OTA 任务。更换默认素材不等于迁移已有设备。
- 判断实际参与编译的源文件时以 [main/CMakeLists.txt](../esp-idf/main/CMakeLists.txt) 为准。旧像素演示和旧打包脚本保留作历史参考。

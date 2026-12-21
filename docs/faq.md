# 常见问题

## 启动后没有热点

默认本地版直接显示鱼群，五连敲和长按 BOOT 都不会开热点。要连接手机端请确认构建日志为 `Aquarium mode: cubee`，并检查[联网版构建目录](../FLASHING.md#构建)。

## 本地版没有画面或重启后进度没恢复

检查串口 `REEF_LOCAL`。`mount_failed` 表示 SPIFFS 未成功挂载，`invalid_asset_or_placement` 会指出异常包。确认应用与素材是同一次构建。`writable=0` 表示当前进度不能保存。断电不补算成长，正常写入间隔为一分钟，主动保存可以使用 `REBOOT`。详见[存档说明](local.md#存档和切换版本)。

## 编译找不到 SDK 或编译器

从 [烧录说明](../FLASHING.md#准备环境) 开始。`idf.py --version` 能运行只说明已激活环境，还要检查对应的 Xtensa 编译器。本地版无需 Cubee SDK。联网版如果 Git 拉取失败，先核对 [组件清单](../esp-idf/main/idf_component.yml) 指向的仓库、网络和访问权限。没有 Cubee SDK 也能运行[主机测试](../CONTRIBUTING.md#运行测试)。

## 烧完停在配网页

联网版首次配置持续开放，等待手机提交可用的 2.4 GHz 网络。连接 `Cubee Aquarium` 后手动访问 [192.168.4.1](http://192.168.4.1/)。试连过程中热点和路由器可能切换信道，手机掉线时重新连接热点。已配置设备重新打开配网后，三分钟内未提交可自动退出。

## 屏幕偏移、镜像或没有鱼

- 核对[目标和接线](hardware.md#屏幕接线)。联网版可从棱镜正面看配网文字，再判断方向。LC3 和经典板的行偏移不同。
- 新板上只刷 `flash` 会缺出厂资源。确认是空白板后再按[新板流程](../FLASHING.md#新板初始化)刷 `spiffs-flash`。
- 已有鱼场先看串口 `REEF_VIEW` 和平台的在缸数量。鱼已捞空会保持空缸。不要用出厂 SPIFFS 镜像排查已有存档的设备。

## 为什么有 Wi-Fi 却无法投放

`NET_STATE` 中 `sta=true` 表示已连路由器，`mqtt=true` 才表示平台连接建立。确认已配置[设备身份](cubee.md)、完成校时，且收到 `getConfig accepted`。授权和首条鱼由 Cubee 服务处理，自制板仅烧录公开固件不会获得身份。

## 双击没有鱼食

本地版先等上次鱼食消失，放稳后再试。发送 `FEED` 可单独检查动画。联网版还需排除展示模式、空缸。串口 `REEF_TAP_SKIP reason=display_only` 表示未建场，`empty` 表示当前无鱼。联网版已建场的双击只播放动画。参见[体感诊断](interaction.md#串口检查)。

## 三种体感都没有反应

在 LC3 上连续查询两次 `IMU_STATE`，对照 `ready`、`samples`、`read_errors`、`stalls` 和 `retries`。若连续重试，先记录启动和失败日志，再断电检查 U1、I²C 上拉和插接方向。老版本可能没有 `stalls` 字段。

## 重新上电仍处于下载模式

若 LC3 原生串口显示 `waiting for download`，松开 BOOT，再短按 RESET。看到 `SPI_FAST_FLASH_BOOT` 后检查程序日志。串口忙时先关闭其他监视器。

## 反馈问题需要提供什么

请附板型、固件版本、复现步骤和已脱敏的关键日志。设备身份、Wi-Fi 密码、签名下载地址和完整分区镜像请勿上传。[贡献指南](../CONTRIBUTING.md) · [私密反馈](../SECURITY.md)

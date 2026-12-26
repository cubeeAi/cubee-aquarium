# OTA 与签名

[分区与迁移](../FLASHING.md#首次启用公共-ota) · [设备身份](cubee.md) · [安全反馈](../SECURITY.md)

## 信任范围

仅 `--mode cubee` 构建包含以下功能。本地版通过[有线烧录](../FLASHING.md#已有设备更新)更新。

联网固件复用公共 `cubee_ota` 和当前 MQTT 连接。产品为 `CYBRAQUARIUM`，硬件型号为 `CB-AQM-001`，按实际芯片报告 `ESP32-S3` 或 `ESP32`。公钥位于 [ota_public.pem](../esp-idf/main/ota_public.pem)，平台的 `signingKeyId` 为该 P-256 公钥 SPKI DER 的 SHA-256 小写十六进制指纹。只将公钥编入固件。私钥用于离线签名，不能放入仓库、固件或设备分区。

在两项订阅完成及 SNTP 校时后，组件通过 `versionInfo` 上报当前应用，并独占 `ota.switch` 执行路径。组件校验签名、目标和大小，保存任务，等待接单回执的 PUBACK 后通过 HTTPS 下载到非活动槽。升级与配网、重启和资源安装互斥。新镜像在启动时检查首帧和鱼场存档，无须等网络恢复。失败时由支持回滚的引导程序恢复原槽，联网后按组件协议补报进度和版本。

两槽各为 `0x140000` 字节，末尾 `0x3F0000` 起的 64 KiB 用作独立 NVS 分区 `ota_state`。原 SPIFFS、身份、应用槽地址均不变。旧分区表无法启用 OTA。串口的 `OTA ready` 仅说明组件初始化成功，首次迁移仍需核对并安装支持回滚的引导程序，见[烧录说明](../FLASHING.md)。

## 自行维护的固件

仓库公钥验证 Cubee 签名。自行维护发布链时，在独立的签名环境生成并保管自己的 P-256 密钥对，仅替换上述公钥文件。同步更新所用平台的验签公钥登记和目标匹配信息。自行替换公钥后，原签名发布包不能通过新公钥验签。变更前为已有设备规划有线更新路径。

下列命令从仓库根目录输出公钥标识，全程只读公钥。

```sh
openssl pkey -pubin -in esp-idf/main/ota_public.pem -outform DER | openssl dgst -sha256
```

[分区表](../esp-idf/partitions.csv) 中的 `ota_state` 和 `otadata` 各有用途。单独写入应用无法创建新分区或替换引导。OTA 更新只携带应用，既有设备的素材和鱼场数据需要单独管理。

## S3 联网版的 TLS 内存

从 0.1.7 起，S3 联网版使用板载 PSRAM 分配 mbedTLS 动态缓冲。MQTT 与 HTTPS 同时接收时，单条 TLS 记录可能需要 16,749 字节的连续内存，内部堆不足会导致下载中断。升级槽大小和证书验证方式不变。

从旧构建升级时请使用新的构建目录，确认 sdkconfig 同时启用 `CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y`、`CONFIG_SPIRAM_BOOT_INIT=y` 和 `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`。若旧固件因内部堆不足无法完成 OTA，可按[已有设备更新](../FLASHING.md#已有设备更新)通过 USB 更新应用，保留出厂身份、鱼场存档和资源分区。

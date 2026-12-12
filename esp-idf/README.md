# Cubee 赛博鱼缸 ESP-IDF 固件

Cubee 样机使用经典 ESP32 4 MB 和 ST7789 240 × 240。固件由 ESP-IDF 5.5.3 构建，直接使用其 SPI LCD、FreeRTOS、SoftAP、HTTP 和 NVS 组件。

## 接线

| ST7789 | ESP32 |
| --- | --- |
| SCL | GPIO18 |
| SDA | GPIO23 |
| CS | GPIO27 |
| DC | GPIO25 |
| RES | GPIO26 |
| VCC 和高电平点亮的 BLK | 3.3 V |
| GND | GND |

场景和摆件使用深水底色，泡泡与饲料的中间色阶单独提亮。
## 构建并烧录

见 [经典 ESP32 4 MB 烧录说明](../FLASHING.md)。复用旧构建目录时，请确认 `sdkconfig` 中主任务栈为 8192 字节、系统事件任务栈为 4096 字节，与 `sdkconfig.defaults` 一致。

## 手机热点配网

连接现有 PocketReef 热点，打开 [Wi-Fi 配网页](http://192.168.4.1/wifi)。首次启动可直接配网。已保存 Wi-Fi 时，长按鱼缸 BOOT 两秒可重新打开 3 分钟配网窗口。

选择或手输 2.4 GHz 网络。设备在后台试连，拿到 IP 后才保存凭据。失败时恢复之前的配置。热点首页和 /wifi 打开同一配网页，家庭 Wi-Fi 用于设备出站连接。AP+STA 共用同一无线电，切换路由器信道时手机可能需要重连热点。

## 资源商店与初始资源

默认布局见 `factory-attributes.json`。蓝洞入口中有六种各一条的展示鱼、可躲藏珊瑚洞和扇贝壳。原始商城 ZIP 放在 `factory/<artifactId>.zip`。设备从 SPIFFS 扫描并检验文件，实际显示首帧之后才上报 `resourceCapabilities`、`localResources` 和 `sceneLayout`。首次布局使用持久化的 UUID 和修订号 1。展示鱼不产生首绑赠鱼、购买或养成批次记录。

`applySceneComposition` 和鱼苗投放按 `artifactId` 查询所缺资源。`getResourceDownloadUrls` 使用独立 MQTT 请求，取得签名 HTTPS 地址后分块写入暂存文件。固件验证 ZIP 目录、CRC、RAQ1 结构、类型、素材键及数据长度，然后提交安装文件。布局在保存成功后切换。申请地址或下载失败时保留当前布局。串口命令 `ASSET_PROBE <artifactId> <assetKey>` 探测鱼素材，`SCENE_PROBE <artifactId> <assetKey>` 探测造景。两者都执行下载、暂存和校验，完成后清理暂存，不改变库存和布局。

本机库存上限为 6 套造景、24 件摆件和 12 条鱼。实际可装数量还受资源分区剩余空间约束。下载按 512 字节逻辑块无损压缩连续零字节，原样保存压缩无收益的块。SPIFFS 上新下载的素材以 `<artifactId>.rzp` 保存为本机 RZP1 格式，原始 `.zip` 仍可直接读取。旧固件无法识别 RZP1。安装和启动均按还原后的 ZIP 校验 CRC，显示按原始偏移读取对应块。暂存前先回收整块已删页，碎片较多时由 SPIFFS 优先整理已删页最多的块。空间预算使用分区实际可用量，预留两份成长存档和索引页，空间不足时保留当前布局。当前布局支持 1 套造景、最多 16 个摆件和 6 条鱼。

串口维护命令 `COMPACT_FISH` 逐个压缩空闲鱼包，跳过当前布局、在养及待投放的鱼。仅在副本更小且还原后与原包逐字节一致时移除原包。断电时若两份同时存在，启动优先读取原包，重发命令会重新校验副本。完成后以 `fish cache finished` 日志为准。转换后请使用支持 RZP1 的固件，避免回退后素材无法读取。

若连首份副本也没有空间，可在仓库根目录执行 `python3 tests/archive_test.py --export-factory-fish /tmp/reef-fish`，目标目录必须尚未创建。为维护构建指定 `-DREEF_RECOVERY_PACKAGE=/tmp/reef-fish/<artifactId>.rzp`，选择设备已有且空闲的一种出厂鱼。普通构建不启用此选项。维护镜像只在收到 `COMPACT_FISH` 并确认应用内副本解码后与设备原包逐字节相同时，才创建恢复标记、释放原包并回写副本。意外断电后使用同一维护镜像重启，待完成恢复并核对库存后再更换固件。

### 成长鱼群

测试板清空鱼场并移除布局中的展示鱼后，六种鱼素材仍可用于投放。设备在校时和首帧显示后，用 QoS 1 同包上报空布局鱼群和 `fishFarmState`。空缸的 `farmEpoch`、`stateRevision` 和 `lastResultSeq` 均为字符串 `"0"`。首次投放沿用 Core 下发的代次和批次，从结果序号 `"1"` 补报。

成长鱼投放也使用上述按需回收规则。在缸鱼与正在投放的鱼所引用的包会保留。回收只影响设备本机的下载缓存，再次应用造景、摆件或投放鱼时会重新下载所需的包。

收到 `managed_aquarium_applyFishFarmOperation` 后，固件先保存接单意图，再发送 `ACCEPTED`。投放以 Core 的批次 ID 区分同种鱼，保存数量、素材及当批成长规则。只要缸里还有幼鱼，设备就上报 `canFeed: true`，每次喂养给各幼鱼批次增加规则指定的成长量。空缸或全部成熟时上报 `false`。`quantity` 由 Core 用于结算鱼食。成功写入存档后，实体屏撒下一把共 12 粒缓沉鱼食，最多三条参与本次喂养且靠近落点的鱼会追食。鱼啄到颗粒后稍作停顿，其余鱼继续巡游。重复命令和重启恢复只重放业务结果。捞鱼只处理成鱼，按批次报告实际数量。成鱼事实先于该批次的捞鱼结果入队。换绑收到新的 Core 数字代次后，旧鱼群、接单记录和待报序号一起隔离。

成长使用设备单调计时，无 Wi-Fi 时照常推进。幼鱼每 60 秒及关键事务保存成长检查点。重启先恢复已保存的成长量，随后只在 SNTP 确认时间时补算可信检查点到本次开机之前的间隔。屏幕按每批成长比例缩放，后台造景切换只改变背景和摆件。尚未接入成长代次的设备显示布局中的成鱼尺寸巡游鱼。

鱼群、接单意图和待报结果写入 SPIFFS 的候选槽，完整同步后通过 NVS 切换活动槽。固件保留最近 64 项操作结果和所有未确认结果；超出窗口且已获业务确认的结果可回收。Core 下行重投沿用创建时间，越过回收边界的旧命令返回 `STALE_OPERATION`。旧版 RFM1 存档的鱼群、在途补报及已有回执均可恢复。未确认队列最多 40 项，并为在缸幼鱼的成熟记录预留空间。

`ACCEPTED` 入 SDK 队列失败后，每 250 ms 可重试一次，五秒内仍未成功入队则持久完成 `ACCEPT_ACK_TIMEOUT` 失败结果，释放接单槽并补报原操作。设备发送 `reportFishFarmChanges` 时每批 1～32 项且最多 8 KiB。等待业务确认时按原请求退避重投，MQTT 重连时可重发。Core 明确暂时失败时按最长两分钟退避，以新请求 ID 重发同样的代次、序号和内容。永久拒绝时暂停本代次的补报和新接单，保留未确认结果以供核对。变化、业务确认及重连时通过 `fishFarmState` 上报全量快照，结算由 Core 完成。

造景缺少素材时单独发送与原命令 `reqId` 对应的 `sceneApplyProgress`，阶段依次为 `DOWNLOADING`、`INSTALLING`、`CONFIRMING`。单个包有可用的 Content-Length 时按已写字节计算百分比。多包或总长度未知时在全部下载成功前省略百分比。布局原子提交后通过 `sceneLayout.lastAppliedReqId` 确认生效。

画面以 240×240 绘制。鱼使用 64×64 的 RGB565LE 与 A4 动画，随景深连续变化。水光、前景遮挡、摆件接触点和洞穴随造景切换。

### 发布产物格式

加载规格为 `REEF_RGB565_V1`，`loaderVersion` 为 1。每个 ZIP 只有一个未压缩的 `reef.bin` 条目，包内以 `RAQ1` 开头。资源 ID 在设备上按十进制字符串保存，素材键取自包内。每个新包按下载原长限制在 2 MiB 以内，分区按实际写入量限制。串口下载日志中的 `bytes` 为收到的原包字节数，`stored` 为本机暂存字节数，`budget` 为本次暂存空间上限。设备通过原 MQTT 契约上报，使用 QoS 1 和当前时间戳。

## Cubee MQTT 接入

平台身份沿用 DeskBuddy 的只读 NVS 分区和命名空间，鱼缸的 factory_nvs 预留在 0x3EE000，大小 0x2000，命名空间为 factory_cfg。分区移植只缩短了原鱼缸未挂载的 SPIFFS，原有 NVS 和应用槽地址保持兼容。

| 字段 | 用途 |
| --- | --- |
| mqtt_host、mqtt_port | MQTT TLS 入口，端口字段为 U32，默认 8883 |
| mqtt_device_id、mqtt_secret | 一机一码，设备 ID 同时作为 ClientId 和 Username |
| product_key | 鱼缸产品身份，用于校验 getConfig 回包 |
| ntp_host | 可选的授时地址。省略时使用路由器 DHCP 下发的 NTP |

身份完整、STA 获取 IP 且设备时钟有效后才建立 TLS 连接。cmd 和 resp 均获 SUBACK 后发送 getConfig。已实现分片组包、reqId 重投时的回执重放，以及 reboot 和 enterConfigMode 的接单与结果回执。鱼缸产品标识为 `CYBRAQUARIUM`，硬件型号为 `CB-AQM-001`。

MQTT 订阅就绪后，向 `cubee/{deviceId}/telemetry` 独立上报 `versionInfo`，使用 QoS 1。样机普通遥测也使用 QoS 1，进入平台可靠收件流程。报文中的 `rssi`（dBm）、`wifiConnected` 和 `configPortalActive` 使用顶层物模型字段，平台据此更新设备影子。RSSI 以当前路由器信号为准，读取失败时省略。首包在连上后 0～60 秒内错峰发送，后续采用 `getConfig` 给出的基准周期及 80%～120% 的随机间隔。配网窗口开关变化时单独补报。已保存 Wi-Fi 的设备以 STA 模式启动。初次配网、长按 BOOT 或平台指令开启 PocketReef 热点和配网页。手动窗口为三分钟，保存成功后短暂保留配网页显示结果，再关闭热点和 HTTP 服务。串口 NET_STATE 中的 hotspot 来自驱动的 AP 事件。

UART0 监听使用 115200。NET_STATE 可查询配网、STA 和 MQTT 状态。WIFI_SCAN 可在配网窗口内发起扫描，串口只记录状态和数量。

通用恢复策略、MQTT 协议和严格 JSON 校验移植自 DeskBuddy 工作区，基线提交为 32038bb。相关代码使用 [Apache-2.0](licenses/DeskBuddy-Apache-2.0.txt)。

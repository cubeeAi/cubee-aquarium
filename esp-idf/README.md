# Cubee 赛博鱼缸 ESP-IDF 固件

经典 ESP32 与 LC3 插接式 ESP32-S3 SuperMini 均采用 4 MB Flash 和 ST7789 240 × 240 屏幕。固件由 ESP-IDF 5.5.3 构建，直接使用其 SPI LCD、FreeRTOS、SoftAP、HTTP 和 NVS 组件。

## 接线

| ST7789 | 经典 ESP32 | LC3 ESP32-S3 |
| --- | --- | --- |
| SCL | GPIO18 | GPIO7 |
| SDA | GPIO23 | GPIO9 |
| CS | GPIO27 | GPIO6 |
| DC | GPIO25 | GPIO5 |
| RES | GPIO26 | GPIO4 |
| VCC 和高电平点亮的 BLK | 3.3 V | 3.3 V |
| GND | GND | GND |

LC3 的屏幕方向相对经典 ESP32 旋转 180°。ST7789 的 240 × 240 可视区域从第 0 行开始，经典板保留双轴反向和 80 行偏移。

LC3 使用板载 USB-C 的 USB Serial/JTAG 控制台，GPIO43/44 为 UART0 测试点。QMI8658C 的 SDA、SCL 分别接 GPIO2、8，载板使用外部上拉。GPIO10 是 INT1，本功能不依赖中断。

### 双击喂鱼

将 LC3 放稳，轻敲棱镜两下，间隔 100～500 毫秒，建议约 0.2～0.3 秒。第二下之后约 0.32 秒，缸内会出现 12 粒鱼食，鱼群陆续追食。展示鱼和在养鱼都可以离线互动。敲击只播放本地动画，不扣鱼粮、不加速成长，正式喂养仍由 Cubee 端发起。

加速度计按 500 Hz 采样，敲击检测使用相邻样本的最大轴差，忽略回弹和单次触碰。摇晃优先，受惊和停摇后恢复期间的敲击不会延后补投。识别一次双击后冷却 1.2 秒，空缸或还有鱼食时不重复投放。

串口命令 `IMU_STATE` 的 `impulse_mg` 是上次查询以来的瞬时轴差峰值，`taps`、`doubles` 分别统计识别到的敲击和通过防误触判断的双击。实际撒粮时打印 `REEF_TAP_FEED fish=...`。双击和摇晃共用一次三轴读取，LCD 只取采样任务的最新状态。

### 连续摇晃

持续来回摇晃时，鱼群会加速分散、快速转身，停止后约两秒内恢复巡游。追食动画会暂时让位给逃窜，投喂结算和养成记录不受影响。该效果可离线使用，适用于展示鱼和用户在养的鱼。

检测使用 QMI8658C 的三轴加速度，滤去重力后，达到 95 mg 的来回摇动至少持续 300 毫秒并出现三次明显反向才进入受惊状态。串口 `reef_imu` 的 `shake=1` 与 `shake=0` 分别表示触发和停摇。LC3 串口命令 `IMU_STATE` 返回当前三轴原始值、上次查询后的峰值（mg）、本次开机累计反向和触发次数。若初始化失败或连续三次读取失败，固件停用体感并记录错误，其余功能继续运行。

场景和摆件使用深水底色，泡泡与饲料的中间色阶单独提亮。
## 构建并烧录

见 [两种板型的烧录说明](../FLASHING.md)。复用旧构建目录时，请确认 `sdkconfig` 中主任务栈为 8192 字节、系统事件任务栈为 4096 字节，与 `sdkconfig.defaults` 一致。

## 手机热点配网

连接现有 PocketReef 热点，打开 [Wi-Fi 配网页](http://192.168.4.1/wifi)。首次启动可直接配网。已保存 Wi-Fi 时，长按鱼缸 BOOT 两秒可重新打开 3 分钟配网窗口。

选择或手输 2.4 GHz 网络。设备在后台试连，拿到 IP 后才保存凭据。失败时恢复之前的配置。热点首页和 /wifi 打开同一配网页，家庭 Wi-Fi 用于设备出站连接。AP+STA 共用同一无线电，切换路由器信道时手机可能需要重连热点。

无线驱动初始化失败或启动后 20 秒内复位时，画面和养成继续离线运行。固件依次等待 30 秒、1 分钟、2 分钟，随后每 5 分钟重试。等待期间重启会按当前档位重新计时。无线电连续运行 20 秒后清除退避记录。旧版因启动保护关闭 Wi-Fi 的设备升级后也会自动重试。等待时长按 BOOT 两秒或通过串口发送 `WIFI_ON` 可提前启动。驱动启动后的路由器断线与 MQTT 重连由网络任务处理。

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
| ntp_host | 指定后仅使用该授时地址。省略时优先使用 DHCP 下发的 NTP，未下发时使用 `ntp.aliyun.com` |

设备拿到 IP 后才启动校时。串口 `reef_mqtt` 日志中的 `SNTP source` 分别用 `factory`、`dhcp`、`fallback` 表示出厂配置、路由器下发或备用时间源。`clock_valid=0` 表示当前还在等有效时间。看到 `MQTT client started=1` 后，用 `NET_STATE` 核对 `sta=true` 和 `mqtt=true`，再检查 `getConfig accepted` 确认平台已回复。

身份完整、STA 获取 IP 且设备时钟有效后才建立 TLS 连接。cmd 和 resp 均获 SUBACK 后发送 getConfig。已实现分片组包、reqId 重投时的回执重放，以及 reboot 和 enterConfigMode 的接单与结果回执。鱼缸产品标识为 `CYBRAQUARIUM`，硬件型号为 `CB-AQM-001`。

MQTT 订阅就绪后，向 `cubee/{deviceId}/telemetry` 独立上报 `versionInfo`，使用 QoS 1。样机普通遥测也使用 QoS 1，进入平台可靠收件流程。报文中的 `rssi`（dBm）、`wifiConnected` 和 `configPortalActive` 使用顶层物模型字段，平台据此更新设备影子。RSSI 以当前路由器信号为准，读取失败时省略。首包在连上后 0～60 秒内错峰发送，后续采用 `getConfig` 给出的基准周期及 80%～120% 的随机间隔。配网窗口开关变化时单独补报。已保存 Wi-Fi 的设备以 STA 模式启动。初次配网、长按 BOOT 或平台指令开启 PocketReef 热点和配网页。手动窗口为三分钟，保存成功后短暂保留配网页显示结果，再关闭热点和 HTTP 服务。串口 NET_STATE 中的 hotspot 来自驱动的 AP 事件。

经典 ESP32 使用 UART0，LC3 使用原生 USB 串口，串口终端选择 115200。NET_STATE 可查询配网、STA 和 MQTT 状态。WIFI_SCAN 可在配网窗口内发起扫描，串口只记录状态和数量。

通用恢复策略、MQTT 协议和严格 JSON 校验移植自 DeskBuddy 工作区，基线提交为 32038bb。相关代码使用 [Apache-2.0](licenses/DeskBuddy-Apache-2.0.txt)。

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

LCD 输出会轻提 RGB565 中间色阶以改善棱镜在白天的辨识度，黑色保留为纯黑。
## 构建并烧录

见 [经典 ESP32 4 MB 烧录说明](../FLASHING.md)。

## 手机热点配网

连接现有 PocketReef 热点，打开 [Wi-Fi 配网页](http://192.168.4.1/wifi)。首次启动可直接配网。已保存 Wi-Fi 时，长按鱼缸 BOOT 两秒可重新打开 3 分钟配网窗口。

选择或手输 2.4 GHz 网络。设备在后台试连，拿到 IP 后才保存凭据。失败时恢复之前的配置。热点首页和 /wifi 打开同一配网页，家庭 Wi-Fi 用于设备出站连接。AP+STA 共用同一无线电，切换路由器信道时手机可能需要重连热点。

## 资源商店与初始资源

使用开局资源包中的珊瑚晨汐（`388966570388357120 / coral-sunrise`）、叉叶绿海藻（`388970329772392449 / kenney-seaweed-green-b`）和一条碧玉灯斑虾虎（`388967363699015681 / lantern-goby-jade`）。首次启动或清除可写 NVS 后，固件先清理旧缓存，再将随固件携带的 RIP1 原始产物安装到 `/reef`。默认布局修订号为 1，摆件实例 `starter-seaweed` 位于 (120, 165)。已有设备首次升级到这组开局资源时，会清除旧下载缓存，并把仍引用旧素材的布局切到开局布局。在缸鱼正在引用的素材会保留。迁移完成后，普通重启恢复已保存布局及后续下载资源。

开局展示鱼以 56 像素宽的精灵巡游。受 Core 管理的鱼群在实体屏上从至少 28 像素的幼鱼宽度逐步长到至少 56 像素，尺寸更大的鱼种继续使用规则规定的大小。显示尺寸下限不影响成长和结算。MQTT 订阅就绪并通过 `getConfig` 后，固件通过 `reportFishFarmChanges` 单独上报 `seq: "1"` 的 `STARTER`，携带资源与整数 `count: 1`，省略 `farmEpoch`。

超时与重启复用已保存的原报文；明确拒绝后按退避等待绑定或服务恢复，再用新请求 ID。Core 返回 `REGISTERED` 后，固件保存回执、已成熟批次和已确认序号 1，再从布局移除开局展示鱼、递增 `layoutRevision`，并上报 `fishFarmState` 成鱼快照。后续结果从序号 2 起，捞出的鱼按该批次结算。收到 `ALREADY_REGISTERED` 或 `STARTER_NOT_ELIGIBLE` 时结束首报及展示鱼，本地已有鱼场状态照常使用。

`applySceneComposition` 接收完整布局。设备使用独立 `reqId` 通过 MQTT `req/resp` 批量查询本机缺失的资源地址，校验证书后使用 HTTPS 下载。包完整通过校验后进入 SPIFFS，实际尺寸验收和布局保存均成功后切换画面。命令以原 `reqId` 回执，并上报 `sceneLayout`。需要更新本机清单时随同上报 `localResources`。取址、下载、加载或保存失败时保留原布局。新包装不下时，设备先验证下载内容、类型和素材键，再按文件时间从旧到新回收必要的同类闲置资源包。开局包、当前布局和待应用布局引用的包会保留。一个包里的任一素材仍在使用时保留整包。没有足够空间可从闲置包腾出时返回 `INVENTORY_LIMIT`。

| 项目 | 4 MB 样机首版上限 |
| --- | --- |
| 本机库存 | 6 套造景、24 件摆件、12 条鱼，含开局资源。摆件和鱼苗按数量累计 |
| 当前布局 | 1 套造景、16 个摆件实例、6 条鱼，最多 6 种 |
| 素材尺寸 | 背景 120×120、摆件最多 32×32、鱼 16×16。LCD 按两倍显示 |
| 本机包 | 单包 24 KiB，已保存包和下载暂存合计 512 KiB |
| 运行资源 | 每份场景最多 32 KiB 解码索引像素，旧画面保留到新画面提交完成 |
| 网络 | 单任务串行，每批最多 4 个缺失产物，HTTPS 分块读写。取址和下载阶段按 120 秒总预算检查，MQTT 接收上限沿用 8 KiB |

上限是此版代码的约束。实机联调需记录最大布局下的最小空闲堆、HTTPS 握手峰值和 SPIFFS 断电恢复结果。构建使用按体积优化的默认配置以适配现有双应用槽。复用已有 `sdkconfig` 时，请确认 `CONFIG_COMPILER_OPTIMIZATION_SIZE=y`。

### 成长鱼群

成长鱼投放也使用上述按需回收规则。在缸鱼与正在投放的鱼所引用的包会保留。回收只影响设备本机的下载缓存，再次应用造景、摆件或投放鱼时会重新下载所需的包。

收到 `managed_aquarium_applyFishFarmOperation` 后，固件先保存接单意图，再发送 `ACCEPTED`。投放以 Core 的批次 ID 区分同种鱼，保存数量、素材及当批成长规则。只要缸里还有幼鱼，设备就上报 `canFeed: true`，每次喂养给各幼鱼批次增加规则指定的成长量。空缸或全部成熟时上报 `false`。`quantity` 由 Core 用于结算鱼食。成功写入存档后，实体屏撒下一把共 12 粒缓沉鱼食，最多三条参与本次喂养且靠近落点的鱼会追食。鱼啄到颗粒后稍作停顿，其余鱼继续巡游。重复命令和重启恢复只重放业务结果。捞鱼只处理成鱼，按批次报告实际数量。成鱼事实先于该批次的捞鱼结果入队。换绑收到新的 Core 数字代次后，旧鱼群、接单记录和待报序号一起隔离。

成长使用设备单调计时，无 Wi-Fi 时照常推进。幼鱼每 60 秒及关键事务保存成长检查点。重启先恢复已保存的成长量，随后只在 SNTP 确认时间时补算可信检查点到本次开机之前的间隔。屏幕按每批规则独立缩放，后台造景切换只改变背景和摆件。尚未接入成长代次的设备显示布局中的成鱼尺寸巡游鱼。

鱼群、接单意图和待报结果写入 SPIFFS 的候选槽，完整同步后通过 NVS 切换活动槽。固件保留最近 64 项操作结果和所有未确认结果；超出窗口且已获业务确认的结果可回收。Core 下行重投沿用创建时间，越过回收边界的旧命令返回 `STALE_OPERATION`。旧版 RFM1 存档的鱼群、在途补报及已有回执均可恢复。未确认队列最多 40 项，并为在缸幼鱼的成熟记录预留空间。

`ACCEPTED` 入 SDK 队列失败后，每 250 ms 可重试一次，五秒内仍未成功入队则持久完成 `ACCEPT_ACK_TIMEOUT` 失败结果，释放接单槽并补报原操作。设备发送 `reportFishFarmChanges` 时每批 1～32 项且最多 8 KiB。等待业务确认时按原请求退避重投，MQTT 重连时可重发。Core 明确暂时失败时按最长两分钟退避，以新请求 ID 重发同样的代次、序号和内容。永久拒绝时暂停本代次的补报和新接单，保留未确认结果以供核对。变化、业务确认及重连时通过 `fishFarmState` 上报全量快照，结算由 Core 完成。

造景缺少素材时单独发送与原命令 `reqId` 对应的 `sceneApplyProgress`，阶段依次为 `DOWNLOADING`、`INSTALLING`、`CONFIRMING`。单个包有可用的 Content-Length 时按已写字节计算百分比。多包或总长度未知时在全部下载成功前省略百分比。布局原子提交后通过 `sceneLayout.lastAppliedReqId` 确认生效。

展示鱼和养成鱼共用 C 端已登记的素材朝向、尾根和游动类型。索引尾帧仅为当前可见素材生成，最多六种素材各增加四张 16×16 索引帧，共 6,144 字节像素。串口每五秒记录平均及峰值合成时间、LCD/SPI 刷屏时间和开机以来最小空闲堆，可用于对比同一造景下的 0、1、6 条鱼。

主机故障注入验证可在仓库根目录运行 `python3 tests/farm_runtime_test.py --idf-path /path/to/esp-idf`。测试复用固件状态、场景和包解析代码，并在临时目录模拟 ESP-IDF I/O。

### 发布产物格式

固件上报 `profileCode=REEF_INDEXED_V1`、`loaderVersion=1`。每个包包含 1～8 个同类型素材，以 `assetKey` 选择，素材数量字段计入本机库存，场景应用仍受当前布局上限约束。包头由 ASCII `RIP1`、类别（造景 1、摆件 2、鱼 3）、素材数、调色板颜色数（2～128）和保留零字节组成。其后是小端 RGB565 色表。每个素材依次存键长、宽、高、可用数量（各 1 字节）、素材键，以及逐行存放的每像素 1 字节索引。精灵索引 0 表示透明。

在仓库根目录用 Pillow 生成可上传的产物。为避免超出固件尺寸，PNG 应先裁切或缩放到上表尺寸。

```sh
python3 scripts/pack_reef_resource.py fish /tmp/clownfish.rip \
  --asset clownfish 6 asset-research/fish/clownfish.png
```

## Cubee MQTT 接入

平台身份沿用 DeskBuddy 的只读 NVS 分区和命名空间，鱼缸的 factory_nvs 预留在 0x3EE000，大小 0x2000，命名空间为 factory_cfg。分区移植只缩短了原鱼缸未挂载的 SPIFFS，原有 NVS 和应用槽地址保持兼容。

| 字段 | 用途 |
| --- | --- |
| mqtt_host、mqtt_port | MQTT TLS 入口，端口字段为 U32，默认 8883 |
| mqtt_device_id、mqtt_secret | 一机一码，设备 ID 同时作为 ClientId 和 Username |
| product_key | 鱼缸产品身份，用于校验 getConfig 回包 |
| ntp_host | 可选的授时地址。省略时使用路由器 DHCP 下发的 NTP |

身份完整、STA 获取 IP 且设备时钟有效后才建立 TLS 连接。cmd 和 resp 均获 SUBACK 后发送 getConfig。已实现分片组包、reqId 重投时的回执重放，以及 reboot 和 enterConfigMode 的接单与结果回执。鱼缸产品标识为 `CYBRAQUARIUM`，硬件型号为 `CB-AQM-001`。

MQTT 订阅就绪后，向 `cubee/{deviceId}/telemetry` 独立上报 `versionInfo`，使用 QoS 1。样机普通遥测也使用 QoS 1，进入平台可靠收件流程。报文中的 `rssi`（dBm）、`wifiConnected` 和 `configPortalActive` 使用顶层物模型字段，平台据此更新设备影子。RSSI 以当前路由器信号为准，读取失败时省略。首包在连上后 0～60 秒内错峰发送，后续采用 `getConfig` 给出的基准周期及 80%～120% 的随机间隔。配网窗口开关变化时单独补报。

UART0 监听使用 115200。NET_STATE 可查询配网、STA 和 MQTT 状态。WIFI_SCAN 可在配网窗口内发起扫描，串口只记录状态和数量。

通用恢复策略、MQTT 协议和严格 JSON 校验移植自 DeskBuddy 工作区，基线提交为 32038bb。相关代码使用 [Apache-2.0](licenses/DeskBuddy-Apache-2.0.txt)。

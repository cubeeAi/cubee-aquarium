# Cubee 平台接入

[先看本地体验](getting-started.md) · [资源下载](resources.md) · [OTA](ota.md)

本页适用于 `--mode cubee` 构建。默认的[本地版](local.md)不会连接平台，使用独立的成长记录。

## 无造景

`applySceneComposition` 指令和 `sceneLayout` 回报共用 `composition.scene`。选择无造景时传 `{"builtinKey":"water-only"}`，省略场景产物 ID。摆件仍按原资源引用和坐标校验。固件保留水光、气泡和鱼群，隐藏静态底图及其前景。上线时先确认设备已支持此键，旧固件无法正确显示。官网的 USB 布置仅对官网本地固件开放。

## 设备身份与联网

配网热点负责连接路由器。绑定、首任机主资格、投放和结算还依赖 Cubee 服务。仓库包含设备端实现，不提供生产设备身份、客户端账号或云端服务。自行组装时，请通过所使用的平台获取设备专属参数。不要复制其他设备的身份分区。

平台身份沿用 DeskBuddy 的只读 NVS 分区和命名空间，鱼缸的 factory_nvs 预留在 0x3EE000，大小 0x2000，命名空间为 factory_cfg。分区移植只缩短了原鱼缸未挂载的 SPIFFS，原有 NVS 和应用槽地址保持兼容。

| 字段 | 用途 |
| --- | --- |
| mqtt_host、mqtt_port | MQTT TLS 入口，端口字段为 U32，默认 8883 |
| mqtt_device_id、mqtt_secret | 一机一码，设备 ID 同时作为 ClientId 和 Username |
| product_key | 鱼缸产品身份，用于校验 getConfig 回包 |
| ntp_host | 指定后仅使用该授时地址。省略时优先使用 DHCP 下发的 NTP，未下发时使用 `ntp.aliyun.com` |

设备拿到 IP 后才启动校时。串口 `reef_mqtt` 日志中的 `SNTP source` 分别用 `factory`、`dhcp`、`fallback` 表示出厂配置、路由器下发或备用时间源。`clock_valid=0` 表示当前还在等有效时间。看到 `MQTT client started=1` 后，用 `NET_STATE` 核对 `sta=true` 和 `mqtt=true`，再检查 `getConfig accepted` 确认平台已回复。

身份完整、STA 获取 IP 且设备时钟有效后才建立 TLS 连接。cmd 和 resp 均获 SUBACK 后发送 getConfig。已实现分片组包、reqId 重投时的回执重放，以及 reboot 和 enterConfigMode 的接单与结果回执。鱼缸产品标识为 `CYBRAQUARIUM`，硬件型号为 `CB-AQM-001`。

MQTT 订阅就绪后，向 `cubee/{deviceId}/telemetry` 独立上报 `versionInfo`，使用 QoS 1。样机普通遥测也使用 QoS 1，进入平台可靠收件流程。报文中的 `rssi`（dBm）、`wifiConnected` 和 `configPortalActive` 使用顶层物模型字段，平台据此更新设备影子。RSSI 以当前路由器信号为准，读取失败时省略。首包在连上后 0～60 秒内错峰发送，后续采用 `getConfig` 给出的基准周期及 80%～120% 的随机间隔。已保存 Wi-Fi 的设备以 STA 模式启动。配网窗口内设备会暂时离线，恢复 MQTT 后按实际状态上报。串口 NET_STATE 中的 hotspot 来自驱动的 AP 事件。

经典 ESP32 使用 UART0，LC3 使用原生 USB 串口，串口终端选择 115200。NET_STATE 可查询配网、STA 和 MQTT 状态。WIFI_SCAN 通过热点本机地址调用公共扫描接口，串口只记录请求状态与 HTTP 状态码。LC3 串口 `REEF_SETUP_HINT` 的 2、1 表示还需敲击的次数，4 表示准备配网，5 表示配网页就绪，6 表示试连中，7 表示配网成功，8 表示请重试，0 表示恢复鱼缸。

通用恢复策略、MQTT 协议和严格 JSON 校验移植自 DeskBuddy 工作区，基线提交为 32038bb。相关代码使用 [Apache-2.0](../esp-idf/licenses/DeskBuddy-Apache-2.0.txt)。

## 成长鱼群

首次连接后等待命令及响应订阅、`getConfig` 身份核对和首次布局入队。当前配置回包不包含绑定标记，由 Core 判断机主资格。设备将单条小丑鱼 `STARTER` 请求保存后以 QoS 1 发送，序号为 `"1"`，省略 `farmEpoch`。断网、超时及重启沿用原始请求。若 Core 明确拒绝且允许再次尝试，保留展示鱼，退避后使用新请求。

收到有效的 `REGISTERED` 回执后，依次保存回执、成熟批次和布局。六条展示鱼全部退场，保留六种素材、摆件坐标和布局代次，布局有变动才递增修订号。后续养成结果从 `"2"` 开始。重复登记、无资格或已有鱼场时不自行创建批次。明确收到 `ALREADY_REGISTERED` 或 `STARTER_NOT_ELIGIBLE` 时也会清空展示鱼。断电后先恢复未完成的提交，捞空后重启仍为空缸。

成长鱼投放也使用[按需回收规则](resources.md#安装和回收)。在缸鱼与正在投放的鱼所引用的包会保留。回收只影响设备本机的下载缓存，再次应用造景、摆件或投放鱼时会重新下载所需的包。

收到 `managed_aquarium_applyFishFarmOperation` 后，固件先保存接单意图，再发送 `ACCEPTED`。投放以 Core 的批次 ID 区分同种鱼，保存数量、素材及当批成长规则。只要缸里还有幼鱼，设备就上报 `canFeed: true`，每次喂养给各幼鱼批次增加规则指定的成长量。空缸或全部成熟时上报 `false`。`quantity` 由 Core 用于结算鱼食。成功写入存档后，实体屏撒下一把共 12 粒缓沉鱼食，最多三条参与本次喂养且靠近落点的鱼会追食。鱼啄到颗粒后稍作停顿，其余鱼继续巡游。重复命令和重启恢复只重放业务结果。捞鱼只处理成鱼，按批次报告实际数量。成鱼事实先于该批次的捞鱼结果入队。换绑收到新的 Core 数字代次后，旧鱼群、接单记录和待报序号一起隔离。

成长使用设备单调计时，无 Wi-Fi 时照常推进。幼鱼每 60 秒及关键事务保存成长检查点。重启先恢复已保存的成长量，随后只在 SNTP 确认时间时补算可信检查点到本次开机之前的间隔。批次体长从原鱼苗宽度（最低 14）随成长进度线性增长至原成鱼基准宽度（最低 26）的 1.5 倍。例如原规则 14→38 的鱼苗长到一半时为 35.5，成熟时为 57。景深在体长基础上另行计算。存档规则与成熟所需时长不变，换景只改变背景和摆件。尚未接入成长代次的设备显示布局中的成鱼尺寸巡游鱼。

鱼群、接单意图和待报结果写入 SPIFFS 的候选槽，完整同步后通过 NVS 切换活动槽。固件保留最近 64 项操作结果和所有未确认结果；超出窗口且已获业务确认的结果可回收。Core 下行重投沿用创建时间，越过回收边界的旧命令返回 `STALE_OPERATION`。旧版 RFM1 存档的鱼群、在途补报及已有回执均可恢复。未确认队列最多 40 项，并为在缸幼鱼的成熟记录预留空间。

`ACCEPTED` 入 SDK 队列失败后，每 250 ms 可重试一次，五秒内仍未成功入队则持久完成 `ACCEPT_ACK_TIMEOUT` 失败结果，释放接单槽并补报原操作。设备发送 `reportFishFarmChanges` 时每批 1～32 项且最多 8 KiB。等待业务确认时按原请求退避重投，MQTT 重连时可重发。Core 明确暂时失败时按最长两分钟退避，以新请求 ID 重发同样的代次、序号和内容。永久拒绝时暂停本代次的补报和新接单，保留未确认结果以供核对。变化、业务确认及重连时通过 `fishFarmState` 上报全量快照，结算由 Core 完成。

造景缺少素材时单独发送与原命令 `reqId` 对应的 `sceneApplyProgress`，阶段依次为 `DOWNLOADING`、`INSTALLING`、`CONFIRMING`。单个包有可用的 Content-Length 时按已写字节计算百分比。多包或总长度未知时在全部下载成功前省略百分比。布局原子提交后通过 `sceneLayout.lastAppliedReqId` 确认生效。

## 本地验证范围

[首绑测试](../tests/starter_test.py)模拟授权、落盘失败、重启和已领取的回复。[鱼场运行测试](../tests/farm_runtime_test.py)覆盖批次、成长、重复操作、造景和缓存。它们用临时目录替代设备存储，不发送平台请求。

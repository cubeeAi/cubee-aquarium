# 本地版搭配与养成

[从零开始](getting-started.md) · [烧录](../FLASHING.md) · [素材图册](../assets/reef-v2/README.md) · [联网版](cubee.md)

默认构建直接从屏幕下方的主控运行。装好 ESP-IDF 和对应工具链、拿到所需素材后，构建和运行都不需要 Cubee 账号、设备身份或网络。首次烧录要同时写入应用和 SPIFFS。上电后直接看鱼，五连敲和长按 BOOT 都不会打开热点。

## 官网烧录和布置

在电脑 Chrome 或 Edge 中打开官网「设备」，选「赛博鱼缸 · 本地版」。空白板首次使用时点「详情与烧录」，核对 4 MB 板型和接线，勾选确认后选择串口。设备启动后点击「布置鱼缸」，弹窗内可以随时返回详情。

已刷官网本地版的设备可直接点卡片上的「布置鱼缸」。先读取设备，再从官网选择素材。满六条鱼时先点击一条已选鱼的名称移除它。造景列表下滑加载更多，选「无造景」保留水光和气泡，也可以只放珊瑚。最多摆放 16 件造物，直接拖动调位置。点击「同步到鱼缸」，等回读确认再拔线。浏览器需要联网取素材，鱼缸平时只需供电。未安装六轴传感器时可用弹窗里的「喂食」。

官网版通过原生 USB 使用 `AQ1 INFO` 读取板型、可用空间和布局。`BEGIN` 回收非活动槽，新增包依次走 `PUT`、`DATA`、`END`。固件校验偏移、内容、资源键和摆放范围，`APPLY` 成功后才切换布局，最后用 `INFO` 复核。中断后重新读取再同步。旧版和联网版不支持此协议。

## 先试一组巨藻林

[默认搭配](../esp-idf/local.json)使用深蓝礁区、六条鱼、珊瑚洞和扇贝壳。[巨藻林示例](../esp-idf/local-kelp.json)换成一条蝠鲼、两条小丑鱼、海胆和海星。下面的命令在仓库根目录执行，需要完整检出或提前执行 `git sparse-checkout add assets/reef-v2/packages`。

```sh
python3 scripts/build.py --target esp32s3-lc3 --layout esp-idf/local-kelp.json
```

经典板把目标改成 `esp32-4mb`。选好搭配后，按[烧录指南](../FLASHING.md#新板初始化)写入同一次构建的应用和资源。去掉 `--layout` 重新构建即可选回默认搭配。

## 自己选鱼、造景和摆件

复制一个 JSON 到自己的文件，按下表修改，再把路径传给 `--layout`。文件以 UTF-8 保存。使用图册链接或 [catalog.json](../assets/reef-v2/catalog.json) 中的 `key`，例如 `reef-v2-clownfish`。搭配在构建时确定。

| 字段 | 填什么 |
| --- | --- |
| `scene` | [造景](../assets/reef-v2/scenes.md)的素材键，选一个 |
| `fish` | 1～6 个[鱼类](../assets/reef-v2/fish.md)素材键，可重复。同种鱼各自巡游，共用一个成长进度 |
| `objects` | 0～16 个[摆件](../assets/reef-v2/objects.md)，可省略。每项包含 `key`、`x`、`y`，以 240 × 240 画布左上角为原点，坐标指向摆件左上角 |
| `growSeconds` | 幼鱼成熟所需通电秒数，默认 3600，范围 1～2592000 |
| `boostSeconds` | 每次成功喂食给每种幼鱼增加的成长秒数，默认 60，范围 0～2592000。填 0 时保留动画 |

[打包脚本](../scripts/local_assets.py)校验类型、数量和摆件缩放后的边界。同种素材只保存一份。默认搭配复用九个出厂文件，自选搭配按需从图册加载素材。文件名、坐标和成长规则编进应用，资源写入 SPIFFS。输出在对应构建目录的 `reef-local/` 和 `spiffs.bin`，请修改输入 JSON，保留生成文件供构建工具管理。

4 MB 的板子给 SPIFFS 分配了 1,433,600 字节，其中还要放文件系统索引。素材的大部分空间用于动画帧。若生成镜像时报空间不足，优先减少不同种类的鱼、摆件，或更换造景。重复使用同一种鱼不会增加包数。改搭配后请同时更新应用和素材，避免索引与实际文件不匹配。

## 喂食与检查进度

1. 用 LC3 时，扶稳底座，轻敲两下，停半秒。两种板型都可以向 [115200 串口](../FLASHING.md#串口检查)发送 `FEED` 并换行。鱼缸会撒下 12 粒鱼食。还有剩余鱼食时再次请求会跳过，成长量也不会重复增加。
2. 发送 `STATE`。`REEF_LOCAL_FISH` 逐种打印数量和 `growth_permille`，0 表示刚入缸，1000 表示成鱼。基础体长从 23 平滑增长至 54，画面还会随景深缩放。成鱼仍可追食。
3. 发送 `REBOOT` 测试保存恢复。保存失败时设备取消这次重启并打印原因。断电期间没有可靠时钟，成长暂停。

## 存档和切换版本

进度写入 NVS 的 `reef_local/growth_v1`，只记录当前搭配的鱼种和已累计的成长时间。幼鱼每 60 秒保存一次，全部成熟并保存后停止周期写入。突然断电时，尚未写入的这段时间和喂食奖励可能丢失。看到 `writable=0` 或 `save_failed` 时请检查 NVS，固件不会为恢复进度而擦除分区。

重启时按完整鱼种键匹配最近保存的记录。换景、换摆件、调换鱼的顺序都不会调换进度。新鱼从幼鱼开始。已移出搭配的鱼不再保留在下一次保存的记录里。修改成熟时长会按已累计秒数重新计算进度。

**已有 Cubee 鱼场的设备请勿用 `spiffs-flash` 试装本地版。** 两版存档独立，应用也不互相同步成长，但共享 SPIFFS 物理分区。重写该分区会覆盖联网鱼场文件和已下载素材。优先使用空白板。详见[已有设备更新](../FLASHING.md#已有设备更新)。

## 开发入口

- [构建选项](../scripts/build.py)与 [CMake 源文件清单](../esp-idf/main/CMakeLists.txt)决定编入哪个版本。默认本地版不解析 Cubee 托管组件。
- [Tank](../esp-idf/main/reef_local.cpp)装载包、按鱼种恢复年龄并定期保存。[渲染任务](../esp-idf/main/reef_view.cpp)合并双击与串口喂食，使用[体长插值](../esp-idf/main/reef_farm_state.cpp)和[海洋模拟](../esp-idf/main/reef_ocean.cpp)驱动画面。
- [主机回归](../tests/local_test.py)使用真实资源包，模拟 SPIFFS 和 NVS。激活 ESP-IDF 后运行 `python3 tests/local_test.py`。

## 烟花造景

使用包含 `assets/reef-v2/packages` 的完整检出，在项目根目录执行
`python3 scripts/build.py --target esp32s3-lc3 --layout esp-idf/local-fireworks.json`。
[示例搭配](../esp-idf/local-fireworks.json)沿用默认鱼群和摆件，造景可换成[图册](../assets/reef-v2/scenes.md)中的任一烟花。
官网本地版在传输新造景前用 `AQ1 LOADER` 检查加载器，要求回复 `AQ1 OK 2` 或更高版本。
只选旧素材时握手不变。官网固件和图册使用同一版 `scripts/export_web.py` 导出。

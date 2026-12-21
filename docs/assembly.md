# LC3 打印、装配与验收

[硬件清单与接线](hardware.md) · [新板初始化](../FLASHING.md#新板初始化) · [官网制作教程与装配视频](https://www.cubee.chat/site/docs/aquarium/hardware/) · [故障排查](faq.md)

## 打印清单

**主机打印三件，配桌面托盘共四件。** 屏幕托架装在机壳内。15° 桌面托盘托住装好的整机，主机也可以单独平放。

| 零件 | STL 文件 | 数量 | 外形尺寸（毫米） |
| --- | --- | --- | --- |
| 底壳 | [LC3-base.stl](../hardware/lc3/LC3-base.stl) | 1 | 60 × 52 × 31.68 |
| 屏幕托架 | [LC3-lcd_cradle.stl](../hardware/lc3/LC3-lcd_cradle.stl) | 1 | 50.7 × 45.5 × 6.18 |
| 上盖 | [LC3-lid.stl](../hardware/lc3/LC3-lid.stl) | 1 | 56.8 × 48.8 × 3 |
| 15° 桌面托盘 | [LC3-Desk-15.stl](../hardware/lc3/LC3-Desk-15.stl) | 选配 1 | 170 × 110 × 72 |

- **通用切片软件**可直接导入[仓库里的 STL](../hardware/lc3)，按毫米、100% 比例切片。主机三件分别作为独立对象排盘，托盘单独一盘，大平底朝下。
- **Bambu Studio** 可直接打开[白色外壳 3MF](https://github.com/cubeeAi/cubee-aquarium-hardware/releases/download/lc3-v1.0/LC3-WhitePLA.3mf)，主机三件已排好。托盘的 3MF 在[托盘包](https://github.com/cubeeAi/cubee-aquarium-hardware/releases/download/lc3-v1.0/LC3-Desk-15.zip)中。每件在 STL 和 3MF 中选一种打印即可。
- **需要改模**可下载[外壳包](https://github.com/cubeeAi/cubee-aquarium-hardware/releases/download/lc3-v1.0/LC3-Case.zip)中的 OpenSCAD 源文件，托盘包另含 STEP 和 Fusion 工程。

官网参考配置为 A1 mini、0.4 mm 喷嘴、0.20 mm 层高、PLA、纹理 PEI 板、关闭支撑。打印前按自己的机器和耗材重新切片，确认托盘能完整放进打印区域。

## 主机装配

![LC3 三件俯视图。底壳 USB-C 开口、托架贯通缺口和上盖螺孔较近的长边都朝后](images/lc3-orientation.png)

装配时以 USB-C 开口为后方。先核对[载板与紧固件](hardware.md#lc3-插接载板)，每次插拔线束或调整零件前都先断电。

1. **底壳与载板。** 载板放在底壳的四个柱台上，用 4 颗 M3 × 8 螺钉从底部穿过底壳和载板，分别拧入 16 mm 铜柱。对齐两排排母插好 SuperMini，USB-C 对准后方开口。
2. **屏幕托架。** 先用一颗 M2 螺钉试穿屏板四角，卡住时停下核对孔径。托架四个套筒朝上，贯通缺口朝后。屏幕正面朝上，八个焊孔朝前，线从前端浅槽向下走。用 4 颗 M2 × 8 螺钉和托架下方的 M2 螺母固定，对角轻拧，避开玻璃和排线。
3. **接线与点屏。** 对照 [J3 针序](hardware.md#屏幕接线)接好八芯线，沿左侧收线。把托架放在铜柱上，确认线束没有受压。先不合盖，接 USB [烧录并验证显示](../FLASHING.md)。配网文字按棱镜正面视角显示，直接看裸屏可能看到镜像。
4. **上盖与棱镜。** 断电后将上盖方形浅槽朝上，螺孔靠近的长边朝后。用 4 颗 M3 × 12 螺钉从上方穿过托架套筒，拧入铜柱。确认 USB-C 插头能插到底。将 25.4 mm 分光棱镜放入上盖凹槽，由上盖承重，避免压到屏幕。通电后从正面检查画面，必要时调整棱镜方向。

## 15° 桌面托盘

<img src="images/lc3-desk-15.png" width="440" alt="托盘摆放示意，左侧斜托放鱼缸，右后方放手机，右前方放耳机盒">

棱镜没有锁扣，移动主机前先取下。让托盘前沿的三道水纹朝自己，主机 USB-C 朝后，放入左侧斜托。底壳靠住低端的两块短挡边，线缆从后方引出并留出余量。主机放稳后再放回棱镜，无需额外螺钉。

## 验收

- 屏幕四边完整，底部可见沙地，没有明显偏移或裁切。
- 本地版直接显示鱼群，串口发送 `FEED` 后能看见鱼食下沉。
- 联网版通过棱镜正面能读清配网文字。首次配网成功后回到鱼缸画面。
- LC3 的 `IMU_STATE` 显示 `ready=1`，连续查询时 `samples` 增加。
- 联网版启用鱼场前保持展示模式。已开通设备重启后恢复自己的批次与布局。

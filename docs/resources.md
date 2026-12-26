# 写实版素材与固件格式

[全套素材](../assets/reef-v2/README.md) · [许可与署名](../assets/reef-v2/LICENSE.md) · [开缸与养成](cubee.md)

## 出厂素材

完整图册有 291 项。默认搭配复用 [factory 目录](../esp-idf/factory) 的九个包。要在本地版改鱼种、造景和坐标，请看[本地搭配](local.md)。打包器只写入选中的素材。

下面的上报、下载和缓存流程仅适用于 Cubee 联网版。联网版默认布局见 [factory-attributes.json](../esp-idf/factory-attributes.json)。深蓝礁区中有六种各一条的展示鱼、可躲藏珊瑚洞 (112, 181) 和扇贝壳 (92, 206)。出厂 SPIFFS 包含无损压缩的 `389864960701759489.rzp` 及八份原始 ZIP。设备按原安装产物 ID 和素材键校验，首次成功显示并校时后上报 `resourceCapabilities`、`localResources` 和 `sceneLayout`。首次布局使用持久化的 UUID 和修订号 1。展示鱼可以巡游和受惊，不能双击撒粮，鱼场快照为空。

| 名称 | 产物 ID | 素材键 |
| --- | --- | --- |
| 深蓝礁区 | `389864960701759489` | [`reef-v2-deep-reef`](../assets/reef-v2/packages/reef-v2-deep-reef.zip) |
| 可躲藏珊瑚洞 | `389868554788274177` | [`reef-v2-coral-hideout`](../assets/reef-v2/packages/reef-v2-coral-hideout.zip) |
| 扇贝壳 | `389867866700120065` | [`reef-v2-scallop-shell`](../assets/reef-v2/packages/reef-v2-scallop-shell.zip) |
| 小丑鱼 | `389854622027612160` | [`reef-v2-clownfish`](../assets/reef-v2/packages/reef-v2-clownfish.zip) |
| 蓝吊 | `389854699018256384` | [`reef-v2-blue-tang-fish`](../assets/reef-v2/packages/reef-v2-blue-tang-fish.zip) |
| 黄海马 | `389854691695001601` | [`reef-v2-yellow-seahorse`](../assets/reef-v2/packages/reef-v2-yellow-seahorse.zip) |
| 黄吊 | `389854693649547264` | [`reef-v2-yellow-tang`](../assets/reef-v2/packages/reef-v2-yellow-tang.zip) |
| 皇家拟雀鲷 | `389854836142637057` | [`reef-v2-nachat-royalgramma`](../assets/reef-v2/packages/reef-v2-nachat-royalgramma.zip) |
| 斑点鹰鳐 | `389861512543469569` | [`reef-v2-spotted-eagle-ray`](../assets/reef-v2/packages/reef-v2-spotted-eagle-ray.zip) |

## 安装和回收

`applySceneComposition` 和鱼苗投放按 `artifactId` 查询所缺资源。`getResourceDownloadUrls` 使用独立 MQTT 请求，取得签名 HTTPS 地址后分块写入暂存文件。固件验证 ZIP 目录、CRC、RAQ1 结构、类型、素材键及数据长度，然后提交安装文件。布局在保存成功后切换。申请地址或下载失败时保留当前布局。串口命令 `ASSET_PROBE <artifactId> <assetKey>` 探测鱼素材，`SCENE_PROBE <artifactId> <assetKey>` 探测造景。两者都执行下载、暂存和校验，完成后清理暂存，不改变库存和布局。

本机库存上限为 6 套造景、24 件摆件和 12 条鱼。实际可装数量还受资源分区剩余空间约束。下载按 512 字节逻辑块无损压缩连续零字节，原样保存压缩无收益的块。SPIFFS 上新下载的素材以 `<artifactId>.rzp` 保存为本机 RZP1 格式，原始 `.zip` 仍可直接读取。旧固件无法识别 RZP1。安装和启动均按还原后的 ZIP 校验 CRC，显示按原始偏移读取对应块。暂存前先回收整块已删页，碎片较多时由 SPIFFS 优先整理已删页最多的块。空间预算使用分区实际可用量，预留两份成长存档和索引页，空间不足时保留当前布局。当前布局支持 1 套造景、最多 16 个摆件和 6 条鱼。

串口维护命令 `COMPACT_FISH` 逐个压缩空闲鱼包，跳过当前布局、在养及待投放的鱼。仅在副本更小且还原后与原包逐字节一致时移除原包。断电时若两份同时存在，启动优先读取原包，重发命令会重新校验副本。完成后以 `fish cache finished` 日志为准。转换后请使用支持 RZP1 的固件，避免回退后素材无法读取。

若连首份副本也没有空间，可在仓库根目录执行 `python3 tests/archive_test.py --export-factory-fish /tmp/reef-fish`，目标目录必须尚未创建。为维护构建指定 `-DREEF_RECOVERY_PACKAGE=/tmp/reef-fish/<artifactId>.rzp`，选择设备已有且空闲的一种出厂鱼。普通构建不启用此选项。维护镜像只在收到 `COMPACT_FISH` 并确认应用内副本解码后与设备原包逐字节相同时，才创建恢复标记、释放原包并回写副本。意外断电后使用同一维护镜像重启，待完成恢复并核对库存后再更换固件。

## 资源包格式

加载规格为 `REEF_RGB565_V1`，`loaderVersion` 为 2，兼容加载器 1 的写实包。每个 ZIP 只有一个未压缩的 `reef.bin` 条目，包内以 `RAQ1` 开头。资源 ID 在设备上按十进制字符串保存，素材键取自包内。每个新包按下载原长限制在 2 MiB 以内，分区按实际写入量限制。串口下载日志中的 `bytes` 为收到的原包字节数，`stored` 为本机暂存字节数，`budget` 为本次暂存空间上限。设备通过原 MQTT 契约上报，使用 QoS 1 和当前时间戳。

多字节整数使用小端序。`reef.bin` 以 `RAQ1`、1 字节类别、1 字节键长、2 个保留零字节和键的原始字节开头。素材键以 `reef-v2-` 开头。A4 的高半字节对应较早的像素。

| 类别 | 数据 |
| --- | --- |
| 1 造景 | 场景参数、落点与遮挡多边形、240 × 240 RGB565LE 底图、12 帧 120 × 120 水光 A4，可带 12 帧植被 |
| 2 摆件 | 宽高和落点类型，RGB565LE 加 A4，宽为偶数且宽高均不超过 96 |
| 3 鱼 | 周期与运动类型，12 帧 64 × 64 RGB565LE 加 A4，每帧 10,240 字节 |

详细布局见 [RAQ1 解析器](../esp-idf/main/reef_raq.cpp) 和 [RZP1 分块读取](../esp-idf/main/reef_archive.cpp)。`scripts/pack_reef_resource.py` 输出旧版 `REEF_INDEXED_V1`，不能用于这批写实素材。

## 验证资源

在仓库根目录运行。最后一个参数可换成自制包所在的目录。

```sh
python3 tests/catalog_test.py
python3 tests/archive_test.py assets/reef-v2/packages
```

设备端通过 `artifactId` 和 `assetKey` 配对加载。本地素材名不会自动成为平台产物 ID。更换出厂内容需要同步出厂包、属性和相关测试，并确认布局、开缸鱼种和 SPIFFS 容量。

### 粒子烟花造景

从固件 0.1.6 起，加载器 2 支持七个烟花造景。设备下载的还是普通 `SCENE` / `PACKAGE`，
用 `artifactId` 和 `assetKey` 换景。版本适配必须设置 `minLoaderVersion=2`。
旧版解析器不支持短参数段。升级设备后先核对 `resourceCapabilities.loaderVersion` 再应用。
已使用烟花时，降级到旧固件前先切回普通造景并确认布局。

RAQ1 头的保留位仍为零。烟花造景保留水光、游道、摆件落点和遮挡多边形；植被区域和周期为零。
多边形后跟 `FWK1` 和参数，不含底图、水光贴图或逐帧动画。固定头为版本 1、段数 1～6（各 1 字节）
和发射间隔 800～5000 毫秒（2 字节）。每段 12 字节，依次为花型 1～6、星数 12～100、
半径 24～96、尾迹采样 0～6、重力系数 0～32、阻力乘十 10～50（各 1 字节），
寿命 600～3000 毫秒、外色和内色 RGB565（各 2 字节，颜色非零）。每段连续燃放三发，末段后循环。
水光亮度和节奏沿用环境参数，十二帧水纹在显示时生成。气泡、漂浮颗粒、鱼、摆件和喂食仍按原逻辑绘制。

编辑 [烟花编排](../assets/reef-v2/scenes/fireworks.json) 后运行 `python3 scripts/pack_fireworks.py`。
生成器继承月下礁台的环境参数，在主机上调用固件解析器和粒子引擎生成封面。
混合秀把六段编排打入自身包内，无需另外下载六款。已发布的版本应创建新产物，不覆盖现有包。

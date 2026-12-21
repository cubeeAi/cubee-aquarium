# Cubee 写实鱼缸素材库

[鱼类 200](fish.md) · [摆件 60](objects.md) · [造景 24](scenes.md) · [许可与署名](LICENSE.md) · [固件格式](../../docs/resources.md)

| [深蓝礁区](packages/reef-v2-deep-reef.zip) | [巨藻林](packages/reef-v2-kelp-cathedral.zip) | [蓝洞入口](packages/reef-v2-blue-hole.zip) |
| --- | --- | --- |
| ![深蓝礁区底图](covers/reef-v2-deep-reef.png) | ![巨藻林底图](covers/reef-v2-kelp-cathedral.png) | ![蓝洞入口底图](covers/reef-v2-blue-hole.png) |

这些是可单独使用的背景预览。打开分类图册可按中文名和 `reef-v2-` 素材键查找，点击 ZIP 下载单项安装包。想自己做动画，可以从[小丑鱼十二帧图](fish/clownfish-swim-12x64.png)和[原始模型](models/clownfish.glb)开始。

## 目录

| 路径 | 内容 |
| --- | --- |
| [catalog.json](catalog.json) | 每项的类型、名称、键、来源、许可、预览、包名和源文件。路径相对本目录 |
| [covers](covers) · [packages](packages) | 284 张封面和 284 份 `REEF_RGB565_V1` 安装包。固件另有 [9 项出厂子集](../../docs/resources.md#出厂素材) |
| [models](models) · [png](png) · [previews](previews) | 259 份 GLB 和原作者提供的部分角度图及预览 |
| [fish](fish) | 每种鱼的 64 × 64 单帧和 12 帧横向图集。朝向、周期等见各条目的 `files.swim` |
| [props](props) · [珊瑚洞](scenes/coral-cave-layout.json) | 摆件透明图和洞口前后层 |
| [scenes](scenes) | 240 × 240 底图、[原图](scenes/source)、[水光与植被](scenes/motion)、[摆件落点](scenes/摆件摆放.json) |
| [firmware](firmware) | RGB565LE 和 A4 帧、图层数据、[造景与摆件合成索引](firmware/compositing/index.json)。这些中间文件供二次开发，设备安装使用 `packages/` 下的 ZIP |

## 示例搭配

[合成索引](firmware/compositing/index.json)按未加 `reef-v2-` 前缀的场景名组织。`recommendation` 给出建议鱼种和摆件，`waterTone` 是水体颜色。索引中的背景路径和 `patchFile` 均相对于索引所在目录。需要调整遮挡时，先看[珊瑚洞的图层顺序](scenes/coral-cave-layout.json)。

在仓库根目录执行 `python3 tests/catalog_test.py` 检查清单，执行 `python3 tests/archive_test.py assets/reef-v2/packages` 验证所有 ZIP。设备的 SPIFFS 只需保存出厂包和当前使用的资源。

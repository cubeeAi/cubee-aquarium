# 构建、烧录与串口

[硬件接线](docs/hardware.md) · [初次使用](docs/getting-started.md) · [故障排查](docs/faq.md)

| 设备情况 | 操作 |
| --- | --- |
| 空白板 | [完整程序和配套 SPIFFS](#新板初始化) |
| 已有鱼场，使用当前分区，确认从 app0 启动 | [只更新应用](#已有设备更新) |
| 旧分区表、首次引入回滚、旧像素版或运行槽不明 | 先核实[分区和迁移条件](#首次启用公共-ota) |

## 官网本地版首刷包

仅用于空白 ESP32-C3 Mini（4 MB Flash）或与联网版相同的 ESP32-S3 SuperMini（4 MB Flash、2 MB 四线 PSRAM）。屏幕沿用 LC3 接线，主控使用原生 USB Serial/JTAG。官网包使用单应用槽，SPIFFS 从 `0x150000` 开始，长度 `0x29e000`。它会覆盖联网版第二个 OTA 槽和旧素材区，不能给已有设备做 OTA 升级。联网版仍按原 S3 交付流程获取。

完整检出仓库并激活 ESP-IDF 后执行以下命令。最后一个参数换成官网工程的实际输出目录。

```sh
python3 scripts/build.py --web --target esp32c3-mini
python3 scripts/build.py --web --target esp32s3-lc3
python3 scripts/export_web.py /path/to/cubee-website/public/aquarium-local
```

导出器仅接收两个独立的官网构建目录，输出 C3.zip、S3.zip、catalog.json、缩略图、压缩素材和署名文件。官网构建时需一起打包。用户操作见[本地版搭配](docs/local.md)。

## 仅下载固件

两版默认搭配均可略过全量素材库。自选搭配还需执行 `git sparse-checkout add assets/reef-v2/packages`。若打算运行完整测试或修改素材，请使用普通克隆，或在下面的检出目录运行 `git sparse-checkout disable`。

```sh
git clone --filter=blob:none --sparse https://github.com/cubeeAi/cubee-aquarium.git
cd cubee-aquarium
git sparse-checkout set esp-idf scripts
```

## 准备环境

使用 [ESP-IDF 5.5.3](https://github.com/espressif/esp-idf/tree/v5.5.3)。下面的示例使用 Linux 或 WSL 的 Bash，假设 ESP-IDF 已按该版本安装。需要用到两款板型时，在 ESP-IDF 目录中为两个目标安装工具链。

```sh
./install.sh esp32,esp32s3
. ./export.sh
idf.py --version
command -v xtensa-esp32-elf-gcc
command -v xtensa-esp32s3-elf-gcc
```

若已装好工具链，只需在新终端激活对应环境。串口必须能从执行烧录的系统访问。Windows 原生终端使用实际 COM 端口，WSL 中使用映射进该环境的设备路径。

本地版在工程内关闭组件管理器，默认只使用本仓库和 ESP-IDF。Cubee 联网版需启用组件管理器，首次构建联网读取 [Cubee 设备 SDK](https://github.com/cubeeAi/cubee-device-esp-idf/tree/v0.4.0/components)。[组件清单](esp-idf/main/idf_component.yml)固定了 `v0.4.0` 的提交，包含配网、OTA 及间接依赖的版本组件。仓库为两个芯片分别保存锁文件。

联网版 CI 使用 `idf-component-manager==2.5.2`。如果配置阶段提示 `cubee_version/idf_component.yml` 的 `path` 找不到目录，请在已激活的 ESP-IDF Python 环境执行以下命令，然后重新构建。该版本能解析 `cubee_ota` 对同仓库相邻组件的相对路径。本地版可跳过此步。

```sh
python3 -m pip install idf-component-manager==2.5.2
```

## 构建

在仓库根目录选择一行，运行对应的命令，并在同一终端设置 `BUILD`。各模式有独立目录。`python3 scripts/build.py` 省略参数时编译经典 ESP32 本地版。

| 运行模式 | 板型 | 构建命令 | 设置目录 |
| --- | --- | --- | --- |
| 本地 | LC3 | `python3 scripts/build.py --target esp32s3-lc3` | `BUILD=build-local-lc3` |
| 本地 | 经典 | `python3 scripts/build.py --target esp32-4mb` | `BUILD=build-local-esp32` |
| Cubee | LC3 | `python3 scripts/build.py --target esp32s3-lc3 --mode cubee` | `BUILD=build-lc3` |
| Cubee | 经典 | `python3 scripts/build.py --target esp32-4mb --mode cubee` | `BUILD=build-network` |

本地版可用 `--layout` [选择鱼种、摆件和造景](docs/local.md)。直接运行 `idf.py` 时，新构建目录也默认本地版。构建联网版须传 `-DREEF_MODE=cubee`。旧设备升级前核对构建日志中的 `Aquarium mode`。联网版还应核对 `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE` 和 `CONFIG_MBEDTLS_CERTIFICATE_BUNDLE`。

在当前终端继续，先确认目标芯片和端口。示例中的 `/dev/ttyACM0` 仅作占位。若使用 WSL 下的 USB 串口，确认该路径确实属于要写入的鱼缸。

```sh
cd esp-idf
PORT=/dev/ttyACM0
grep '^REEF_MODE:' "$BUILD/CMakeCache.txt"
grep '^CONFIG_IDF_TARGET=' "$BUILD/sdkconfig"
ls "$BUILD"/{cubee_aquarium.bin,spiffs.bin,flasher_args.json}
```

LC3 应显示 `esp32s3`，经典板应显示 `esp32`。两者引导偏移不同，分别从 `0x0` 和 `0x1000` 开始，以对应 `flasher_args.json` 为准。不要跨板混刷。

## 新板初始化

**以下两条命令仅用于确认没有需要保留的数据的新板。** 第一条写入引导、分区表、OTA 初始数据和应用。第二条写入出厂资源分区，会覆盖该分区上的鱼场与素材。

```sh
idf.py -B "$BUILD" -D SDKCONFIG="$BUILD/sdkconfig" -p "$PORT" flash
idf.py -B "$BUILD" -D SDKCONFIG="$BUILD/sdkconfig" -p "$PORT" spiffs-flash
```

本项目将 [SPIFFS 镜像](esp-idf/main/CMakeLists.txt)单独生成。请确保两条命令使用同一个构建目录。

- **本地版**直接进入鱼缸。发送 `STATE` 查看成长，`FEED` 试喂，详见[本地操作](docs/local.md#喂食与检查进度)。
- **Cubee 联网版**首次启动显示配网引导。手机连接 `Cubee Aquarium`，按屏幕密码连接并打开 [192.168.4.1](http://192.168.4.1/)。完成 2.4 GHz Wi-Fi 配置后，检查[开机画面与互动](docs/getting-started.md)。上云另需 [factory_nvs 设备身份](docs/cubee.md)。

## 已有设备更新

**先确认设备使用的模式。** 更新已有 Cubee 鱼缸时显式加 `--mode cubee`。切换模式不会转换存档。两版共享 SPIFFS 物理分区，写入本地素材镜像会覆盖联网版的鱼场和下载记录。保留已有鱼场时不要重写 SPIFFS。

本地版的年龄保存在独立 NVS 中。同一搭配更新程序时只需更新应用。更换搭配时，确认设备专用于本地模式且当前从 app0 启动，再执行下方 `app-flash` 和上方 `spiffs-flash` 写入匹配的两份镜像。更换搭配后原鱼种按素材键恢复进度。

仅在确认板型一致、使用[当前分区表](esp-idf/partitions.csv)，并从 app0（`0x10000`）启动时，才使用以下应用更新命令。它保留现有 Wi-Fi、设备身份、素材和鱼场记录。它不会替换 SPIFFS 中的旧素材。

```sh
idf.py -B "$BUILD" -D SDKCONFIG="$BUILD/sdkconfig" -p "$PORT" app-flash
```

如果当前从 app1 运行，写 app0 后不一定会切换到新应用。先确认串口启动日志和 OTA 选槽状态。不要对已有鱼场运行整片擦除或 `spiffs-flash`。

## 首次启用公共 OTA

本节只适用于 Cubee 联网版。旧板只刷应用无法启用回滚和 OTA 状态存储。确认板型、活动槽和原分区表后，使用同一目标构建的回滚引导、分区表和应用进行首次有线迁移。末尾 64 KiB 原崩溃转储区改为 `ota_state`，两个应用槽、`otadata`、SPIFFS、系统 NVS 与 `factory_nvs` 地址保持不变。若末尾有旧数据，先核对内容和迁移范围。组件不会自动擦除异常分区。

从旧像素版或试样版切换时，按文件迁移[九个出厂资源](docs/resources.md#出厂素材)，保留非资源文件及其元数据，确认存档可读后再清理退役素材。后续 [OTA](docs/ota.md) 仅更新应用。

## 串口检查

```sh
idf.py -B "$BUILD" -D SDKCONFIG="$BUILD/sdkconfig" -p "$PORT" monitor
```

控制台为 115200。LC3 使用原生 USB-C，经典板使用 UART0。检查应用版本和 `REEF_VIEW`。本地版可输入 `STATE` 或 `FEED`，联网版使用 `NET_STATE`。LC3 两版都支持 `IMU_STATE`。命令行输入请使用能发送换行的串口终端。再次烧录前先退出监视器。若停在 `waiting for download`，松开 BOOT 并短按 RESET，看到 `SPI_FAST_FLASH_BOOT` 后再判断启动状态。

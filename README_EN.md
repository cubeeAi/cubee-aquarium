# Cubee Aquarium

[简体中文](README.md) · [Wiring](docs/hardware.md) · [Flashing](FLASHING.md) · [Contributing](CONTRIBUTING.md)

An ESP32 renders a reef on a 240 × 240 display beneath a 25.4 mm beam-splitter cube. Fish change direction and depth, slip behind coral, and release bubbles. The device renders the scene locally.

**Local mode is the default.** Once the application and assets are flashed, the tank starts without Wi-Fi, a Cubee account or device credentials.

| Factory scene | LC3 assembly |
| :---: | :---: |
| ![Six fish swimming in the deep reef scene](docs/images/deep-reef.png) | <img src="docs/images/lc3-assembly.png" width="330" alt="Exploded view of the LC3 enclosure, display and prism"> |

The six-second loop shows frames from the firmware renderer running on a computer. The drawing shows the LC3 assembly. The optical result depends on alignment and ambient light.

**[LC3 assembly guide](docs/assembly.md)** · Print one base, one display cradle and one lid. The optional 15° desk tray holds the assembled tank. [Four STL files](hardware/lc3) · [Hardware downloads](https://github.com/cubeeAi/cubee-aquarium-hardware/releases/tag/lc3-v1.0)

## Artwork

Browse [200 fish](assets/reef-v2/fish.md), [60 objects](assets/reef-v2/objects.md) and [24 scenes](assets/reef-v2/scenes.md). The [library](assets/reef-v2/README.md) includes editable sources, sprite sheets and individual firmware packages. See [asset licensing](assets/reef-v2/LICENSE.md). To build without downloading the whole library, use [sparse checkout](FLASHING.md#仅下载固件).

## Build a tank

Choose a classic ESP32 with 4 MB flash or the LC3 carrier with an ESP32-S3 SuperMini, 4 MB flash, 2 MB quad PSRAM and a QMI8658C accelerometer. Both use an SPI ST7789 panel. [Check the pin table](docs/hardware.md#屏幕接线) before connecting power.

Activate ESP-IDF 5.5.3 with the Xtensa toolchain. Both local builds use the included assets and skip the Cubee SDK. From the repository root, choose one target.

```sh
python3 scripts/build.py --target esp32s3-lc3
# Classic ESP32
python3 scripts/build.py --target esp32-4mb
```

**Blank boards only.** Set `PORT` to your serial port and `BUILD` to the matching directory. The second command installs the factory assets. Flashing SPIFFS on an existing tank overwrites saved fish and resources.

```sh
cd esp-idf
BUILD=build-local-lc3  # use build-local-esp32 for classic ESP32
PORT=/dev/ttyACM0
idf.py -B "$BUILD" -D SDKCONFIG="$BUILD/sdkconfig" -p "$PORT" flash
idf.py -B "$BUILD" -D SDKCONFIG="$BUILD/sdkconfig" -p "$PORT" spiffs-flash
idf.py -B "$BUILD" -D SDKCONFIG="$BUILD/sdkconfig" -p "$PORT" monitor
```

## Local mode

The default tank starts with six juvenile fish, a coral hideout and a shell. On LC3, tap twice to feed or gently shake the base to startle the fish. Both boards accept newline-terminated `FEED` and `STATE` commands at 115200 baud. The default growth period is one hour of powered time. Each successful feeding advances juvenile growth by one minute. Progress is saved every minute while growing. `REBOOT` saves before restarting.

Edit [local.json](esp-idf/local.json) or use `python3 scripts/build.py --target esp32s3-lc3 --layout esp-idf/local-kelp.json` for the kelp forest. The example needs `assets/reef-v2/packages`. Flash the matching application and SPIFFS image together on a local tank. Each species shares one growth record in a dedicated NVS namespace. [Layout guide](docs/local.md)

## Cubee mode

Add `--mode cubee` to either build command. Use `BUILD=build-lc3` on S3 or `BUILD=build-network` on classic ESP32. This build fetches the public [Cubee SDK](https://github.com/cubeeAi/cubee-device-esp-idf/tree/v0.4.0). On first boot, join `Cubee Aquarium` using the displayed password, then open [192.168.4.1](http://192.168.4.1/) to configure 2.4 GHz Wi-Fi. Five taps on LC3 reopen setup.

A registered device identity and Cubee service access are required for stocking, growth feeding, harvesting, scene downloads and platform OTA. An eligible first registration replaces the display fish with one mature clownfish. Saved batches grow locally while disconnected. Double-tapping on LC3 triggers a feeding animation only in an active farm with fish. The two modes keep separate progress. **Writing SPIFFS will overwrite an existing Cubee farm and downloaded assets.**

## Development and licensing

With ESP-IDF active, run `bash scripts/test-host.sh` on Linux or WSL. Host tests need no device credentials or Cubee SDK checkout. See [architecture](docs/architecture.md), [resource formats](docs/resources.md), [security reporting](SECURITY.md) and [release notes](CHANGELOG.md). Detailed guides are in Chinese.

Based on [Pocket Reef](https://github.com/gmchenn-sys/pocket-reef). See the [MIT license](LICENSE), [third-party notices](THIRD_PARTY_NOTICES.md) and [asset inventory](docs/resources.md#出厂素材). The project artwork has separate terms.

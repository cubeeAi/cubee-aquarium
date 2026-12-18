#!/usr/bin/env python3
"""构建经典 ESP32 或 ESP32-S3 LC3 的 Cubee 赛博鱼缸 ESP-IDF 固件。"""

import argparse
from pathlib import Path
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    # 兼容原来指定经典 ESP32 板型的调用。
    parser.add_argument("--target", choices=("esp32-4mb", "esp32s3-lc3"), default="esp32-4mb")
    args = parser.parse_args()
    # 分开保存两种芯片的 SDK 配置、引导和应用，防止跨板混刷。
    chip, build = ("esp32s3", "build-lc3") if args.target == "esp32s3-lc3" else ("esp32", "build-network")

    project = Path(__file__).resolve().parents[1] / "esp-idf"
    subprocess.run(
        ["idf.py", "-B", build, "-D", f"IDF_TARGET={chip}",
         "-D", f"SDKCONFIG={build}/sdkconfig", "build"],
        cwd=project,
        check=True,
    )


if __name__ == "__main__":
    main()

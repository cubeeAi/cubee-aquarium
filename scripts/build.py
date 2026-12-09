#!/usr/bin/env python3
"""构建经典 ESP32 4 MB 的 Cubee 赛博鱼缸 ESP-IDF 固件。"""

import argparse
from pathlib import Path
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    # 兼容原来指定经典 ESP32 板型的调用。
    parser.add_argument("--target", choices=("esp32-4mb",), default="esp32-4mb")
    parser.parse_args()

    project = Path(__file__).resolve().parents[1] / "esp-idf"
    subprocess.run(
        ["idf.py", "-B", "build-network", "-D", "SDKCONFIG=build-network/sdkconfig", "build"],
        cwd=project,
        check=True,
    )


if __name__ == "__main__":
    main()

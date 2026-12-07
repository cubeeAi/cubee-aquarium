#!/usr/bin/env python3
"""按板型构建 Pocket Reef。经典 ESP32 使用 ESP-IDF，ESP32-S3 沿用上游构建。"""

import argparse
from pathlib import Path
import subprocess


root = Path(__file__).resolve().parents[1]
sketch = root / "AquariumHome"

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--target", choices=("esp32s3", "esp32-4mb"), default="esp32s3")
args = parser.parse_args()

# 两份固件使用同一份打包的网页，避免手机端出现版本分叉。
subprocess.run(["python3", str(sketch / "bundle_page.py")], check=True)
if args.target == "esp32-4mb":
    subprocess.run(
        ["idf.py", "-B", "build-network", "-D", "SDKCONFIG=build-network/sdkconfig", "build"],
        cwd=root / "esp-idf",
        check=True,
    )
else:
    subprocess.run(
        [
            "arduino-cli", "compile", "--fqbn", "esp32:esp32:esp32s3:FlashSize=16M,PSRAM=opi,CDCOnBoot=default",
            "--output-dir", str(root / "build"), str(sketch),
        ],
        check=True,
    )

#!/usr/bin/env python3
"""按板型和运行模式隔离 ESP-IDF 构建目录，默认编译独立鱼缸。"""

import argparse
from pathlib import Path
import subprocess


def main():
    """明确传入模式和布局，避免 CMake 沿用上一次的自定义搭配。"""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", choices=("esp32-4mb", "esp32s3-lc3"), default="esp32-4mb")
    parser.add_argument("--mode", choices=("local", "cubee"), default="local")
    parser.add_argument("--layout", type=Path, help="本地搭配 JSON，默认使用 esp-idf/local.json")
    args = parser.parse_args()
    project = Path(__file__).resolve().parents[1] / "esp-idf"
    s3 = args.target == "esp32s3-lc3"
    chip = "esp32s3" if s3 else "esp32"
    options = [f"-DREEF_MODE={args.mode}"]
    if args.mode == "local":
        build = "build-local-lc3" if s3 else "build-local-esp32"
        layout = (args.layout or project / "local.json").resolve()
        if not layout.is_file():
            parser.error(f"找不到本地搭配文件 {layout}")
        options.append(f"-DREEF_LAYOUT={layout}")
    else:
        if args.layout:
            parser.error("--layout 仅支持本地版")
        # 保留联网版原有目录，兼容已有开发板的应用更新流程。
        build = "build-lc3" if s3 else "build-network"

    subprocess.run(
        ["idf.py", "-B", build, "-D", f"IDF_TARGET={chip}",
         "-D", f"SDKCONFIG={build}/sdkconfig", *options, "build"],
        cwd=project,
        check=True,
    )


if __name__ == "__main__":
    main()

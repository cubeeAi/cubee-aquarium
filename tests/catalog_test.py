#!/usr/bin/env python3
"""逐项核对公开图册、来源、固件包和出厂引用，避免缺件或把旧格式混入写实库。"""
import json
from collections import Counter
from pathlib import Path
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[1]
LIB = ROOT / "assets/reef-v2"
KINDS = {"SCENE": 1, "OBJECT": 2, "FISH": 3}


def check_paths(data):
    """可编辑资源中还包含帧数、方向等参数，只核对本地路径字段。"""
    if isinstance(data, dict):
        for value in data.values():
            check_paths(value)
    elif isinstance(data, list):
        for value in data:
            check_paths(value)
    elif isinstance(data, str) and "/" in data:
        path = (LIB / data).resolve()
        assert LIB in path.parents and path.is_file() and path.stat().st_size, data


def main():
    catalog = json.loads((LIB / "catalog.json").read_text(encoding="utf-8"))
    assert catalog["profileCode"] == "REEF_RGB565_V1"
    by_key = {}
    for item in catalog["items"]:
        key = item["key"]
        assert key not in by_key and key.startswith("reef-v2-"), key
        by_key[key] = item
        assert item["packageFile"] == f"packages/{key}.zip", key
        assert item["coverFile"] == f"covers/{key}.png", key
        check_paths(item["coverFile"])
        check_paths(item["files"])
        assert item["source"].startswith("https://") and item["origin"], key
        if item["origin"] == "Cubee":
            assert item["license"] == "CC-BY-4.0", key
        else:
            assert item["license"] == "CC0-1.0" and item["files"]["glb"], key

        # 完整解码和 CRC 交由固件主机测试。这里验证清单、文件名与包内类型和键一致。
        with ZipFile(LIB / item["packageFile"]) as package:
            assert package.namelist() == ["reef.bin"], key
            with package.open("reef.bin") as stream:
                header = stream.read(8)
                assert header[:4] == b"RAQ1" and header[4] == KINDS[item["kind"]], key
                assert stream.read(header[5]).decode("ascii") == key, key

    assert {p.stem for p in (LIB / "packages").glob("*.zip")} == set(by_key)
    assert {p.stem for p in (LIB / "covers").glob("*.png")} == set(by_key)
    factory = ROOT / "esp-idf"
    attrs = json.loads((factory / "factory-attributes.json").read_text())
    for group in attrs["localResources"].values():
        for ref in group:
            item = by_key[ref["assetKey"]]
            archive = factory / "factory" / (ref["artifactId"] + ".zip")
            # 深蓝礁区仅在设备上采用 RZP1，跨格式比较由 archive_test 的 --deep-reef 完成。
            if ref["assetKey"] == "reef-v2-deep-reef":
                assert archive.with_suffix(".rzp").is_file()
            else:
                assert archive.read_bytes() == (LIB / item["packageFile"]).read_bytes(), archive
    print("PASS catalog", dict(Counter(x["kind"] for x in by_key.values())))


if __name__ == "__main__":
    main()

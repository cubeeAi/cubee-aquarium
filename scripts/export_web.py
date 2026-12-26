#!/usr/bin/env python3
"""把两个官网本地版构建和已署名素材交给官网，严禁打入联网版或出厂身份。"""
import argparse
import hashlib
import json
from pathlib import Path
from shutil import copyfile
from zipfile import ZipFile, ZIP_DEFLATED
from local_assets import ROOT, IDF, compact, metadata


def firmware(out, name, directory, chip, chip_id):
    """逐项白名单封装，校验目标、应用芯片标识、构建模式及实际分区布局。"""
    build = IDF / directory
    cache = (build / "CMakeCache.txt").read_text().splitlines()
    for key, expected in (("REEF_WEB", "ON"), ("REEF_MODE", "local")):
        if not any(row.startswith(key + ":") and row.endswith("=" + expected) for row in cache):
            raise ValueError("仅能导出 --web 本地版")
    info = json.loads((build / "flasher_args.json").read_text())
    if info["extra_esptool_args"]["chip"] != chip or info["flash_settings"]["flash_size"] != "4MB":
        raise ValueError("板型不符")
    parts = {int(k, 16): v for k, v in info["flash_files"].items()}
    if parts != {0: "bootloader/bootloader.bin", 32768: "partition_table/partition-table.bin",
                 57344: "ota_data_initial.bin", 65536: "cubee_aquarium.bin"}:
        raise ValueError("首刷布局不符")
    config = set((build / "sdkconfig").read_text().splitlines())
    # S3 与联网版共用 SuperMini 的四线 PSRAM 及启动检查，避免旧缓存混入发布包。
    if name == "S3" and (not {"CONFIG_SPIRAM=y", "CONFIG_SPIRAM_MODE_QUAD=y",
                              "CONFIG_SPIRAM_SPEED_40M=y", "CONFIG_SPIRAM_BOOT_INIT=y"} <= config
                         or "CONFIG_SPIRAM_IGNORE_NOTFOUND=y" in config):
        raise ValueError("请使用 S3 SuperMini 的四线 PSRAM 配置重新构建")
    if 'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions.web.csv"' not in config:
        raise ValueError("分区表不符")
    parts[0x150000] = "spiffs.bin"
    model = "AQ-LOCAL-" + name
    layout = dict(schemaVersion=1, hardwareModel=model, chipFamily="ESP32-" + name,
                  flashSizeBytes=4194304, parts=[])
    filename = name + ".zip"
    with ZipFile(out / filename, "w", ZIP_DEFLATED) as archive:
        for addr, path in sorted(parts.items()):
            data = (build / path).read_bytes()
            if addr in (0, 65536) and (data[0] != 233 or int.from_bytes(data[12:14], "little") != chip_id):
                raise ValueError("固件芯片不符")
            if addr == 0x150000 and len(data) != 0x29e000:
                raise ValueError("素材分区长度不符")
            archive.writestr(path, data)
            layout["parts"].append(dict(offset=addr, path=path))
        archive.writestr("cubee-flash.json", json.dumps(layout))
    data = (out / filename).read_bytes()
    version = json.loads((build / "project_description.json").read_text())["project_version"]
    return dict(id=model, hardwareModel=model, version=version, filename=filename, webFlash=True,
                sizeBytes=len(data), sha256=hashlib.sha256(data).hexdigest())


def export(out):
    """浏览器只加载缩略图，点击同步时才按键读取所需的 RZP1。"""
    out.mkdir(parents=True, exist_ok=True)
    boards = {"C3": firmware(out, "C3", "build-local-c3-web", "esp32c3", 5),
              "S3": firmware(out, "S3", "build-local-s3-supermini-web", "esp32s3", 9)}
    library = ROOT / "assets/reef-v2"
    rows = []
    for item in json.loads((library / "catalog.json").read_text())["items"]:
        key = item["key"]
        path = library / item["packageFile"]
        kind, info = metadata(path, key)
        raw = compact(path.read_bytes())
        row = {field: item[field] for field in ("name", "key", "kind", "origin", "license", "source")}
        row["bytes"] = len(raw)
        # 老包继续使用原握手，只有参数造景要求新版设备明确回应版本。
        if "minLoaderVersion" in item:
            row["minLoaderVersion"] = item["minLoaderVersion"]
        if kind == 1:
            row["scales"] = list(info[18:37:7])
        elif kind == 2:
            row.update(w=info[0], h=info[1], seat=info[2])
        rows.append(row)
        image = item["coverFile"] if kind == 1 else item["files"]["sprite"]
        copyfile(library / image, out / (key + ".png"))
        (out / (key + ".rzp")).write_bytes(raw)
    initial = json.loads((IDF / "local.json").read_text())
    copyfile(library / "LICENSE.md", out / "LICENSE.md")
    copyfile(ROOT / "THIRD_PARTY_NOTICES.md", out / "THIRD_PARTY_NOTICES.md")
    copyfile(ROOT / "LICENSE", out / "LICENSE.txt")
    (out / "catalog.json").write_text(json.dumps(dict(boards=boards, items=rows, initial=initial),
                                                ensure_ascii=False, separators=(",", ":")))
    print(f"已导出 C3、S3 和 {len(rows)} 项素材")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    export(parser.parse_args().output)

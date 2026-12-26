#!/usr/bin/env python3
"""从搭配表生成本地版资源索引与 SPIFFS 输入目录，不改动出厂文件。"""

import argparse
import json
from pathlib import Path
import re
import struct
from zipfile import BadZipFile, ZipFile, ZIP_STORED

ROOT = Path(__file__).resolve().parents[1]
IDF = ROOT / "esp-idf"
LIBRARY = ROOT / "assets/reef-v2/packages"


def compact(data):
    """与 reef_archive.cpp 的 RZP1 兼容。每块单独压缩，保留随机读取能力。"""
    output = bytearray(b"RZP1")
    lengths = bytearray()
    for start in range(0, len(data), 512):
        block = data[start:start + 512]
        encoded = bytearray()
        pos = 0
        # 长零串来自透明帧。控制字最多描述 128 字节，无收益时存原块。
        for zeros in re.finditer(rb"\0{3,}|$", block):
            for i in range(pos, zeros.start(), 128):
                chunk = block[i:min(zeros.start(), i + 128)]
                encoded.append(len(chunk) - 1)
                encoded.extend(chunk)
            for i in range(zeros.start(), zeros.end(), 128):
                encoded.append(127 + min(128, zeros.end() - i))
            pos = zeros.end()
        piece = encoded if len(encoded) < len(block) else block
        output.extend(piece)
        lengths.extend(struct.pack("<H", len(piece)))
    return bytes(output + lengths + struct.pack("<I", len(data)))


def metadata(source, key):
    """读取 RAQ1 头部。出厂深蓝礁区只有 RZP1，稀疏检出时也能核对摆件边界。"""
    if source.suffix == ".rzp":
        # 预置的 ZIP 本地头与场景座位表都在首个 512 字节块，无须解开整张图。
        blob = source.read_bytes()
        raw_size, = struct.unpack_from("<I", blob, len(blob) - 4)
        index = len(blob) - 4 - 2 * ((raw_size + 511) // 512)
        if blob[:4] != b"RZP1" or index < 4:
            raise ValueError(f"出厂包损坏 {key}")
        size, = struct.unpack_from("<H", blob, index)
        block = blob[4:4 + size]
        if size < 512:
            buf = bytearray()
            pos = 0
            while pos < size:
                tag = block[pos]
                count = (tag & 127) + 1
                pos += 1
                if tag & 128:
                    buf.extend(bytes(count))
                else:
                    buf.extend(block[pos:pos + count])
                    pos += count
            block = buf
        if len(block) != 512 or block[:4] != b"PK\x03\x04":
            raise ValueError(f"出厂包头部损坏 {key}")
        name, extra = struct.unpack_from("<HH", block, 26)
        data = block[30 + name + extra:]
    else:
        with ZipFile(source) as archive:
            entry = archive.getinfo("reef.bin")
            if (len(archive.infolist()) != 1 or entry.compress_type != ZIP_STORED
                    or source.stat().st_size > 2097152 or entry.file_size > 2097152):
                raise ValueError(f"无效资源包 {key}")
            data = archive.read(entry)
    if data[:4] != b"RAQ1" or len(data) < 8 or data[8:8 + data[5]] != key.encode():
        raise ValueError(f"包内素材键不匹配 {key}")
    return data[4], data[8 + data[5]:8 + data[5] + 37]


def integer(value, low, high, field):
    """配置中的秒数和坐标必须是范围内的整数，拒绝 JSON 布尔值。"""
    if type(value) is not int or not low <= value <= high:
        raise ValueError(f"{field} 须为 {low}～{high} 的整数")
    return value


def generate(layout, out, web=False):
    """只使用白名单素材键拼接路径，同种鱼或同一摆件只占一个资源包。"""
    config = json.loads(layout.read_text(encoding="utf-8"))
    if not isinstance(config, dict) or set(config) - {"scene", "objects", "fish", "growSeconds", "boostSeconds"}:
        raise ValueError("搭配表字段不正确")
    fish = config.get("fish")
    objects = config.get("objects", [])
    if not isinstance(fish, list) or not 1 <= len(fish) <= 6:
        raise ValueError("请选择 1～6 条鱼")
    if not isinstance(objects, list) or len(objects) > 16:
        raise ValueError("最多放置 16 个摆件")
    duration = integer(config.get("growSeconds", 3600), 1, 2592000, "growSeconds")
    boost = integer(config.get("boostSeconds", 60), 0, 2592000, "boostSeconds")
    factory = json.loads((IDF / "factory-attributes.json").read_text(encoding="utf-8"))["localResources"]
    installed = {row["assetKey"]: row["artifactId"] for group in factory.values() for row in group}
    # 只压缩构建副本，联网版出厂目录保持原样。
    factory_scene = config.get("scene") in [s["assetKey"] for s in factory["scenes"]]
    files = {}
    selected = {}
    entries = []

    def place(key, kind, x=0, y=0):
        """优先复用九个出厂包，方便只检出固件目录。其他素材来自公开图册。"""
        if not isinstance(key, str) or not re.fullmatch(r"reef-v2-[A-Za-z0-9_.-]{1,72}", key):
            raise ValueError(f"素材键不合法 {key!r}")
        if key not in selected:
            if key in installed:
                source = IDF / "factory" / (installed[key] + ".zip")
                if not source.is_file():
                    source = source.with_suffix(".rzp")
                name = source.name
            else:
                source = LIBRARY / (key + ".zip")
                if not source.is_file():
                    raise ValueError(f"找不到 {key}，请检查素材键及 assets/reef-v2/packages 是否已检出")
                # 自选包按序编号，避免超出 SPIFFS 的文件名长度限制。
                name = f"local{len(files)}.rzp"
            actual, info = metadata(source, key)
            raw = source.read_bytes()
            if source.suffix == ".zip" and (web or key not in installed or not factory_scene):
                name = Path(name).with_suffix(".rzp").name
                raw = compact(raw)
            files[name] = raw
            selected[key] = actual, name, info
        actual, name, info = selected[key]
        if kind != actual:
            raise ValueError(f"素材类别不匹配 {key}")
        entries.append(f'  {{"/reef/{name}", "{key}", {kind}, {x}, {y}}},')
        return info

    # RAQ1 场景在水光、前景和水色参数后存三组七字节的座位数据。
    # 按实际场景的缩放检查物件右边缘和底边，防止写入后才发现布局不可用。
    scene = place(config.get("scene"), 1)
    scales = scene[18:37:7]
    for obj in objects:
        if not isinstance(obj, dict) or set(obj) != {"key", "x", "y"}:
            raise ValueError("每个摆件须指定 key、x 和 y")
        x = integer(obj["x"], 0, 239, "x")
        y = integer(obj["y"], 0, 239, "y")
        width, height, seat = place(obj["key"], 2, x, y)[:3]
        if seat >= len(scales):
            raise ValueError(f"摆件位置类型错误 {obj['key']}")
        scale = scales[seat]
        if x + max(1, (width * scale + 50) // 100) > 240 or y + max(1, (height * scale + 50) // 100) > 240:
            raise ValueError(f"摆件超出 240×240 边界 {obj['key']}")
    for key in fish:
        place(key, 3)

    # 输出目录只存放脚本管理的包。更换搭配时移除上次生成的多余文件。
    packages = out / "packages"
    packages.mkdir(parents=True, exist_ok=True)
    marker = out / ".local-files"
    previous = set(marker.read_text(encoding="utf-8").splitlines()) if marker.exists() else set()
    for path in packages.iterdir():
        if path.name not in previous or path.is_symlink():
            raise ValueError(f"构建目录存在非生成文件 {path}")
        if path.name not in files and re.fullmatch(r"(?:local)?[0-9]+\.(?:zip|rzp)", path.name):
            path.unlink()
    marker.write_text("\n".join(files), encoding="utf-8")
    for name, data in files.items():
        (packages / name).write_bytes(data)
    header = out / "local_layout.h"
    content = "\n".join([
        "// 由 scripts/local_assets.py 按搭配表生成。",
        f"constexpr int kGrowSeconds = {duration}, kBoostSeconds = {boost};",
        "constexpr Placement kLayout[] = {", *entries, "};", "",
    ])
    if not header.exists() or header.read_text(encoding="utf-8") != content:
        header.write_text(content, encoding="utf-8")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("layout", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--web", action="store_true", help="压缩出厂素材，为 USB 换装保留空间")
    args = parser.parse_args()
    try:
        generate(args.layout, args.output, args.web)
    except (OSError, ValueError, BadZipFile, KeyError, struct.error, IndexError) as exc:
        parser.error(str(exc))

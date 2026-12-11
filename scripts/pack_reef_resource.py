#!/usr/bin/env python3
"""生成 REEF_INDEXED_V1 资源包，保留精灵透明像素并校验板端尺寸。"""

from argparse import ArgumentParser
from pathlib import Path
import re
import struct

from PIL import Image


KINDS = {"scene": (1, 1), "object": (2, 16), "fish": (3, 6)}
MAX_BYTES = 24 * 1024


def rgb565(pixel):
    """将 RGB888 色值转换为固件使用的 RGB565 颜色。"""
    r, g, b = pixel
    return ((r & 248) << 8) | ((g & 252) << 3) | (b >> 3)


def load_assets(kind, entries):
    """读取同一类别的素材。count 是该素材在一个布局中可使用的数量。"""
    if not 1 <= len(entries) <= 8:
        raise ValueError("每包须包含 1～8 个素材")
    keys = set()
    for key, raw_count, filename in entries:
        if not re.fullmatch(r"[A-Za-z0-9_.-]{1,80}", key) or key in keys:
            raise ValueError(f"素材键非法或重复：{key}")
        keys.add(key)
        count = int(raw_count)
        if not 1 <= count <= KINDS[kind][1]:
            raise ValueError(f"数量超出 {kind} 范围：{count}")
        with Image.open(filename) as source:
            width, height = source.size
            if kind == "scene":
                valid_size = (width, height) == (120, 120)
            elif kind == "fish":
                valid_size = (width, height) == (16, 16)
            else:
                valid_size = 1 <= width <= 32 and 1 <= height <= 32
            if not valid_size:
                raise ValueError(f"素材尺寸不符合 {kind} 格式：{filename} {width}×{height}")
            rgba = source.convert("RGBA")
        transparent = (0, 0, 0) if kind == "scene" else None
        pixels = []
        for y in range(height):
            for x in range(width):
                pixel = rgba.getpixel((x, y))
                pixels.append(pixel[:3] if pixel[3] >= 128 else transparent)
        yield key.encode("ascii"), count, width, height, pixels


def pack(kind, assets):
    """同一包共享调色板，运行时再将索引重映射到当前场景。"""
    internal_bytes = 8 + sum(4 + len(key) + width * height
                             for key, _, width, height, _ in assets)
    if internal_bytes > MAX_BYTES - 4:
        raise ValueError("资源包超过 24 KiB")

    source_colors = list(dict.fromkeys(pixel for *_, pixels in assets
                                      for pixel in pixels if pixel is not None))
    source_colors = source_colors or [(0, 0, 0)]
    samples = Image.new("RGB", (len(source_colors), 1))
    samples.putdata(source_colors)
    quantized = samples.quantize(colors=127, dither=Image.Dither.NONE).convert("RGB")

    # 色号 0 对精灵表示透明。实际黑色使用非零色号。
    palette = [0]
    indices = {}
    locations = {}
    for i, pixel in enumerate(source_colors):
        color = rgb565(quantized.getpixel((i, 0)))
        if color not in locations:
            locations[color] = len(palette)
            palette.append(color)
        indices[pixel] = locations[color]

    data = bytearray(b"RIP1") + bytes((KINDS[kind][0], len(assets), len(palette), 0))
    data.extend(struct.pack(f"<{len(palette)}H", *palette))
    for key, count, width, height, pixels in assets:
        data.extend(bytes((len(key), width, height, count)))
        data.extend(key)
        data.extend(0 if pixel is None else indices[pixel] for pixel in pixels)
    if len(data) > MAX_BYTES:
        raise ValueError("资源包超过 24 KiB")
    return data


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("kind", choices=KINDS)
    parser.add_argument("output", type=Path)
    parser.add_argument("--asset", action="append", nargs=3, required=True,
                        metavar=("KEY", "COUNT", "PNG"))
    args = parser.parse_args()
    try:
        data = pack(args.kind, list(load_assets(args.kind, args.asset)))
    except (ValueError, OSError) as exc:
        parser.error(str(exc))
    args.output.write_bytes(data)
    print(f"{args.output}: {len(data)} bytes")


if __name__ == "__main__":
    main()

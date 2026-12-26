#!/usr/bin/env python3
"""从烟花源参数生成七个可独立安装的 RAQ1 造景，并用固件渲染器绘制目录封面。"""
import json
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import zlib
from zipfile import ZipFile, ZipInfo

ROOT = Path(__file__).resolve().parents[1]
LIB = ROOT / "assets/reef-v2"
SRC = ROOT / "esp-idf/main"
PARAMS = "scenes/fireworks.json"


def color(s):
    """文件内色彩使用与条带缓冲一致的 RGB565 小端整数。"""
    if not re.fullmatch(r"#[0-9a-fA-F]{6}", s):
        raise ValueError(s)
    r, g, b = bytes.fromhex(s[1:])
    return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)


def payload(key, item, cues, base):
    """继承月下礁台的水光时间、摆件落点和游道，不复制任何图像或依赖已安装的底图。"""
    ids = item.get("playlist", [item["id"]])
    if not 1 <= len(ids) <= 6 or not 800 <= item["gap"] <= 5000:
        raise ValueError(key)
    data = bytearray(struct.pack("<4sBBH", b"RAQ1", 1, len(key), 0) + key.encode("ascii"))
    data.extend(base)
    data.extend(b"FWK1")
    data.extend(struct.pack("<BBH", 1, len(ids), item["gap"]))
    for name in ids:
        p = cues[name]
        data.extend(struct.pack("<6B3H", p["shape"], p["stars"], p["radius"], p["trail"],
                                p["gravity"], p["drag"], p["life"], color(p["outer"]), color(p["inner"])))
    return data


def png(rgb):
    """封面取自设备的实际粒子轨迹，不把预览文件写进设备 ZIP。"""
    if len(rgb) != 240 * 240 * 3:
        raise ValueError("封面尺寸不正确")

    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))

    rows = b"".join(b"\0" + rgb[i:i + 720] for i in range(0, len(rgb), 720))
    header = struct.pack(">IIBBBBB", 240, 240, 8, 2, 0, 0, 0)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b"")


def main():
    """临时编译主机预览器。先通过固件校验和渲染，再替换对应的造景包。"""
    params = json.loads((LIB / PARAMS).read_text())
    if params["version"] != 1:
        raise ValueError("未知参数版本")
    cues = {p["id"]: p for p in params["scenes"]}
    if len(cues) != len(params["scenes"]):
        raise ValueError("造景 ID 重复")
    with ZipFile(LIB / "packages/reef-v2-moonlit-reef.zip") as z:
        raw = z.read("reef.bin")
        base = raw[8 + raw[5]:][:60]
        if base[7:13] != bytes(6) or base[58:] != bytes(2):
            raise ValueError("水环境模板发生变化")
    with tempfile.TemporaryDirectory() as folder:
        work = Path(folder)
        # 借用主机测试已有的 ROM CRC 兼容实现，包头和解码都走正式固件。
        import sys
        sys.path.insert(0, str(ROOT / "tests"))
        from archive_test import CRC
        (work / "esp_rom_crc.h").write_text(CRC)
        renderer = work / "preview"
        subprocess.run(["c++", "-std=c++17", "-O2", "-I", str(work), "-I", str(SRC),
                        str(ROOT / "scripts/fireworks_preview.cpp"),
                        *(str(SRC / f"reef_{name}.cpp") for name in ("fireworks", "archive", "assets", "raq")),
                        "-o", str(renderer)], check=True)
        for name, item in cues.items():
            if not re.fullmatch(r"[a-z0-9-]{1,48}", name):
                raise ValueError(name)
            key = "reef-v2-firework-" + name
            package = work / (key + ".zip")
            with ZipFile(package, "w") as z:
                z.writestr(ZipInfo("reef.bin"), payload(key, item, cues, base))
            rgb = subprocess.check_output([str(renderer), str(package), str(item["coverMs"])])
            (LIB / "covers" / (key + ".png")).write_bytes(png(rgb))
            (LIB / "packages" / package.name).write_bytes(package.read_bytes())
            print(key, package.stat().st_size)


if __name__ == "__main__":
    main()

"""把素材库中的 CC0 像素画打包为设备屏幕使用的珊瑚礁场景。"""

from argparse import ArgumentParser
from pathlib import Path
import struct

from PIL import Image, ImageEnhance, ImageOps

ROOT = Path(__file__).resolve().parents[1]
ART = ROOT / "asset-research"
TARGET = ROOT / "esp-idf/main/assets/coral.bin"
FISH = (
    "clownfish", "yellow-tang", "atlantic-blue-tang",
    "green-chromis", "yellow-boxfish", "raccoon-butterflyfish",
)
SIDE = 120
SPRITE = 16
COLORS = 128


def artwork(path):
    """输出去掉外沿透明区域的原画，缩放时保留像素边缘。"""
    with Image.open(ART / (path + ".png")) as source:
        rgba = source.convert("RGBA")
    return rgba.crop(rgba.getbbox())


def reef_background():
    """组合黑底、沙地与亮色前景，桌面棱镜保留大面积透明观感。"""
    scene = Image.new("RGBA", (SIDE, SIDE), (0, 0, 0, 255))
    sand = artwork("props/kenney-terrain-sand-a").resize((24, 10), Image.Resampling.NEAREST)
    sand = ImageEnhance.Brightness(sand).enhance(0.77)
    for x in range(0, SIDE, sand.width):
        scene.alpha_composite(sand, (x, SIDE - sand.height))

    corals = artwork("props/pixel-corals")
    layers = (
        (artwork("props/seaweed-4"), (4, 76), (17, 36)),
        (artwork("props/kenney-rock-b"), (11, 101), (25, 13)),
        (artwork("props/kenney-seaweed-orange-a"), (0, 90), (19, 22)),
        (corals.crop((0, 16, 16, 32)), (27, 87), (23, 23)),
        (artwork("props/kenney-rock-a"), (78, 100), (37, 13)),
        (artwork("props/kenney-seaweed-pink-a"), (69, 82), (21, 28)),
        (artwork("creatures/tube-sponge"), (94, 77), (21, 31)),
        (artwork("creatures/starfish"), (53, 103), (10, 10)),
    )
    for layer, position, size in layers:
        scene.alpha_composite(layer.resize(size, Image.Resampling.NEAREST), position)
    return scene.convert("RGB").quantize(colors=85, dither=Image.Dither.NONE).convert("RGB")


def fish_sprite(name):
    """来源的鱼朝左，统一翻到朝右，绘图时根据当前航向镜像。"""
    source = ImageOps.mirror(artwork("fish/" + name))
    sprite = Image.new("RGBA", (SPRITE, SPRITE))
    sprite.alpha_composite(source, ((SPRITE - source.width) // 2, (SPRITE - source.height) // 2))
    return sprite


def rgb565(pixel):
    r, g, b = pixel[:3]
    return ((r & 248) << 8) | ((g & 252) << 3) | (b >> 3)


def pack(background, sprites):
    """CRF1 包中先存小端 RGB565 调色板，再按行存背景和六张鱼图的索引。"""
    palette = [0]
    colors = {0: 0}

    def index(pixel, sprite=False):
        if sprite and pixel[3] < 128:
            return 0
        color = rgb565(pixel)
        # 0 是场景黑色和精灵透明索引，精灵实际不透明的黑边单独保留。
        key = (color, "opaque") if sprite and color == 0 else color
        if key not in colors:
            colors[key] = len(palette)
            palette.append(color)
        return colors[key]

    def pixels(image):
        return (image.getpixel((x, y)) for y in range(image.height) for x in range(image.width))

    bg = bytes(index(p) for p in pixels(background))
    fish = b"".join(bytes(index(p, True) for p in pixels(sprite)) for sprite in sprites)
    if len(palette) > COLORS:
        raise ValueError(f"珊瑚礁需要 {len(palette)} 色，超过 {COLORS} 色")
    return b"CRF1" + struct.pack(f"<{COLORS}H", *palette, *([0] * (COLORS - len(palette)))) + bg + fish


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--preview", type=Path, help="额外输出与设备尺寸一致的构图预览")
    args = parser.parse_args()
    background = reef_background()
    sprites = [fish_sprite(name) for name in FISH]
    data = pack(background, sprites)
    TARGET.write_bytes(data)
    if args.preview:
        preview = background.resize((240, 240), Image.Resampling.NEAREST).convert("RGBA")
        positions = ((17, 54), (93, 48), (173, 62), (34, 115), (110, 146), (185, 165))
        for sprite, (x, y) in zip(sprites, positions, strict=True):
            preview.alpha_composite(sprite.resize((32, 32), Image.Resampling.NEAREST), (x, y - 16))
        preview.save(args.preview)
    print(f"{TARGET.name}: {len(data)} bytes, {len(sprites)} fish")


if __name__ == "__main__":
    main()

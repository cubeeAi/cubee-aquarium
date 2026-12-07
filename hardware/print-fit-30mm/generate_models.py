"""生成赛博鱼缸的屏幕托盘和棱镜压框，尺寸单位为毫米。

托盘背面开槽走线，底面留空给屏幕后方的元件。压框独立打印，放在
托盘上沿；两件通过薄胶条固定。此模型供光学试装，主控板放在托盘外。
"""

from itertools import product
from pathlib import Path
import struct


# 按屏幕模块的实际外轮廓修改。四周各留间隙，不计入屏幕标称尺寸。
SCREEN_SIZE = 30.0
SCREEN_SIDE_CLEARANCE = 0.3

# 屏幕落在托盘的承托面上。屏幕较薄时可在承托边加垫片，
# 让屏幕面尽量靠近压框，同时避免压框直接压迫玻璃。
SCREEN_RECESS_DEPTH = 4.0
TRAY_SUPPORT_HEIGHT = 1.6
TRAY_WALL = 1.6
SCREEN_EDGE_SUPPORT = 1.8
CABLE_SLOT_WIDTH = 24.0

# 棱镜放在压框上，四角留装配间隙。中心窗口比棱镜略小，
# 让底面有承托边，同时让中间光路贯通。
PRISM_SIZE = 25.4
PRISM_SIDE_CLEARANCE = 0.25
OPTICAL_WINDOW = 24.8
FRAME_THICKNESS = 1.6
GUIDE_HEIGHT = 1.6
GUIDE_WALL = 1.2
GUIDE_RETURN = 3.0


def screen_tray():
    """返回托盘的矩形实体，前、左、右和后角承托屏幕。"""
    pocket = SCREEN_SIZE / 2 + SCREEN_SIDE_CLEARANCE
    outer = pocket + TRAY_WALL
    opening = pocket - SCREEN_EDGE_SUPPORT
    height = TRAY_SUPPORT_HEIGHT + SCREEN_RECESS_DEPTH
    rear_opening = CABLE_SLOT_WIDTH / 2

    # 负 Y 为正面。后部两个角保留承托，中央留出上下贯通的排线槽。
    return [
        (-outer, -outer, 0, outer, -opening, TRAY_SUPPORT_HEIGHT),
        (-outer, -opening, 0, -opening, outer, TRAY_SUPPORT_HEIGHT),
        (opening, -opening, 0, outer, outer, TRAY_SUPPORT_HEIGHT),
        (-opening, opening, 0, -rear_opening, outer, TRAY_SUPPORT_HEIGHT),
        (rear_opening, opening, 0, opening, outer, TRAY_SUPPORT_HEIGHT),
        (-outer, -outer, TRAY_SUPPORT_HEIGHT, outer, -pocket, height),
        (-outer, -pocket, TRAY_SUPPORT_HEIGHT, -pocket, outer, height),
        (pocket, -pocket, TRAY_SUPPORT_HEIGHT, outer, outer, height),
        (-pocket, pocket, TRAY_SUPPORT_HEIGHT, -rear_opening, outer, height),
        (rear_opening, pocket, TRAY_SUPPORT_HEIGHT, pocket, outer, height),
    ]


def prism_frame():
    """返回压框的矩形实体，棱镜由四个低角挡定位。"""
    outer = SCREEN_SIZE / 2 + SCREEN_SIDE_CLEARANCE + TRAY_WALL
    window = OPTICAL_WINDOW / 2
    prism = PRISM_SIZE / 2 + PRISM_SIDE_CLEARANCE
    top = FRAME_THICKNESS + GUIDE_HEIGHT

    # 压框从平底开始打印。四角挡只在上表面生长，中心无需桥接。
    boxes = [
        (-outer, -outer, 0, outer, -window, FRAME_THICKNESS),
        (-outer, window, 0, outer, outer, FRAME_THICKNESS),
        (-outer, -window, 0, -window, window, FRAME_THICKNESS),
        (window, -window, 0, outer, window, FRAME_THICKNESS),
    ]
    for sx, sy in product((-1, 1), repeat=2):
        for x1, y1, x2, y2 in (
            (prism, prism - GUIDE_RETURN, prism + GUIDE_WALL, prism + GUIDE_WALL),
            (prism - GUIDE_RETURN, prism, prism, prism + GUIDE_WALL),
        ):
            x_low, x_high = sorted((sx * x1, sx * x2))
            y_low, y_high = sorted((sy * y1, sy * y2))
            boxes.append((x_low, y_low, FRAME_THICKNESS, x_high, y_high, top))
    return boxes


# 每个四边形从实体外侧观察为逆时针。相邻实体的共用面在导出时剔除。
FACES = (
    ((-1, 0, 0), ((0, 0, 0), (0, 0, 1), (0, 1, 1), (0, 1, 0))),
    ((1, 0, 0), ((1, 0, 0), (1, 1, 0), (1, 1, 1), (1, 0, 1))),
    ((0, -1, 0), ((0, 0, 0), (1, 0, 0), (1, 0, 1), (0, 0, 1))),
    ((0, 1, 0), ((0, 1, 0), (0, 1, 1), (1, 1, 1), (1, 1, 0))),
    ((0, 0, -1), ((0, 0, 0), (0, 1, 0), (1, 1, 0), (1, 0, 0))),
    ((0, 0, 1), ((0, 0, 1), (1, 0, 1), (1, 1, 1), (0, 1, 1))),
)


def write_stl(path, boxes):
    """将矩形实体的并集写成二进制 STL，保留共边顶点以便切片。"""
    # 在所有盒面坐标处切分网格。盒面之间的单元要么全实、要么全空，
    # 同一平面上的相邻单元共用坐标，导出的四边形可直接三角化。
    axes = [sorted({box[i] for box in boxes for i in (axis, axis + 3)})
            for axis in range(3)]
    occupied = set()
    for x, y, z in product(*(range(len(coords) - 1) for coords in axes)):
        point = tuple((coords[index] + coords[index + 1]) / 2
                      for coords, index in zip(axes, (x, y, z)))
        if any(all(box[i] < point[i] < box[i + 3] for i in range(3)) for box in boxes):
            occupied.add((x, y, z))

    facets = []
    for x, y, z in sorted(occupied):
        for normal, corners in FACES:
            dx, dy, dz = normal
            if (x + dx, y + dy, z + dz) in occupied:
                continue
            vertices = [(axes[0][x + a], axes[1][y + b], axes[2][z + c])
                        for a, b, c in corners]
            for a, b, c in ((0, 1, 2), (0, 2, 3)):
                facets.append(struct.pack("<12fH", *normal, *vertices[a],
                                          *vertices[b], *vertices[c], 0))

    with path.open("wb") as output:
        output.write(b"Cubee aquarium prototype, millimetres".ljust(80, b"\0"))
        output.write(struct.pack("<I", len(facets)))
        output.writelines(facets)


if __name__ == "__main__":
    directory = Path(__file__).resolve().parent
    write_stl(directory / "screen-tray-30mm.stl", screen_tray())
    write_stl(directory / "prism-frame-25.4mm.stl", prism_frame())

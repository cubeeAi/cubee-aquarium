#include "reef_water.h"

namespace reef {
namespace {
uint16_t at(const Palette &palette, int i) {
  return palette.bytes[2 * i] | (palette.bytes[2 * i + 1] << 8);
}

// 从最终背景中取中心开阔水域的平均色，取样窗口以 LCD 坐标表示。
uint16_t averageWater(const uint8_t *background, const Palette &panel, int top) {
  unsigned red = 0, green = 0, blue = 0;
  constexpr int width = 28, height = 10, count = width * height;
  for (int y = top; y < top + height; ++y) for (int x = 113; x < 113 + width; ++x) {
    const auto c = at(panel, background[(y / 2) * kBackgroundSide + x / 2]);
    red += c >> 11;
    green += (c >> 5) & 63;
    blue += c & 31;
  }
  return ((red / count) << 11) | ((green / count) << 5) | (blue / count);
}
}  // namespace

WaterLight sampleWater(const uint8_t *background, const Palette &panel) {
  return {averageWater(background, panel, 23), averageWater(background, panel, 116)};
}

// 背景与摆件共用 B 版的深水底色，阴影沿用地表纹理。
uint16_t sceneryColor(uint16_t c) {
  const int r = c >> 11, g = (c >> 5) & 63, b = c & 31;
  return ((5 * r + 3 * 2 + 4) / 8 << 11) | ((5 * g + 3 * 11 + 4) / 8 << 5) |
         ((5 * b + 3 * 9 + 4) / 8);
}

uint16_t WaterLight::fishColor(uint16_t original, bool far, int band) const {
  const int water = band == 0 ? shallow : lower;
  const int weight = (far ? 5 : 3) + band;
  const auto mix = [&](int shift, int mask) {
    int a = (original >> shift) & mask;
    if (shift == 11) a = (a * (far ? 29 : 31) + 16) / 32;
    return ((a * (24 - weight) + ((water >> shift) & mask) * weight + 12) / 24) << shift;
  };
  return mix(11, 31) | mix(5, 63) | mix(0, 31);
}

bool Foreground::contains(int x, int y, uint8_t index) const {
  for (const auto &r : regions) {
    if (x >= r.left && x < r.right && y >= r.top && y < r.bottom && r.colors[index]) return true;
  }
  return false;
}

Foreground sceneForeground(std::string_view key, const Palette &palette) {
  Foreground mask;
  auto &a = mask.regions[0], &b = mask.regions[1];
  const bool coral = key == "coral-reef", cave = key == "deep-sea-cave";
  if (coral) {
    a = {0, 34, 120, 142, {}};
    b = {165, 94, kWidth, 160, {}};
  } else if (cave) {
    a = {0, 0, 70, 195, {}};
    b = {170, 0, kWidth, 195, {}};
  } else if (key == "quiet-shellbank") {
    a = {0, 158, 39, 213, {}};
    b = {212, 158, kWidth, 213, {}};
    for (const int index : {24, 27, 28, 29, 30, 31, 37}) a.colors.set(index);
    b.colors = a.colors;
    return mask;
  } else {
    return mask;
  }
  for (int i = 0; i < palette.colors; ++i) {
    const auto v = at(palette, i);
    const int r = (v >> 11) * 255 / 31, g = ((v >> 5) & 63) * 255 / 63, blue = (v & 31) * 255 / 31;
    if (coral) {
      a.colors[i] = r > 64 && r * 100 > g * 113 && blue * 100 < r * 115;
      b.colors[i] = r > 85 && r * 100 > g * 109 && blue * 100 > g * 85;
    } else {
      a.colors[i] = b.colors[i] = blue > g && r + 30 > g && r + 96 > blue && g < 114;
    }
  }
  return mask;
}
}  // namespace reef

#pragma once

#include <array>
#include <bitset>
#include <string_view>

#include "reef_assets.h"

namespace reef {
// 三个光照档位均复用合成画布的色号。0 始终留给精灵透明像素。
using FishShades = std::array<std::array<uint8_t, 256>, 3>;

// 前景与源场景同色号，按已验证的局部区域裁剪，避免遮挡同色的远景。
struct ForegroundRegion {
  int left = 0, top = 0, right = 0, bottom = 0;
  std::bitset<256> colors;
};
struct Foreground {
  std::array<ForegroundRegion, 2> regions{};
  bool contains(int x, int y, uint8_t index) const;
};

// 当前有独立前景的背景使用自身的岩壁、珊瑚或岸石；其他场景由摆件承担前景。
Foreground sceneForeground(std::string_view key, const Palette &palette);
uint16_t sceneryColor(uint16_t color);

struct WaterLight {
  uint16_t shallow, lower;
  // 预计算同一鱼色在不同远近及水层的面板颜色，游动期间无需混色。
  uint16_t fishColor(uint16_t original, bool far, int band) const;
};
WaterLight sampleWater(const uint8_t *background, const Palette &panel);
}  // namespace reef

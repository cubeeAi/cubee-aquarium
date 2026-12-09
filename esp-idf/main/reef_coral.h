#pragma once

#include <cstddef>
#include <cstdint>

extern const uint8_t coralStart[] asm("_binary_coral_bin_start");
extern const uint8_t coralEnd[] asm("_binary_coral_bin_end");

namespace reef_coral {
// CRF1 格式由 scripts/generate_coral_scene.py 生成，手机端复用同一份数据。
constexpr int kCount = 6;
constexpr int kBackgroundSide = 120;
constexpr int kSpriteSide = 16;
constexpr int kColors = 128;
constexpr int kSpriteExtent = kSpriteSide * 2;
constexpr std::size_t kPaletteOffset = 4;
constexpr std::size_t kBackgroundOffset = kPaletteOffset + kColors * 2;
constexpr std::size_t kFishOffset = kBackgroundOffset + kBackgroundSide * kBackgroundSide;
constexpr std::size_t kBytes = kFishOffset + kCount * kSpriteSide * kSpriteSide;

struct SeamGeometry {
  static int width(int) { return kSpriteExtent; }
  static int anchorOffset(int, bool) { return 0; }
};
}  // namespace reef_coral

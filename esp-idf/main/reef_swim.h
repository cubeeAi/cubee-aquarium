#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <string_view>

#include "reef_assets.h"

namespace reef {

enum class Facing : int8_t { Left = -1, Unknown, Right };
enum class SwimStyle : uint8_t { Stroke, Hover, Glide };

// 尾根从头朝左的 16×16 素材起算。0 表示保持原始轮廓。
struct FishProfile {
  Facing native = Facing::Unknown;
  SwimStyle style = SwimStyle::Stroke;
  uint8_t tailRoot = 0;

  bool operator==(const FishProfile &other) const {
    return native == other.native && style == other.style && tailRoot == other.tailRoot;
  }
};

FishProfile fishProfile(std::string_view key);
bool mirrorFish(FishProfile profile, Facing facing);

using FishPixels = std::array<uint8_t, kSpriteSide * kSpriteSide>;

// 仅保存四张摆尾图。中间帧和低内存时直接借用已准备好的原图索引。
class FishFrames {
 public:
  void prepare(const uint8_t *neutral, FishProfile profile);
  const uint8_t *pixels(const uint8_t *neutral, unsigned phase) const;

 private:
  std::unique_ptr<std::array<FishPixels, 4>> tails_;
};

struct FoodPellet {
  float x = 0, y = 0;
  bool visible = false;
};

// 个体游动状态只由绘制线程持有。成长和喂食均沿用当前坐标及速度。
struct FishMotion {
  float x = 0, y = 0, homeY = 0;
  float speed = 0, phase = 0;
  float vx = 0, vy = 0, stroke = 0;
  float turn = 0, bite = 0;
  Facing facing = Facing::Right, cruise = Facing::Right;

  void start(float centerX, float centerY, float pace, float offset, Facing direction);
  void advance(FishProfile profile, int width, float clock, float dt,
               FoodPellet *food = nullptr, float depthBias = 0);
  int drawWidth(FishProfile profile, int width) const;
  unsigned tailPhase() const;
};

}  // namespace reef

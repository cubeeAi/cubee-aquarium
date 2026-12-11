#include "reef_feeding.h"

#include <algorithm>
#include <cmath>
#include <cmath>
#include <limits>

namespace reef {
namespace {
constexpr float kFoodSeconds = 10;
constexpr size_t kChaseCount = 3;

// 一把鱼食从中间散开，分批落水。颗粒缓沉到各自的水层，再等鱼来啄。
float landingX(size_t i) { return 120 + (float(i) - 5.5f) * 16; }
float landingY(size_t i) { return 79 + (i * 7 % 9) * 7; }

float distanceSquared(float x, float y, float otherX, float otherY) {
  const float dx = x - otherX, dy = y - otherY;
  return dx * dx + dy * dy;
}
}  // namespace

void FeedingAnimation::update(uint64_t epoch, uint64_t event, uint64_t atMs, uint64_t now,
                              const std::array<FeedingFish, kFish> &candidates) {
  const float elapsed = now >= atMs ? (now - atMs) / 1000.f : 0;
  if (epoch != epoch_ || event != event_) {
    epoch_ = epoch;
    event_ = event;
    hunters_ = {};
    pellets_ = {};
    if (event_ && elapsed < kFoodSeconds) {
      for (auto &food : pellets_) food.visible = true;
      auto available = candidates;
      // 取三个主要落点各自最近的鱼。每条鱼只入选一次，其余鱼保持巡游。
      constexpr size_t landing[] = {2, 6, 9};
      static_assert(std::size(landing) == kChaseCount);
      for (size_t i = 0; i < hunters_.size(); ++i) {
        auto closest = available.end();
        float distance = std::numeric_limits<float>::max();
        for (auto fish = available.begin(); fish != available.end(); ++fish) {
          if (!fish->batch) continue;
          const float squared = distanceSquared(fish->x, fish->y, landingX(landing[i]), landingY(landing[i]));
          if (squared < distance) {
            distance = squared;
            closest = fish;
          }
        }
        if (closest == available.end()) break;
        hunters_[i] = {closest->batch, closest->index};
        closest->batch = 0;
      }
    }
  }

  // 同一事件只移动仍可见的粮粒。咬掉的粒子不会在快照刷新时复活。
  for (size_t i = 0; i < pellets_.size(); ++i) {
    auto &food = pellets_[i];
    if (!food.visible) continue;
    const float age = elapsed - (i % 4) * .13f;
    const float spread = std::clamp(age * 1.1f, 0.f, 1.f);
    food.x = 120 + (landingX(i) - 120) * spread + sinf(age * 2 + i) * 2.f * spread;
    food.y = age < 0 ? 0 : std::min(landingY(i), 16 + (20 + i % 5 * 2) * age);
    if (elapsed >= kFoodSeconds) food.visible = false;
  }
  // 已捞走的鱼释放保留的粮粒，其他追食鱼可以接着吃。
  for (auto &hunter : hunters_) {
    if (hunter.batch && std::none_of(candidates.begin(), candidates.end(), [&](const FeedingFish &fish) {
          return fish.batch == hunter.batch && fish.index == hunter.index;
        })) hunter = {};
  }
}

// 每次只追一粒。完成啄食停顿后重新选最近的粒子，同一个粒子最多供一条鱼追。
FoodPellet *FeedingAnimation::target(uint64_t batch, unsigned index, const FishMotion &motion) {
  auto found = std::find_if(hunters_.begin(), hunters_.end(), [&](const Hunter &hunter) {
    return hunter.batch == batch && hunter.index == index;
  });
  if (found == hunters_.end() || motion.bite > 0) return nullptr;
  if (found->target >= 0 && pellets_[found->target].visible) return &pellets_[found->target];
  found->target = -1;
  float nearest = std::numeric_limits<float>::max();
  for (size_t i = 0; i < pellets_.size(); ++i) {
    const auto &food = pellets_[i];
    if (!food.visible || food.y <= 0 || std::any_of(hunters_.begin(), hunters_.end(),
          [&](const Hunter &other) { return other.target == int(i); })) continue;
    const float distance = distanceSquared(motion.x, motion.y, food.x, food.y);
    if (distance < nearest) {
      nearest = distance;
      found->target = i;
    }
  }
  return found->target < 0 ? nullptr : &pellets_[found->target];
}

}  // namespace reef

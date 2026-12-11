#pragma once

#include <array>
#include <cstdint>

#include "reef_swim.h"

namespace reef {

// 候选鱼属于本次已确认喂养的批次。追食绑定批次和个体序号，列表重排时仍能对应原鱼。
struct FeedingFish {
  uint64_t batch = 0;
  unsigned index = 0;
  float x = 0, y = 0;
};

// 只在绘制线程运行。颗粒和鱼位都有固定上限，动画不分配内存，也不写入成长存档。
class FeedingAnimation {
 public:
  // event 在一代内唯一。相同快照继续同一动画，过期快照不会重新撒食。
  void update(uint64_t epoch, uint64_t event, uint64_t atMs, uint64_t now,
              const std::array<FeedingFish, kFish> &candidates);
  FoodPellet *target(uint64_t batch, unsigned index, const FishMotion &motion);
  const std::array<FoodPellet, 12> &pellets() const { return pellets_; }

 private:
  uint64_t epoch_ = 0, event_ = 0;
  struct Hunter {
    uint64_t batch = 0;
    unsigned index = 0;
    int target = -1;
  };
  std::array<Hunter, 3> hunters_{};
  std::array<FoodPellet, 12> pellets_{};
};

}  // namespace reef

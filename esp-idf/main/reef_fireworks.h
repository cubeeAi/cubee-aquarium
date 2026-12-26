#pragma once
#include <cstdint>
#include "reef_raq.h"

namespace reef {
// 同一渲染任务在条带提交前准备一次，按扫描线索引所有可见光点。
// 不保存整幅 RGB 帧，也不把粒子状态写入鱼场存档。
class Fireworks {
 public:
  // 换景会全屏刷新，故可直接丢弃旧脏区和计时基准。
  void reset(uint64_t now) { start = now; count = 0; }
  void prepare(const Raq &scene, uint64_t now, uint16_t (&grid)[15]);
  void draw(int y, int left, int right, uint16_t *row) const;
 private:
  // 每条尾迹以同一轨迹的历史时刻采样。先提交亮芯，预算耗尽只裁掉远端余烬。
  struct Point { uint16_t color, next; uint8_t x, y; };
  static constexpr int capacity = 768;
  Point points[capacity];
  uint16_t head[240], count = 0;
  uint64_t start = 0;
  void emit(int x, int y, uint16_t color, int brightness);
};

// 以现有水光的 120×120 A4 布局生成一个 16 行条带，沿用相同的关键帧插值。
void fireworkLight(int key, int band, uint8_t (&rows)[8][60]);
}

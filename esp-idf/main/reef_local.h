#pragma once

#include "reef_farm.h"
#include "nvs.h"

namespace reef::local {

// 仅由屏幕任务拥有。复用联网版的画面和体长算法，不创建云端批次、回执或网络任务。
// 鱼种和摆件在启动时确定，巡游过程中只改变成长基线，不反复装载精灵。
class Tank {
 public:
  // NVS 故障只影响进度保存。素材不完整则拒绝启动，绝不格式化原有分区。
  bool prepare(uint64_t now);
  // now 为开机后的单调毫秒，同帧串口与双击使用相同时间，避免重复结算。
  void tick(uint64_t now);
#if REEF_WEB
  // 仅官网本地包编入该协议。屏幕线程串行处理，外部调用者只借用本次命令。
  std::string usb(const std::string &cmd, uint64_t now);
#endif
  void feed(uint64_t now);
  // 保存失败保留待写标记，调用方据此取消主动重启。
  bool checkpoint(uint64_t now);
  void report(uint64_t now) const;

  std::shared_ptr<Frame> frame;
  std::shared_ptr<farm::Visual> visual;

 private:
  // 进度只保存在 reef_local 命名空间。句柄随主任务常驻，无需每帧开关。
  nvs_handle_t storage = 0;
  bool writable = false;
  bool dirty = false;
  uint64_t lastAttempt = 0;

#if REEF_WEB
  struct Slot { std::string key; unsigned id; };
  // 活动槽直到下一次成功提交都不可复用，暂存槽在下次 BEGIN 前失效。
  std::vector<Slot> active, pending;
  std::string current, uploadKey;
  FILE *output = nullptr;
  unsigned expected = 0, received = 0, slotId = 0;
  bool editing = false;
  uint64_t lastPacket = 0;
  void cancelUpload();
  void restoreLayout(uint64_t now);
  bool compose(const std::string &layout, bool restoring, uint64_t now);
  bool loadPlacement(std::string path, const std::string &key, unsigned kind, int x, int y,
                     Frame &next, farm::Visual &school);
#endif
  // 保存最近两缸的鱼龄。旧的六项记录仍能按原长度读取。
  struct Age { char key[84]; uint32_t ms; };
  static_assert(sizeof(Age) == 88);
#if REEF_WEB
  Age ages[2*kFish]{};
#else
  Age ages[kFish]{};
#endif
  void restoreAge(farm::Batch &batch);
  void restore();
  void advance(uint64_t now, bool feeding);
};
}  // namespace reef::local

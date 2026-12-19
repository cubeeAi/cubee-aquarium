#pragma once
#include <cstdint>

namespace m2 {
// 手势提示和公共配网服务互斥占屏，网络任务只向显示端提供状态和剩余秒数。
enum class SetupHint : uint8_t { None, One, Two, Opening=4, Hotspot, Connecting, Saved, Failed };
struct SetupScreen {
    SetupHint hint=SetupHint::None;
    uint16_t seconds=0;
};

// 调用方提供 240×16 的 RGB565 缓冲，top 为 0 到 224 之间的 16 倍数。
void renderSetupBand(const SetupScreen &screen,int top,uint16_t *pixels);
} // namespace m2

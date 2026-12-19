#pragma once

#include <cstdint>
#include <cstdlib>

namespace m2 {
// QMI8658C 在 ±4g 档每 g 为 8192。用缓慢跟随的重力向量滤掉安装姿态，
// 统计同一小段时间里反复换向的加速度。单次敲击或拿起后放下不会直接触发。
class ShakeDetector {
 public:
    // 诊断只记录变化峰值、有效反转和触发总数，便于核对低幅度摇动，不保存轨迹。
    float takePeak() { const float value=maxPower; maxPower=0; return value; }
    uint32_t reversals() const { return changes; }
    uint32_t events() const { return starts; }
    bool update(uint32_t now, int16_t x, int16_t y, int16_t z) {
        const uint32_t dt = now - sampleAt;
        sampleAt = now;
        if (!initialized || dt > 200) {
            initialized = true;
            gx = x; gy = y; gz = z;
            turns = 0; peak = 0; shaking = false;
            return false;
        }
        const float dx = x - gx, dy = y - gy, dz = z - gz;
        const float follow = dt / (220.f + dt);
        gx += dx * follow; gy += dy * follow; gz += dz * follow;
        if (now - lastTurn > 440) {
            turns = 0; peak = 0; shaking = false;
        }
        // 轻摇也能触发，防误触由连续换向和时长共同保证。
        constexpr float threshold = .095f * 8192.f;
        const float power = dx*dx + dy*dy + dz*dz;
        if (power > maxPower) maxPower=power;
        if (power < threshold*threshold) return shaking;

        const float dot = dx*px + dy*py + dz*pz;
        // 相邻峰夹角超过 120 度才算反向。最短间隔排除短促的机械振铃。
        if (!peak) {
            first = lastTurn = now;
        } else if (dot < 0 && 4*dot*dot > peak*power) {
            if (now - lastTurn < 65) return shaking;
            lastTurn = now;
            ++changes;
            if (turns < 3) ++turns;
            if (!shaking && turns >= 3 && now - first >= 300) {
                ++starts;
                shaking = true;
            }
        } else if (power <= peak || dot <= 0) {
            return shaking;
        }
        px = dx; py = dy; pz = dz; peak = power;
        return shaking;
    }

 private:
    float gx=0, gy=0, gz=0, px=0, py=0, pz=0, peak=0;
    uint32_t sampleAt=0, first=0, lastTurn=0;
    float maxPower=0;
    uint32_t changes=0, starts=0;
    unsigned turns=0;
    bool initialized=false, shaking=false;
};

// 同一加速度计按 500 Hz 采样。相邻样本的最大轴差用于识别短冲击，
// 刻意避开摇晃检测使用的低频重力偏移。所有时间差按无符号毫秒计，允许回绕。
// 双击需要等待下一下，五连敲达到门槛即确认。后续敲击留在同一组，不再触发。
enum class TapAction : uint8_t { None, Feed, Setup };

class TapDetector {
 public:
    // 时间相减使用无符号毫秒。只记录同一次冲击首次过门槛的样本，
    // 较弱的前沿不会抢先把后续峰值判成回弹。断采和摇晃清空未确认的计数。
    TapAction update(uint32_t now, int delta, bool shaking) {
        const uint32_t gap = now - previous;
        previous = now;
        if (!initialized || gap > 20 || shaking) {
            initialized = true;
            count = 0;
            peakAt = now;
            if (shaking) { recovering = true; shakeAt = now; }
            return TapAction::None;
        }
        if (recovering && now - shakeAt < 1350) return TapAction::None;
        recovering = false;
        if (cooling && now - fedAt >= 1200) cooling = false;

        // 第三下后屏幕已提示配网，多留一点时间让人看清提示再接着敲。
        // 只有恰好两下会结算喂食。五下以上整组锁定，直到停手。
        TapAction action = TapAction::None;
        const uint32_t window = count >= 3 ? 850 : 500;
        if (count && now - lastAt > window) {
            if (count == 2 && !cooling) {
                action = TapAction::Feed;
                cooling = true;
                fedAt = now;
            }
            count = 0;
        }
        // 以约 85 mg 的轴差识别轻敲，独立冲击间要留出 32 ms 无峰值的间隔。
        // 同一次敲击的连续振铃不延长组内计时，也不重复计数。
        if (delta >= 700) {
            const bool quiet = now - peakAt >= 32;
            peakAt = now;
            if (quiet && (!count || now - lastAt >= 100)) {
                ++hits;
                lastAt = now;
                if (count < 5 && ++count == 5) return TapAction::Setup;
            }
        }
        return action;
    }
    uint32_t taps() const { return hits; }
    uint8_t streak() const { return count; }

 private:
    uint32_t previous=0, peakAt=0, lastAt=0, shakeAt=0, fedAt=0, hits=0;
    uint8_t count=0;
    bool initialized=false, recovering=false, cooling=false;
};

// 只跨任务传递剩余敲击提示和一次性动作，采样任务不访问网络。
struct Motion {
    bool shaking=false, feed=false, setup=false;
    uint8_t streak=0;
    uint32_t tapAt=0;
};
void initMotion();
Motion takeMotion();
void reportMotion();
}  // namespace m2

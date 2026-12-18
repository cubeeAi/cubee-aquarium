#pragma once

#include <cstdint>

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
class TapDetector {
 public:
    // delta 为相邻两次读数中变化最大的轴，单位与 ShakeDetector 相同。
    bool update(uint32_t now, int delta, bool shaking) {
        const uint32_t gap = now - previous;
        previous = now;
        if (!initialized || gap > 20 || shaking) {
            initialized = true;
            waiting = paired = false;
            noisyAt = now;
            if (shaking) { recovering = true; shakeAt = now; }
            return false;
        }
        if (recovering && now - shakeAt < 1350) return false;
        recovering = false;
        if (cooling && now - fedAt < 1200) return false;
        cooling = false;

        // 连续振铃只取第一下。两次独立冲击之间须有一段平静，便于排除碰撞回弹。
        const bool quiet = now - noisyAt >= 32;
        if (delta >= 300) noisyAt = now;
        if (waiting && now - firstAt > 500) waiting = false;
        if (quiet && delta >= 900 && !paired) {
            if (!waiting) {
                firstAt = now;
                waiting = true;
                ++hits;
            } else if (now - firstAt >= 100) {
                waiting = false;
                paired = true;
                secondAt = now;
                ++hits;
            }
        }
        // 留出识别持续摇动的时间，期间一旦受惊即丢弃双击，停摇后不补投。
        if (!paired || now - secondAt < 320) return false;
        paired = false;
        if (!quiet || delta >= 300) return false;
        cooling = true;
        fedAt = now;
        return true;
    }
    uint32_t taps() const { return hits; }

 private:
    uint32_t previous=0, noisyAt=0, firstAt=0, secondAt=0, shakeAt=0, fedAt=0, hits=0;
    bool initialized=false, waiting=false, paired=false, recovering=false, cooling=false;
};

// LC3 独立采样，画面任务只取当前受惊状态和一次性的双击事件。
struct Motion { bool shaking=false, feed=false; };
void initMotion();
Motion takeMotion();
void reportMotion();
}  // namespace m2

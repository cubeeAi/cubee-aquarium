#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>

namespace m2 {
// 判断加速度数据是否仍在刷新，不依赖鱼缸的摆放角度或动作幅度。
// 只有连续读到完全相同的三轴原始值才累计时间，长调度间隔不算冻结。
class MotionWatchdog {
 public:
    enum class Status { Waiting, Active, Frozen };
    static constexpr uint32_t timeoutMs = 500;

    // 每次重配传感器后重新建立基线，至少看到一次真实变化才允许识别手势。
    Status update(uint32_t now, int16_t x, int16_t y, int16_t z) {
        const uint32_t gap = now - previous;
        previous = now;
        if (!initialized || x != lastX || y != lastY || z != lastZ) {
            active = initialized;
            initialized = true;
            lastX = x; lastY = y; lastZ = z;
            unchanged = 0;
        } else if (gap > 20) {
            unchanged = 0;
        } else {
            unchanged += gap;
            if (unchanged >= timeoutMs) return Status::Frozen;
        }
        return active ? Status::Active : Status::Waiting;
    }

 private:
    uint32_t previous=0, unchanged=0;
    int16_t lastX=0, lastY=0, lastZ=0;
    bool initialized=false, active=false;
};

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

// 双击等待停手，五连敲达到门槛即确认。后续敲击留在同一组，不再触发。
enum class TapAction : uint8_t { None, Feed, Setup };

class TapDetector {
 public:
    // 与摇晃检测共用三轴原始值，按 500 Hz 输入。断采重建重力方向，
    // 摇晃及恢复期仍跟踪基线，但不能把这段时间的冲击带入下一组。
    TapAction update(uint32_t now, int16_t x, int16_t y, int16_t z, bool shaking) {
        const int16_t axes[] = {x, y, z};
        const uint32_t gap = now - previous;
        previous = now;
        impulse = 0;
        if (!initialized || gap > 20) {
            initialized = true;
            for (int i=0; i<3; ++i) gravity[i] = recent[i] = last[i] = axes[i];
            count = 0;
            pending = false;
            vibration = 0;
            peakAt = now;
        }
        if (shaking) { recovering = true; shakeAt = now; }
        if (recovering && now - shakeAt >= 1350) recovering = false;
        const bool hit = detectImpact(now, gap, axes);
        if (recovering) {
            count = 0;
            return TapAction::None;
        }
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
        if (hit && (!count || now - lastAt >= minInterval)) {
            ++hits;
            lastAt = now;
            if (count < 5 && ++count == 5) return TapAction::Setup;
        }
        return action;
    }
    int delta() const { return impulse; }
    uint32_t rejected() const { return rejectedHits; }
    uint32_t taps() const { return hits; }
    uint8_t streak() const { return count; }

 private:
    static constexpr uint32_t minInterval = 100;

    // 短周期跟踪机身运动，长周期估计安装姿态。比较冲击前和余振后的
    // 两条基线，拦住横移中夹杂的竖直颠簸，也能识别从静止突然起步。
    bool moving() const {
        constexpr float limit = .040f * 8192.f;
        float offset = 0;
        for (int i=0; i<3; ++i) {
            const float d = recent[i] - gravity[i];
            offset += d*d;
        }
        return offset > limit*limit;
    }

    // 棱镜朝上时板载 Z 轴也可能是斜的。沿重力方向统计短冲击的能量，
    // 避免把横移急停或桌面摩擦当成敲击。回弹只延长静默期，不重开窗口。
    bool detectImpact(uint32_t now, uint32_t gap, const int16_t *axes) {
        int diff[3];
        for (int i=0; i<3; ++i) {
            diff[i] = int(axes[i]) - last[i];
            last[i] = axes[i];
            impulse = std::max(impulse, std::abs(diff[i]));
        }
        if (recovering) pending = false;
        // 托盘摩擦的正负振动会在三轴均值里相互抵消。单独跟踪轴差的均方值，
        // 用冲击前的背景判断是否静稳，当前样本不能把它自己判成干扰。
        constexpr float noiseLimit = .017f * 8192.f;
        const bool noisy = vibration > noiseLimit * noiseLimit;
        // 沿用两击间最短间隔让余振衰减。两击之间即使没有大峰值，
        // 连续摩擦或搬动也必须撤销未完成的动作，避免跨移动拼成五连敲。
        if (!pending && count && now - lastAt >= minInterval && (noisy || moving())) count = 0;
        if (impulse >= 700) {
            if (!pending && !recovering && now - peakAt >= 32) {
                pending = true;
                onset = now;
                inMotion = noisy || moving();
                power = projected = 0;
                samples = 0;
            }
            peakAt = now;
        }
        const float fast = gap / (16.f + gap);
        const float slow = gap / (220.f + gap);
        // 与短周期基线共用 16 ms 时间常数。限幅只用于背景估计，
        // 保留原始冲击强度和方向，避免一次重敲压住下一次正常敲击。
        const float noise = std::min(float(impulse), .040f * 8192.f);
        vibration += (noise * noise - vibration) * fast;
        for (int i=0; i<3; ++i) {
            recent[i] += (axes[i] - recent[i]) * fast;
            if (!pending) gravity[i] += (axes[i] - gravity[i]) * slow;
        }
        if (!pending) return false;

        // 观察 24 ms，期间冻结重力方向。用能量占比判断方向，无需开方，
        // 不让受调度延迟影响的少量孤立读数直接决定是否配网。
        float dot = 0;
        for (int i=0; i<3; ++i) {
            dot += diff[i] * gravity[i];
            power += float(diff[i]) * diff[i];
        }
        projected += dot * dot;
        ++samples;
        if (now - onset < 24) return false;
        pending = false;

        float norm = 0;
        for (float v : gravity) norm += v*v;
        if (inMotion || moving()) {
            // 清掉位移前的未决手势，防止搬动前后的敲击拼成一组。
            count = 0;
        } else if (samples >= 6 && norm > 0 && projected >= .55f * norm * power) {
            return true;
        }
        ++rejectedHits;
        return false;
    }

    int16_t last[3]{};
    float gravity[3]{}, recent[3]{}, power=0, projected=0, vibration=0;
    int impulse=0;
    unsigned samples=0;
    uint32_t onset=0, rejectedHits=0;
    uint32_t previous=0, peakAt=0, lastAt=0, shakeAt=0, fedAt=0, hits=0;
    uint8_t count=0;
    bool initialized=false, recovering=false, cooling=false, pending=false, inMotion=false;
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

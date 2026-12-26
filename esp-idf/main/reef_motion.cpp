#include "reef_shake.h"
#include <algorithm>
#include <cmath>
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/i2c_master.h"
#include "esp_log.h"

namespace m2 {
namespace {
constexpr char tag[] = "reef_imu";
constexpr int timeoutMs = 8;
i2c_master_bus_handle_t bus = nullptr;
i2c_master_dev_handle_t imu = nullptr;
// 采样任务独占 I2C。临界区只交换小型快照，不做总线读写或打印。
portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
struct Snapshot {
    Motion motion;
    bool ready=false;
    int16_t axes[3]{};
    uint32_t samples=0, turns=0, events=0, taps=0, rejected=0, doubles=0, feedAt=0;
    uint32_t retries=0, readErrors=0, stalls=0, gapMs=0;
    int impulse=0;
    float peak=0;
} state;

// 载板上已有 2.2k 上拉。只开加速度计，摇晃和敲击共用同一组三轴读数。
esp_err_t configure() {
    i2c_master_bus_config_t cfg{};
    cfg.i2c_port = I2C_NUM_0;
    cfg.sda_io_num = GPIO_NUM_2;
    cfg.scl_io_num = GPIO_NUM_8;
    cfg.clk_source = I2C_CLK_SRC_DEFAULT;
    cfg.glitch_ignore_cnt = 7;
#if REEF_LOCAL
    // 空接时让总线保持空闲。实际接传感器仍应配外部上拉。
    cfg.flags.enable_internal_pullup = true;
#endif
    // 本任务终生独占同一对句柄。瞬时故障只复位总线和重配传感器，不叠加设备或采样任务。
    esp_err_t rc = bus ? i2c_master_bus_reset(bus) : i2c_new_master_bus(&cfg, &bus);
    if (rc != ESP_OK) return rc;
    i2c_device_config_t dev{};
    dev.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    dev.device_address = 0x6a;
    dev.scl_speed_hz = 400000;
    rc = i2c_master_probe(bus, dev.device_address, timeoutMs);
    if (rc != ESP_OK) return rc;
    if (!imu) {
        rc = i2c_master_bus_add_device(bus, &dev, &imu);
        if (rc != ESP_OK) return rc;
    }
    const uint8_t reg = 0;
    uint8_t who = 0;
    rc = i2c_master_transmit_receive(imu, &reg, 1, &who, 1, timeoutMs);
    if (rc != ESP_OK) return rc;
    if (who != 0x05) return ESP_ERR_INVALID_RESPONSE;
    // 先停采，设地址递增、小端、±4g / 500Hz，最后只打开加速度计。
    constexpr uint8_t setup[][2] = {{0x08,0}, {0x02,0x40}, {0x03,0x14}, {0x08,1}};
    for (const auto &pair : setup) {
        rc = i2c_master_transmit(imu, pair, sizeof(pair), timeoutMs);
        if (rc != ESP_OK) return rc;
    }
    return ESP_OK;
}

// 正常启动和首次冻结只按原顺序停采再配置。重配后仍冻结才向已识别的
// QMI8658C 发送复位命令（手册 5.9），将退避时间留给芯片完成复位。
esp_err_t resetSensor() {
    constexpr uint8_t reset[] = {0x60, 0xb0};
    return i2c_master_transmit(imu, reset, sizeof(reset), timeoutMs);
}

// 短促的敲击可能完全落在两帧之间。每 2 毫秒读取一次，摇晃按原来的帧率量级取样。
// 遇到 I2C 阻塞或调度延迟时跳过错失的周期，避免连续补读同一份数据。
// 卡死与 I2C 访问超时分别统计，避免把一次通信异常误报为数据冻结。
esp_err_t sampleUntilError(bool &stalled) {
    // 重连时保留本次开机的累计计数，不继承断采前的重力、未配对敲击和受惊状态。
    portENTER_CRITICAL(&lock);
    const uint32_t turns = state.turns, events = state.events, taps = state.taps, rejected = state.rejected;
    portEXIT_CRITICAL(&lock);
    uint32_t previousAt = 0;
    bool first = true;
    MotionWatchdog watchdog;
    ShakeDetector detector;
    TapDetector tap;
    uint32_t sampledAt = 0;
    int16_t axes[3]{};
    unsigned failures = 0;
    bool shaking = false;
    TickType_t wake = xTaskGetTickCount();
    constexpr TickType_t period = pdMS_TO_TICKS(2);
    static_assert(period > 0, "LC3 needs a 2 ms sampling period");
    for (;;) {
        if (xTaskDelayUntil(&wake, period) == pdFALSE) wake = xTaskGetTickCount();
        constexpr uint8_t start = 0x35;
        uint8_t raw[6];
        const esp_err_t rc = i2c_master_transmit_receive(imu, &start, 1, raw, sizeof(raw), timeoutMs);
        if (rc != ESP_OK) {
            portENTER_CRITICAL(&lock);
            ++state.readErrors;
            portEXIT_CRITICAL(&lock);
            if (++failures < 3) continue;
            return rc;
        }
        failures = 0;
        const uint32_t now = esp_timer_get_time()/1000;
        for (int i=0; i<3; ++i)
            axes[i] = int16_t(raw[2*i] | (uint16_t(raw[2*i+1]) << 8));
        const auto status = watchdog.update(now, axes[0], axes[1], axes[2]);
        if (status == MotionWatchdog::Status::Frozen) {
            stalled = true;
            portENTER_CRITICAL(&lock);
            std::copy_n(axes, 3, state.axes);
            portEXIT_CRITICAL(&lock);
            return ESP_ERR_TIMEOUT;
        }
        if (status == MotionWatchdog::Status::Waiting) continue;
        if (first || now - sampledAt >= 32) {
            sampledAt = now;
            const bool active = detector.update(now, axes[0], axes[1], axes[2]);
            if (active != shaking)
                ESP_LOGI(tag, "shake=%d turns=%u", int(active), unsigned(turns+detector.reversals()));
            shaking = active;
        }
        const auto action = tap.update(now, axes[0], axes[1], axes[2], shaking);
        const float peak = detector.takePeak();
        portENTER_CRITICAL(&lock);
        if (!first) {
            state.impulse = std::max(state.impulse, tap.delta());
            state.gapMs = std::max(state.gapMs, now-previousAt);
        }
        state.ready = true;
        ++state.samples;
        std::copy_n(axes, 3, state.axes);
        state.peak = std::max(state.peak, peak);
        state.turns = turns + detector.reversals();
        state.events = events + detector.events();
        state.taps = taps + tap.taps();
        state.rejected = rejected + tap.rejected();
        state.motion.shaking = shaking;
        // 只在计数变化时记录采样时间。日志由显示任务输出，不在 2 ms 采样中打印。
        if (state.motion.streak != tap.streak()) {
            state.motion.streak = tap.streak();
            state.motion.tapAt = now;
        }
        if (action == TapAction::Setup) state.motion.setup = true;
        if (shaking || action == TapAction::Setup) state.motion.feed = false;
        if (action == TapAction::Feed) {
            ++state.doubles;
            state.motion.feed = true;
            state.feedAt = now;
        }
        portEXIT_CRITICAL(&lock);
        if (first) ESP_LOGI(tag, "QMI8658C ready WHO_AM_I=0x05 data=fresh tap=on");
        first = false;
        previousAt = now;
    }
}

// 读错和数据冻结都只重启本任务里的传感器。持续冻结时不会发布 ready，
// 因而能沿用初始化失败的退避，避免不断复位。LCD、网络和养成照常运行。
void sampleMotion(void *) {
    unsigned retryMs = 1000;
    bool reconfigured = false;
    for (;;) {
        bool stalled = false;
        esp_err_t rc = configure();
#if REEF_LOCAL
        // DIY 板可不焊 IMU。只在首次采样前作有界探测，已工作的传感器仍按原策略恢复。
        if (rc != ESP_OK && !state.samples && state.retries >= 2) {
            ESP_LOGW(tag, "IMU unavailable, continuing without gestures: %s", esp_err_to_name(rc));
            if (imu && i2c_master_bus_rm_device(imu) == ESP_OK) imu = nullptr;
            if (bus && !imu && i2c_del_master_bus(bus) == ESP_OK) bus = nullptr;
            vTaskDelete(nullptr);
            return;
        }
#endif
        if (rc == ESP_OK) {
            // 刚开采时寄存器还可能全零，等首批数据稳定后再建立重力基线。
            vTaskDelay(pdMS_TO_TICKS(50));
            rc = sampleUntilError(stalled);
        }
        portENTER_CRITICAL(&lock);
        const bool sampled = state.ready;
        state.ready = false;
        state.motion = {};
        if (stalled) ++state.stalls;
        ++state.retries;
        const auto stalls = state.stalls;
        portEXIT_CRITICAL(&lock);
        if (sampled) {
            retryMs = 1000;
            reconfigured = false;
        }
        if (stalled) {
            ESP_LOGW(tag, "motion stalled unchanged_ms=%u stalls=%u retry_ms=%u",
                     unsigned(MotionWatchdog::timeoutMs), unsigned(stalls), retryMs);
            if (reconfigured) {
                const esp_err_t result = resetSensor();
                ESP_LOGW(tag, "QMI8658C soft reset: %s", esp_err_to_name(result));
            }
            reconfigured = !reconfigured;
        } else {
            ESP_LOGW(tag, "motion %s failed: %s retry_ms=%u",
                     sampled ? "read" : "init", esp_err_to_name(rc), retryMs);
        }
        vTaskDelay(pdMS_TO_TICKS(retryMs));
        retryMs = std::min(30000u, retryMs*2);
    }
}
}  // namespace

// 将总线初始化和故障恢复均交给唯一采样任务，不在显示线程等待传感器。
void initMotion() {
    if (xTaskCreate(sampleMotion, "reef_imu", 4096, nullptr, 3, nullptr) != pdPASS)
        ESP_LOGE(tag, "motion task creation failed");
}

// 丢弃换景或长时间阻塞期间积压的敲击，事件只允许消费一次。
Motion takeMotion() {
    portENTER_CRITICAL(&lock);
    Motion result = state.motion;
    const uint32_t at = state.feedAt;
    state.motion.feed = false;
    state.motion.setup = false;
    portEXIT_CRITICAL(&lock);
    if (result.feed && uint32_t(esp_timer_get_time()/1000) - at > 200) {
        result.feed = false;
        ESP_LOGI(tag, "double tap ignored: stale");
    }
    return result;
}

// 串口按需读取两次查询之间的重力偏移峰值和瞬时冲击峰值，单位均为 mg。
void reportMotion() {
    portENTER_CRITICAL(&lock);
    const Snapshot s = state;
    state.peak = 0;
    state.impulse = 0;
    state.gapMs = 0;
    portEXIT_CRITICAL(&lock);
    ESP_LOGI(tag, "ready=%d samples=%u xyz=%d,%d,%d peak_mg=%d turns=%u events=%u active=%d "
             "impulse_mg=%d taps=%u doubles=%u rejected=%u gap_ms=%u read_errors=%u retries=%u stalls=%u",
             int(s.ready), unsigned(s.samples), int(s.axes[0]), int(s.axes[1]), int(s.axes[2]),
             int(std::sqrt(s.peak)*1000.f/8192.f), unsigned(s.turns), unsigned(s.events),
             int(s.motion.shaking), s.impulse*1000/8192, unsigned(s.taps), unsigned(s.doubles),
             unsigned(s.rejected), unsigned(s.gapMs), unsigned(s.readErrors), unsigned(s.retries), unsigned(s.stalls));
}
}  // namespace m2

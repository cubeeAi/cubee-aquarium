#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

extern "C" {
#include "cJSON.h"
}

namespace mqtt_protocol {

constexpr size_t kMaxMessageBytes = 8192;
constexpr size_t kCommandCacheSize = 12;
constexpr size_t kMaxPendingCommands = 4;
using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;

// 构造仅使用 TLS 的连接地址；迁移已知旧入口，非法主机、端口或其他 1883 入口返回空字符串。
std::string tls_broker_uri(const std::string &host, int port);
// 构造设备的 Cubee Topic 前缀；身份包含分隔符、通配符或空白时返回空字符串。
std::string topic_base(const std::string &device_id);
// 判断普通设备命令；OTA 使用独立持久化接单路径，天气服务仅允许设备主动调用云端。
bool supported_command(const std::string &type);
// 校验无参数服务的载荷；允许省略或空对象，拒绝数组、null、错误类型及未知参数。
bool empty_service_payload(const cJSON *payload);
// 严格解析完整 JSON 对象；拒绝尾随内容和嵌入 NUL，返回值自动释放 cJSON。
Json parse_object(const std::string &message);
// 校验下行公共字段；ts 接受平台十进制秒数字符串和旧版整数，不依赖设备墙钟。
bool valid_envelope(cJSON *root);
// 读取亮度百分比；仅接受 0～100 的 JSON 整数，失败时不修改输出值。
bool read_percent(cJSON *item, int *value);

enum class ReceiveState { Incomplete, Complete, Rejected };

// 组装 ESP-MQTT 分片，限制内存占用；只在 MQTT 回调任务使用，不共享可变接收缓冲。
class MessageAssembler {
public:
    // 接收一个连续分片；首片必须携带 Topic，只有 Complete 时才能读取完整消息。
    ReceiveState append(const char *topic, size_t topic_size, const char *data,
                        size_t data_size, size_t offset, size_t total_size);
    // 清理断线或非法分片留下的半包，防止后续连接继续使用旧数据。
    void reset();
    // 返回已组装 Topic；引用有效期截至下一次 append/reset。
    const std::string &topic() const { return topic_; }
    // 返回已组装载荷；引用有效期截至下一次 append/reset。
    const std::string &message() const { return message_; }

private:
    std::string topic_;
    std::string message_;
    size_t expected_size_ = 0;
};

enum class AdmissionState { Accepted, Replay, Busy };
// 表示接单判定及应重放的原始回执，不暴露缓存内部对象。
struct Admission {
    AdmissionState state = AdmissionState::Busy;
    std::string ack;
};

// 在 MQTT 回调与主循环业务 worker 之间串行交接命令，缓存接单及最终回执供重投复用。
class CommandInbox {
public:
    // 预留命令位置；重复 reqId 返回既有回执，容量满返回 Busy 且不记住该请求。
    Admission reserve(const std::string &req_id, const std::string &message,
                      const std::string &accepted_ack);
    // 接单回执进入 MQTT outbox 后开放执行，保证最终回执不会抢在 ACCEPTED 之前。
    void activate(const std::string &req_id);
    // 按接收顺序取出命令，并可输出其 reqId；空字符串表示没有已接单任务。
    std::string take(std::string *req_id = nullptr);
    // 缓存任务最终回执并释放在途名额；重连不会清空已完成结果。
    void complete(const std::string &req_id, const std::string &ack);
    // 已接单的任务在最终回执生成前阻止 OTA 占用设备。
    bool pending();

private:
    enum class State { Empty, Reserved, Queued, Executing, Finished };
    // 保存命令在本次启动中的生命周期；执行中的记录不允许被缓存替换。
    struct Record {
        std::string req_id;
        std::string message;
        std::string ack;
        State state = State::Empty;
        uint64_t order = 0;
    };
    std::mutex mutex_;
    std::array<Record, kCommandCacheSize> records_ = {};
    uint64_t next_order_ = 0;
};

} // namespace mqtt_protocol

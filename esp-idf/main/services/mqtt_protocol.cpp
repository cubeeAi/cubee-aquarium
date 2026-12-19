#include "services/mqtt_protocol.h"
#include "services/bounded_json.h"

#include <cmath>
#include <utility>

namespace mqtt_protocol {

std::string tls_broker_uri(const std::string &host, int port)
{
    // 旧只读 NVS 保留设备身份，仅在内存中将已知明文入口迁移为带域名校验的正式入口。
    if ((host == "43.153.134.2" || host == "mqtt.cubee.chat") && port == 1883) {
        return "mqtts://mqtt.cubee.chat:8883";
    }
    if (host.empty() || host.size() > 253 || port <= 0 || port > 65535 || port == 1883) {
        return {};
    }
    // NVS 字段只接收主机名或 IPv4，拒绝 URI、用户信息和路径，避免改变连接目标及传输方式。
    for (unsigned char ch : host) {
        if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9') || ch == '-' || ch == '.')) {
            return {};
        }
    }
    return "mqtts://" + host + ":" + std::to_string(port);
}

std::string topic_base(const std::string &device_id)
{
    if (device_id.empty() || device_id.size() > 128) {
        return {};
    }
    for (unsigned char ch : device_id) {
        if (ch <= 32 || ch == 127 || ch == '/' || ch == '+' || ch == '#') {
            return {};
        }
    }
    return "cubee/" + device_id;
}

bool supported_command(const std::string &type)
{
    return type == "reboot" || type == "enterConfigMode" || type == "applySceneComposition";
}

// 无参数服务只接受缺省或空对象，避免将用户误传的 Wi-Fi 或凭据当成配置修改。
bool empty_service_payload(const cJSON *payload)
{
    return payload == nullptr || (cJSON_IsObject(payload) && payload->child == nullptr);
}

Json parse_object(const std::string &message)
{
    if (message.empty() || message.size() > kMaxMessageBytes ||
        message.find('\0') != std::string::npos) {
        return Json(nullptr, cJSON_Delete);
    }
    // 先做有界严格解析，拒绝重复键、转义 NUL 和深层嵌套，再使用数值 cJSON 供属性校验。
    Json checked(reef_bounded_json_parse(message.data(), message.size()), cJSON_Delete);
    if (!checked) return Json(nullptr, cJSON_Delete);
    checked.reset();
    Json root(cJSON_ParseWithLengthOpts(message.c_str(), message.size() + 1, nullptr, true), cJSON_Delete);
    if (!cJSON_IsObject(root.get())) {
        root.reset();
    }
    return root;
}

bool valid_envelope(cJSON *root)
{
    const cJSON *schema = cJSON_GetObjectItemCaseSensitive(root, "schemaVersion");
    const cJSON *type = cJSON_GetObjectItemCaseSensitive(root, "type");
    const cJSON *req_id = cJSON_GetObjectItemCaseSensitive(root, "reqId");
    const cJSON *ts = cJSON_GetObjectItemCaseSensitive(root, "ts");
    if (!cJSON_IsNumber(schema) || schema->valuedouble != 1 ||
        !cJSON_IsString(type) || type->valuestring == nullptr ||
        !cJSON_IsString(req_id) || req_id->valuestring == nullptr) {
        return false;
    }
    const std::string type_value = type->valuestring;
    const std::string req_value = req_id->valuestring;
    if (type_value.empty() || type_value.size() > 64 || req_value.empty() || req_value.size() > 128) {
        return false;
    }
    if (cJSON_IsNumber(ts)) {
        return std::isfinite(ts->valuedouble) && ts->valuedouble >= 0 &&
               ts->valuedouble <= 9007199254740991.0 && std::floor(ts->valuedouble) == ts->valuedouble;
    }
    if (!cJSON_IsString(ts) || ts->valuestring == nullptr) {
        return false;
    }
    const std::string value = ts->valuestring;
    if (value.empty() || value.size() > 19 ||
        (value.size() == 19 && value > "9223372036854775807")) {
        return false;
    }
    return value.find_first_not_of("0123456789") == std::string::npos;
}

bool read_percent(cJSON *item, int *value)
{
    if (value == nullptr || !cJSON_IsNumber(item) || !std::isfinite(item->valuedouble) ||
        item->valuedouble < 0 || item->valuedouble > 100 ||
        std::floor(item->valuedouble) != item->valuedouble) {
        return false;
    }
    *value = static_cast<int>(item->valuedouble);
    return true;
}

ReceiveState MessageAssembler::append(const char *topic, size_t topic_size, const char *data,
                                      size_t data_size, size_t offset, size_t total_size)
{
    if (offset == 0) {
        reset();
        if (topic == nullptr || topic_size == 0 || topic_size > 256 ||
            total_size == 0 || total_size > kMaxMessageBytes) {
            return ReceiveState::Rejected;
        }
        topic_.assign(topic, topic_size);
        expected_size_ = total_size;
    }
    if (expected_size_ == 0 || total_size != expected_size_ || offset != message_.size() ||
        data_size == 0 || data == nullptr || offset > total_size || data_size > total_size - offset) {
        reset();
        return ReceiveState::Rejected;
    }
    message_.append(data, data_size);
    return message_.size() == expected_size_ ? ReceiveState::Complete : ReceiveState::Incomplete;
}

void MessageAssembler::reset()
{
    topic_.clear();
    message_.clear();
    expected_size_ = 0;
}

Admission CommandInbox::reserve(const std::string &req_id, const std::string &message,
                               const std::string &accepted_ack)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    Record *available = nullptr;
    size_t pending = 0;
    for (auto &record : records_) {
        if (record.state != State::Empty && record.req_id == req_id) {
            return {AdmissionState::Replay, record.ack};
        }
        if (record.state == State::Reserved || record.state == State::Queued || record.state == State::Executing) {
            ++pending;
        } else if (available == nullptr || record.state == State::Empty ||
                   (available->state != State::Empty && record.order < available->order)) {
            available = &record;
        }
    }
    if (pending >= kMaxPendingCommands || available == nullptr) {
        return {};
    }
    *available = {req_id, message, accepted_ack, State::Reserved, ++next_order_};
    return {AdmissionState::Accepted, accepted_ack};
}

void CommandInbox::activate(const std::string &req_id)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    for (auto &record : records_) {
        if (record.req_id == req_id && record.state == State::Reserved) {
            record.state = State::Queued;
            return;
        }
    }
}

std::string CommandInbox::take(std::string *req_id)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    Record *next = nullptr;
    for (auto &record : records_) {
        if ((record.state == State::Queued || record.state == State::Reserved) &&
            (next == nullptr || record.order < next->order)) {
            next = &record;
        }
    }
    if (next == nullptr || next->state == State::Reserved) {
        return {};
    }
    next->state = State::Executing;
    if (req_id != nullptr) {
        *req_id = next->req_id;
    }
    return std::move(next->message);
}

bool CommandInbox::pending()
{
    const std::lock_guard<std::mutex> lock(mutex_);
    for (const auto &record : records_)
        if (record.state == State::Queued || record.state == State::Executing) return true;
    return false;
}

void CommandInbox::complete(const std::string &req_id, const std::string &ack)
{
    const std::lock_guard<std::mutex> lock(mutex_);
    for (auto &record : records_) {
        if (record.req_id == req_id && record.state == State::Executing) {
            record.ack = ack;
            record.state = State::Finished;
            return;
        }
    }
}

} // namespace mqtt_protocol

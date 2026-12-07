#include "reef_mqtt.h"
#include "reef_network.h"
#include "services/mqtt_protocol.h"
#include "services/network_recovery.h"

#include <atomic>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <deque>

#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "mqtt_client.h"
#include "nvs.h"
#include "nvs_flash.h"

namespace {
using mqtt_protocol::Json;
constexpr char kTag[] = "reef_mqtt";
constexpr char kFactoryPartition[] = "factory_nvs", kFactoryNamespace[] = "factory_cfg";
constexpr uint64_t kMqttRetryMs = 10000;
constexpr std::time_t kEarliestTime = 1700000000;

struct Identity {
  std::string device;
  std::string secret;
  std::string product;
  std::string broker;
  std::string timeHost;
};
struct Incoming {
  bool command;
  std::string payload;
};

Identity identity;
std::string cmdTopic, respTopic, ackTopic, reqTopic;
esp_mqtt_client_handle_t mqtt = nullptr;
std::mutex lock;
deskbuddy_network::ConnectionState session;
mqtt_protocol::MessageAssembler assembler;
mqtt_protocol::CommandInbox commandInbox;
std::deque<Incoming> incoming;
std::atomic<bool> ready{false};
unsigned sessionId = 0;
unsigned sessionObserved = 0;
bool started = false, wasOnline = false, timeService = false;
uint64_t nextStart = 0, notReadySince = 0;
struct ConfigRequest {
  std::string id;
  std::string json;
  uint64_t next = 0;
  unsigned attempts = 0;
} config;
unsigned telemetryInterval = 60;
int rebootMessage = -1, lastPublished = -1;
bool rebootAcked = false;
uint64_t rebootDeadline = 0;
std::string lastRebootAck;

uint64_t nowMs() { return esp_timer_get_time() / 1000; }

// 由 DeskBuddy 工厂分区读取有界字符串，只返回真实内容给传输层。
std::string readString(nvs_handle_t handle, const char *key, size_t limit) {
  size_t length = 0;
  if (nvs_get_str(handle, key, nullptr, &length) != ESP_OK || length < 2 || length > limit + 1)
    return {};
  std::string value(length, '\0');
  if (nvs_get_str(handle, key, value.data(), &length) != ESP_OK) return {};
  value.pop_back();
  return value;
}

std::string field(const cJSON *doc, const char *key) {
  const auto *item = cJSON_GetObjectItemCaseSensitive(doc, key);
  return cJSON_IsString(item) && item->valuestring ? item->valuestring : "";
}

std::string serialize(const cJSON *doc) {
  char *text = doc ? cJSON_PrintUnformatted(doc) : nullptr;
  std::string result = text ? text : "";
  cJSON_free(text);
  return result;
}

std::string makeAck(const std::string &id, bool ok, const char *code, const char *message) {
  Json doc(cJSON_CreateObject(), cJSON_Delete);
  if (!doc || !cJSON_AddNumberToObject(doc.get(), "schemaVersion", 1) ||
      !cJSON_AddStringToObject(doc.get(), "reqId", id.c_str()) ||
      !cJSON_AddBoolToObject(doc.get(), "ok", ok) ||
      !cJSON_AddStringToObject(doc.get(), "code", code) ||
      !cJSON_AddStringToObject(doc.get(), "message", message) ||
      !cJSON_AddNumberToObject(doc.get(), "ts", static_cast<double>(std::time(nullptr)))) return {};
  return serialize(doc.get());
}

// SDK outbox 只负责传输。业务接单、完成和请求重试继续围绕 reqId 处理。
int enqueue(const std::string &topic, const std::string &payload) {
  return mqtt && ready.load() && !payload.empty()
      ? esp_mqtt_client_enqueue(mqtt, topic.c_str(), payload.c_str(), payload.size(), 1, 0, true)
      : -1;
}

void reject(const std::string &id, const char *code, const char *message) {
  if (!id.empty() && id.size() <= 128) enqueue(ackTopic, makeAck(id, false, code, message));
}

bool persistReboot(const std::string &ack) {
  if (ack.empty()) return false;
  nvs_handle_t handle;
  if (nvs_open("reef_mqtt", NVS_READWRITE, &handle) != ESP_OK) return false;
  esp_err_t err = nvs_set_str(handle, "reboot_v1", ack.c_str());
  if (err == ESP_OK) err = nvs_commit(handle);
  nvs_close(handle);
  return err == ESP_OK;
}

void acceptCommand(const std::string &payload) {
  auto doc = mqtt_protocol::parse_object(payload);
  if (!doc) return;
  const std::string id = field(doc.get(), "reqId");
  const std::string type = field(doc.get(), "type");
  if (!mqtt_protocol::valid_envelope(doc.get())) {
    reject(id, "BAD_PAYLOAD", "invalid command envelope");
    return;
  }
  if (!mqtt_protocol::supported_command(type)) {
    reject(id, "UNSUPPORTED_TYPE", "unsupported command for Pocket Reef");
    return;
  }
  if (!mqtt_protocol::empty_service_payload(cJSON_GetObjectItemCaseSensitive(doc.get(), "payload"))) {
    reject(id, "BAD_PAYLOAD", "command accepts no parameters");
    return;
  }
  // 重启后的平台重投也能取得旧回执，避免因 ACK 丢失而执行第二次重启。
  if (type == "reboot" && !lastRebootAck.empty()) {
    auto previous = mqtt_protocol::parse_object(lastRebootAck);
    if (field(previous.get(), "reqId") == id) {
      enqueue(ackTopic, lastRebootAck);
      return;
    }
  }
  if (rebootDeadline) {
    reject(id, "BUSY", "device reboot scheduled");
    return;
  }

  const std::string accepted = makeAck(id, true, "ACCEPTED", "command queued");
  if (accepted.empty()) return;
  const auto admission = commandInbox.reserve(id, payload, accepted);
  if (admission.state == mqtt_protocol::AdmissionState::Busy) {
    reject(id, "BUSY", "command queue full");
  } else if (enqueue(ackTopic, admission.ack) >= 0) {
    commandInbox.activate(id);
  }
}

void executeCommand() {
  if (rebootDeadline) return;
  std::string id;
  const std::string payload = commandInbox.take(&id);
  if (payload.empty()) return;
  auto doc = mqtt_protocol::parse_object(payload);
  const bool reboot = field(doc.get(), "type") == "reboot";
  std::string ack;
  if (reboot) {
    ack = makeAck(id, true, "DONE", "device reboot scheduled");
    if (persistReboot(ack)) lastRebootAck = ack;
    else ack = makeAck(id, false, "INTERNAL_ERROR", "cannot store reboot acknowledgement");
  } else {
    const bool ok = reefOpenProvisioning() == ESP_OK;
    ack = makeAck(id, ok, ok ? "DONE" : "BUSY", ok ? "Wi-Fi setup opened" : "Wi-Fi setup unavailable");
  }
  commandInbox.complete(id, ack);
  if (reboot && !ack.empty() && ack == lastRebootAck) {
    // 回调记录最新 PUBACK。enqueue 在状态锁之外，避免反向等待 MQTT 客户端锁。
    const int messageId = enqueue(ackTopic, ack);
    std::lock_guard<std::mutex> guard(lock);
    rebootMessage = messageId;
    rebootAcked = messageId > 0 && messageId == lastPublished;
    rebootDeadline = nowMs() + 3000;
  } else {
    enqueue(ackTopic, ack);
  }
}

/** 共用 getConfig 请求契约，重试复用同一个请求身份和原始报文。 */
void requestConfig(unsigned currentSession) {
  if (sessionObserved != currentSession) {
    sessionObserved = currentSession;
    if (config.json.empty() || config.attempts >= 3) config = {};
    else config.next = 0; // 网络重连时继续原 getConfig 请求，不重新生成 reqId。
  }
  if (config.id.empty()) {
    char id[32];
    std::snprintf(id, sizeof id, "%08lx%08lx", (unsigned long)esp_random(), (unsigned long)esp_random());
    Json doc(cJSON_CreateObject(), cJSON_Delete);
    if (!doc || !cJSON_AddNumberToObject(doc.get(), "schemaVersion", 1) ||
        !cJSON_AddStringToObject(doc.get(), "reqId", id) ||
        !cJSON_AddStringToObject(doc.get(), "type", "getConfig") ||
        !cJSON_AddNumberToObject(doc.get(), "ts", static_cast<double>(std::time(nullptr))) ||
        !cJSON_AddObjectToObject(doc.get(), "payload")) return;
    config = {id, serialize(doc.get()), 0, 0};
  }
  const uint64_t now = nowMs();
  if (config.attempts < 3 && !config.json.empty() && now >= config.next) {
    ++config.attempts;
    config.next = now + 5000 * config.attempts;
    enqueue(reqTopic, config.json);
  }
}

void acceptConfig(const std::string &payload) {
  auto doc = mqtt_protocol::parse_object(payload);
  if (!doc || config.json.empty() || !mqtt_protocol::valid_envelope(doc.get()) ||
      field(doc.get(), "reqId") != config.id || field(doc.get(), "type") != "getConfig" ||
      field(doc.get(), "code") != "DONE" ||
      !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(doc.get(), "ok"))) return;
  const auto *value = cJSON_GetObjectItemCaseSensitive(doc.get(), "payload");
  const auto *interval = cJSON_GetObjectItemCaseSensitive(value, "telemetryIntervalSec");
  const auto *schema = cJSON_GetObjectItemCaseSensitive(value, "schemaVersion");
  const auto *model = cJSON_GetObjectItemCaseSensitive(value, "model");
  if (!cJSON_IsObject(value) || (model && !cJSON_IsString(model)) || field(value, "deviceId") != identity.device ||
      field(value, "productKey") != identity.product || field(value, "model").size() > 100 ||
      !cJSON_IsNumber(schema) || schema->valuedouble != 1 ||
      !cJSON_IsNumber(interval) || interval->valuedouble < 1 || interval->valuedouble > 86400 ||
      std::floor(interval->valuedouble) != interval->valuedouble) return;
  telemetryInterval = static_cast<unsigned>(interval->valuedouble);
  config.json.clear();
  ESP_LOGI(kTag, "getConfig accepted; telemetry interval %u s", telemetryInterval);
}

// MQTT SDK 回调只推进传输状态、订阅和有界收包。解析、NVS、重启由 worker 完成。
void eventHandler(void *, esp_event_base_t, int32_t id, void *data) {
  auto *event = static_cast<esp_mqtt_event_handle_t>(data);
  if (!event) return;
  if (id == MQTT_EVENT_CONNECTED) {
    {
      std::lock_guard<std::mutex> guard(lock);
      if (!session.mqtt_connected()) return;
    }
    const int cmd = esp_mqtt_client_subscribe(event->client, cmdTopic.c_str(), 1);
    const int resp = esp_mqtt_client_subscribe(event->client, respTopic.c_str(), 1);
    std::lock_guard<std::mutex> guard(lock);
    session.subscriptions_requested(cmd, resp);
    return;
  }
  std::lock_guard<std::mutex> guard(lock);
  switch (id) {
    case MQTT_EVENT_SUBSCRIBED: {
      const int grant = event->data && event->data_len == 1
          ? static_cast<unsigned char>(event->data[0]) : -1;
      if (session.subscription_acknowledged(event->msg_id, grant)) {
        ready = true;
        ++sessionId;
      }
      break;
    }
    case MQTT_EVENT_DISCONNECTED:
      session.mqtt_disconnected();
      ready = false;
      assembler.reset();
      incoming.clear();
      break;
    case MQTT_EVENT_PUBLISHED:
      lastPublished = event->msg_id;
      if (event->msg_id == rebootMessage) rebootAcked = true;
      break;
    case MQTT_EVENT_DATA: {
      if (!session.signals.mqtt_connected || event->data_len < 0 || event->topic_len < 0 ||
          event->current_data_offset < 0 || event->total_data_len < 0) {
        assembler.reset();
        break;
      }
      const auto result = assembler.append(event->topic, event->topic_len, event->data,
                                            event->data_len, event->current_data_offset, event->total_data_len);
      if (result != mqtt_protocol::ReceiveState::Complete) break;
      if ((assembler.topic() == cmdTopic || assembler.topic() == respTopic) && incoming.size() < 4)
        incoming.push_back({assembler.topic() == cmdTopic, assembler.message()});
      assembler.reset();
      break;
    }
    case MQTT_EVENT_ERROR:
      ESP_LOGW(kTag, "MQTT transport error");
      break;
  }
}

bool startClient() {
  if (!mqtt) {
    esp_mqtt_client_config_t settings{};
    settings.broker.address.uri = identity.broker.c_str();
    settings.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
    settings.credentials.client_id = identity.device.c_str();
    settings.credentials.username = identity.device.c_str();
    settings.credentials.authentication.password = identity.secret.c_str();
    settings.session.keepalive = 40;
    settings.network.reconnect_timeout_ms = kMqttRetryMs;
    settings.outbox.limit = 24 * 1024;
    mqtt = esp_mqtt_client_init(&settings);
    if (!mqtt) return false;
    if (esp_mqtt_client_register_event(mqtt, MQTT_EVENT_ANY, eventHandler, nullptr) != ESP_OK) {
      esp_mqtt_client_destroy(mqtt);
      mqtt = nullptr;
      return false;
    }
  }
  {
    std::lock_guard<std::mutex> guard(lock);
    session.signals.enabled = true;
    session.signals.ip_ready = true;
    session.disconnect_requested = false;
    session.attach_mqtt();
    session.begin_reconnect();
  }
  return esp_mqtt_client_start(mqtt) == ESP_OK;
}

void stopClient() {
  // stop 等待 SDK 任务停止，不可在回调或持有同一把锁时调用。
  {
    std::lock_guard<std::mutex> guard(lock);
    ready = false;
    session.lost_ip();
  }
  if (started) {
    esp_mqtt_client_stop(mqtt);
    started = false;
  }
  notReadySince = 0;
  std::lock_guard<std::mutex> guard(lock);
  session.mqtt_disconnected();
  incoming.clear();
  assembler.reset();
}
} // namespace

void reefMqttPrepare() {
  if (nvs_flash_init_partition(kFactoryPartition) != ESP_OK) return;
  nvs_handle_t factory;
  if (nvs_open_from_partition(kFactoryPartition, kFactoryNamespace, NVS_READONLY, &factory) != ESP_OK) return;
  const auto host = readString(factory, "mqtt_host", 253);
  uint32_t port = 8883;
  nvs_get_u32(factory, "mqtt_port", &port);
  identity.device = readString(factory, "mqtt_device_id", 128);
  identity.secret = readString(factory, "mqtt_secret", 256);
  identity.product = readString(factory, "product_key", 100);
  identity.timeHost = readString(factory, "ntp_host", 253);
  nvs_close(factory);

  auto base = mqtt_protocol::topic_base(identity.device);
  identity.broker = port <= 65535 ? mqtt_protocol::tls_broker_uri(host, port) : "";
  if (base.empty() || identity.secret.empty() || identity.secret == "REPLACE_WITH_DEVICE_SECRET" ||
      identity.product.empty() || identity.broker.empty()) {
    identity = {};
    ESP_LOGW(kTag, "factory identity incomplete, MQTT disabled");
    return;
  }
  cmdTopic = base + "/cmd";
  respTopic = base + "/resp";
  ackTopic = base + "/cmd/ack";
  reqTopic = base + "/req";
  nvs_handle_t runtime;
  if (nvs_open("reef_mqtt", NVS_READONLY, &runtime) == ESP_OK) {
    lastRebootAck = readString(runtime, "reboot_v1", 768);
    nvs_close(runtime);
  }

  // 有出厂身份时才开启授时，使用明确配置的服务器或路由器 DHCP 下发的服务器。
  const char *ntp = identity.timeHost.empty() ? nullptr : identity.timeHost.c_str();
  esp_sntp_config_t timeConfig = ESP_NETIF_SNTP_DEFAULT_CONFIG(ntp);
  timeConfig.num_of_servers = ntp ? 1 : 0;
  timeConfig.server_from_dhcp = !ntp;
  timeConfig.wait_for_sync = false;
  timeConfig.start = false;
  timeService = esp_netif_sntp_init(&timeConfig) == ESP_OK;
}

void reefMqttTick(bool hasStationIp) {
  if (identity.broker.empty()) return;
  const uint64_t now = nowMs();
  bool shouldReboot = false;
  {
    std::lock_guard<std::mutex> guard(lock);
    shouldReboot = rebootDeadline && (rebootAcked || now >= rebootDeadline);
  }
  if (shouldReboot) esp_restart();

  if (!hasStationIp) {
    if (started) stopClient();
    wasOnline = false;
    return;
  }
  if (!wasOnline) {
    if (timeService) esp_netif_sntp_start();
    wasOnline = true;
  }
  if (std::time(nullptr) < kEarliestTime) return;
  if (!started && now >= nextStart) {
    started = startClient();
    nextStart = now + kMqttRetryMs;
  }
  if (!started) return;

  bool subscriptionFailed = false, connected = false;
  Incoming message;
  unsigned currentSession = 0;
  {
    std::lock_guard<std::mutex> guard(lock);
    subscriptionFailed = session.signals.mqtt_subscriptions_failed;
    connected = session.signals.mqtt_connected;
    currentSession = sessionId;
    if (ready && !incoming.empty()) {
      message = std::move(incoming.front());
      incoming.pop_front();
    }
  }
  if (connected && !ready) {
    if (!notReadySince) notReadySince = now;
    if (subscriptionFailed || now - notReadySince >= 30000) {
      stopClient();
      nextStart = now + kMqttRetryMs;
    }
  } else notReadySince = 0;
  if (!ready) return;

  requestConfig(currentSession);
  if (!message.payload.empty()) {
    if (message.command) acceptCommand(message.payload);
    else acceptConfig(message.payload);
  }
  executeCommand();
}

bool reefMqttReady() { return ready.load(); }

#include "reef_mqtt.h"
#include "reef_farm.h"
#include "reef_network.h"
#include "reef_scene.h"
#include "services/mqtt_protocol.h"
#include "services/network_recovery.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <deque>

#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_netif_sntp.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_sntp.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "mqtt_client.h"
#include "nvs.h"
#include "nvs_flash.h"

namespace {
using mqtt_protocol::Json;
constexpr char kTag[] = "reef_mqtt";
constexpr char kFactoryPartition[] = "factory_nvs", kFactoryNamespace[] = "factory_cfg";
constexpr uint64_t kMqttRetryMs = 10000;
constexpr uint64_t kReportRetryMs = 5000;
constexpr std::time_t kEarliestTime = 1700000000;
// lwIP 持有域名指针，备用地址须在所有联网周期内有效。
constexpr char kFallbackNtp[] = "ntp.aliyun.com";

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
std::string cmdTopic, respTopic, ackTopic, reqTopic, telemetryTopic;
esp_mqtt_client_handle_t mqtt = nullptr;
std::mutex lock;
deskbuddy_network::ConnectionState session;
mqtt_protocol::MessageAssembler assembler;
mqtt_protocol::CommandInbox commandInbox;
std::deque<Incoming> incoming;
std::atomic<bool> ready{false}, localReboot{false};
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

// 由网络工作任务独占。重连后重新上报版本和首份状态，启动标识保持到下次重启。
struct ReportSchedule {
  uint64_t versionAt = 0;
  uint64_t statusAt = 0;
  uint64_t retryAt = 0, sceneAt = 0;
  reef::ReportCursor scene;
  reef::farm::ReportCursor farm;
  uint64_t farmAt = 0, changesAt = 0, progressAt = 0;
  uint64_t farmRecoveryAt = 0;
  bool versionSent = false;
  bool statusSent = false;
  bool portalOpen = false;
} reports;
std::atomic<int> sceneMessage{-1};
int rebootMessage = -1, lastPublished = -1;
bool rebootAcked = false;
uint64_t rebootDeadline = 0;
std::string lastRebootAck, sceneAck;
uint64_t sceneAckAt = 0;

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
  return mqtt && ready.load() && !payload.empty() && payload.size() <= mqtt_protocol::kMaxMessageBytes
      ? esp_mqtt_client_enqueue(mqtt, topic.c_str(), payload.c_str(), payload.size(), 1, 0, true)
      : -1;
}

// 平台普通状态和版本信息共用遥测 Topic，采集时间用 Unix 秒。
Json reportEnvelope(std::time_t stamp) {
  Json doc(cJSON_CreateObject(), cJSON_Delete);
  if (!doc || !cJSON_AddNumberToObject(doc.get(), "schemaVersion", 1) ||
      !cJSON_AddNumberToObject(doc.get(), "ts", static_cast<double>(stamp)) ||
      !cJSON_AddStringToObject(doc.get(), "firmwareVersion", esp_app_get_description()->version)) doc.reset();
  return doc;
}

// 在本次启动第一次联网时生成 UUID，MQTT 重连仍使用同一个 bootId。
const char *bootId() {
  static char id[37]{};
  if (!id[0]) {
    uint8_t bytes[16]{};
    esp_fill_random(bytes, sizeof bytes);
    bytes[6] = (bytes[6] & 0x0f) | 0x40;
    bytes[8] = (bytes[8] & 0x3f) | 0x80;
    std::snprintf(id, sizeof id, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                  bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7],
                  bytes[8], bytes[9], bytes[10], bytes[11], bytes[12], bytes[13], bytes[14], bytes[15]);
  }
  return id;
}

// 按现有 versionInfo 物模型报告运行中的固件版本、分区和实际 UTC 时间。
bool publishVersionReport(std::time_t stamp) {
  // 同一产品的两种板卡共用产品型号，芯片字段按实际编译目标上报。
#if CONFIG_IDF_TARGET_ESP32S3
  constexpr char chipModel[] = "ESP32-S3";
#else
  constexpr char chipModel[] = "ESP32";
#endif
  std::tm utc{};
  char reportedAt[21]{};
  if (!gmtime_r(&stamp, &utc) || !std::strftime(reportedAt, sizeof reportedAt, "%Y-%m-%dT%H:%M:%SZ", &utc))
    return false;

  auto doc = reportEnvelope(stamp);
  if (!doc) return false;
  auto *version = cJSON_AddObjectToObject(doc.get(), "versionInfo");
  if (!version) return false;
  auto *hardware = cJSON_AddObjectToObject(version, "hardware");
  auto *boot = cJSON_AddObjectToObject(version, "boot");
  auto *modules = cJSON_AddArrayToObject(version, "modules");
  Json module(cJSON_CreateObject(), cJSON_Delete);
  if (!hardware || !boot || !modules || !module ||
      !cJSON_AddNumberToObject(version, "schemaVersion", 1) ||
      !cJSON_AddStringToObject(version, "reportedAt", reportedAt) ||
      !cJSON_AddStringToObject(hardware, "model", "CB-AQM-001") ||
      !cJSON_AddStringToObject(hardware, "chipModel", chipModel) ||
      !cJSON_AddStringToObject(boot, "bootId", bootId()) ||
      !cJSON_AddStringToObject(module.get(), "moduleCode", "MAIN") ||
      !cJSON_AddStringToObject(module.get(), "artifactType", "FIRMWARE") ||
      !cJSON_AddStringToObject(module.get(), "version", esp_app_get_description()->version))
    return false;
  const auto *running = esp_ota_get_running_partition();
  if (running && !cJSON_AddStringToObject(boot, "appSlot", running->label)) return false;
  if (!cJSON_AddItemToArray(modules, module.get())) return false;
  module.release();
  return enqueue(telemetryTopic, serialize(doc.get())) >= 0;
}

// STA 有 IP 时才会上报。AP 记录读取失败时省略 RSSI，配网窗口变化时只补报该字段。
bool publishStatusReport(std::time_t stamp, bool full, bool portalOpen, bool hasStationIp) {
  auto doc = reportEnvelope(stamp);
  if (!doc || !cJSON_AddBoolToObject(doc.get(), "configPortalActive", portalOpen)) return false;
  if (full) {
    wifi_ap_record_t ap{};
    if (!cJSON_AddBoolToObject(doc.get(), "wifiConnected", hasStationIp)) return false;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK && !cJSON_AddNumberToObject(doc.get(), "rssi", ap.rssi))
      return false;
  }
  // 普通状态也走平台的可靠收件路径，和版本快照共用现有有界 outbox。
  return enqueue(telemetryTopic, serialize(doc.get())) >= 0;
}

// versionInfo 独立用 QoS 1，普通状态按平台基准间隔错峰。失败重试有下限，避免填满 outbox。
// 当前布局和本机资源在同一操作后一起上报。重连会清空游标并补报两个快照。
void publishSceneReport(uint64_t now, std::time_t stamp) {
  if (now < reports.sceneAt) return;
  reports.sceneAt = now + 500;
  auto doc = reportEnvelope(stamp);
  reef::ReportCursor next;
  if (!doc || !reef::addReport(doc.get(), reports.scene, next)) return;
  // 空缸首次连接时让 C 端在同一条可信遥测中拿到布局和未开通鱼场。
  // 养成代次建立后继续使用原独立快照及补报流程。
  reef::farm::ReportCursor opening;
  const bool attachFarm = !reports.scene.layout && !reef::starterCommitPending() &&
                          !reef::farm::visual() && reef::farm::storageReady();
  if (attachFarm && (!reef::farm::addReport(doc.get(), {}, opening) || !opening.clockTrusted)) return;
  const auto wire = serialize(doc.get());
  const int mid = enqueue(telemetryTopic, wire);
  if (mid < 0) {
    reports.sceneAt = now + kReportRetryMs;
    return;
  }
  reports.scene = next;
  if (attachFarm) reports.farm = std::move(opening);
  sceneMessage = mid;
  printf("REEF_RESOURCE_TX mid=%d %s\n", mid, wire.c_str());
}

void publishSceneProgress(uint64_t now, std::time_t stamp) {
  if (now < reports.progressAt) return;
  for (int i = 0; i < 3; ++i) {
    const auto progress = reef::pendingProgress();
    if (!progress.stage) return;
    auto doc = reportEnvelope(stamp);
    if (!reef::addProgress(doc.get(), progress) || enqueue(telemetryTopic, serialize(doc.get())) < 0) {
      reports.progressAt = now + kReportRetryMs;
      return;
    }
    reef::clearProgress(progress);
  }
}

void publishFarmReport(uint64_t now, std::time_t stamp) {
  if (now < reports.farmAt) return;
  reports.farmAt = now + 500;
  auto doc = reportEnvelope(stamp);
  reef::farm::ReportCursor next;
  const bool refresh = reports.farmRecoveryAt && now >= reports.farmRecoveryAt;
  if (!doc || !reef::farm::addReport(doc.get(), refresh ? reef::farm::ReportCursor{} : reports.farm, next) ||
      !next.clockTrusted) return;
  if (enqueue(telemetryTopic, serialize(doc.get())) >= 0) {
    reports.farm = std::move(next);
    if (refresh) reports.farmRecoveryAt = 0;
  } else reports.farmAt = now + kReportRetryMs;
}

void publishReports(uint64_t now, bool hasStationIp) {
  const std::time_t stamp = std::time(nullptr);
  publishSceneReport(now, stamp);
  if (!reef::starterCommitPending()) publishFarmReport(now, stamp);
  if (!reports.versionSent && now >= reports.versionAt) {
    reports.versionSent = publishVersionReport(stamp);
    reports.versionAt = now + kReportRetryMs;
    if (reports.versionSent) ESP_LOGI(kTag, "versionInfo queued");
  }
  if (now < reports.retryAt) return;
  const bool full = now >= reports.statusAt;
  const bool portalOpen = reefProvisioningOpen();
  if (!full && (!reports.statusSent || portalOpen == reports.portalOpen)) return;
  if (!publishStatusReport(stamp, full, portalOpen, hasStationIp)) {
    reports.retryAt = now + kReportRetryMs;
    return;
  }
  reports.statusSent = true;
  reports.portalOpen = portalOpen;
  if (full) {
    reports.statusAt = now + uint64_t(telemetryInterval) * (80 + esp_random() % 41) * 10;
    ESP_LOGI(kTag, "telemetry status queued");
  }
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
  if (type == reef::farm::kApplyFarm) {
    // 已有结果在重启或重连后照常重放。新命令先有持久接单位置，再入 ACK outbox。
    reef::farm::Operation operation;
    if (!reef::farm::readOperation(id, cJSON_GetObjectItemCaseSensitive(doc.get(), "payload"), operation) ||
        !reef::farm::readCommandStamp(doc.get(), operation.stamp)) {
      reject(id, "BAD_PAYLOAD", "invalid farm operation");
      return;
    }
    const auto code = reef::farm::admit(operation, !rebootDeadline && !reef::starterBlocksFarmAdmission());
    if (code == "ACCEPTED") return;
    const bool success = code == "DONE";
    enqueue(ackTopic, makeAck(id, success, code.c_str(),
                             success ? "farm operation applied" : code.c_str()));
    return;
  }
  if (!mqtt_protocol::supported_command(type)) {
    reject(id, "UNSUPPORTED_TYPE", "unsupported command for Cubee Aquarium");
    return;
  }
  const auto *params = cJSON_GetObjectItemCaseSensitive(doc.get(), "payload");
  if (type == reef::kApply) {
    if (const std::string code = reef::replay(id); !code.empty()) {
      const bool success = code == "DONE";
      enqueue(ackTopic, makeAck(id, success, code.c_str(), success ? "scene applied" : "scene apply failed"));
      return;
    }
    if (!reef::validCommand(id, params)) {
      reject(id, "BAD_PAYLOAD", "invalid scene composition");
      return;
    }
  } else if (!mqtt_protocol::empty_service_payload(params)) {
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
  const std::string type = field(doc.get(), "type");
  const bool reboot = type == "reboot";
  std::string ack;
  if (type == reef::kApply) {
    const auto *params = cJSON_GetObjectItemCaseSensitive(doc.get(), "payload");
    if (const char *error = reef::submit(id, params))
      ack = makeAck(id, false, error, "scene task unavailable");
    else return;
  } else if (reboot) {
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
    reports = {};
    reef::farm::reportSessionStarted();
    reef::starterSessionStarted();
    // 跳过建立连接所在的 Unix 秒，另补一份覆盖重连过早时尚未过期的旧投放。
    reports.farmAt = nowMs() + 1100;
    reports.farmRecoveryAt = nowMs() + 61000;
    reports.statusAt = nowMs() + esp_random() % 60001;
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

// req/resp 共用一个主题，资源地址按类型及独立 reqId 匹配。
void acceptResponse(const std::string &payload) {
  auto doc = mqtt_protocol::parse_object(payload);
  if (doc && (reef::acceptLookup(doc.get()) || reef::acceptStarterResponse(doc.get(), nowMs()) ||
              reef::farm::acceptResponse(doc.get()))) return;
  if (!doc || config.json.empty() || !mqtt_protocol::valid_envelope(doc.get()) ||
      field(doc.get(), "reqId") != config.id || field(doc.get(), "type") != "getConfig" ||
      field(doc.get(), "code") != "DONE" ||
      !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(doc.get(), "ok"))) return;
  const auto *value = cJSON_GetObjectItemCaseSensitive(doc.get(), "payload");
  const auto *interval = cJSON_GetObjectItemCaseSensitive(value, "telemetryIntervalSec");
  const auto *schema = cJSON_GetObjectItemCaseSensitive(value, "schemaVersion");
  const auto *model = cJSON_GetObjectItemCaseSensitive(value, "model");
  // 平台允许尚未设置设备型号，getConfig 此时会显式返回 model: null。
  if (!cJSON_IsObject(value) || (model && !cJSON_IsNull(model) && !cJSON_IsString(model)) ||
      field(value, "deviceId") != identity.device || field(value, "productKey") != identity.product ||
      field(value, "model").size() > 100 ||
      !cJSON_IsNumber(schema) || schema->valuedouble != 1 ||
      !cJSON_IsNumber(interval) || interval->valuedouble < 1 || interval->valuedouble > 86400 ||
      std::floor(interval->valuedouble) != interval->valuedouble) return;
  telemetryInterval = static_cast<unsigned>(interval->valuedouble);
  config.json.clear();
  const size_t suffixLength = std::min<size_t>(8, identity.device.size());
  const auto *suffix = identity.device.c_str() + identity.device.size() - suffixLength;
  ESP_LOGI(kTag, "getConfig accepted; telemetry interval %u s device_suffix=%s", telemetryInterval, suffix);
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
      if(event->msg_id==sceneMessage.load())printf("REEF_RESOURCE_PUBACK mid=%d\n",event->msg_id);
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
  telemetryTopic = base + "/telemetry";
  nvs_handle_t runtime;
  if (nvs_open("reef_mqtt", NVS_READONLY, &runtime) == ESP_OK) {
    lastRebootAck = readString(runtime, "reboot_v1", 768);
    nvs_close(runtime);
  }

  // 出厂时间源独占槽位。未指定时先预置备用域名，若 DHCP 下发 NTP 地址，
  // lwIP 会在获取 IP 前用该地址替换同一槽位并清除域名。取到 IP 后才启动授时。
  const bool useDhcp = identity.timeHost.empty();
  const char *ntp = useDhcp ? kFallbackNtp : identity.timeHost.c_str();
  esp_sntp_config_t timeConfig = ESP_NETIF_SNTP_DEFAULT_CONFIG(ntp);
  timeConfig.server_from_dhcp = useDhcp;
  timeConfig.wait_for_sync = false;
  timeConfig.start = false;
  // 只有 SNTP 同步回调建立可信墙钟，开机默认时间或时间门槛无法证明断电时长。
  timeConfig.sync_cb = [](timeval *) { reef::farm::clockSynchronized(); };
  const esp_err_t result = esp_netif_sntp_init(&timeConfig);
  timeService = result == ESP_OK;
  if (!timeService) ESP_LOGW(kTag, "SNTP init failed: %s", esp_err_to_name(result));
}

void reefRequestLocalReboot() {
  localReboot = true;
}

void reefMqttTick(bool hasStationIp) {
  if (identity.broker.empty() && !localReboot) return;
  const uint64_t now = nowMs();
  bool shouldReboot = false;
  {
    std::lock_guard<std::mutex> guard(lock);
    shouldReboot = rebootDeadline && (rebootAcked || now >= rebootDeadline);
  }
  if (shouldReboot || localReboot) {
    // esp_restart 会关闭 Wi-Fi，先由本任务停掉 MQTT，避免中断仍在接收的 TLS 连接。
    if (started) stopClient();
    reef::farm::checkpoint();
    esp_restart();
  }
  // 资源安装任务断线时也可能完成。取回结论并将已接单操作落盘后再等待网络。
  if (sceneAck.empty()) {
    auto result = reef::takeResult();
    if (result.farmAsset) {
      reef::farm::completeInstallation(std::move(result));
    } else if (!result.id.empty()) {
      const bool success = result.code == "DONE";
      sceneAck = makeAck(result.id, success, result.code.c_str(),
                         success ? "scene applied" : "scene apply failed");
      commandInbox.complete(result.id, sceneAck);
      sceneAckAt = 0;
    }
  }
  reef::farm::drive();

  if (!hasStationIp) {
    if (started) stopClient();
    if (wasOnline && timeService) {
      esp_sntp_stop();
      // 切换 Wi-Fi 时丢弃旧路由器提供的地址，下一次 DHCP 仍可覆盖备用域名。
      if (identity.timeHost.empty()) esp_sntp_setservername(0, kFallbackNtp);
    }
    wasOnline = false;
    return;
  }
  if (!wasOnline) {
    if (timeService) {
      const char *source = !identity.timeHost.empty() ? "factory" :
                           (esp_sntp_getservername(0) ? "fallback" : "dhcp");
      ESP_LOGI(kTag, "SNTP source=%s clock_valid=%d", source, int(std::time(nullptr) >= kEarliestTime));
      const esp_err_t result = esp_netif_sntp_start();
      if (result != ESP_OK) ESP_LOGW(kTag, "SNTP start failed: %s", esp_err_to_name(result));
    }
    wasOnline = true;
  }
  if (std::time(nullptr) < kEarliestTime) return;
  if (!started && now >= nextStart) {
    started = startClient();
    ESP_LOGI(kTag, "clock valid, MQTT client started=%d", int(started));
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
    else acceptResponse(message.payload);
  }

  // 入队失败由持久接单槽在本次会话继续尝试。超时前绝不开放执行。
  if (const auto id = reef::farm::acceptanceDue(); !id.empty()) {
    if (enqueue(ackTopic, makeAck(id, true, "ACCEPTED", "farm operation queued")) >= 0)
      reef::farm::accepted(id);
  }
  if (const auto request = reef::lookupMessage(now); !request.empty()) enqueue(reqTopic, request);
  if (now >= reports.changesAt) {
    // MQTT worker 只做有界轮询；业务确认和退避由持久补报状态决定。
    auto batch = reef::farm::changeRequest(std::time(nullptr));
    reports.changesAt = now + 250;
    if (!batch.empty()) enqueue(reqTopic, batch);
  }
  const auto farmAck = reef::farm::pendingAck();
  if (!farmAck.id.empty()) {
    const bool success = farmAck.code == "DONE";
    if (enqueue(ackTopic, makeAck(farmAck.id, success, farmAck.code.c_str(),
                                 success ? "farm operation applied" : farmAck.code.c_str())) >= 0)
      reef::farm::clearAck(farmAck.id);
  }
  // 进度单独上报，布局和鱼群快照独立重连和重试。
  publishSceneProgress(now, std::time(nullptr));
  if (!sceneAck.empty() && now >= sceneAckAt) {
    if (enqueue(ackTopic, sceneAck) >= 0) sceneAck.clear();
    else sceneAckAt = now + kReportRetryMs;
  }
  executeCommand();
  // getConfig 验证设备身份，已安装资源和布局先进入遥测队列。机主绑定以 Core 判定为准。
  if (!config.id.empty() && config.json.empty() && reports.scene.layout) {
    const auto starter = reef::starterMessage(now, std::time(nullptr));
    if (!starter.empty() && enqueue(reqTopic, starter) >= 0)
      ESP_LOGI(kTag, "STARTER queued request=reportFishFarmChanges seq=1");
  }
  publishReports(now, hasStationIp);
}

bool reefMqttReady() { return ready.load(); }

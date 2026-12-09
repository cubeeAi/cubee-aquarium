#include "reef_farm.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <optional>
#include <string_view>
#include <sys/time.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "services/mqtt_protocol.h"

namespace reef::farm {
namespace {
constexpr char kTag[] = "reef_farm", kNvKey[] = "active";
constexpr const char *kSlots[] = {"/reef/.farm0", "/reef/.farm1"};
constexpr uint64_t kCheckpointMs = 60000, kStoreRetryMs = 5000;
constexpr uint64_t kAcceptTimeoutMs = 5000, kAcceptRetryMs = 250;
constexpr uint64_t kReportDelaysMs[] = {5000, 10000, 20000, 40000, 80000, 120000};
constexpr uint64_t kEarliestWallMs = 1700000000000ULL;

// MQTT worker 与 LCD 主循环共享状态事务，网络回调只设置简短的原子标志。
// 独立显示锁保护只读快照，渲染不等待磁盘和 HTTPS。
std::mutex transaction, visualLock;
State state;
std::shared_ptr<const Visual> display;
nvs_handle_t storage = 0;
uint8_t activeSlot = 1;
std::atomic<bool> trustedClock{false};
uint64_t baseMs = 0, retryAt = 0;
uint64_t bootWallMs = 0, restoredEpoch = 0;
std::vector<uint64_t> restoredBatches;
bool restoreTime = false, bootInterrupted = false, acceptedAck = false;
bool replayAcceptance = false;
uint64_t acceptAt = 0, acceptDeadline = 0;
uint64_t reportAt = 0;
size_t reportAttempts = 0, reportFailures = 0;
std::optional<InFlight> pendingReportPolicy;
std::string installId;
uint64_t installEpoch = 0;
reef::Result installed;
Result finalAck;

uint64_t monotonicMs() { return esp_timer_get_time() / 1000; }

uint64_t wallMs() {
  timeval time{};
  if (!trustedClock || gettimeofday(&time, nullptr) != 0 || time.tv_sec <= 0) return 0;
  const uint64_t value = uint64_t(time.tv_sec) * 1000 + time.tv_usec / 1000;
  return value >= kEarliestWallMs ? value : 0;
}

// 先同步完整候选文件，再用 NVS 单字节切换活动槽。写文件失败或中途掉电时仍读取原快照。
// 结果、待补报序号、活动鱼群和接单意图都以同一个提交点生效。
bool save(const State &next) {
  if (!storage) return false;
  const auto bytes = encode(next);
  if (bytes.empty()) return false;
  const uint8_t target = 1 - activeSlot;
  FILE *file = fopen(kSlots[target], "wb");
  if (!file) return false;
  bool ok = fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size() &&
            fflush(file) == 0 && fsync(fileno(file)) == 0;
  if (fclose(file) != 0) ok = false;
  if (!ok) return false;
  if (nvs_set_u8(storage, kNvKey, target) != ESP_OK || nvs_commit(storage) != ESP_OK) return false;
  activeSlot = target;
  return true;
}

bool restore() {
  const auto status = nvs_get_u8(storage, kNvKey, &activeSlot);
  if (status == ESP_ERR_NVS_NOT_FOUND) return true;
  if (status != ESP_OK || activeSlot > 1) return false;
  const auto close = [](FILE *file) { fclose(file); };
  std::unique_ptr<FILE, decltype(close)> file(fopen(kSlots[activeSlot], "rb"), close);
  if (!file || fseek(file.get(), 0, SEEK_END) != 0) return false;
  const long size = ftell(file.get());
  if (size <= 0 || size > long(kMaxStateBytes) || fseek(file.get(), 0, SEEK_SET) != 0) return false;
  std::string bytes(size, '\0');
  return fread(bytes.data(), 1, bytes.size(), file.get()) == bytes.size() && decode(bytes, state);
}

// 仅在事务提交后更新画面引用。未换代的鱼继续共用已安装精灵，下载失败无需重读原鱼素材。
void publishVisual(const std::shared_ptr<const FishSprite> &sprite = {}) {
  const auto prior = visual();
  auto next = std::make_shared<Visual>();
  next->epoch = state.epoch;
  next->atMs = baseMs;
  for (const auto &batch : state.batches) {
    VisibleBatch fish{batch, {}};
    if (prior && prior->epoch == state.epoch) {
      const auto old = std::find_if(prior->batches.begin(), prior->batches.end(),
                                   [&](const VisibleBatch &entry) { return entry.batch.id == batch.id; });
      if (old != prior->batches.end()) fish.sprite = old->sprite;
    }
    if (!fish.sprite && sprite) fish.sprite = sprite;
    next->batches.push_back(std::move(fish));
  }
  std::lock_guard<std::mutex> guard(visualLock);
  display = std::move(next);
}

// 重启前的可信墙钟只能证明前一存档到本次开机之间的间隔。
// 开机到校时这段已经按单调时钟累计，扣除它也避免给本次新投放的鱼补算。
bool addElapsed(State &next, uint64_t now, uint64_t wall) {
  const bool resolvingTime = restoreTime && wall;
  if (resolvingTime && next.epoch == restoredEpoch && wall > now &&
      wall - now > bootWallMs) {
    const uint64_t gap = wall - now - bootWallMs;
    for (auto &batch : next.batches) {
      if (std::find(restoredBatches.begin(), restoredBatches.end(), batch.id) != restoredBatches.end())
        next.advanceBatch(batch, gap);
    }
  }
  next.advance(now >= baseMs ? now - baseMs : 0);
  next.wallMs = wall;
  return resolvingTime;
}

bool commit(State next, uint64_t now, bool timeResolved,
            const std::shared_ptr<const FishSprite> &sprite = {}) {
  if (!save(next)) {
    retryAt = now + kStoreRetryMs;
    ESP_LOGW(kTag, "farm snapshot write failed");
    return false;
  }
  if (timeResolved) {
    restoreTime = false;
    restoredBatches.clear();
  }
  state = std::move(next);
  baseMs = now;
  retryAt = 0;
  publishVisual(sprite);
  return true;
}

void finish(const char *error, const std::shared_ptr<const FishSprite> &asset = {}) {
  State next = state;
  const uint64_t now = monotonicMs();
  const bool timeResolved = addElapsed(next, now, wallMs());
  // 先推完成熟，再执行 HARVEST。它的 catches 总引用已生成 MATURED 的批次。
  const char *failure = next.finish(error);
  const Result ack{state.pending.id, failure ? failure : "DONE"};
  if (!commit(std::move(next), now, timeResolved, failure ? nullptr : asset)) return;
  acceptedAck = replayAcceptance = false;
  acceptAt = acceptDeadline = 0;
  finalAck = ack;
}

// 同一代次中首条未确认 seq 唯一标识在途批次。时间与尾序号一起持久化。
std::string requestId(const State &value) {
  auto id = "farm-report-" + std::to_string(value.epoch) + "-" +
            std::to_string(value.changes.front().seq);
  if (value.flight.retry) id += "-r" + std::to_string(value.flight.retry);
  return id;
}

std::string requestJson(const State &value, uint64_t last, uint64_t stamp) {
  mqtt_protocol::Json root(cJSON_CreateObject(), cJSON_Delete);
  if (!root || !cJSON_AddNumberToObject(root.get(), "schemaVersion", 1) ||
      !cJSON_AddStringToObject(root.get(), "type", kReportFarm) ||
      !cJSON_AddStringToObject(root.get(), "reqId", requestId(value).c_str()) ||
      !cJSON_AddNumberToObject(root.get(), "ts", double(stamp))) return {};
  auto *payload = cJSON_AddObjectToObject(root.get(), "payload");
  if (!addId(payload, "farmEpoch", value.epoch)) return {};
  auto *changes = cJSON_AddArrayToObject(payload, "changes");
  if (!changes) return {};
  for (const auto &change : value.changes) {
    if (change.seq > last) break;
    mqtt_protocol::Json row(cJSON_CreateObject(), cJSON_Delete);
    if (!writeChange(row.get(), change) || !cJSON_AddItemToArray(changes, row.get())) return {};
    row.release();
  }
  const std::unique_ptr<char, decltype(&cJSON_free)> bytes(cJSON_PrintUnformatted(root.get()), cJSON_free);
  return bytes ? bytes.get() : "";
}

// 只改动补报控制状态，继续引用原连续序号和结果正文，不推移成长基线。
bool saveReportPolicy(const InFlight &flight, uint64_t now) {
  State next = state;
  next.flight = flight;
  if (!save(next)) {
    retryAt = now + kStoreRetryMs;
    return false;
  }
  state = std::move(next);
  return true;
}

uint64_t nextReportDelay(size_t &attempt) {
  const uint64_t delay = kReportDelaysMs[attempt];
  if (attempt + 1 < sizeof(kReportDelaysMs) / sizeof(kReportDelaysMs[0])) ++attempt;
  return delay;
}

}  // namespace

void prepare() {
  std::lock_guard<std::mutex> guard(transaction);
  baseMs = 0;  // 本次开机到读取存档的时间也计入成长。
  if (nvs_open("reef_farm", NVS_READWRITE, &storage) != ESP_OK) return;
  if (!restore()) {
    ESP_LOGE(kTag, "selected farm snapshot cannot be recovered");
    nvs_close(storage);
    storage = 0;
    return;
  }
  if (!state.epoch) return;
  bootWallMs = state.wallMs;
  restoredEpoch = state.epoch;
  restoreTime = bootWallMs >= kEarliestWallMs;
  bootInterrupted = !state.pending.id.empty();
  // 恢复暂时拒绝的退避级别。开机后仍复用已经保存的请求身份。
  reportFailures = std::min<size_t>(state.flight.retry,
      sizeof(kReportDelaysMs) / sizeof(kReportDelaysMs[0]) - 1);
  reportAttempts = reportFailures;
  auto next = std::make_shared<Visual>();
  next->epoch = state.epoch;
  for (const auto &batch : state.batches) {
    restoredBatches.push_back(batch.id);
    auto sprite = loadFishSprite(batch.resource);
    if (!sprite) ESP_LOGW(kTag, "saved farm resource unavailable");
    next->batches.push_back({batch, std::move(sprite)});
  }
  std::lock_guard<std::mutex> guardDisplay(visualLock);
  display = std::move(next);
}

void clockSynchronized() { trustedClock = true; }

std::shared_ptr<const Visual> visual() {
  std::lock_guard<std::mutex> guard(visualLock);
  return display;
}

void tick(uint64_t now) {
  // 绘制线程不会为另一个任务正在写盘而等待。提交未完成期间继续显示已提交的快照。
  std::unique_lock<std::mutex> guard(transaction, std::try_to_lock);
  if (!guard || !state.epoch || !storage || now < retryAt || now < baseMs) return;
  const uint64_t remaining = state.timeToMaturity();
  const uint64_t wall = wallMs();
  const bool checkpointDue = remaining != UINT64_MAX &&
                             now - baseMs >= std::min(remaining, kCheckpointMs);
  const bool acceptanceExpired = !acceptedAck && acceptDeadline && now >= acceptDeadline;
  if (!bootInterrupted && !acceptanceExpired && !(restoreTime && wall) && !checkpointDue) return;
  if (bootInterrupted || acceptanceExpired) {
    // 接单和成功结果有各自的持久提交点。重启仍看见 pending 可以确定本地操作未提交。
    finish(bootInterrupted ? "INTERRUPTED" : "ACCEPT_ACK_TIMEOUT");
    if (state.pending.id.empty()) bootInterrupted = false;
    return;
  }
  State next = state;
  const bool timeResolved = addElapsed(next, now, wall);
  commit(std::move(next), now, timeResolved);
}

std::string admit(const Operation &op, bool acceptingNew) {
  std::lock_guard<std::mutex> guard(transaction);
  if (op.epoch < state.epoch) return "STALE_FARM_EPOCH";
  if (op.epoch == state.epoch) {
    if (const auto *old = state.find(op.id)) return old->code;
    if (state.pending.id == op.id && !bootInterrupted) {
      if (acceptedAck) replayAcceptance = true;
      return "ACCEPTED";
    }
    if (pendingReportPolicy && pendingReportPolicy->blocked) return "REPORT_CONFLICT";
  }
  if (!acceptingNew) return "BUSY";
  if (!storage) return "STORAGE_UNAVAILABLE";
  const uint64_t now = monotonicMs();
  if (now < retryAt) return "STORAGE_FAILED";
  State next = state;
  const uint64_t wall = wallMs();
  const bool replaced = op.epoch > state.epoch;
  const bool timeResolved = replaced || addElapsed(next, now, wall);
  if (const char *error = next.admit(op)) return error;
  next.wallMs = wall;
  if (!commit(std::move(next), now, timeResolved)) return "STORAGE_FAILED";
  acceptedAck = bootInterrupted = replayAcceptance = false;
  acceptAt = now;
  acceptDeadline = now + kAcceptTimeoutMs;
  if (replaced) {
    pendingReportPolicy.reset();
    reportAt = reportAttempts = reportFailures = 0;
    finalAck = {};
    installed = {};
  }
  return "ACCEPTED";
}

std::string acceptanceDue() {
  std::lock_guard<std::mutex> guard(transaction);
  if (state.pending.id.empty() || bootInterrupted) return {};
  if (acceptedAck) {
    if (!replayAcceptance) return {};
    replayAcceptance = false;
    return state.pending.id;
  }
  const auto now = monotonicMs();
  if (now < acceptAt || now >= acceptDeadline) return {};
  acceptAt = now + kAcceptRetryMs;
  return state.pending.id;
}

void accepted(const std::string &id) {
  std::lock_guard<std::mutex> guard(transaction);
  if (!bootInterrupted && !id.empty() && id == state.pending.id) acceptedAck = true;
}

void drive() {
  std::lock_guard<std::mutex> guard(transaction);
  if (!acceptedAck || state.pending.id.empty() || monotonicMs() < retryAt) return;
  const auto &op = state.pending;
  if (op.action != Action::Release) {
    finish(nullptr);
    return;
  }
  if (!installed.id.empty()) {
    const auto &result = installed;
    finish(result.code == "DONE" ? nullptr : result.code.c_str(), result.sprite);
    if (state.pending.id.empty()) installed = {};
    return;
  }
  if (!installId.empty()) return;
  if (const char *error = state.releaseError()) {
    finish(error);
    return;
  }
  if (const auto snapshot = visual()) {
    for (const auto &entry : snapshot->batches) {
      if (entry.sprite && entry.batch.resource == op.resource) {
        finish(nullptr, entry.sprite);
        return;
      }
    }
  }
  const char *error = submitFishSprite(op.id, op.resource);
  if (error) {
    if (std::string_view(error) != "BUSY") finish(error);
    return;
  }
  installId = op.id;
  installEpoch = state.epoch;
}

void completeInstallation(reef::Result result) {
  std::lock_guard<std::mutex> guard(transaction);
  if (result.id != installId) return;
  if (installEpoch == state.epoch && result.id == state.pending.id) installed = std::move(result);
  installId.clear();
}

Result pendingAck() {
  std::lock_guard<std::mutex> guard(transaction);
  return finalAck;
}

void clearAck(const std::string &id) {
  std::lock_guard<std::mutex> guard(transaction);
  if (finalAck.id == id) finalAck = {};
}

void checkpoint() {
  std::lock_guard<std::mutex> guard(transaction);
  if (!state.epoch || !storage) return;
  const uint64_t now = monotonicMs();
  State next = state;
  const bool timeResolved = addElapsed(next, now, wallMs());
  commit(std::move(next), now, timeResolved);
}

bool addReport(cJSON *root, const ReportCursor &sent, ReportCursor &next) {
  std::lock_guard<std::mutex> guard(transaction);
  if (!state.epoch) return false;
  next = {state.epoch, state.revision,
          state.changes.empty() ? state.lastSeq : state.changes.front().seq - 1};
  if (next.epoch == sent.epoch && next.revision == sent.revision &&
      next.acknowledged == sent.acknowledged) return false;
  const uint64_t now = monotonicMs();
  // Core 只采纳已确认批次的快照。结算推进后即使鱼群不再变化，也补发当前全量快照。
  return writeSnapshot(root, state, now > baseMs ? now - baseMs : 0);
}

void reportSessionStarted() {
  std::lock_guard<std::mutex> guard(transaction);
  // 断线丢响应时可立刻重投原报文。Core 已明确要求稍后重试时仍遵守退避。
  reportAttempts = 0;
  if (!reportFailures) reportAt = 0;
}

std::string changeRequest(uint64_t stamp) {
  std::lock_guard<std::mutex> guard(transaction);
  const uint64_t now = monotonicMs();
  if (!storage || !stamp || state.changes.empty() || now < retryAt) return {};
  if (pendingReportPolicy) {
    if (!saveReportPolicy(*pendingReportPolicy, now)) return {};
    pendingReportPolicy.reset();
  }
  if (state.flight.blocked || now < reportAt) return {};
  if (state.flight.last) {
    reportAt = now + nextReportDelay(reportAttempts);
    return requestJson(state, state.flight.last, state.flight.stamp);
  }
  size_t count = std::min<size_t>(32, state.changes.size());
  // 使用实际序列化的信封长度。最多缩小至一项，持久化后不再改变报文。
  while (count) {
    const auto last = state.changes[count - 1].seq;
    auto message = requestJson(state, last, stamp);
    if (message.empty()) return {};
    if (message.size() <= mqtt_protocol::kMaxMessageBytes) {
      if (!saveReportPolicy({last, stamp}, now)) return {};
      reportAt = now + nextReportDelay(reportAttempts);
      return message;
    }
    count /= 2;
  }
  return {};
}

bool acceptResponse(cJSON *doc) {
  const auto *type = cJSON_GetObjectItemCaseSensitive(doc, "type");
  if (!cJSON_IsString(type) || !type->valuestring ||
      std::string_view(type->valuestring) != kReportFarm) return false;
  const auto *ok = cJSON_GetObjectItemCaseSensitive(doc, "ok");
  if (!mqtt_protocol::valid_envelope(doc) || !cJSON_IsBool(ok)) return true;
  const auto *id = cJSON_GetObjectItemCaseSensitive(doc, "reqId");
  std::lock_guard<std::mutex> guard(transaction);
  if (!state.flight.last || state.changes.empty() || state.flight.blocked || pendingReportPolicy ||
      std::string_view(id->valuestring) != requestId(state)) return true;
  const uint64_t now = monotonicMs();
  if (cJSON_IsFalse(ok)) {
    const auto *codeField = cJSON_GetObjectItemCaseSensitive(doc, "code");
    const std::string code = cJSON_IsString(codeField) ? codeField->valuestring : "";
    auto flight = state.flight;
    // Core 会冻结该 reqId 的响应。明确的暂时失败用新请求 ID 重送原代次、序号和正文。
    const bool transient = code == "B0001" || code == "A0321" || code == "UPSTREAM_ERROR";
    if (transient && flight.retry != UINT32_MAX) {
      ++flight.retry;
      reportAt = now + nextReportDelay(reportFailures);
      reportAttempts = reportFailures;
    } else {
      // RESOURCE_CONFLICT、A0402、权限错误以及未知拒绝均暂停当前代次，保留队首。
      flight.blocked = true;
      ESP_LOGW(kTag, "Core stopped farm report: %s",
               validKey(code, 48) ? code.c_str() : "INVALID_RESPONSE_CODE");
    }
    if (!saveReportPolicy(flight, now)) pendingReportPolicy = flight;
    return true;
  }
  const auto *payload = cJSON_GetObjectItemCaseSensitive(doc, "payload");
  uint64_t acknowledged = 0;
  if (!readId(payload, "acknowledgedSeq", acknowledged)) return true;
  State next = state;
  if (!next.acknowledge(acknowledged)) return true;
  if (save(next)) {
    state = std::move(next);
    reportAt = reportAttempts = reportFailures = 0;
  } else retryAt = now + kStoreRetryMs;
  return true;
}

}  // namespace reef::farm

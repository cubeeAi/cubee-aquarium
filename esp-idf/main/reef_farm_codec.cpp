#include "reef_farm_codec.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace reef::farm {
namespace {
const cJSON *get(const cJSON *item, const char *key) {
  return cJSON_GetObjectItemCaseSensitive(item, key);
}

std::string str(const cJSON *json) {
  return cJSON_IsString(json) && json->valuestring ? json->valuestring : "";
}

bool integer(const cJSON *json, int min, int max, int &value) {
  if (!cJSON_IsNumber(json) || !std::isfinite(json->valuedouble) ||
      json->valuedouble < min || json->valuedouble > max ||
      std::floor(json->valuedouble) != json->valuedouble) return false;
  value = int(json->valuedouble);
  return true;
}

bool readResource(const cJSON *json, Ref &ref) {
  if (!cJSON_IsObject(json)) return false;
  if (const auto *builtin = get(json, "builtinKey")) {
    ref = {"", str(builtin)};
    return !get(json, "artifactId") && !get(json, "assetKey") && validKey(ref.key);
  }
  ref = {str(get(json, "artifactId")), str(get(json, "assetKey"))};
  return validArtifact(ref.artifact) && validKey(ref.key);
}

bool readRules(const cJSON *json, Rules &rules) {
  constexpr int hi = std::numeric_limits<int32_t>::max();
  return cJSON_IsObject(json) && readId(json, "version", rules.version) &&
         integer(get(json, "capacity"), 1, kCapacity, rules.capacity) &&
         integer(get(json, "growSeconds"), 1, hi, rules.growSeconds) &&
         integer(get(json, "boostSeconds"), 1, hi, rules.boostSeconds) &&
         integer(get(json, "maxFeeds"), 0, hi, rules.maxFeeds) &&
         integer(get(json, "juvenileWidth"), 1, 239, rules.juvenileWidth) &&
         integer(get(json, "adultWidth"), 2, 240, rules.adultWidth) &&
         rules.adultWidth > rules.juvenileWidth;
}

// 数值用无符号变长编码。短数量和规则不会为 64 位 ID 填充的空间付出额外闪存。
struct Writer {
  std::string data = "RFM2";

  void number(uint64_t value) {
    while (value >= 128) {
      data.push_back(char((value & 127) | 128));
      value >>= 7;
    }
    data.push_back(char(value));
  }

  void text(const std::string &value) {
    number(value.size());
    data += value;
  }

  void reference(const Ref &ref) {
    text(ref.artifact);
    text(ref.key);
  }

  void rules(const Rules &value) {
    number(value.version);
    number(value.capacity);
    number(value.growSeconds);
    number(value.boostSeconds);
    number(value.maxFeeds);
    number(value.juvenileWidth);
    number(value.adultWidth);
  }
};

// 读盘先检查全部边界。损坏或不认识的版本留在盘上，调用方停止接单。
struct Reader {
  const std::string &data;
  size_t offset = 4;
  bool ok = true;

  uint64_t number(uint64_t max = kDecimalMax) {
    uint64_t value = 0;
    for (unsigned shift = 0; ok && offset < data.size() && shift <= 56; shift += 7) {
      const auto byte = uint8_t(data[offset++]);
      value |= uint64_t(byte & 127) << shift;
      if (!(byte & 128)) {
        if (value > max) ok = false;
        return ok ? value : 0;
      }
    }
    ok = false;
    return 0;
  }

  std::string text(size_t max) {
    const size_t size = number(max);
    if (!ok || offset > data.size() || size > data.size() - offset) {
      ok = false;
      return {};
    }
    auto value = data.substr(offset, size);
    offset += size;
    return value;
  }

  Ref reference() {
    Ref ref{text(19), text(80)};
    if (!validKey(ref.key) || (!ref.artifact.empty() && !validArtifact(ref.artifact))) ok = false;
    return ref;
  }

  Rules rules() {
    constexpr int hi = std::numeric_limits<int32_t>::max();
    Rules value{number(), int(number(kCapacity)), int(number(hi)), int(number(hi)),
                int(number(hi)), int(number(239)), int(number(240))};
    if (!value.version || !value.capacity || !value.growSeconds || !value.boostSeconds ||
        !value.juvenileWidth || value.adultWidth <= value.juvenileWidth) ok = false;
    return value;
  }
};

}  // namespace

bool readId(const cJSON *json, const char *key, uint64_t &value) {
  const auto *item = get(json, key);
  return cJSON_IsString(item) && decimal(item->valuestring, value) && value;
}

bool addId(cJSON *json, const char *key, uint64_t value) {
  return json && cJSON_AddStringToObject(json, key, std::to_string(value).c_str());
}

bool addResource(cJSON *json, const Ref &resource) {
  if (!json) return false;
  if (resource.artifact.empty()) return cJSON_AddStringToObject(json, "builtinKey", resource.key.c_str());
  return cJSON_AddStringToObject(json, "artifactId", resource.artifact.c_str()) &&
         cJSON_AddStringToObject(json, "assetKey", resource.key.c_str());
}

// Core 以 UUID 关联预留与结算，固件按原文本幂等匹配，不接受简写的 UUID。
bool uuid(const std::string &text) {
  if (text.size() != 36) return false;
  for (size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (c != '-') return false;
    } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

// Core 重投沿用 createdAt 的秒级时间戳。保留整数和旧式数字字符串两种信封表示。
bool readCommandStamp(const cJSON *envelope, uint64_t &stamp) {
  const auto *ts = get(envelope, "ts");
  if (cJSON_IsString(ts)) return decimal(ts->valuestring, stamp) && stamp;
  if (!cJSON_IsNumber(ts) || !std::isfinite(ts->valuedouble) || ts->valuedouble < 1 ||
      ts->valuedouble > 9007199254740991.0 || std::floor(ts->valuedouble) != ts->valuedouble)
    return false;
  stamp = static_cast<uint64_t>(ts->valuedouble);
  return true;
}

bool readStarterGrant(const cJSON *payload, const Ref &resource, StarterGrant &grant) {
  StarterGrant next;
  auto &batch = next.batch;
  if (!readId(payload, "farmEpoch", next.epoch) ||
      !readId(payload, "batchId", batch.id) ||
      !readId(payload, "speciesId", batch.species) ||
      !integer(get(payload, "quantity"), 1, 1, batch.count) ||
      !readRules(get(payload, "rules"), batch.rules)) return false;
  batch.resource = resource;
  batch.mature = true;
  batch.agedMs = batch.targetMs();
  grant = std::move(next);
  return true;
}

bool readOperation(const std::string &reqId, const cJSON *payload, Operation &op) {
  op = {};
  op.id = str(get(payload, "operationId"));
  if (!cJSON_IsObject(payload) || !uuid(reqId) || reqId != op.id ||
      !readId(payload, "farmEpoch", op.epoch)) return false;
  const auto action = str(get(payload, "action"));
  const bool hasSpecies = get(payload, "speciesId") != nullptr;
  if (hasSpecies && !readId(payload, "speciesId", op.species)) return false;

  if (action == "RELEASE") {
    op.action = Action::Release;
    return hasSpecies && readId(payload, "batchId", op.batch) &&
           integer(get(payload, "quantity"), 1, INT32_MAX, op.quantity) &&
           readRules(get(payload, "rules"), op.rules) &&
           readResource(get(payload, "resource"), op.resource);
  }
  if (get(payload, "batchId") || get(payload, "rules") || get(payload, "resource")) return false;
  if (action == "FEED") {
    op.action = Action::Feed;
    return !hasSpecies && integer(get(payload, "quantity"), 1, INT32_MAX, op.quantity);
  }
  if (action == "HARVEST") {
    op.action = Action::Harvest;
    return !get(payload, "quantity");
  }
  return false;
}

std::string encode(const State &state) {
  Writer out;
  out.number(state.epoch);
  out.number(state.revision);
  out.number(state.lastSeq);
  out.number(state.wallMs);
  out.number(state.flight.last);
  out.number(state.flight.stamp);
  out.number(state.flight.retry);
  out.number(state.flight.blocked);
  out.number(state.retiredThrough);

  out.number(state.batches.size());
  for (const auto &batch : state.batches) {
    out.number(batch.id);
    out.number(batch.species);
    out.number(batch.count);
    out.reference(batch.resource);
    out.rules(batch.rules);
    out.number(batch.agedMs);
    out.number(batch.feeds);
    out.number(batch.mature);
  }
  out.number(state.results.size());
  for (const auto &result : state.results) {
    out.text(result.id);
    out.text(result.code);
    out.number(result.stamp);
  }
  out.number(state.changes.size());
  for (const auto &change : state.changes) {
    out.number(change.seq);
    out.number(change.batch);
    const bool matured = change.result.id.empty();
    out.number(matured ? 0 : static_cast<uint8_t>(change.action));
    if (matured) continue;
    const Result *record = state.find(change.result.id);
    if (!record) return {};
    out.number(record - state.results.data());
    out.number(change.catches.size());
    for (const auto &caught : change.catches) {
      out.number(caught.batch);
      out.number(caught.count);
    }
  }
  const auto &pending = state.pending;
  out.text(pending.id);
  if (!pending.id.empty()) {
    out.number(pending.stamp);
    out.number(static_cast<uint8_t>(pending.action));
    out.number(pending.batch);
    out.number(pending.species);
    out.number(pending.quantity);
    if (pending.action == Action::Release) {
      out.reference(pending.resource);
      out.rules(pending.rules);
    }
  }
  return out.data.size() <= kMaxStateBytes ? std::move(out.data) : std::string{};
}

bool decode(const std::string &bytes, State &state) {
  const bool legacy = bytes.compare(0, 4, "RFM1") == 0;
  if (bytes.size() > kMaxStateBytes || (!legacy && bytes.compare(0, 4, "RFM2"))) return false;
  // 向前兼容原快照。未确认的批次、返回码及原在途请求身份逐项保留。
  Reader in{bytes};
  State next;
  next.epoch = in.number();
  next.revision = in.number();
  next.lastSeq = in.number();
  next.wallMs = in.number();
  next.flight.last = in.number();
  next.flight.stamp = in.number();
  if (!legacy) {
    next.flight.retry = static_cast<uint32_t>(in.number(UINT32_MAX));
    next.flight.blocked = in.number(1);
    next.retiredThrough = in.number();
  }
  const size_t batchCount = in.number(kCapacity);
  int fish = 0;
  for (size_t i = 0; i < batchCount && in.ok; ++i) {
    Batch item;
    item.id = in.number();
    item.species = in.number();
    item.count = int(in.number(kCapacity));
    item.resource = in.reference();
    item.rules = in.rules();
    item.agedMs = in.number(item.targetMs());
    // 次数只用于累计记录，允许读回超过历史规则上限的新存档。
    item.feeds = int(in.number(INT32_MAX));
    item.mature = in.number(1);
    fish += item.count;
    if (!item.id || !item.species || !item.count || fish > kCapacity ||
        item.mature != (item.agedMs == item.targetMs()) ||
        std::any_of(next.batches.begin(), next.batches.end(),
                    [&](const Batch &batch) { return batch.id == item.id; })) return false;
    next.batches.push_back(std::move(item));
  }
  const size_t records = in.number(kMaxOperations);
  for (size_t i = 0; i < records && in.ok; ++i) {
    Result result{in.text(36), in.text(48), legacy ? 0 : in.number()};
    if (!uuid(result.id) || !validKey(result.code, 48) || next.find(result.id)) return false;
    next.results.push_back(std::move(result));
  }
  const size_t changes = in.number(kMaxChanges);
  if (changes > next.lastSeq) return false;
  size_t expectedResult = SIZE_MAX;
  for (size_t i = 0; i < changes && in.ok; ++i) {
    Change change;
    change.seq = in.number(next.lastSeq);
    change.batch = in.number();
    if (change.seq != next.lastSeq - changes + 1 + i) return false;
    const auto kind = in.number(3);
    if ((kind == 0 || kind == uint8_t(Action::Release)) != (change.batch != 0)) return false;
    if (kind) {
      change.action = static_cast<Action>(kind);
      const size_t index = in.number(kMaxOperations - 1);
      if (index >= records || (expectedResult != SIZE_MAX && index != expectedResult)) return false;
      expectedResult = index + 1;
      // 非空的未确认操作记录是整个结果日志的后缀，按其顺序恢复。
      change.result = next.results[index];
      const size_t catches = in.number(kCapacity);
      for (size_t c = 0; c < catches && in.ok; ++c) {
        Catch caught{in.number(), int(in.number(kCapacity))};
        if (!caught.batch || !caught.count) return false;
        change.catches.push_back(caught);
      }
    }
    next.changes.push_back(std::move(change));
  }
  if (expectedResult != SIZE_MAX && expectedResult != records) return false;
  if ((!next.flight.last && (next.flight.retry || next.flight.blocked || next.flight.stamp)) ||
      (next.flight.last && (next.changes.empty() || !next.flight.stamp ||
      next.flight.last < next.changes.front().seq || next.flight.last > next.lastSeq ||
      next.flight.last - next.changes.front().seq >= 32))) return false;
  auto &pending = next.pending;
  pending.id = in.text(36);
  if (!pending.id.empty()) {
    if (!uuid(pending.id) || next.find(pending.id) || records == kMaxOperations) return false;
    pending.epoch = next.epoch;
    pending.stamp = legacy ? 0 : in.number();
    pending.action = static_cast<Action>(in.number(3));
    pending.batch = in.number();
    pending.species = in.number();
    pending.quantity = int(in.number(INT32_MAX));
    if (pending.action == Action::Release) {
      pending.resource = in.reference();
      pending.rules = in.rules();
      if (!pending.batch || !pending.species || !pending.quantity) return false;
    } else if (pending.action == Action::Feed) {
      if (!pending.quantity || pending.species || pending.batch) return false;
    } else if (pending.action != Action::Harvest || pending.quantity || pending.batch) return false;
  }
  if (!in.ok || in.offset != bytes.size() || !next.epoch || !next.revision) return false;
  state = std::move(next);
  return true;
}

bool writeChange(cJSON *json, const Change &change) {
  if (!json || !addId(json, "seq", change.seq)) return false;
  if (change.result.id.empty())
    return cJSON_AddStringToObject(json, "kind", "MATURED") && addId(json, "batchId", change.batch);

  const char *kind = nullptr;
  switch (change.action) {
    case Action::Release: kind = "RELEASE"; break;
    case Action::Feed: kind = "FEED"; break;
    case Action::Harvest: kind = "HARVEST"; break;
  }
  const bool applied = change.result.code == "DONE";
  if (!kind || !cJSON_AddStringToObject(json, "kind", kind) ||
      !cJSON_AddStringToObject(json, "operationId", change.result.id.c_str()) ||
      !cJSON_AddBoolToObject(json, "applied", applied) ||
      (change.action == Action::Release && !addId(json, "batchId", change.batch)) ||
      (!applied && !cJSON_AddStringToObject(json, "error", change.result.code.c_str()))) return false;
  if (!change.catches.empty()) {
    auto *catches = cJSON_AddArrayToObject(json, "catches");
    if (!catches) return false;
    for (const auto &caught : change.catches) {
      auto *entry = cJSON_CreateObject();
      if (!entry || !cJSON_AddItemToArray(catches, entry)) {
        cJSON_Delete(entry);
        return false;
      }
      if (!addId(entry, "batchId", caught.batch) ||
          !cJSON_AddNumberToObject(entry, "count", caught.count)) return false;
    }
  }
  return true;
}

bool writeSnapshot(cJSON *root, const State &state, uint64_t extraMs) {
  auto *doc = cJSON_AddObjectToObject(root, "fishFarmState");
  if (!doc || !addId(doc, "farmEpoch", state.epoch) ||
      !addId(doc, "stateRevision", state.revision) ||
      !cJSON_AddStringToObject(doc, "pendingOperationId", state.pending.id.c_str()) ||
      !addId(doc, "lastResultSeq", state.lastSeq) ||
      !cJSON_AddBoolToObject(doc, "canFeed", state.canFeed())) return false;
  auto *fish = cJSON_AddArrayToObject(doc, "fish");
  if (!fish) return false;
  for (const auto &batch : state.batches) {
    auto *entry = cJSON_CreateObject();
    if (!entry || !cJSON_AddItemToArray(fish, entry)) {
      cJSON_Delete(entry);
      return false;
    }
    // 成鱼状态和可捞权限以已经提交的 MATURED 为准。
    const int growth = batch.mature ? 1000 : std::min(999, batch.growthAt(extraMs));
    if (!addId(entry, "batchId", batch.id) ||
        !addResource(cJSON_AddObjectToObject(entry, "resource"), batch.resource) ||
        !cJSON_AddNumberToObject(entry, "count", batch.count) ||
        !cJSON_AddStringToObject(entry, "stage", batch.mature ? "MATURE" : "JUVENILE") ||
        !cJSON_AddNumberToObject(entry, "growthPermille", growth)) return false;
  }
  return true;
}

}  // namespace reef::farm

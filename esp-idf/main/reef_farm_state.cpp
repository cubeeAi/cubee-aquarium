#include "reef_farm_state.h"

#include <algorithm>

namespace reef::farm {

bool decimal(const char *text, uint64_t &result) {
  if (!text || !*text || (*text == '0' && text[1])) return false;
  uint64_t value = 0;
  size_t size = 0;
  for (; *text; ++text) {
    if (++size > 19 || *text < '0' || *text > '9') return false;
    const unsigned digit = *text - '0';
    if (value > (kDecimalMax - digit) / 10) return false;
    value = value * 10 + digit;
  }
  result = value;
  return true;
}

uint64_t Batch::targetMs() const {
  return uint64_t(rules.growSeconds) * 1000;
}

bool Batch::canFeed() const {
  return !mature;
}

int Batch::growthAt(uint64_t extraMs) const {
  const auto target = targetMs();
  if (!target || mature || agedMs >= target) return 1000;
  return int((agedMs + std::min(target - agedMs, extraMs)) * 1000 / target);
}

// 沿用原来的幼鱼起点和成鱼基准下限。只提高生长终点，避免放大新投放的鱼苗。
// 新旧批次都从冻结规则和已累计的进度推导体长，重启或换景不会再次放大。
float Batch::widthAt(uint64_t extraMs) const {
  const float juvenile = std::max(rules.juvenileWidth, 14);
  const float adult = 1.5f * std::max(rules.adultWidth, 26);
  return juvenile + (adult - juvenile) * growthAt(extraMs) / 1000.f;
}

const Result *State::find(const std::string &id) const {
  const auto found = std::find_if(results.begin(), results.end(),
                                 [&](const Result &result) { return result.id == id; });
  return found == results.end() ? nullptr : &*found;
}

void State::retireResults(uint64_t legacyCutoff) {
  if (results.size() <= kDedupWindow) return;
  // 每个未确认的操作结果对应队尾一条 change，成熟事件不占操作结果位置。
  const size_t unconfirmed = std::count_if(changes.begin(), changes.end(),
                                         [](const Change &change) { return !change.result.id.empty(); });
  const size_t limit = results.size() - std::max(kDedupWindow, unconfirmed);
  size_t removed = 0;
  for (; removed < limit; ++removed) {
    const uint64_t stamp = results[removed].stamp ? results[removed].stamp : legacyCutoff;
    if (!stamp) break;
    retiredThrough = std::max(retiredThrough, stamp);
  }
  results.erase(results.begin(), results.begin() + removed);
}

const char *State::admit(const Operation &op) {
  if (op.epoch < epoch) return "STALE_FARM_EPOCH";
  if (op.epoch > epoch) {
    // 平台递增的数字代次隔离旧鱼群、操作和在途报文。调用方先持久化副本。
    *this = {};
    epoch = op.epoch;
    revision = 1;
  }
  if (!op.stamp) return "BAD_PAYLOAD";
  if (!pending.id.empty()) return "BUSY";
  if (flight.blocked) return "REPORT_CONFLICT";
  // RFM1 的旧结果没有各自时间戳。首次收到新下行时，以这一条之前的时间作为迁移边界。
  retireResults(op.stamp - 1);
  if (op.stamp <= retiredThrough) return "STALE_OPERATION";
  // 成鱼状态和 MATURED 记录一起写盘，积压时仍给现有幼鱼保留成熟空间。
  // 同时给新投放批次和本操作结果预留空间，超限在发送 ACCEPTED 之前拒绝。
  const size_t juvenile = std::count_if(batches.begin(), batches.end(),
                                      [](const Batch &batch) { return !batch.mature; });
  constexpr uint64_t reserved = kCapacity + 2;
  if (results.size() >= kMaxOperations || changes.size() + juvenile + 2 > kMaxChanges ||
      lastSeq > kDecimalMax - reserved || revision > kDecimalMax - reserved)
    return "FARM_JOURNAL_FULL";
  pending = op;
  return nullptr;
}

bool State::canFeed() const {
  return std::any_of(batches.begin(), batches.end(), [](const Batch &batch) { return batch.canFeed(); });
}

uint64_t State::timeToMaturity() const {
  uint64_t least = UINT64_MAX;
  for (const auto &batch : batches) {
    if (!batch.mature) least = std::min(least, batch.targetMs() - batch.agedMs);
  }
  return least;
}

void State::advanceBatch(Batch &batch, uint64_t elapsedMs) {
  if (!batch.mature) batch.agedMs += std::min(elapsedMs, batch.targetMs() - batch.agedMs);
}

void State::advance(uint64_t elapsedMs) {
  for (auto &batch : batches) advanceBatch(batch, elapsedMs);
  matureBatches();
}

void State::append(Change &change) {
  change.seq = ++lastSeq;
  changes.push_back(std::move(change));
}

void State::matureBatches() {
  bool changed = false;
  for (auto &batch : batches) {
    if (batch.mature || batch.agedMs < batch.targetMs()) continue;
    if (changes.size() >= kMaxChanges || lastSeq == kDecimalMax) break;
    Change event;
    event.batch = batch.id;
    append(event);
    batch.mature = true;
    changed = true;
  }
  if (changed) ++revision;
}

// 在启动 HTTPS 前检查投放空间。同一代次在途操作独占投放槽位。
const char *State::releaseError() const {
  int used = 0;
  for (const auto &batch : batches) {
    if (batch.id == pending.batch) return "DUPLICATE_BATCH";
    used += batch.count;
  }
  return pending.quantity > pending.rules.capacity - used ? "CAPACITY_EXCEEDED" : nullptr;
}

const char *State::finish(const char *error) {
  Change outcome;
  const auto &op = pending;
  outcome.result.id = op.id;
  outcome.result.stamp = op.stamp;
  outcome.action = op.action;
  if (op.action == Action::Release) outcome.batch = op.batch;
  if (!error && op.action == Action::Release) {
    error = releaseError();
    if (!error)
      batches.push_back({op.batch, op.species, op.quantity, op.resource, op.rules});
  }
  if (!error && op.action == Action::Feed) {
    if (!canFeed()) error = "NO_FEEDABLE_FISH";
    for (auto &batch : batches) {
      if (!batch.canFeed()) continue;
      // quantity 是 Core 预留的鱼食成本。一次喂养为每个符合条件的批次计一次加速。
      // 保留累计统计和磁盘字段。达到旧规则的次数也继续推进幼鱼成长。
      if (batch.feeds < INT32_MAX) ++batch.feeds;
      advanceBatch(batch, uint64_t(batch.rules.boostSeconds) * 1000);
    }
  }
  if (!error && op.action == Action::Harvest) {
    for (const auto &batch : batches) {
      if (batch.mature && (!op.species || op.species == batch.species))
        outcome.catches.push_back({batch.id, batch.count});
    }
    if (outcome.catches.empty()) error = "NO_MATURE_FISH";
    else batches.erase(std::remove_if(batches.begin(), batches.end(), [&](const Batch &batch) {
      return batch.mature && (!op.species || op.species == batch.species);
    }), batches.end());
  }
  outcome.result.code = error ? error : "DONE";
  results.push_back(outcome.result);
  append(outcome);
  pending = {};
  if (!error) ++revision;
  matureBatches();
  return error;
}

bool State::acknowledge(uint64_t seq) {
  if (!flight.last || changes.empty() || seq < changes.front().seq || seq > flight.last) return false;
  // 批内 ACK 可以只确认前缀。剩余记录继续按原来的 seq 进入下一批请求。
  changes.erase(changes.begin(), changes.begin() + (seq - changes.front().seq + 1));
  retireResults();
  flight = {};
  return true;
}

}  // namespace reef::farm

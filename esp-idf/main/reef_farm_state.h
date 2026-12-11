#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "reef_assets.h"

namespace reef::farm {

// 物模型允许 12 条鱼。每个仍在成长的批次预留一项成熟补报空间。
inline constexpr size_t kCapacity = 12;
inline constexpr size_t kMaxChanges = 40;
// 最近 64 个操作保留可重放结果。未确认的结果即使超过窗口也不可回收。
inline constexpr size_t kDedupWindow = 64;
inline constexpr size_t kMaxOperations = 128;
inline constexpr uint64_t kDecimalMax = INT64_MAX;

// 使用模型指定的十进制字符串解析 ID。内部用整数比较代次、顺序和累计值。
bool decimal(const char *text, uint64_t &result);

// 成长规则由 Core 随投放冻结。已在缸里的批次不受后来投放所附规则影响。
struct Rules {
  uint64_t version = 0;
  int capacity = 0;
  int growSeconds = 0;
  int boostSeconds = 0;
  int maxFeeds = 0;  // 保留旧物模型和冻结规则字段，设备按幼鱼状态决定能否喂养。
  int juvenileWidth = 0;
  int adultWidth = 0;
};

enum class Action : uint8_t { Release = 1, Feed, Harvest };

// operationId 与 MQTT reqId 完全相同。batch 或 species 为零表示该字段缺省。
struct Operation {
  std::string id;
  uint64_t epoch = 0, stamp = 0;
  Action action = Action::Release;
  uint64_t batch = 0, species = 0;
  int quantity = 0;
  Ref resource;
  Rules rules;
};

// agedMs 记录已计入的成长量，包含在线、离线计时和投食加速。
// mature 表示成熟记录已经排入可靠补报。仅达到目标时长不足以标记为可捞。
struct Batch {
  uint64_t id = 0, species = 0;
  int count = 0;
  Ref resource;
  Rules rules;
  uint64_t agedMs = 0;
  int feeds = 0;
  bool mature = false;

  uint64_t targetMs() const;
  bool canFeed() const;
  // 只为 LCD 计算当前宽度。可提高两阶段的显示下限，不修改批次冻结的规则或成长量。
  int widthAt(uint64_t extraMs, int minJuvenile = 0, int minAdult = 0) const;
  int growthAt(uint64_t extraMs) const;
};

// 保留原下行时间戳，支持窗口回收后拦截已退休的命令。
struct Result {
  std::string id, code;
  uint64_t stamp = 0;
};

// 捞鱼按实际移除的批次及条数结算。成熟记录引用单个批次。
struct Catch {
  uint64_t batch = 0;
  int count = 0;
};

struct Change {
  uint64_t seq = 0;
  uint64_t batch = 0;
  // 独立成熟记录无 result。RELEASE 即使失败也携带接单时的批次 ID。
  Action action = Action::Release;
  Result result;
  std::vector<Catch> catches;
};

// 记录本次请求的边界及原始时间。可靠报文可由同一组不可变记录重建。
struct InFlight {
  uint64_t last = 0;
  uint64_t stamp = 0;
  uint32_t retry = 0;
  bool blocked = false;
};

// 所有成员由同一个网络 worker 管理。调用方修改副本并成功写盘后才发布新状态。
// rev 是全量鱼群修订号。仅出站请求状态变动或清理 ACK 不影响该修订号。
struct State {
  uint64_t epoch = 0, revision = 0;
  uint64_t lastSeq = 0, wallMs = 0;
  uint64_t retiredThrough = 0;
  std::vector<Batch> batches;
  std::vector<Result> results;
  std::vector<Change> changes;
  Operation pending;
  InFlight flight;

  // 优先重放窗口里的原回执。只能回收已经被 Core 确认的旧结果。
  const Result *find(const std::string &id) const;
  const char *admit(const Operation &op);
  bool canFeed() const;
  uint64_t timeToMaturity() const;
  const char *releaseError() const;

  // 把经过的单调时间加到所有未成熟批次，并为本次达到目标的批次生成事件。
  // 如果通过可信校时补算断电，调用方使用 advanceBatch 只处理重启前的批次。
  void advance(uint64_t elapsedMs);
  void advanceBatch(Batch &batch, uint64_t elapsedMs);
  void matureBatches();

  // 提交当前接单的结果。调用方提前检查素材安装、存储和其他执行条件。
  // error 非空时只记录未执行结果，成功时变更鱼群并可靠上报实际捞出的批次。
  const char *finish(const char *error = nullptr);

  // 仅当前在途范围内的最大连续序号可以确认。明确确认后才移除队首。
  bool acknowledge(uint64_t seq);

 private:
  void append(Change &change);
  void retireResults(uint64_t legacyCutoff = 0);
};

}  // namespace reef::farm

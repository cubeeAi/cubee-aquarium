#pragma once

#include "reef_farm_state.h"
#include "cJSON.h"

namespace reef::farm {

inline constexpr char kApplyFarm[] = "managed_aquarium_applyFishFarmOperation";
inline constexpr char kReportFarm[] = "reportFishFarmChanges";
inline constexpr size_t kMaxStateBytes = 20 * 1024;

// 解析可选或按操作类型必填的参数，ID 保留精确十进制值。
bool readOperation(const std::string &reqId, const cJSON *payload, Operation &op);
bool readCommandStamp(const cJSON *envelope, uint64_t &stamp);

// 首批资源来自固件随包产物，代次、批次和冻结规则由 Core 返回。
struct StarterGrant {
  uint64_t epoch = 0;
  Batch batch;
};
bool readStarterGrant(const cJSON *payload, const Ref &resource, StarterGrant &grant);

// 磁盘格式显式记录字段和长度，与编译器结构体填充无关。
// 同一格式保存成长、接单、最终结果和完整的未确认变更。
std::string encode(const State &state);
bool decode(const std::string &bytes, State &state);

// 提取当前物模型上的正十进制整数，拒绝 JSON number 和空值。
bool readId(const cJSON *json, const char *key, uint64_t &value);
bool addId(cJSON *json, const char *key, uint64_t value);
bool addResource(cJSON *json, const Ref &resource);

// 按 Core 的 wire 格式写入结果与快照，保持字符串 ID 和 JSON 整数的类型。
bool writeChange(cJSON *json, const Change &change);
bool writeSnapshot(cJSON *root, const State &state, uint64_t extraMs);
}  // namespace reef::farm

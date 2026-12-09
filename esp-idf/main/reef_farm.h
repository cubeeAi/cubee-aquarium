#pragma once

#include <memory>
#include <vector>

#include "reef_farm_codec.h"
#include "reef_scene.h"

namespace reef::farm {

// LCD 只读取不可变精灵和最后持久化的成长基线。帧间宽度变化无需分配内存或写盘。
struct VisibleBatch {
  Batch batch;
  std::shared_ptr<const FishSprite> sprite;
};

struct Visual {
  uint64_t epoch = 0;
  uint64_t atMs = 0;
  std::vector<VisibleBatch> batches;
};

// 在资源文件系统挂载后恢复，tick 在关闭无线电时也会定时调用。
void prepare();
void tick(uint64_t now);
void clockSynchronized();

std::shared_ptr<const Visual> visual();

// 在 ACK 入队之前持久化接单意图。重复命令只返回已有结果或接单状态。
std::string admit(const Operation &op, bool acceptingNew = true);

// worker 在 ACK 失败后按间隔重试，直到该接单意图成功入队或有界结束。
std::string acceptanceDue();
void accepted(const std::string &id);

// 在现有 MQTT worker 驱动已接单命令。取址与下载由场景资源任务执行。
void drive();
void completeInstallation(reef::Result result);
Result pendingAck();
void clearAck(const std::string &id);

// 设备在可信校时前仍然按单调时间推进。软重启前额外写一次成长检查点。
void checkpoint();

struct ReportCursor {
  uint64_t epoch = 0, revision = 0, acknowledged = 0;
};

// 首次连接、业务状态变化以及 Core 确认变更后生成全量快照。
bool addReport(cJSON *root, const ReportCursor &sent, ReportCursor &next);

// 保持当前在途批次的边界、reqId 与正文。返回空字符串表示没有可发记录。
void reportSessionStarted();
std::string changeRequest(uint64_t stamp);
bool acceptResponse(cJSON *doc);

}  // namespace reef::farm

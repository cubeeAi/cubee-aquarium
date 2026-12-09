#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "cJSON.h"
#include "reef_assets.h"

namespace reef {
inline constexpr char kApply[] = "applySceneComposition";
inline constexpr char kLookup[] = "getResourceDownloadUrls";

struct PlacedImage {
  int x, y;
  Image image;
};

// Frame 在磁盘写入完成后一次性交给 LCD 线程。空背景像素表示复用固件内置背景。
struct Frame {
  Palette palette;
  Image background;
  std::vector<PlacedImage> objects;
  std::vector<Image> fish;
};

// 成长鱼精灵用独立色表保存，随后合成到任意造景。场景切换不会释放正在显示的鱼。
struct FishSprite {
  Palette palette;
  Image image;
};

struct Result {
  std::string id, code;
  bool farmAsset = false;
  std::shared_ptr<const FishSprite> sprite{};
};

struct ReportCursor {
  uint32_t layout = 0, catalog = 0;
};

// prepare 在 NVS 初始化后、网络启动前调用。不可写时仍可显示出厂布局。
void prepare();
std::shared_ptr<const Frame> frame();

// MQTT 校验与排队由网络线程处理。存储、取址等待和 HTTPS 在单个场景任务内串行执行。
bool validCommand(const std::string &id, const cJSON *payload);
std::string replay(const std::string &id);
const char *submit(const std::string &id, const cJSON *payload);
Result takeResult();

// 进度以原造景 reqId 关联。遥测入队后才移除该阶段。
struct SceneProgress {
  std::string id;
  const char *stage = nullptr;
  int percent = -1;  // 尚不能计算总进度或已经进入安装阶段。
};
SceneProgress pendingProgress();
bool addProgress(cJSON *root, const SceneProgress &item);
void clearProgress(const SceneProgress &sent);

// 启动时读取已安装的精灵。新资源走同一个场景安装租约、缓存和取址流程。
std::shared_ptr<const FishSprite> loadFishSprite(const Ref &resource);
const char *submitFishSprite(const std::string &id, const Ref &resource);

// 串口用同一取址和下载链探测发布产物。结果只写串口，临时包不入库。
const char *probeFishResource(const Ref &resource);

// 请求达到发送时间时返回同一个 reqId 的重试报文；只消费完全匹配的响应。
std::string lookupMessage(uint64_t now);
bool acceptLookup(cJSON *envelope);

// 根据游标合并应上报的布局和清单，首次连接同时附带资源加载能力。
bool addReport(cJSON *root, const ReportCursor &sent, ReportCursor &current);
}  // namespace reef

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

// 保留包内素材键，供显示层匹配原生朝向与游动配置。
struct SceneFish {
  Image image;
  std::string key;
};

// Frame 持有完整 RIP1 画面，验证成功后一次性交给 LCD 线程。
struct Frame {
  // 无造景只隐藏底图、前景和植被，水光、游动与摆件仍使用基准海域参数。
  bool waterOnly = false;
  std::string backgroundKey;  // 当前背景对应的前景遮挡区域。
  Palette palette;
  Image background;
  std::vector<PlacedImage> objects;
  std::vector<SceneFish> fish;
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
// 鱼场恢复后先续交已经持久化的首绑回执，普通重启无需等待网络。
void recoverStarter();
// 只有当前帧真正显示后，才能上报对应布局。
void rendered(const std::shared_ptr<const Frame>&frame);
std::shared_ptr<const Frame> frame();

// MQTT 校验与排队由网络线程处理。存储、取址等待和 HTTPS 在单个场景任务内串行执行。
// 包含串口触发的压缩和探测，资源写入期间不允许升级。
bool sceneBusy();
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

// 串口按需将闲置的原版鱼包无损压缩，正在使用的鱼包留待空闲时再处理。
const char *compactFishCache();

// 串口用同一取址和下载链探测发布产物。结果只写串口，临时包不入库。
const char *probeResource(const Ref &resource, bool scene);

// 请求达到发送时间时返回同一个 reqId 的重试报文；只消费完全匹配的响应。
std::string lookupMessage(uint64_t now);
bool acceptLookup(cJSON *envelope);

// MQTT worker 在订阅和身份校验完成后驱动开局成鱼请求。只认可匹配的 Core 业务成功回执。
void starterSessionStarted();
bool starterCommitPending();
bool starterBlocksFarmAdmission();
std::string starterMessage(uint64_t now, uint64_t stamp);
bool acceptStarterResponse(cJSON *envelope, uint64_t now);

// 根据游标合并应上报的布局和清单，首次连接同时附带资源加载能力。
bool addReport(cJSON *root, const ReportCursor &sent, ReportCursor &current);
}  // namespace reef

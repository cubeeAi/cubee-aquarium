#include "reef_local.h"

#include <algorithm>
#include <cstring>
#include "esp_spiffs.h"
#include "nvs_flash.h"

namespace reef::local {
namespace {
// 生成的索引只包含已校验的素材键、短文件名、类型及左上角坐标。
// 运行时还要校验包内信息，防止只更新了应用或只更新了 SPIFFS 时串用素材。
struct Placement {
  const char *path;
  const char *key;
  unsigned kind;
  int x, y;
};
#include "local_layout.h"

constexpr uint64_t kSaveIntervalMs = 60000;
constexpr char kSaveKey[] = "growth_v1";
// 读取真实 ZIP/RZP，校验 CRC 后保留页表。摆件边界使用与显示层相同的场景缩放。
bool load(const Placement &item, Frame &frame, farm::Visual &visual) {
  auto stream = openRaq(item.path, true);
  if (!stream || stream->info.key != item.key || stream->info.kind != item.kind) return false;
  const auto &info = stream->info;
  Image image{};
  image.stream = stream;
  image.width = info.width;
  image.height = info.height;
  if (item.kind == unsigned(Kind::Scene)) {
    frame.backgroundKey = item.key;
    frame.background = std::move(image);
  } else if (item.kind == unsigned(Kind::Object)) {
    const auto scale = frame.background.stream->info.seats[info.seat].scale;
    auto pixels = [scale](int raw) { return std::max(1, (raw * scale + 50) / 100); };
    if (item.x + pixels(info.width) > kWidth || item.y + pixels(info.height) > kHeight) return false;
    frame.objects.push_back({item.x, item.y, std::move(image)});
  } else {
    // 重复选择同种鱼时共用一个成长进度和一份精灵，游动位置仍各自独立。
    for (auto &entry : visual.batches) {
      if (entry.batch.resource.key == item.key) {
        ++entry.batch.count;
        return true;
      }
    }
    auto sprite = std::make_shared<FishSprite>();
    sprite->image = std::move(image);
    farm::Batch batch{};
    batch.resource.key = item.key;
    batch.count = 1;
    batch.rules.growSeconds = kGrowSeconds;
    batch.rules.boostSeconds = kBoostSeconds;
    batch.rules.juvenileWidth = 23;
    batch.rules.adultWidth = 36;  // Batch::widthAt 统一计算 1.5 倍成鱼终点。
    visual.batches.push_back({std::move(batch), std::move(sprite)});
  }
  return true;
}
}  // namespace

// 本地版用同一分区的资源文件，但从不读写联网版的布局、鱼场、配网或设备身份。
bool Tank::prepare(uint64_t now) {
  esp_vfs_spiffs_conf_t config{};
  config.base_path = "/reef";
  config.partition_label = "spiffs";
#if REEF_WEB
  // 换景前旧画面仍持有页表，新画面校验成功后才释放。
  config.max_files = 2 * (kObjects + kFish + 1) + 1;
#else
  config.max_files = kObjects + kFish + 2;  // 含背景和装载时临时打开的校验文件。
#endif
  if (auto err = esp_vfs_spiffs_register(&config); err != ESP_OK) {
    printf("REEF_LOCAL mount_failed=%s\n", esp_err_to_name(err));
    return false;
  }
  frame = std::make_shared<Frame>();
  visual = std::make_shared<farm::Visual>();
  for (const auto &item : kLayout) {
    if (!load(item, *frame, *visual)) {
      printf("REEF_LOCAL invalid_asset_or_placement=%s file=%s\n", item.key, item.path);
      return false;
    }
  }
  visual->atMs = lastAttempt = now;
  restore();
#if REEF_WEB
  restoreLayout(now);
#endif
  report(now);
  return true;
}

// 没有可信墙钟时仅累计通电时间。读取异常时保留旧数据，不用空进度覆盖。
void Tank::restore() {
  auto err = nvs_flash_init();
  if (err == ESP_OK) err = nvs_open("reef_local", NVS_READWRITE, &storage);
  if (err != ESP_OK) {
    printf("REEF_LOCAL storage_unavailable=%s\n", esp_err_to_name(err));
    return;
  }
  size_t size = sizeof ages;
  err = nvs_get_blob(storage, kSaveKey, ages, &size);
  if (err == ESP_ERR_NVS_NOT_FOUND) {
    writable = true;
    return;
  }
  if (err != ESP_OK || (size != sizeof ages && size != sizeof(Age)*kFish)) {
    printf("REEF_LOCAL invalid_save=%s bytes=%u\n", esp_err_to_name(err), unsigned(size));
    return;
  }
  writable = true;
  for (auto &entry : visual->batches) restoreAge(entry.batch);
}

// 完整素材键决定鱼龄，不能把退出的鱼龄传给占用同一位置的新鱼。
void Tank::restoreAge(farm::Batch &b) {
  if (!writable) return;
  for (const auto &age : ages) {
    if (std::strncmp(age.key, b.resource.key.c_str(), sizeof age.key) != 0) continue;
    b.agedMs = std::min<uint64_t>(age.ms, b.targetMs());
    b.mature = b.agedMs == b.targetMs();
    break;
  }
}

#if REEF_WEB
// 路径只来自内部槽或编译期出厂表。实际素材与声明必须一致。
bool Tank::loadPlacement(std::string path, const std::string &key, unsigned kind, int x, int y,
                         Frame &next, farm::Visual &school) {
  if (path.empty()) for (const auto &item : kLayout) if (key == item.key) path = item.path;
  return !path.empty() && load({path.c_str(), key.c_str(), kind, x, y}, next, school);
}
#endif

// 屏幕用 widthAt 对两次检查点之间的时间插值。提交时只结算一次时间差，
// 喂食奖励仅给幼鱼。成鱼也可以继续追食，体长不会超过目标。
void Tank::advance(uint64_t now, bool feeding) {
  const auto elapsed = now - visual->atMs;
  for (auto &entry : visual->batches) {
    auto &b = entry.batch;
    if (b.mature) continue;
    const auto bonus = feeding ? uint64_t(b.rules.boostSeconds) * 1000 : 0;
    b.agedMs = std::min(b.targetMs(), b.agedMs + elapsed + bonus);
    b.mature = b.agedMs == b.targetMs();
    dirty = true;
  }
  visual->atMs = now;
}

// 保持写入有界。连续喂食也只在分钟检查点或主动重启时写一次，成熟后停写。
void Tank::tick(uint64_t now) {
#if REEF_WEB
  if (editing && now - lastPacket > 30000) cancelUpload();
#endif
  if (now - lastAttempt >= kSaveIntervalMs) checkpoint(now);
}

void Tank::feed(uint64_t now) {
  advance(now, true);
}

bool Tank::checkpoint(uint64_t now) {
  lastAttempt = now;
  advance(now, false);
  if (!dirty) return true;
  if (!writable) return false;
  decltype(ages) saved{};
  size_t i = 0;
  for (const auto &entry : visual->batches) {
    const auto &b = entry.batch;
    if (i >= kFish || b.resource.key.size() >= sizeof saved[i].key) {
      printf("REEF_LOCAL invalid_growth_entry\n");
      return false;
    }
    std::memcpy(saved[i].key, b.resource.key.data(), b.resource.key.size());
    saved[i++].ms = uint32_t(b.agedMs);
  }
#if REEF_WEB
  // 已移出的鱼种按最近入缸顺序保留，最多十二种，不扩大 NVS 写入频率。
  for (const auto &age : ages) {
    if (i == 2*kFish || !age.key[0]) break;
    bool present = false;
    for (size_t j = 0; j < i; ++j)
      if (!std::strncmp(saved[j].key, age.key, sizeof age.key)) present = true;
    if (!present) saved[i++] = age;
  }
#endif
  auto err = nvs_set_blob(storage, kSaveKey, saved, sizeof saved);
  if (err == ESP_OK) err = nvs_commit(storage);
  if (err != ESP_OK) {
    printf("REEF_LOCAL save_failed=%s\n", esp_err_to_name(err));
    return false;
  }
  std::memcpy(ages, saved, sizeof ages);
  dirty = false;
  return true;
}

// 串口 STATE 使用和画面相同的插值时间，即使还没写盘也能看到最新进度。
void Tank::report(uint64_t now) const {
  printf("REEF_LOCAL scene=%s grow_s=%d boost_s=%d writable=%d\n",
         frame->backgroundKey.c_str(), kGrowSeconds, kBoostSeconds, int(writable));
  for (const auto &entry : visual->batches) {
    const auto &b = entry.batch;
    printf("REEF_LOCAL_FISH key=%s count=%d growth_permille=%d\n",
           b.resource.key.c_str(), b.count, b.growthAt(now - visual->atMs));
  }
}
}  // namespace reef::local

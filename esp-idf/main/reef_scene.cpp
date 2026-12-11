#include "reef_scene.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <dirent.h>
#include <limits>
#include <mutex>
#include <optional>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_random.h"
#include "esp_spiffs.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "reef_farm.h"
#include "services/mqtt_protocol.h"

namespace reef {
namespace {
using mqtt_protocol::Json;
constexpr char kTag[] = "reef_scene", kPath[] = "/reef", kPart[] = "spiffs";
constexpr char kStorage[] = "reef_scene", kStateKey[] = "layout_v1";
constexpr char kTemp[] = "/reef/.incoming";
constexpr char kStarterPacketKey[] = "starter_pkt_v1";
constexpr char kCacheVersionKey[] = "seed_cache";
constexpr uint8_t kStarterCacheVersion = 1;
constexpr size_t kStarterPacketBytes = 1024;
constexpr std::array<uint64_t, 5> kStarterRetryMs{5000, 15000, 30000, 60000, 120000};
constexpr uint64_t kStarterUnsupportedMs = 300000;
constexpr uint64_t kStarterStoreRetryMs = 3000;
constexpr size_t kStateBytes = 6144;
constexpr int kRecentResults = 4, kBatchSize = 4, kUrlLength = 384;
constexpr int kTimeoutMs = 8000, kLookupTimeoutMs = 16000, kApplyTimeoutMs = 120000;

// 三个文件直接使用已发布的 RIP1 字节。安装路径和遥测都使用同一个产物 ID。
extern const uint8_t sunriseStart[] asm("_binary_388966570388357120_rip_start");
extern const uint8_t sunriseEnd[] asm("_binary_388966570388357120_rip_end");
extern const uint8_t seaweedStart[] asm("_binary_388970329772392449_rip_start");
extern const uint8_t seaweedEnd[] asm("_binary_388970329772392449_rip_end");
extern const uint8_t gobyStart[] asm("_binary_388967363699015681_rip_start");
extern const uint8_t gobyEnd[] asm("_binary_388967363699015681_rip_end");

struct StarterPackage {
  const char *id, *key;
  const uint8_t *start, *end;

  Ref ref() const { return {id, key}; }
  size_t size() const { return end - start; }
};

constexpr StarterPackage kStarterScene{"388966570388357120", "coral-sunrise", sunriseStart, sunriseEnd};
constexpr StarterPackage kStarterObject{"388970329772392449", "kenney-seaweed-green-b", seaweedStart, seaweedEnd};
constexpr StarterPackage kStarterFish{"388967363699015681", "lantern-goby-jade", gobyStart, gobyEnd};
constexpr const StarterPackage *kStarter[] = {&kStarterScene, &kStarterObject, &kStarterFish};

const StarterPackage *starterPackage(const std::string &id) {
  for (const auto *package : kStarter)
    if (id == package->id) return package;
  return nullptr;
}

// 只读流让同一套 RIP1 校验也能在 SPIFFS 不可写时从固件闪存加载开局画面。
FILE *openStarter(const StarterPackage &package) {
  return fmemopen(const_cast<uint8_t *>(package.start), package.size(), "rb");
}

struct Position {
  Ref resource;
  std::string id;
  int x, y;
};

struct Stock {
  Ref resource;
  int count;
};

struct Layout {
  std::string epoch, lastApplied;
  int revision = 1;
  // 仅存入本地 NVS，与展示鱼删除和布局修订号同一事务提交。
  bool starterGranted = false;
  Ref background;
  std::vector<Position> objects;
  std::vector<Stock> fish;
};

struct Job {
  std::string id;
  Layout requested;
};

// 状态锁只保护租约、任务交接与快照。HTTPS、NVS、SPIFFS 及 JSON 序列化在锁外进行。
std::mutex stateMutex;
Layout current;
std::vector<Result> recent;
std::vector<Item> catalog;
ReportCursor generation{1, 1};
std::shared_ptr<const Frame> currentFrame;
Result completed;
std::deque<SceneProgress> progress;
constexpr char kDownloading[] = "DOWNLOADING";

void setProgress(const std::string &id, const char *stage, int percent = -1) {
  std::lock_guard<std::mutex> guard(stateMutex);
  // 只保留每个阶段的最新进度。网络线程正在发送旧百分比时仍能看到更新。
  if (!progress.empty() && progress.front().id != id) progress.clear();
  if (!progress.empty() && progress.back().stage == stage) {
    progress.back().percent = std::max(progress.back().percent, percent);
  } else {
    progress.push_back({id, stage, percent});
  }
}
bool running = false;
bool mounted = false;
nvs_handle_t stateStore = 0;

struct Lookup {
  std::string id, message;
  std::vector<std::string> artifacts, urls;
  TaskHandle_t waiter = nullptr;
  uint64_t next = 0;
  bool complete = false;
};
Lookup lookup;

// 上报流转只由 MQTT worker 处理。掉电后从布局中的完成标记判断是否需要再次请求。
struct StarterReport {
  std::string id, message, receipt;
  std::optional<farm::StarterGrant> grant;
  uint64_t next = 0;
  size_t attempt = 0;
  bool receiptStored = false;
} starterReport;

const cJSON *get(const cJSON *item, const char *key) {
  return cJSON_GetObjectItemCaseSensitive(item, key);
}

std::string str(const cJSON *value) {
  return cJSON_IsString(value) && value->valuestring ? value->valuestring : "";
}

bool number(const cJSON *value, int min, int max, int &out) {
  if (!cJSON_IsNumber(value) || value->valuedouble < min || value->valuedouble > max ||
      !std::isfinite(value->valuedouble) || std::floor(value->valuedouble) != value->valuedouble)
    return false;
  out = int(value->valuedouble);
  return true;
}

std::string json(const cJSON *value) {
  std::unique_ptr<char, decltype(&cJSON_free)> bytes(cJSON_PrintUnformatted(value), cJSON_free);
  return bytes ? bytes.get() : "";
}

std::string uuid() {
  std::array<uint8_t, 16> b{};
  esp_fill_random(b.data(), b.size());
  b[6] = (b[6] & 0x0f) | 0x40;
  b[8] = (b[8] & 0x3f) | 0x80;
  char out[37];
  snprintf(out, sizeof out, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
           b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
           b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
  return out;
}

bool parseRef(const cJSON *doc, Ref &value) {
  if (!cJSON_IsObject(doc)) return false;
  const auto *artifact = get(doc, "artifactId");
  const auto *asset = get(doc, "assetKey");
  const auto *builtin = get(doc, "builtinKey");
  if (builtin) {
    if (artifact || asset) return false;
    value.key = str(builtin);
    return validKey(value.key);
  }
  value = {str(artifact), str(asset)};
  return validArtifact(value.artifact) && validKey(value.key);
}

// 空摆件和空鱼群是可生效的布局。总量、坐标和重复实例在启动下载前验证。
bool parseLayout(const cJSON *doc, Layout &out, bool stored) {
  out.epoch = str(get(doc, stored ? "layoutEpoch" : "expectedLayoutEpoch"));
  if (!validKey(out.epoch, 36) ||
      !number(get(doc, stored ? "layoutRevision" : "expectedLayoutRevision"),
              1, std::numeric_limits<int>::max(), out.revision)) return false;
  if (const auto *req = stored ? get(doc, "lastAppliedReqId") : nullptr) {
    out.lastApplied = str(req);
    if (!validKey(out.lastApplied, 64)) return false;
  }
  const auto *composition = get(doc, "composition");
  if (!cJSON_IsObject(composition) || !parseRef(get(composition, "scene"), out.background)) return false;
  const auto *objects = get(composition, "objects");
  const auto *fish = get(composition, "fish");
  if (!cJSON_IsArray(objects) || cJSON_GetArraySize(objects) > kObjects ||
      !cJSON_IsArray(fish) || cJSON_GetArraySize(fish) > kFish) return false;
  const cJSON *entry = nullptr;
  cJSON_ArrayForEach(entry, objects) {
    Position prop;
    prop.id = str(get(entry, "instanceId"));
    if (!validKey(prop.id, 64) || !parseRef(get(entry, "resource"), prop.resource) ||
        !number(get(entry, "x"), 0, kWidth - 1, prop.x) ||
        !number(get(entry, "y"), 0, kHeight - 1, prop.y) ||
        std::any_of(out.objects.begin(), out.objects.end(),
                    [&](const Position &p) { return p.id == prop.id; })) return false;
    out.objects.push_back(std::move(prop));
  }
  int total = 0;
  cJSON_ArrayForEach(entry, fish) {
    Stock stock;
    if (!parseRef(get(entry, "resource"), stock.resource) ||
        !number(get(entry, "count"), 1, kFish, stock.count) ||
        total + stock.count > kFish ||
        std::any_of(out.fish.begin(), out.fish.end(),
                    [&](const Stock &s) { return s.resource == stock.resource; })) return false;
    total += stock.count;
    out.fish.push_back(std::move(stock));
  }
  return true;
}

bool addRef(cJSON *doc, const Ref &value) {
  if (!doc) return false;
  if (value.artifact.empty()) return cJSON_AddStringToObject(doc, "builtinKey", value.key.c_str());
  return cJSON_AddStringToObject(doc, "artifactId", value.artifact.c_str()) &&
         cJSON_AddStringToObject(doc, "assetKey", value.key.c_str());
}

cJSON *appendObject(cJSON *array) {
  Json item(cJSON_CreateObject(), cJSON_Delete);
  if (!item || !cJSON_AddItemToArray(array, item.get())) return nullptr;
  return item.release();
}

bool addLayout(cJSON *root, const Layout &layout) {
  auto *doc = cJSON_AddObjectToObject(root, "sceneLayout");
  if (!doc || !cJSON_AddStringToObject(doc, "layoutEpoch", layout.epoch.c_str()) ||
      !cJSON_AddNumberToObject(doc, "layoutRevision", layout.revision) ||
      (!layout.lastApplied.empty() &&
       !cJSON_AddStringToObject(doc, "lastAppliedReqId", layout.lastApplied.c_str()))) return false;
  auto *composition = cJSON_AddObjectToObject(doc, "composition");
  if (!composition || !addRef(cJSON_AddObjectToObject(composition, "scene"), layout.background))
    return false;
  auto *objects = cJSON_AddArrayToObject(composition, "objects");
  auto *fish = cJSON_AddArrayToObject(composition, "fish");
  if (!objects || !fish) return false;
  for (const auto &prop : layout.objects) {
    auto *item = appendObject(objects);
    if (!item || !cJSON_AddStringToObject(item, "instanceId", prop.id.c_str()) ||
        !addRef(cJSON_AddObjectToObject(item, "resource"), prop.resource) ||
        !cJSON_AddNumberToObject(item, "x", prop.x) ||
        !cJSON_AddNumberToObject(item, "y", prop.y)) return false;
  }
  for (const auto &stock : layout.fish) {
    auto *item = appendObject(fish);
    if (!item || !addRef(cJSON_AddObjectToObject(item, "resource"), stock.resource) ||
        !cJSON_AddNumberToObject(item, "count", stock.count)) return false;
  }
  return true;
}

bool addCatalog(cJSON *root, const std::vector<Item> &items) {
  auto *doc = cJSON_AddObjectToObject(root, "localResources");
  if (!doc) return false;
  auto *scenes = cJSON_AddArrayToObject(doc, "scenes");
  auto *objects = cJSON_AddArrayToObject(doc, "objects");
  auto *fish = cJSON_AddArrayToObject(doc, "fish");
  if (!scenes || !objects || !fish) return false;
  for (const auto &entry : items) {
    auto *array = entry.kind == Kind::Scene ? scenes : entry.kind == Kind::Object ? objects : fish;
    auto *item = appendObject(array);
    if (!addRef(item, entry.ref) ||
        (entry.kind != Kind::Scene && !cJSON_AddNumberToObject(item, "count", entry.count))) return false;
  }
  return true;
}

Layout defaults(bool starterGranted) {
  Layout layout;
  layout.epoch = uuid();
  layout.starterGranted = starterGranted;
  layout.background = kStarterScene.ref();
  layout.objects.push_back({kStarterObject.ref(), "starter-seaweed", 120, 165});
  // 开局展示鱼直接用成鱼精灵。Core 的批次授权到达前，不在鱼场创建可结算批次。
  if (!starterGranted) layout.fish.push_back({kStarterFish.ref(), 1});
  return layout;
}

std::string resourcePath(const std::string &id) {
  return std::string(kPath) + "/" + id + ".rip";
}

bool loadAsset(Kind kind, const Ref &ref, Palette &palette, Image &out) {
  if (ref.artifact.empty()) return false;
  // 开局产物的闪存副本和安装文件同源。直接读闪存可让启动画面独立于 SPIFFS，
  // 并省下默认背景的 120×120 字节解码缓冲，给 MQTT 和 HTTPS 交握留空间。
  const auto *starter = starterPackage(ref.artifact);
  FILE *source = starter ? openStarter(*starter) : fopen(resourcePath(ref.artifact).c_str(), "rb");
  std::unique_ptr<FILE, decltype(&fclose)> file(source, fclose);
  return inspectPackage(file.get(), ref.artifact, nullptr, kind, ref.key, &palette, &out,
                        starter ? starter->start : nullptr);
}

int available(const std::vector<Item> &items, Kind kind, const Ref &ref) {
  const auto found = std::find_if(items.begin(), items.end(),
      [&](const Item &item) { return item.kind == kind && item.ref == ref; });
  return found == items.end() ? 0 : found->count;
}

// 真实摆件尺寸和单种数量在下载后检查。构建候选画面时不触碰当前画面。
const char *buildFrame(const Layout &layout, const std::vector<Item> &items, Frame &next) {
  if (!loadAsset(Kind::Scene, layout.background, next.palette, next.background))
    return "RESOURCE_INVALID";
  size_t bytes = next.background.pixels.size();
  for (const auto &prop : layout.objects) {
    const int instances = std::count_if(layout.objects.begin(), layout.objects.end(),
                          [&](const Position &p) { return p.resource == prop.resource; });
    if (instances > available(items, Kind::Object, prop.resource)) return "RESOURCE_INVALID";
    PlacedImage placed{prop.x, prop.y, {}};
    if (!loadAsset(Kind::Object, prop.resource, next.palette, placed.image)) return "RESOURCE_INVALID";
    if (prop.x + placed.image.width * 2 > kWidth || prop.y + placed.image.height * 2 > kHeight)
      return "OBJECT_OUT_OF_BOUNDS";
    bytes += placed.image.pixels.size();
    if (bytes > kDecodedBytes) return "LAYOUT_TOO_LARGE";
    next.objects.push_back(std::move(placed));
  }
  for (const Stock &stock : layout.fish) {
    if (stock.count > available(items, Kind::Fish, stock.resource)) return "RESOURCE_INVALID";
    Image image;
    if (!loadAsset(Kind::Fish, stock.resource, next.palette, image)) return "RESOURCE_INVALID";
    bytes += image.pixels.size() * stock.count;
    if (bytes > kDecodedBytes) return "LAYOUT_TOO_LARGE";
    for (int n = 0; n < stock.count; ++n) next.fish.push_back({image, stock.resource.key});
  }
  return nullptr;
}

size_t cacheBytes = 0;

std::vector<Result> withResult(std::vector<Result> results, const Result &result) {
  if (results.size() >= kRecentResults) results.erase(results.begin());
  results.push_back(result);
  return results;
}

// 一个 NVS 值同时保存布局与近期结果。写入失败不切换画面，也不会回报 DONE。
bool persist(const Layout &layout, const std::vector<Result> &results) {
  if (!stateStore) return false;
  Json saved(cJSON_CreateObject(), cJSON_Delete);
  if (!saved || !addLayout(saved.get(), layout) ||
      !cJSON_AddBoolToObject(saved.get(), "starterGranted", layout.starterGranted)) return false;
  auto *records = cJSON_AddArrayToObject(saved.get(), "results");
  if (!records) return false;
  for (const Result &result : results) {
    auto *record = appendObject(records);
    if (!record || !cJSON_AddStringToObject(record, "reqId", result.id.c_str()) ||
        !cJSON_AddStringToObject(record, "code", result.code.c_str())) return false;
  }
  const std::string bytes = json(saved.get());
  if (bytes.empty() || bytes.size() > kStateBytes) return false;
  esp_err_t status = nvs_set_blob(stateStore, kStateKey, bytes.data(), bytes.size());
  if (status == ESP_OK) status = nvs_commit(stateStore);
  if (status != ESP_OK) ESP_LOGW(kTag, "scene storage write failed: %s", esp_err_to_name(status));
  return status == ESP_OK;
}

bool restore(size_t size, Layout &layout, std::vector<Result> &results) {
  if (!size || size > kStateBytes) return false;
  std::string bytes(size, '\0');
  if (nvs_get_blob(stateStore, kStateKey, bytes.data(), &size) != ESP_OK || size != bytes.size()) return false;
  const auto doc = mqtt_protocol::parse_object(bytes);
  if (!doc) return false;
  // 旧布局存档没有该字段，视为还待 Core 确认。即使布局需重建，也保留读出的完成标记。
  layout.starterGranted = cJSON_IsTrue(get(doc.get(), "starterGranted"));
  if (!parseLayout(get(doc.get(), "sceneLayout"), layout, true)) return false;
  const cJSON *entries = get(doc.get(), "results");
  if (!cJSON_IsArray(entries) || cJSON_GetArraySize(entries) > kRecentResults) return false;
  const cJSON *entry = nullptr;
  cJSON_ArrayForEach(entry, entries) {
    Result result{str(get(entry, "reqId")), str(get(entry, "code"))};
    if (!validKey(result.id, 64) || !validKey(result.code, 40)) return false;
    results.push_back(std::move(result));
  }
  return true;
}

// 只在分区完全空白时初始化文件系统。损坏的文件系统保留现场，仍能显示内置鱼缸。
bool erasedPartition() {
  const auto *partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                                   ESP_PARTITION_SUBTYPE_DATA_SPIFFS, kPart);
  if (!partition) return false;
  std::array<uint8_t, 256> block;
  for (size_t offset = 0; offset < partition->size; offset += block.size()) {
    const size_t size = std::min<size_t>(block.size(), partition->size - offset);
    if (esp_partition_read(partition, offset, block.data(), size) != ESP_OK ||
        std::any_of(block.begin(), block.begin() + size, [](uint8_t b) { return b != 255; }))
      return false;
  }
  return true;
}

void mountResources(bool initialize) {
  esp_vfs_spiffs_conf_t config{};
  config.base_path = kPath;
  config.partition_label = kPart;
  config.max_files = 3;
  esp_err_t status = esp_vfs_spiffs_register(&config);
  if (status != ESP_OK && initialize && erasedPartition()) {
    config.format_if_mount_failed = true;
    status = esp_vfs_spiffs_register(&config);
  }
  mounted = status == ESP_OK;
  if (!mounted) ESP_LOGW(kTag, "resource filesystem unavailable: %s", esp_err_to_name(status));
  else {
    size_t total = 0, used = 0;
    if (esp_spiffs_info(kPart, &total, &used) == ESP_OK)
      ESP_LOGI(kTag, "resource filesystem bytes total=%u used=%u", unsigned(total), unsigned(used));
  }
}

// 从实际文件刷新下载缓存。开局包已由固件资源计入清单，这里只累计其磁盘占用。
void scanResources() {
  if (!mounted) return;
  std::unique_ptr<DIR, decltype(&closedir)> directory(opendir(kPath), closedir);
  if (!directory) return;
  while (const dirent *entry = readdir(directory.get())) {
    const std::string name = entry->d_name;
    if (name.size() < 5 || name.substr(name.size() - 4) != ".rip") continue;
    const std::string id = name.substr(0, name.size() - 4);
    if (!validArtifact(id)) continue;
    const auto path = resourcePath(id);
    struct stat info{};
    if (stat(path.c_str(), &info) != 0 || info.st_size <= 0 || info.st_size > kPackageBytes) continue;
    cacheBytes += info.st_size;
    if (starterPackage(id)) continue;  // 开局包已在清单中，扫描只累计实际磁盘占用。
    std::unique_ptr<FILE, decltype(&fclose)> file(fopen(path.c_str(), "rb"), fclose);
    std::vector<Item> assets;
    if (inspectPackage(file.get(), id, &assets, Kind::Scene, {}, nullptr, nullptr) &&
        fitsInventory(catalog, assets))
      catalog.insert(catalog.end(), assets.begin(), assets.end());
  }
}

// 只清理资源安装包，保留同一 SPIFFS 分区中鱼场的两个事务快照文件。
bool removeOldPackages(const std::shared_ptr<const farm::Visual> &fish) {
  std::unique_ptr<DIR, decltype(&closedir)> directory(opendir(kPath), closedir);
  if (!directory) return false;
  bool complete = true;
  while (const dirent *entry = readdir(directory.get())) {
    const std::string_view name(entry->d_name);
    if (name.size() <= 4 || name.substr(name.size() - 4) != ".rip") continue;
    const std::string id(name.substr(0, name.size() - 4));
    if (!validArtifact(id) || starterPackage(id)) continue;
    // 在缸鱼仍需用原始素材重建画面。受 Core 管理的批次不随资源换代销毁。
    if (fish && std::any_of(fish->batches.begin(), fish->batches.end(),
        [&](const farm::VisibleBatch &batch) { return batch.batch.resource.artifact == id; })) continue;
    if (unlink(resourcePath(id).c_str()) == 0)
      ESP_LOGI(kTag, "old resource removed artifact=%s", id.c_str());
    else if (errno != ENOENT) {
      complete = false;
      ESP_LOGW(kTag, "old resource cleanup failed artifact=%s errno=%d", id.c_str(), errno);
    }
  }
  return complete;
}

// 逐块比较原始产物，正常重启不反复写 SPIFFS，也能发现同 ID 的残缺文件。
bool starterInstalled(const StarterPackage &package, const std::string &path) {
  std::unique_ptr<FILE, decltype(&fclose)> file(fopen(path.c_str(), "rb"), fclose);
  if (!file) return false;
  uint8_t block[256];
  for (size_t offset = 0; offset < package.size();) {
    const size_t length = std::min(sizeof block, package.size() - offset);
    if (fread(block, 1, length, file.get()) != length ||
        std::memcmp(block, package.start + offset, length) != 0) return false;
    offset += length;
  }
  return fgetc(file.get()) == EOF && !ferror(file.get());
}

bool installStarter(const StarterPackage &package) {
  const auto path = resourcePath(package.id);
  if (starterInstalled(package, path)) return true;
  FILE *file = fopen(kTemp, "wb");
  if (!file) return false;
  // 复用安装暂存路径，数据完整同步以后才替换正式文件。重启会清理中断的暂存文件。
  const bool synced = fwrite(package.start, 1, package.size(), file) == package.size() &&
                      fflush(file) == 0 && fsync(fileno(file)) == 0;
  const int closed = fclose(file);
  // SPIFFS 的 rename 不覆盖同名文件。只在暂存成功后移除已确认不匹配的旧包。
  if (synced && closed == 0 && (unlink(path.c_str()) == 0 || errno == ENOENT) &&
      rename(kTemp, path.c_str()) == 0) return true;
  unlink(kTemp);
  return false;
}

bool prepareResources() {
  catalog.clear();
  cacheBytes = 0;
  bool complete = mounted;
  if (mounted) unlink(kTemp);
  for (const auto *package : kStarter) {
    std::vector<Item> items;
    std::unique_ptr<FILE, decltype(&fclose)> file(openStarter(*package), fclose);
    if (!inspectPackage(file.get(), package->id, &items, Kind::Scene, {}, nullptr, nullptr)) {
      complete = false;
      ESP_LOGE(kTag, "invalid embedded starter package: %s", package->id);
      continue;
    }
    if (mounted && !installStarter(*package)) {
      complete = false;
      ESP_LOGW(kTag, "starter package available from firmware only: %s", package->id);
    }
    catalog.insert(catalog.end(), items.begin(), items.end());
  }
  scanResources();
  return complete;
}

bool validUrl(const std::string &url) {
  if (url.size() <= 8 || url.size() > kUrlLength || url.compare(0, 8, "https://") != 0 ||
      std::any_of(url.begin(), url.end(), [](unsigned char c) { return c <= 32 || c >= 127; }))
    return false;
  const auto end = url.find_first_of("/?#", 8);
  const auto host = url.substr(8, end == std::string::npos ? end : end - 8);
  return !host.empty() && host.find_first_of("@\\") == std::string::npos;
}

// 对串口探测的非 2xx 响应，只提取对象存储的短错误码。错误正文可能含签名信息。
std::string httpErrorCode(esp_http_client_handle_t client, int status, int64_t length) {
  if (status < 400 || length <= 0) return {};
  char body[512];
  const int count = esp_http_client_read(client, body, int(std::min<int64_t>(length, sizeof body)));
  if (count <= 0) return {};
  const std::string_view snippet(body, size_t(count));
  const size_t start = snippet.find("<Code>");
  if (start == std::string_view::npos) return {};
  const size_t end = snippet.find("</Code>", start + 6);
  if (end == std::string_view::npos) return {};
  std::string code(snippet.substr(start + 6, end - start - 6));
  return validKey(code, 40) ? code : std::string{};
}

// ESP-IDF 只在资源租约持有期间安装或删除 RIP1。成功回收的包即使本次安装失败也会更新清单。
struct InstallCache {
  std::vector<Item> items;
  size_t bytes = 0;
  bool changed = false;
};

void publishCache(InstallCache &cache) {
  // 调用方持有 stateMutex。换入和换出条目数可能相同，不能以清单长度判断版本。
  if (!cache.changed) return;
  catalog = std::move(cache.items);
  cacheBytes = cache.bytes;
  ++generation.catalog;
}

enum class InstallMode { Scene, Release, Probe };

// 保存布局中的产物级引用，任一素材被引用就要保护同一 RIP1 内的全部素材。
void protectLayout(const Layout &layout, std::vector<std::string> &pinned) {
  pinned.push_back(layout.background.artifact);
  for (const auto &prop : layout.objects) pinned.push_back(prop.resource.artifact);
  for (const auto &stock : layout.fish) pinned.push_back(stock.resource.artifact);
}

// 在改变库存前确认新包包含这次实际请求的素材，其类型和数量与布局匹配。
bool matchesRequested(const Layout &layout, const std::string &id, const std::vector<Item> &items) {
  if (layout.background.artifact == id && !available(items, Kind::Scene, layout.background)) return false;
  for (const auto &prop : layout.objects) {
    if (prop.resource.artifact != id) continue;
    const auto units = std::count_if(layout.objects.begin(), layout.objects.end(),
        [&](const Position &other) { return other.resource == prop.resource; });
    if (units > available(items, Kind::Object, prop.resource)) return false;
  }
  for (const auto &stock : layout.fish) {
    if (stock.resource.artifact == id && stock.count > available(items, Kind::Fish, stock.resource))
      return false;
  }
  return true;
}

// 只回收同类别的闲置安装包。当前布局在新布局提交之前仍要能完整重建。
const char *makeResourceRoom(InstallCache &cache, const std::vector<Item> &incoming,
                             const Layout &requested, InstallMode mode) {
  const Kind kind = incoming.front().kind;
  int needed = -storedLimit(kind);
  for (const auto &item : incoming) needed += item.count;
  for (const auto &item : cache.items) if (item.kind == kind) needed += item.count;
  if (needed <= 0) return nullptr;

  std::vector<std::string> pinned;
  {
    std::lock_guard<std::mutex> guard(stateMutex);
    protectLayout(current, pinned);
  }
  protectLayout(requested, pinned);
  if (kind == Kind::Fish) {
    if (mode == InstallMode::Release) {
      // 本次投放已独占鱼场接单槽，待装鱼在 requested 中，在缸鱼可直接从已提交画面读取。
      if (const auto live = farm::visual())
        for (const auto &entry : live->batches) pinned.push_back(entry.batch.resource.artifact);
    } else if (!farm::protectFishPackages(pinned)) {
      // 造景任务可以遇到等待重试落盘的投放。鱼场无法读取时保留现有鱼素材。
      return "INVENTORY_LIMIT";
    }
  }
  struct Candidate {
    std::string artifact;
    int count;
    size_t bytes;
    time_t modified;
  };
  std::vector<Candidate> idle;
  int recoverable = 0;
  for (const auto &item : cache.items) {
    const auto &id = item.ref.artifact;
    if (item.kind != kind || starterPackage(id) ||
        std::find(pinned.begin(), pinned.end(), id) != pinned.end()) continue;
    const auto known = std::find_if(idle.begin(), idle.end(),
        [&](const Candidate &package) { return package.artifact == id; });
    if (known != idle.end()) {
      known->count += item.count;
    } else {
      struct stat info{};
      if (stat(resourcePath(id).c_str(), &info) != 0 || info.st_size <= 0 ||
          info.st_size > kPackageBytes) continue;
      idle.push_back({id, item.count, size_t(info.st_size), info.st_mtime});
    }
    recoverable += item.count;
  }
  // 确认有足够可回收库存后才写盘。按文件时间先回收较早的包，同一时间按 ID 排序。
  if (recoverable < needed) return "INVENTORY_LIMIT";
  std::sort(idle.begin(), idle.end(), [](const Candidate &a, const Candidate &b) {
    return a.modified == b.modified ? a.artifact < b.artifact : a.modified < b.modified;
  });
  for (const auto &package : idle) {
    if (unlink(resourcePath(package.artifact).c_str()) != 0 && errno != ENOENT) {
      ESP_LOGW(kTag, "idle resource removal failed artifact=%s kind=%u errno=%d",
               package.artifact.c_str(), unsigned(kind), errno);
      continue;
    }
    cache.items.erase(std::remove_if(cache.items.begin(), cache.items.end(), [&](const Item &item) {
      return item.ref.artifact == package.artifact;
    }), cache.items.end());
    cache.bytes -= std::min(cache.bytes, package.bytes);
    cache.changed = true;
    needed -= package.count;
    ESP_LOGI(kTag, "idle resource evicted artifact=%s kind=%u count=%d bytes=%u",
             package.artifact.c_str(), unsigned(kind), package.count, unsigned(package.bytes));
    if (needed <= 0) return nullptr;
  }
  return "STORAGE_INSUFFICIENT";
}

// 串口只显示主机和对象路径。完整带签名的 URL 只交给 HTTPS 客户端。
const char *download(const std::string &id, const std::string &url, uint64_t deadline,
                     InstallCache &cache, const Layout &requested, const std::string &reqId,
                     bool singleScene, InstallMode mode) {
  const bool probe = mode == InstallMode::Probe;
  const uint64_t started = esp_timer_get_time() / 1000;
  const size_t pathEnd = url.find_first_of("?#");
  constexpr uint32_t heapCaps = MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL;
  ESP_LOGI(kTag, "asset HTTPS begin req=%s artifact=%s url=%.*s url_len=%u free=%u largest=%u",
           reqId.c_str(), id.c_str(), int(pathEnd == std::string::npos ? url.size() : pathEnd),
           url.c_str(), unsigned(url.size()), unsigned(heap_caps_get_free_size(heapCaps)),
           unsigned(heap_caps_get_largest_free_block(heapCaps)));
  esp_http_client_config_t settings{};
  settings.url = url.c_str();
  settings.crt_bundle_attach = esp_crt_bundle_attach;
  settings.disable_auto_redirect = true;
  const int64_t remaining = int64_t(deadline) - int64_t(started);
  if (remaining <= 0) {
    ESP_LOGW(kTag, "asset HTTPS failed req=%s artifact=%s phase=budget", reqId.c_str(), id.c_str());
    return "DOWNLOAD_TIMEOUT";
  }
  settings.timeout_ms = int(std::min<int64_t>(remaining, kTimeoutMs));
  settings.buffer_size = 1024;
  auto client = esp_http_client_init(&settings);
  if (!client) {
    ESP_LOGW(kTag, "asset HTTPS failed req=%s artifact=%s phase=init", reqId.c_str(), id.c_str());
    return "DOWNLOAD_FAILED";
  }
  const esp_err_t openResult = esp_http_client_open(client, 0);
  const bool open = openResult == ESP_OK;
  const int64_t length = open ? esp_http_client_fetch_headers(client) : -1;
  const int status = open ? esp_http_client_get_status_code(client) : -1;
  const bool chunked = open && esp_http_client_is_chunked_response(client);
  const char *phase = !open ? "open" : length < 0 ? "headers" : status != 200 ? "status" : "staging";
  const char *error = "DOWNLOAD_FAILED";
  size_t received = 0;
  int lastRead = 0;
  bool complete = false;
  if (open && length >= 0 && status == 200) {
    if (length > kPackageBytes) error = "PACKAGE_TOO_LARGE";
    else if (cache.bytes + length > kCacheBytes)
      error = "STORAGE_INSUFFICIENT";
    else if (FILE *file = fopen(kTemp, "wb")) {
      uint8_t buffer[1024];
      error = nullptr;
      phase = "body";
      int priorPercent = -1;
      for (;;) {
        if (uint64_t(esp_timer_get_time() / 1000) >= deadline) {
          error = "DOWNLOAD_TIMEOUT";
          break;
        }
        const int count = esp_http_client_read(client, reinterpret_cast<char *>(buffer), sizeof buffer);
        lastRead = count;
        if (count < 0) { error = "DOWNLOAD_FAILED"; break; }
        if (!count) break;
        received += count;
        if (received > kPackageBytes) { error = "PACKAGE_TOO_LARGE"; break; }
        if (cache.bytes + received > kCacheBytes || fwrite(buffer, 1, count, file) != size_t(count)) {
          error = "STORAGE_INSUFFICIENT";
          break;
        }
        // URL 服务不提供全部产物的大小。只有单包且已知 Content-Length 时报告字节进度。
        if (singleScene && length > 0) {
          const int percent = std::min(99, int(received * 100 / uint64_t(length)));
          if (percent > priorPercent) {
            setProgress(reqId, kDownloading, percent);
            priorPercent = percent;
          }
        }
      }
      complete = esp_http_client_is_complete_data_received(client);
      if (!error && (!received || !complete || (length > 0 && received != uint64_t(length)))) {
        phase = "body_incomplete";
        error = "DOWNLOAD_FAILED";
      }
      if (!error && (fflush(file) != 0 || fsync(fileno(file)) != 0)) error = "STORAGE_INSUFFICIENT";
      if (fclose(file) != 0 && !error) error = "STORAGE_INSUFFICIENT";
    } else error = "STORAGE_INSUFFICIENT";
  }
  if (error) {
    // 拉取 SDK 的详细 TLS 错误必须先于 cleanup；失败结果仍使用原业务错误码。
    const int socketError = esp_http_client_get_errno(client);
    int tlsCode = 0, tlsFlags = 0;
    const esp_err_t tlsResult = esp_http_client_get_and_clear_last_tls_error(client, &tlsCode, &tlsFlags);
    const auto providerCode = probe ? httpErrorCode(client, status, length) : std::string{};
    ESP_LOGW(kTag, "asset HTTPS failed req=%s artifact=%s phase=%s result=%s open=%s http=%d "
             "headers_len=%lld chunked=%d bytes=%u read=%d complete=%d errno=%d tls=0x%x "
             "mbedtls=%d cert_flags=0x%x provider_code=%s elapsed_ms=%llu",
             reqId.c_str(), id.c_str(), phase, error, esp_err_to_name(openResult), status,
             static_cast<long long>(length), int(chunked), unsigned(received), lastRead, int(complete),
             socketError, unsigned(tlsResult), tlsCode, unsigned(tlsFlags),
             providerCode.empty() ? "-" : providerCode.c_str(),
             static_cast<unsigned long long>(esp_timer_get_time() / 1000 - started));
  } else {
    ESP_LOGI(kTag, "asset HTTPS complete req=%s artifact=%s http=%d headers_len=%lld bytes=%u",
             reqId.c_str(), id.c_str(), status, static_cast<long long>(length), unsigned(received));
  }
  esp_http_client_cleanup(client);
  if (!error) {
    std::vector<Item> items;
    std::unique_ptr<FILE, decltype(&fclose)> file(fopen(kTemp, "rb"), fclose);
    if (!inspectPackage(file.get(), id, &items, Kind::Scene, {}, nullptr, nullptr) ||
        !matchesRequested(requested, id, items)) error = "RESOURCE_INVALID";
    file.reset();
    // 完整校验新包及请求素材后才回收闲置包。UART 探测不改变本机库存。
    if (!error && !probe && !fitsInventory(cache.items, items))
      error = makeResourceRoom(cache, items, requested, mode);
    if (!error && probe) {
      // 串口探测经过同一 HTTPS、SPIFFS 暂存及校验链。成功后清理临时包，不改变本机清单。
      if (unlink(kTemp) != 0) error = "STORAGE_INSUFFICIENT";
    } else if (!error) {
      if (rename(kTemp, resourcePath(id).c_str()) != 0) error = "STORAGE_INSUFFICIENT";
      else {
        cache.items.insert(cache.items.end(), items.begin(), items.end());
        cache.bytes += received;
        cache.changed = true;
      }
    }
  }
  if (error) {
    ESP_LOGW(kTag, "asset result req=%s artifact=%s result=%s", reqId.c_str(), id.c_str(), error);
    unlink(kTemp);
  }
  return error;
}

std::vector<std::string> missingFiles(const Layout &layout, const std::vector<Item> &inventory) {
  std::vector<std::string> ids;
  const auto add = [&](const Ref &ref) {
    if (ref.artifact.empty() || std::find(ids.begin(), ids.end(), ref.artifact) != ids.end()) return;
    if (std::none_of(inventory.begin(), inventory.end(),
                     [&](const Item &item) { return item.ref.artifact == ref.artifact; }))
      ids.push_back(ref.artifact);
  };
  add(layout.background);
  for (const auto &prop : layout.objects) add(prop.resource);
  for (const auto &stock : layout.fish) add(stock.resource);
  return ids;
}

// 每批只拥有一个独立请求身份。断线或丢包由网络线程复用原报文重发。
std::vector<std::string> resolve(const std::vector<std::string> &batch, uint64_t deadline) {
  const int64_t remaining = int64_t(deadline) - esp_timer_get_time() / 1000;
  if (remaining <= 0) return {};
  const std::string id = uuid();
  Json doc(cJSON_CreateObject(), cJSON_Delete);
  if (!doc || !cJSON_AddNumberToObject(doc.get(), "schemaVersion", 1) ||
      !cJSON_AddStringToObject(doc.get(), "reqId", id.c_str()) ||
      !cJSON_AddStringToObject(doc.get(), "type", kLookup) ||
      !cJSON_AddNumberToObject(doc.get(), "ts", static_cast<double>(std::time(nullptr)))) return {};
  auto *payload = cJSON_AddObjectToObject(doc.get(), "payload");
  if (!payload || !cJSON_AddArrayToObject(payload, "artifactIds")) return {};
  auto *ids = cJSON_GetObjectItemCaseSensitive(payload, "artifactIds");
  for (const auto &artifact : batch) {
    Json value(cJSON_CreateString(artifact.c_str()), cJSON_Delete);
    if (!value || !cJSON_AddItemToArray(ids, value.get())) return {};
    value.release();
  }
  std::string message = json(doc.get());
  if (message.empty()) return {};
  doc.reset();
  {
    std::lock_guard<std::mutex> guard(stateMutex);
    lookup = {id, std::move(message), batch, {}, xTaskGetCurrentTaskHandle()};
  }
  ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(std::min<int64_t>(remaining, kLookupTimeoutMs)));
  std::lock_guard<std::mutex> guard(stateMutex);
  auto urls = std::move(lookup.urls);
  lookup = {};
  return urls;
}

const char *downloadMissing(const std::vector<std::string> &missing, InstallCache &cache,
                            const Layout &requested, const std::string &reqId, InstallMode mode) {
  if (missing.empty()) return nullptr;
  if (!mounted) return "STORAGE_UNAVAILABLE";
  const uint64_t deadline = esp_timer_get_time() / 1000 + kApplyTimeoutMs;
  const bool singleScene = mode == InstallMode::Scene && missing.size() == 1;
  for (size_t offset = 0; offset < missing.size();) {
    if (uint64_t(esp_timer_get_time() / 1000) >= deadline) return "DOWNLOAD_TIMEOUT";
    const size_t end = std::min(missing.size(), offset + kBatchSize);
    const std::vector<std::string> batch(missing.begin() + offset, missing.begin() + end);
    const auto urls = resolve(batch, deadline);
    if (urls.size() != batch.size()) {
      ESP_LOGW(kTag, "asset lookup failed req=%s requested=%u received=%u", reqId.c_str(),
               unsigned(batch.size()), unsigned(urls.size()));
      return "URL_LOOKUP_FAILED";
    }
    for (size_t i = 0; i < batch.size(); ++i)
      if (const char *error = download(batch[i], urls[i], deadline, cache, requested, reqId,
                                       singleScene, mode))
        return error;
    offset = end;
  }
  return nullptr;
}

// 鱼苗与造景共享 SPIFFS 暂存文件和 URL 请求，始终只有一个安装任务。
struct FishJob {
  std::string id;
  Ref resource;
  bool probe = false;
};

void fishTask(void *context) {
  {
    std::unique_ptr<FishJob> job(static_cast<FishJob *>(context));
    InstallCache cache;
    {
      std::lock_guard<std::mutex> guard(stateMutex);
      cache.items = catalog;
      cache.bytes = cacheBytes;
    }
    Layout resources;
    resources.fish.push_back({job->resource, 1});
    const auto missing = job->probe ? std::vector<std::string>{job->resource.artifact}
                                    : missingFiles(resources, cache.items);
    const auto mode = job->probe ? InstallMode::Probe : InstallMode::Release;
    const char *error = downloadMissing(missing, cache, resources, job->id, mode);
    if (job->probe) {
      ESP_LOGI(kTag, "asset probe finished req=%s artifact=%s result=%s", job->id.c_str(),
               job->resource.artifact.c_str(), error ? error : "DONE");
      std::lock_guard<std::mutex> guard(stateMutex);
      running = false;
    } else {
      std::shared_ptr<const FishSprite> sprite;
      if (!error) {
        sprite = loadFishSprite(job->resource);
        if (!sprite) error = "RESOURCE_INVALID";
      }
      std::lock_guard<std::mutex> guard(stateMutex);
      publishCache(cache);
      completed = {job->id, error ? error : "DONE", true, std::move(sprite)};
    }
  }
  vTaskDelete(nullptr);
}

void applyTask(void *context) {
  // FreeRTOS 不会展开任务栈，先退出内部作用域，释放该次任务的所有 C++ 对象。
  {
    std::unique_ptr<Job> job(static_cast<Job *>(context));
    Layout old;
    std::vector<Result> results;
    InstallCache cache;
    {
      std::lock_guard<std::mutex> guard(stateMutex);
      old = current;
      results = recent;
      cache.items = catalog;
      cache.bytes = cacheBytes;
    }
    auto &next = job->requested;
    std::shared_ptr<Frame> picture;
    const char *error = nullptr;
    bool neededDownload = false;
    if (!stateStore) error = "STORAGE_UNAVAILABLE";
    else if (old.epoch != next.epoch || old.revision != next.revision) error = "LAYOUT_CONFLICT";
    else if (old.revision == std::numeric_limits<int>::max()) error = "REVISION_EXHAUSTED";
    else {
      const auto missing = missingFiles(next, cache.items);
      neededDownload = !missing.empty();
      if (neededDownload) setProgress(job->id, kDownloading);
      error = downloadMissing(missing, cache, next, job->id, InstallMode::Scene);
      if (!error) {
        if (neededDownload) {
          setProgress(job->id, kDownloading, 100);
          setProgress(job->id, "INSTALLING");
        }
        // HTTPS 客户端已经释放。为候选像素、存档序列化及网络任务保留可用堆。
        size_t pixels = next.objects.size() * 32 * 32;
        if (next.background.artifact != kStarterScene.id) pixels += kBackgroundSide * kBackgroundSide;
        for (const auto &stock : next.fish) pixels += stock.count * kSpriteSide * kSpriteSide;
        if (heap_caps_get_free_size(MALLOC_CAP_8BIT) < pixels + 20 * 1024)
          error = "INSUFFICIENT_MEMORY";
        else {
          picture = std::make_shared<Frame>();
          error = buildFrame(next, cache.items, *picture);
        }
      }
    }
    if (!error) {
      std::lock_guard<std::mutex> guard(stateMutex);
      if (current.epoch != next.epoch || current.revision != next.revision)
        error = "LAYOUT_CONFLICT";
    }
    if (!error) {
      next.revision = old.revision + 1;
      next.starterGranted = old.starterGranted;
      next.lastApplied = job->id;
      auto committed = withResult(results, {job->id, "DONE"});
      if (!persist(next, committed)) error = "STORAGE_FAILED";
      else results = std::move(committed);
    }
    if (!error && neededDownload) setProgress(job->id, "CONFIRMING");
    if (error) {
      picture.reset();
      results = withResult(std::move(results), {job->id, error});
      persist(old, results);
    }
    {
      std::lock_guard<std::mutex> guard(stateMutex);
      if (!error) {
        current = std::move(next);
        currentFrame = std::move(picture);
        ++generation.layout;
      }
      publishCache(cache);
      recent = std::move(results);
      completed = {job->id, error ? error : "DONE"};
    }
    ESP_LOGI(kTag, "scene result=%s heap_min=%u cache_bytes=%u", error ? error : "DONE",
             unsigned(heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT)), unsigned(cache.bytes));
  }
  vTaskDelete(nullptr);
}
// 复用造景任务租约，避免入库回执与造景安装同时覆盖 NVS。写盘不持有绘制锁。
bool persistStarterGrant() {
  Layout next;
  std::vector<Result> results;
  std::shared_ptr<const Frame> picture;
  {
    std::lock_guard<std::mutex> guard(stateMutex);
    if (current.starterGranted) return true;
    if (running || !currentFrame || current.revision == std::numeric_limits<int>::max()) return false;
    running = true;
    next = current;
    results = recent;
    picture = currentFrame;
  }

  const auto resource = kStarterFish.ref();
  size_t offset = 0;
  auto stock = next.fish.begin();
  for (; stock != next.fish.end() && !(stock->resource == resource); ++stock) offset += stock->count;
  if (stock != next.fish.end()) {
    // 只删开局的一条。其余图层和成长鱼场的批次、存档及补报保持独立。
    auto updated = std::make_shared<Frame>(*picture);
    updated->fish.erase(updated->fish.begin() + offset);
    picture = std::move(updated);
    if (--stock->count == 0) next.fish.erase(stock);
  }
  ++next.revision;
  next.starterGranted = true;
  const bool saved = persist(next, results);
  {
    std::lock_guard<std::mutex> guard(stateMutex);
    if (saved) {
      current = std::move(next);
      currentFrame = std::move(picture);
      ++generation.layout;
    }
    running = false;
  }
  if (saved) ESP_LOGI(kTag, "starter fish grant confirmed");
  return saved;
}

// 在 MQTT 入队前留存原请求。届时即使断电，仍可拿原 reqId 取回 Core 的可靠回执。
bool saveStarterPacket(const std::string &packet) {
  return stateStore && packet.size() <= kStarterPacketBytes &&
         nvs_set_blob(stateStore, kStarterPacketKey, packet.c_str(), packet.size() + 1) == ESP_OK &&
         nvs_commit(stateStore) == ESP_OK;
}

void restoreStarterPacket() {
  size_t size = 0;
  if (!stateStore || nvs_get_blob(stateStore, kStarterPacketKey, nullptr, &size) != ESP_OK ||
      size <= 1 || size > kStarterPacketBytes + 1) return;
  std::string packet(size, '\0');
  if (nvs_get_blob(stateStore, kStarterPacketKey, packet.data(), &size) != ESP_OK ||
      size != packet.size() || packet.back() != '\0') return;
  packet.pop_back();
  const auto doc = mqtt_protocol::parse_object(packet);
  if (!doc || !mqtt_protocol::valid_envelope(doc.get()) ||
      str(get(doc.get(), "type")) != farm::kReportFarm) return;
  starterReport.id = str(get(doc.get(), "reqId"));
  if (!get(doc.get(), "ok")) {
    starterReport.message = std::move(packet);
  } else if (acceptStarterResponse(doc.get(), 0) && !starterReport.receipt.empty()) {
    starterReport.receiptStored = true;
  } else {
    starterReport = {};
  }
}

uint64_t starterDelay() {
  const uint64_t delay = kStarterRetryMs[starterReport.attempt];
  if (starterReport.attempt + 1 < kStarterRetryMs.size()) ++starterReport.attempt;
  return delay;
}
}  // namespace

void prepare() {
  size_t size = 0;
  esp_err_t stateStatus = nvs_open(kStorage, NVS_READWRITE, &stateStore);
  if (stateStatus == ESP_OK) stateStatus = nvs_get_blob(stateStore, kStateKey, nullptr, &size);
  mountResources(true);
  prepareResources();
  Layout loaded;
  std::vector<Result> saved;
  auto picture = std::make_shared<Frame>();
  if (stateStatus != ESP_OK || !restore(size, loaded, saved) ||
      buildFrame(loaded, catalog, *picture)) {
    loaded = defaults(loaded.starterGranted);
    saved.clear();
    picture = std::make_shared<Frame>();
    if (const char *error = buildFrame(loaded, catalog, *picture)) {
      ESP_LOGE(kTag, "starter scene unavailable: %s", error);
      return;
    }
    if (!persist(loaded, saved)) ESP_LOGW(kTag, "started with an unpersisted default layout");
  }
  current = std::move(loaded);
  recent = std::move(saved);
  currentFrame = std::move(picture);
  if (!current.starterGranted) restoreStarterPacket();
}

void migrateStarterResources() {
  // 在鱼场存档恢复后、网络和 LCD 循环启动前运行。不可读的鱼场不启用删除，避免误删在缸素材。
  if (!mounted || !stateStore || !currentFrame || !farm::storageReady()) return;
  uint8_t version = 0;
  const auto status = nvs_get_u8(stateStore, kCacheVersionKey, &version);
  if (status != ESP_ERR_NVS_NOT_FOUND && (status != ESP_OK || version >= kStarterCacheVersion)) return;

  const auto oldResource = [](const auto &item) { return !starterPackage(item.resource.artifact); };
  if (!starterPackage(current.background.artifact) ||
      std::any_of(current.objects.begin(), current.objects.end(), oldResource) ||
      std::any_of(current.fish.begin(), current.fish.end(), oldResource)) {
    // 先提交可离线绘制的开局布局，再清理旧包。掉电重启时布局不会引用已删文件。
    auto next = defaults(current.starterGranted);
    if (current.revision < std::numeric_limits<int>::max()) {
      next.epoch = current.epoch;
      next.revision = current.revision + 1;
    }
    auto picture = std::make_shared<Frame>();
    if (buildFrame(next, catalog, *picture) || !persist(next, recent)) return;
    current = std::move(next);
    currentFrame = std::move(picture);
    ++generation.layout;
  }
  const bool removed = removeOldPackages(farm::visual());
  const bool installed = prepareResources();
  ++generation.catalog;
  if (removed && installed && nvs_set_u8(stateStore, kCacheVersionKey, kStarterCacheVersion) == ESP_OK &&
      nvs_commit(stateStore) == ESP_OK) {
    ESP_LOGI(kTag, "starter resource cache migrated; installed entries=%u", unsigned(catalog.size()));
  }
}

std::shared_ptr<const Frame> frame() {
  std::lock_guard<std::mutex> guard(stateMutex);
  return currentFrame;
}

bool validCommand(const std::string &id, const cJSON *payload) {
  Layout requested;
  return validKey(id, 64) && parseLayout(payload, requested, false);
}

std::string replay(const std::string &id) {
  std::lock_guard<std::mutex> guard(stateMutex);
  const auto result = std::find_if(recent.begin(), recent.end(),
                                 [&](const Result &r) { return r.id == id; });
  if (result != recent.end()) return result->code;
  return current.lastApplied == id && !id.empty() ? "DONE" : "";
}

const char *submit(const std::string &id, const cJSON *payload) {
  {
    std::lock_guard<std::mutex> guard(stateMutex);
    if (!currentFrame || !stateStore) return "STORAGE_UNAVAILABLE";
    if (running) return "BUSY";
  }
  auto *job = new (std::nothrow) Job;
  if (!job) return "INSUFFICIENT_MEMORY";
  job->id = id;
  if (!parseLayout(payload, job->requested, false)) {
    delete job;
    return "BAD_PAYLOAD";
  }
  {
    std::lock_guard<std::mutex> guard(stateMutex);
    // 串口探测也会异步取得同一租约。解析期间如被占用，放弃本次调度。
    if (running) {
      delete job;
      return "BUSY";
    }
    running = true;
  }
  if (xTaskCreate(applyTask, "reef_apply", 6144, job, 3, nullptr) == pdPASS) return nullptr;
  delete job;
  std::lock_guard<std::mutex> guard(stateMutex);
  running = false;
  return "INSUFFICIENT_MEMORY";
}

std::shared_ptr<const FishSprite> loadFishSprite(const Ref &resource) {
  auto sprite = std::make_shared<FishSprite>();
  if (!loadAsset(Kind::Fish, resource, sprite->palette, sprite->image)) return {};
  return sprite;
}

static const char *submitFishJob(const std::string &id, const Ref &resource, bool probe) {
  {
    std::lock_guard<std::mutex> guard(stateMutex);
    if (running) return "BUSY";
    running = true;
  }
  auto *job = new (std::nothrow) FishJob{id, resource, probe};
  if (job && xTaskCreate(fishTask, "reef_fish_asset", 6144, job, 3, nullptr) == pdPASS)
    return nullptr;
  delete job;
  std::lock_guard<std::mutex> guard(stateMutex);
  running = false;
  return "INSUFFICIENT_MEMORY";
}

const char *submitFishSprite(const std::string &id, const Ref &resource) {
  return submitFishJob(id, resource, false);
}

const char *probeFishResource(const Ref &resource) {
  if (!validArtifact(resource.artifact) || !validKey(resource.key)) return "BAD_PAYLOAD";
  return submitFishJob("serial-" + uuid(), resource, true);
}

Result takeResult() {
  std::lock_guard<std::mutex> guard(stateMutex);
  if (completed.id.empty()) return {};
  Result result = std::move(completed);
  completed = {};
  running = false;
  return result;
}

SceneProgress pendingProgress() {
  std::lock_guard<std::mutex> guard(stateMutex);
  return progress.empty() ? SceneProgress{} : progress.front();
}

bool addProgress(cJSON *root, const SceneProgress &item) {
  auto *value = root && item.stage ? cJSON_AddObjectToObject(root, "sceneApplyProgress") : nullptr;
  return value && cJSON_AddStringToObject(value, "reqId", item.id.c_str()) &&
         cJSON_AddStringToObject(value, "stage", item.stage) &&
         (item.percent < 0 || cJSON_AddNumberToObject(value, "progressPercent", item.percent));
}

void clearProgress(const SceneProgress &sent) {
  std::lock_guard<std::mutex> guard(stateMutex);
  if (!progress.empty() && progress.front().id == sent.id &&
      progress.front().stage == sent.stage && progress.front().percent == sent.percent)
    progress.pop_front();
}

std::string lookupMessage(uint64_t now) {
  std::lock_guard<std::mutex> guard(stateMutex);
  if (!lookup.waiter || lookup.complete || now < lookup.next) return {};
  lookup.next = now + 5000;
  return lookup.message;
}

bool acceptLookup(cJSON *doc) {
  if (str(get(doc, "type")) != kLookup) return false;
  if (!mqtt_protocol::valid_envelope(doc)) return true;
  const std::string id = str(get(doc, "reqId"));
  std::lock_guard<std::mutex> guard(stateMutex);
  if (!lookup.waiter || lookup.complete || lookup.id != id) return true;
  const auto *items = get(get(doc, "payload"), "items");
  if (cJSON_IsTrue(get(doc, "ok")) && str(get(doc, "code")) == "DONE" &&
      cJSON_IsArray(items) && size_t(cJSON_GetArraySize(items)) == lookup.artifacts.size()) {
    std::vector<std::string> found(lookup.artifacts.size());
    const cJSON *item = nullptr;
    bool valid = true;
    cJSON_ArrayForEach(item, items) {
      const auto artifact = str(get(item, "artifactId"));
      const auto match = std::find(lookup.artifacts.begin(), lookup.artifacts.end(), artifact);
      if (match == lookup.artifacts.end()) { valid = false; break; }
      auto &target = found[match - lookup.artifacts.begin()];
      const auto url = str(get(item, "downloadUrl"));
      if (!target.empty() || !validUrl(url)) { valid = false; break; }
      target = url;
    }
    if (valid) lookup.urls = std::move(found);
  }
  lookup.complete = true;
  xTaskNotifyGive(lookup.waiter);
  return true;
}

void starterSessionStarted() {
  // 订阅恢复时立即检查待上报状态。超时中的同一请求仍复用原 reqId 和 ts。
  starterReport.next = 0;
}

bool starterCommitPending() { return !starterReport.receipt.empty(); }

bool starterBlocksFarmAdmission() {
  // 未分配本地代次时，已发出的 STARTER 独占 seq=1，防止先到的普通命令抢用。
  return starterCommitPending() || (!starterReport.message.empty() && !farm::visual());
}

std::string starterMessage(uint64_t now, uint64_t stamp) {
  if (now < starterReport.next) return {};
  {
    std::lock_guard<std::mutex> guard(stateMutex);
    if (!stateStore || !currentFrame || current.starterGranted) return {};
  }
  if (starterCommitPending()) {
    // 先保存 Core 回执，再写鱼场快照，最后提交布局。任一步失败都从同一回执继续。
    if (!starterReport.receiptStored) starterReport.receiptStored = saveStarterPacket(starterReport.receipt);
    if (starterReport.receiptStored &&
        (!starterReport.grant || farm::registerStarter(*starterReport.grant)) && persistStarterGrant()) {
      starterReport = {};
    } else starterReport.next = now + kStarterStoreRetryMs;
    return {};
  }

  if (starterReport.message.empty()) {
    const auto id = uuid();
    Json request(cJSON_CreateObject(), cJSON_Delete);
    if (!request || !cJSON_AddNumberToObject(request.get(), "schemaVersion", 1) ||
        !cJSON_AddStringToObject(request.get(), "reqId", id.c_str()) ||
        !cJSON_AddStringToObject(request.get(), "type", farm::kReportFarm) ||
        !cJSON_AddNumberToObject(request.get(), "ts", static_cast<double>(stamp))) {
      starterReport.next = now + kStarterStoreRetryMs;
      return {};
    }
    auto *payload = cJSON_AddObjectToObject(request.get(), "payload");
    auto *changes = payload ? cJSON_AddArrayToObject(payload, "changes") : nullptr;
    auto *row = changes ? appendObject(changes) : nullptr;
    if (row && farm::addId(row, "seq", 1) && cJSON_AddStringToObject(row, "kind", "STARTER") &&
        addRef(cJSON_AddObjectToObject(row, "resource"), kStarterFish.ref()) &&
        cJSON_AddNumberToObject(row, "count", 1)) {
      auto packet = json(request.get());
      if (!packet.empty() && saveStarterPacket(packet)) {
        starterReport.id = id;
        starterReport.message = std::move(packet);
      }
    }
    if (starterReport.message.empty()) {
      starterReport.next = now + kStarterStoreRetryMs;
      return {};
    }
  }
  starterReport.next = now + starterDelay();
  return starterReport.message;
}

bool acceptStarterResponse(cJSON *doc, uint64_t now) {
  // 普通补报与首报共用 type，只消费当前首报的 reqId，其余交给鱼场 ACK 处理。
  if (str(get(doc, "type")) != farm::kReportFarm || starterReport.id.empty() ||
      str(get(doc, "reqId")) != starterReport.id) return false;
  const cJSON *ok = get(doc, "ok");
  if (!mqtt_protocol::valid_envelope(doc) || !cJSON_IsBool(ok) || starterCommitPending()) return true;
  const auto code = str(get(doc, "code"));
  const auto message = str(get(doc, "message"));
  const auto *payload = get(doc, "payload");
  std::optional<farm::StarterGrant> grant;
  if (cJSON_IsTrue(ok)) {
    uint64_t acknowledged = 0;
    if (code != "DONE" || !farm::readId(payload, "acknowledgedSeq", acknowledged) || acknowledged != 1)
      return true;
    const auto status = str(get(payload, "status"));
    if (status == "REGISTERED") {
      farm::StarterGrant value;
      if (!farm::readStarterGrant(payload, kStarterFish.ref(), value)) return true;
      grant = std::move(value);
    } else if (status != "ALREADY_REGISTERED") return true;
  } else if (code != "STARTER_NOT_ELIGIBLE" &&
             !(code == "RESOURCE_CONFLICT" && message == "STARTER_NOT_ELIGIBLE")) {
    if (code.empty()) return true;
    // Core 会冻结明确拒绝的响应。绑定或服务恢复后换 ID，超时才重用原报文。
    saveStarterPacket({});
    starterReport.id.clear();
    starterReport.message.clear();
    starterReport.next = now + (code == "UNSUPPORTED_TYPE" ? kStarterUnsupportedMs : starterDelay());
    ESP_LOGW(kTag, "starter registration pending: %s%s",
             validKey(code, 40) ? code.c_str() : "INVALID_RESPONSE_CODE",
             message == "开局鱼种尚未配置" ? " reason=STARTER_SPECIES_UNAVAILABLE" : "");
    return true;
  }
  auto receipt = json(doc);
  if (!receipt.empty() && receipt.size() <= kStarterPacketBytes) {
    starterReport.receipt = std::move(receipt);
    starterReport.grant = std::move(grant);
    starterReport.next = now;
    const auto status = str(get(payload, "status"));
    ESP_LOGI(kTag, "STARTER response status=%s",
             cJSON_IsFalse(ok) ? "STARTER_NOT_ELIGIBLE" : status.c_str());
  }
  return true;
}

bool addReport(cJSON *root, const ReportCursor &sent, ReportCursor &next) {
  Layout layout;
  std::vector<Item> items;
  {
    std::lock_guard<std::mutex> guard(stateMutex);
    if (!currentFrame || (generation.layout == sent.layout && generation.catalog == sent.catalog))
      return false;
    next = generation;
    if (next.layout != sent.layout) layout = current;
    if (next.catalog != sent.catalog) items = catalog;
  }
  if (!sent.layout) {
    auto *capabilities = cJSON_AddObjectToObject(root, "resourceCapabilities");
    if (!capabilities || !cJSON_AddStringToObject(capabilities, "profileCode", kProfile) ||
        !cJSON_AddNumberToObject(capabilities, "loaderVersion", kLoaderVersion)) return false;
  }
  return (next.layout == sent.layout || addLayout(root, layout)) &&
         (next.catalog == sent.catalog || addCatalog(root, items));
}
}  // namespace reef

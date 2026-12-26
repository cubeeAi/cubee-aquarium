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
constexpr char kStorage[] = "reef_scene", kStateKey[] = "layout_rgb1";
constexpr char kTemp[] = "/reef/.incoming";
constexpr char kStarterPacketKey[] = "starter_pkt_v1";
constexpr char kCacheVersionKey[] = "seed_cache";
constexpr uint8_t kStarterCacheVersion = 1;
constexpr size_t kStarterPacketBytes = 1024;
constexpr std::array<uint64_t, 5> kStarterRetryMs{5000, 15000, 30000, 60000, 120000};
constexpr uint64_t kStarterUnsupportedMs = 300000;
constexpr uint64_t kStarterStoreRetryMs = 3000;
constexpr size_t kStateBytes = 6144;
constexpr int kRecentResults = 4, kBatchSize = 4, kUrlLength = 2048;
constexpr int kTimeoutMs = 8000, kLookupTimeoutMs = 16000, kApplyTimeoutMs = 120000;

// 只登记 Core 授权的这一种鱼。展示布局、账号权益和已安装素材不是赠鱼依据。
const Ref starterFish{"389854622027612160", "reef-v2-clownfish"};
constexpr uint64_t kStarterSpecies = 389870154726506496ULL;
extern const uint8_t initialJson[] asm("_binary_factory_attributes_json_start");
extern const uint8_t initialEnd[] asm("_binary_factory_attributes_json_end");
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
  // 协议使用已有的 builtinKey，内部仍固定水光素材，参与正常缓存保护。
  bool waterOnly = false;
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
std::weak_ptr<const Frame> shownFrame;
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
  if (out.background.artifact.empty() && out.background.key == "water-only") {
    // 从出厂属性取真实包 ID，缺失时复用现有下载、校验与回收逻辑。
    auto packet = mqtt_protocol::parse_object(std::string(reinterpret_cast<const char *>(initialJson),
                                                         initialEnd - initialJson));
    if (!packet || !parseRef(get(get(get(packet.get(), "sceneLayout"), "composition"), "scene"),
                             out.background) || out.background.artifact.empty()) return false;
    out.waterOnly = true;
  }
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
  if (!composition || !addRef(cJSON_AddObjectToObject(composition, "scene"),
                              layout.waterOnly ? Ref{"", "water-only"} : layout.background))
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
  auto packet=mqtt_protocol::parse_object(std::string(reinterpret_cast<const char*>(initialJson),initialEnd-initialJson));
  if(packet){auto *layoutNode=cJSON_GetObjectItemCaseSensitive(packet.get(),"sceneLayout");
    if(layoutNode)cJSON_ReplaceItemInObjectCaseSensitive(layoutNode,"layoutEpoch",cJSON_CreateString("factory"));}
  if(!packet || !parseLayout(get(packet.get(),"sceneLayout"),layout,true))return {};
  layout.epoch=uuid();
  layout.starterGranted=starterGranted;
  if (starterGranted) layout.fish.clear();
  return layout;
}

std::string resourcePath(const std::string &id) {
  // 迁移中断时原包优先。只有副本校验完成且原包移除后才使用新文件。
  const std::string base = std::string(kPath) + "/" + id;
  struct stat info{};
  if (stat((base + ".zip").c_str(), &info) == 0 || errno != ENOENT) return base + ".zip";
  return base + ".rzp";
}

bool loadAsset(Kind kind, const Ref &ref, Palette &palette, Image &out) {
  if (ref.artifact.empty()) return false;
  out.stream=openRaq(resourcePath(ref.artifact));
  if(!out.stream || out.stream->info.kind!=unsigned(kind) || out.stream->info.key!=ref.key)return false;
  out.width=out.stream->info.width;out.height=out.stream->info.height;return true;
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
  next.waterOnly = layout.waterOnly;
  next.backgroundKey = layout.waterOnly ? "water-only" : layout.background.key;
  size_t bytes = next.background.pixels.size();
  for (const auto &prop : layout.objects) {
    const int instances = std::count_if(layout.objects.begin(), layout.objects.end(),
                          [&](const Position &p) { return p.resource == prop.resource; });
    if (instances > available(items, Kind::Object, prop.resource)) return "RESOURCE_INVALID";
    PlacedImage placed{prop.x, prop.y, {}};
    if (!loadAsset(Kind::Object, prop.resource, next.palette, placed.image)) return "RESOURCE_INVALID";
    const unsigned scale=next.background.stream->info.seats[placed.image.stream->info.seat].scale;
    if(prop.x+(placed.image.width*scale+50)/100>kWidth || prop.y+(placed.image.height*scale+50)/100>kHeight)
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
  config.max_files = 36;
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
    if (name.size() < 5) continue;
    const auto ext = name.substr(name.size() - 4);
    if (ext != ".zip" && ext != ".rzp") continue;
    const std::string id = name.substr(0, name.size() - 4);
    if (!validArtifact(id)) continue;
    const auto path = resourcePath(id);
    // 断电后同一产物可能有两份，过渡副本不能被当作第二条可用鱼。
    if (path != std::string(kPath) + "/" + name) continue;
    struct stat info{};
    if (stat(path.c_str(), &info) != 0 || info.st_size <= 0 || info.st_size > kPackageBytes) continue;
    cacheBytes += info.st_size;

    std::unique_ptr<FILE, decltype(&fclose)> file(fopen(path.c_str(), "rb"), fclose);
    std::vector<Item> assets;
    if (inspectPackage(file.get(), id, &assets, Kind::Scene, {}, nullptr, nullptr) &&
        fitsInventory(catalog, assets))
      { catalog.insert(catalog.end(), assets.begin(), assets.end());
        for(const auto &item:assets)ESP_LOGI(kTag,"installed id=%s kind=%u key=%s bytes=%ld",id.c_str(),unsigned(item.kind),item.ref.key.c_str(),long(info.st_size)); }
  }
}

#ifdef REEF_RECOVERY_ID
// 维护镜像中的只读副本与应用共同持久化。仅在串口明确发起且逐字节校验完成后写入标记。
// 标记存在而原包已移除时，应用重启必须先还原该副本，不能把中断误判成用户删除。
extern const uint8_t recoveryData[] asm("_binary_reef_recovery_start");
extern const uint8_t recoveryEnd[] asm("_binary_reef_recovery_end");
constexpr char kRecoveryMark[] = "/reef/" REEF_RECOVERY_ID ".hold";
constexpr char kRecoverySource[] = "/reef/" REEF_RECOVERY_ID ".zip";
constexpr char kRecoveryTarget[] = "/reef/" REEF_RECOVERY_ID ".rzp";

bool restoreRecoveryFish() {
  struct stat info{};
  if (stat(kRecoveryMark, &info)) return errno == ENOENT;
  if (!stat(kRecoverySource, &info)) return !unlink(kRecoveryMark);
  if (errno != ENOENT) return false;
  const size_t bytes = recoveryEnd - recoveryData;
  const bool staged = stat(kRecoveryTarget, &info) != 0;
  uint8_t buf[kArchiveBlock];
  if (staged) {
    if (errno != ENOENT) return false;
    reefReclaimDeletedBlocks();
    FILE *out = fopen(kTemp, "wb");
    if (!out) return false;
    // Flash 编程期间缓存可能不可用，通过 RAM 小块转写应用内的只读副本。
    bool ok = !setvbuf(out, nullptr, _IOFBF, 8 * 251);
    for (size_t pos = 0; ok && pos < bytes; pos += sizeof buf) {
      const size_t n = std::min(sizeof buf, bytes - pos);
      memcpy(buf, recoveryData + pos, n);
      ok = fwrite(buf, 1, n, out) == n;
    }
    ok = ok && !fflush(out) && !fsync(fileno(out));
    if (fclose(out) || !ok) return false;
  }
  // 切换前回读文件逐字节比对，已完成重命名但未清理标记也走同一检查。
  const char *path = staged ? kTemp : kRecoveryTarget;
  if (stat(path, &info) || info.st_size != long(bytes)) return false;
  FILE *file = fopen(path, "rb");
  if (!file) return false;
  bool ok = true;
  for (size_t pos = 0; ok && pos < bytes; pos += sizeof buf) {
    const size_t n = std::min(sizeof buf, bytes - pos);
    ok = fread(buf, 1, n, file) == n && !memcmp(buf, recoveryData + pos, n);
  }
  if (fclose(file) || !ok || (staged && rename(kTemp, kRecoveryTarget))) return false;
  return !unlink(kRecoveryMark);
}

// 首包没有足够的暂存页。先从已烧录的应用副本解码全部原始字节，验证通过后才允许切换。
bool compactRecoveryFish(FILE *raw, size_t bytes, size_t &stored) {
  const size_t size = recoveryEnd - recoveryData;
  FILE *copy = fmemopen(const_cast<uint8_t *>(recoveryData), size, "rb");
  if (!copy) return false;
  bool ok = matchesOriginal(raw, copy, bytes, stored) && stored == size;
  if (fclose(copy) || !ok) return false;
  ESP_LOGI(kTag, "fish recovery copy verified original=%u stored=%u", unsigned(bytes), unsigned(stored));
  FILE *mark = fopen(kRecoveryMark, "wb");
  if (!mark) return false;
  // 只需要文件名持久化，避免在 ESP32 ROM 中走单字符写入的 __swbuf_r 路径。
  ok = !fsync(fileno(mark));
  if (fclose(mark) || !ok) return false;
  struct stat info{};
  return !stat(kRecoveryMark, &info);
}
#endif

// 工厂烧录与在线安装使用相同的单资源 ZIP。重启按实物扫描，并丢弃上次中断的暂存。
bool prepareResources() {
  catalog.clear();cacheBytes=0;
  if(!mounted)return false;
  unlink(kTemp);
#ifdef REEF_RECOVERY_ID
  if (!restoreRecoveryFish()) {
    ESP_LOGE(kTag, "fish recovery pending errno=%d", errno);
    return false;
  }
#endif
  scanResources();
  return true;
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
    if (item.kind != kind ||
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

// SPIFFS_info 已扣除文件系统保留块。再留出两份成长存档和新文件的索引页，
// 避免下载占掉下一次养成检查点的空间。实际写入失败仍由 fwrite/同步检查兜住。
size_t stagingBudget(size_t cached) {
  size_t total = 0, used = 0;
  if (esp_spiffs_info(kPart, &total, &used) != ESP_OK || used >= total || cached >= kCacheBytes)
    return 0;
  const size_t available = std::min(total - used, kCacheBytes - cached);
  constexpr size_t reserve = 2 * farm::kMaxStateBytes;
  // 每个 256 字节的索引页至多映射 125 页数据，另计文件头和尾页。
  const size_t overhead = (available / (120 * 251) + 3) * 251;
  return available > reserve + overhead ? available - reserve - overhead : 0;
}

// 只迁移未被画面或鱼场使用的原始鱼包。副本有独立文件名，任一步失败均保留原包。
// 断电留下的 .rzp 须重新与原包逐字节对比，才能继续上次未完成的切换。
bool compactFish(const Ref &ref, size_t &saved) {
  const auto base = std::string(kPath) + "/" + ref.artifact;
  const auto source = base + ".zip", target = base + ".rzp";
  struct stat info{};
  if (stat(source.c_str(), &info)) return errno == ENOENT;
  if (info.st_size <= 0 || info.st_size > kPackageBytes) return false;
  const size_t bytes = info.st_size;
  const auto close = [](FILE *f) { fclose(f); };
  std::unique_ptr<FILE, decltype(close)> raw(fopen(source.c_str(), "rb"), close);
  Archive original;
  if (!raw || !original.open(raw.get())) return false;
  if (original.offsets) return true;
#ifdef REEF_RECOVERY_ID
  if (ref.artifact == REEF_RECOVERY_ID && stat(target.c_str(), &info)) {
    size_t stored = 0;
    if (errno != ENOENT || !compactRecoveryFish(raw.get(), bytes, stored)) return false;
    raw.reset();
    if (unlink(source.c_str()) || !restoreRecoveryFish()) return false;
    saved += bytes - stored;
    ESP_LOGI(kTag, "fish cache verified key=%s original=%u stored=%u",
             ref.key.c_str(), unsigned(bytes), unsigned(stored));
    return true;
  }
#endif
  if (stat(target.c_str(), &info)) {
    if (errno != ENOENT) return false;
    // 前一个原包已验证并释放，下一份写入前先回收其作废块。
    reefReclaimDeletedBlocks();
    FILE *out = fopen(kTemp, "wb");
    if (!out) {
      ESP_LOGW(kTag, "fish cache open failed errno=%d", errno);
      return false;
    }
    bool ok = packOriginal(raw.get(), out, bytes) && !fflush(out) && !fsync(fileno(out));
    if (!ok) ESP_LOGW(kTag, "fish cache write failed errno=%d", errno);
    if (fclose(out) || !ok || rename(kTemp, target.c_str())) {
      ESP_LOGW(kTag, "fish cache staging failed errno=%d", errno);
      unlink(kTemp);
      return false;
    }
  }
  std::unique_ptr<FILE, decltype(close)> copy(fopen(target.c_str(), "rb"), close);
  size_t stored = 0;
  if (!copy || !matchesOriginal(raw.get(), copy.get(), bytes, stored)) {
    ESP_LOGW(kTag, "fish cache verify failed");
    return false;
  }
  copy.reset();
  raw.reset();
  if (unlink(source.c_str())) {
    ESP_LOGW(kTag, "fish cache switch failed errno=%d", errno);
    return false;
  }
  saved += bytes - stored;
  ESP_LOGI(kTag, "fish cache verified key=%s original=%u stored=%u",
           ref.key.c_str(), unsigned(bytes), unsigned(stored));
  return true;
}

// 仅由串口显式启动，复用安装租约。迁移不改变库存项、布局与存档，也不持锁擦写闪存。
void compactFishTask(void *) {
  {
    std::vector<Ref> fish;
    std::vector<std::string> pinned;
    {
      std::lock_guard<std::mutex> guard(stateMutex);
      protectLayout(current, pinned);
      for (const auto &item : catalog) if (item.kind == Kind::Fish) fish.push_back(item.ref);
    }
    size_t saved = 0;
#ifdef REEF_RECOVERY_ID
    auto first = std::find_if(fish.begin(), fish.end(), [](const Ref &r) { return r.artifact == REEF_RECOVERY_ID; });
    if (first != fish.end()) std::iter_swap(first, fish.begin());
#endif
    bool ok = farm::protectFishPackages(pinned);
    for (const auto &ref : fish) {
      if (!ok) break;
      if (std::find(pinned.begin(), pinned.end(), ref.artifact) != pinned.end()) continue;
      ok = compactFish(ref, saved);
      if (!ok) ESP_LOGW(kTag, "fish cache retained key=%s errno=%d", ref.key.c_str(), errno);
    }
    {
      std::lock_guard<std::mutex> guard(stateMutex);
      cacheBytes -= std::min(cacheBytes, saved);
      running = false;
    }
    ESP_LOGI(kTag, "fish cache finished result=%s saved=%u", ok ? "DONE" : "FAILED", unsigned(saved));
  }
  vTaskDelete(nullptr);
}

// 原始响应仍受协议上限、完整性和素材校验约束。分区空间按压缩后的实际字节计算。
const char *download(const std::string &id, const std::string &url, uint64_t deadline,
                     InstallCache &cache, const Layout &requested, const std::string &reqId,
                     bool singleScene, InstallMode mode) {
  const bool probe = mode == InstallMode::Probe;
  const uint64_t started = esp_timer_get_time() / 1000;
  constexpr uint32_t heapCaps = MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL;
  ESP_LOGI(kTag, "asset HTTPS begin req=%s artifact=%s url_len=%u free=%u largest=%u",
           reqId.c_str(), id.c_str(), unsigned(url.size()), unsigned(heap_caps_get_free_size(heapCaps)),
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
  size_t received = 0, stored = 0, budget = 0;
  int lastRead = 0;
  bool complete = false;
  if (open && length >= 0 && status == 200) {
    if (length > kPackageBytes) error = "PACKAGE_TOO_LARGE";
    else if (!(budget = stagingBudget(cache.bytes))) error = "STORAGE_INSUFFICIENT";
    else if (FILE *file = fopen(kTemp, "wb")) {
      uint8_t buffer[kArchiveBlock];
      ArchiveWriter writer;
      error = writer.begin(file, size_t(length), budget) ? nullptr : "STORAGE_INSUFFICIENT";
      phase = "body";
      int priorPercent = -1;
      while (!error) {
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
        if (!writer.append(buffer, count)) {
          ESP_LOGW(kTag, "asset staging failed bytes=%u file_error=%d errno=%d",
                   unsigned(writer.stored()), ferror(file), errno);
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
      if (!error && (!writer.finish() || fflush(file) != 0 || fsync(fileno(file)) != 0))
        error = "STORAGE_INSUFFICIENT";
      stored = writer.stored();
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
             "mbedtls=%d cert_flags=0x%x provider_code=%s stored=%u budget=%u elapsed_ms=%llu",
             reqId.c_str(), id.c_str(), phase, error, esp_err_to_name(openResult), status,
             static_cast<long long>(length), int(chunked), unsigned(received), lastRead, int(complete),
             socketError, unsigned(tlsResult), tlsCode, unsigned(tlsFlags),
             providerCode.empty() ? "-" : providerCode.c_str(), unsigned(stored), unsigned(budget),
             static_cast<unsigned long long>(esp_timer_get_time() / 1000 - started));
  } else {
    ESP_LOGI(kTag, "asset HTTPS complete req=%s artifact=%s http=%d headers_len=%lld bytes=%u stored=%u budget=%u",
             reqId.c_str(), id.c_str(), status, static_cast<long long>(length), unsigned(received),
             unsigned(stored), unsigned(budget));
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
        cache.bytes += stored;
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
  // 先回收上一笔临时文件留下的整块，避免持有 HTTPS 连接时连续擦除。
  reefReclaimDeletedBlocks();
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
  bool scene = false;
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
    if (job->scene) resources.background = job->resource;
    else resources.fish.push_back({job->resource, 1});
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
    // 首报收口后，换景只允许操作造景和摆件，不允许把展示鱼写回布局。
    else if (old.starterGranted && !next.fish.empty()) error = "BAD_PAYLOAD";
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
        {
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
    if (running || !currentFrame ||
        (!current.fish.empty() && current.revision == std::numeric_limits<int>::max())) return false;
    running = true;
    next = current;
    results = recent;
    picture = currentFrame;
  }

  // 六条展示鱼同时退场。保留当前布局代次、摆件和素材，空布局只落完成标记。
  const bool changed = !next.fish.empty();
  if (changed) {
    auto updated = std::make_shared<Frame>(*picture);
    updated->fish.clear();
    picture = std::move(updated);
    next.fish.clear();
    ++next.revision;
  }
  next.starterGranted = true;
  const bool saved = persist(next, results);
  {
    std::lock_guard<std::mutex> guard(stateMutex);
    if (saved) {
      current = std::move(next);
      currentFrame = std::move(picture);
      if (changed) ++generation.layout;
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

// 布局上的完成标记先于清理提交。掉电留下的旧回执在下次启动继续清理。
void clearStarterPacket() {
  if (!stateStore) return;
  const auto status = nvs_erase_key(stateStore, kStarterPacketKey);
  if (status != ESP_ERR_NVS_NOT_FOUND && (status != ESP_OK || nvs_commit(stateStore) != ESP_OK))
    ESP_LOGW(kTag, "starter packet cleanup failed");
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
    // 旧像素鱼首报不能换用同一个 reqId 发送写实版资源。
    const auto *changes = get(get(doc.get(), "payload"), "changes");
    const auto *row = cJSON_GetArrayItem(changes, 0);
    Ref resource;
    if (cJSON_GetArraySize(changes) != 1 || str(get(row, "kind")) != "STARTER" ||
        !parseRef(get(row, "resource"), resource) || !(resource == starterFish)) {
      starterReport = {};
      return;
    }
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
  // 恢复尚未完成时不能用不完整的库存覆盖原布局。
  if (!prepareResources()) return;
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
    if (!persist(loaded, saved)) {
      ESP_LOGE(kTag, "failed to persist default layout");
      return;
    }
  }
  current = std::move(loaded);
  recent = std::move(saved);
  currentFrame = std::move(picture);
  if (!current.starterGranted) restoreStarterPacket();
  else clearStarterPacket();
}

std::shared_ptr<const Frame> frame() {
  std::lock_guard<std::mutex> guard(stateMutex);
  return currentFrame;
}

void rendered(const std::shared_ptr<const Frame>&frame){
  std::lock_guard<std::mutex> guard(stateMutex);shownFrame=frame;
}

bool sceneBusy() {
  std::lock_guard<std::mutex> guard(stateMutex);
  return running;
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

// 造景探测也使用单资源任务，不下发布局、不保留暂存包。
static const char *submitFishJob(const std::string &id, const Ref &resource, bool probe, bool scene = false) {
  {
    std::lock_guard<std::mutex> guard(stateMutex);
    if (running) return "BUSY";
    running = true;
  }
  auto *job = new (std::nothrow) FishJob{id, resource, probe, scene};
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

// 与安装共用互斥标志，避免启动任务时仍持有其第一步需要的状态锁。
const char *compactFishCache() {
  {
    std::lock_guard<std::mutex> guard(stateMutex);
    if (!mounted || !currentFrame) return "STORAGE_UNAVAILABLE";
    if (running) return "BUSY";
    running = true;
  }
  if (xTaskCreate(compactFishTask, "reef_compact", 8192, nullptr, 3, nullptr) == pdPASS)
    return nullptr;
  std::lock_guard<std::mutex> guard(stateMutex);
  running = false;
  return "INSUFFICIENT_MEMORY";
}

const char *probeResource(const Ref &resource, bool scene) {
  if (!validArtifact(resource.artifact) || !validKey(resource.key)) return "BAD_PAYLOAD";
  return submitFishJob("serial-" + uuid(), resource, true, scene);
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
  // 含尚未发出首报及被拒绝后的退避期，普通操作不能抢占首个结果序号。
  std::lock_guard<std::mutex> guard(stateMutex);
  return !current.starterGranted;
}

// 在鱼场恢复后、网络任务启动前执行。已建场的旧设备只清残留展示鱼，不再领取。
void recoverStarter() {
  if (!currentFrame || current.starterGranted || !farm::storageReady()) return;
  if (starterCommitPending() || farm::visual()) starterMessage(0, 0);
}

std::string starterMessage(uint64_t now, uint64_t stamp) {
  if (now < starterReport.next) return {};
  {
    std::lock_guard<std::mutex> guard(stateMutex);
    if (!stateStore || !currentFrame || current.starterGranted) return {};
  }
  if (!farm::storageReady()) return {};
  if (starterCommitPending() || farm::visual()) {
    // 持久化已确认的回执，再提交鱼场和布局。已有存档包括捞空的鱼场，不能重复创建批次。
    if (starterCommitPending() && !starterReport.receiptStored)
      starterReport.receiptStored = saveStarterPacket(starterReport.receipt);
    if ((!starterCommitPending() || starterReport.receiptStored) &&
        (!starterReport.grant || farm::registerStarter(*starterReport.grant)) && persistStarterGrant()) {
      clearStarterPacket();
      starterReport = {};
    } else starterReport.next = now + kStarterStoreRetryMs;
    return {};
  }

  // 首帧上报和 getConfig 确认后由 MQTT worker 驱动。Core 裁定首任机主资格。
  if (!stamp) return {};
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
        addRef(cJSON_AddObjectToObject(row, "resource"), starterFish) &&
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
      if (!farm::readStarterGrant(payload, starterFish, value) || value.batch.species != kStarterSpecies) {
        ESP_LOGW(kTag, "starter response rejected: species, quantity, batch or rules");
        return true;
      }
      grant = std::move(value);
    } else if (status != "ALREADY_REGISTERED") return true;
  } else if (code != "STARTER_NOT_ELIGIBLE" &&
             !(code == "RESOURCE_CONFLICT" && message == "STARTER_NOT_ELIGIBLE")) {
    if (code.empty()) return true;
    // Core 会冻结明确拒绝的响应。绑定或服务恢复后换 ID，超时才重用原报文。
    clearStarterPacket();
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
    if (!currentFrame || shownFrame.lock() != currentFrame || (generation.layout == sent.layout && generation.catalog == sent.catalog))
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

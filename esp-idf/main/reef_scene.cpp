#include "reef_scene.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <deque>
#include <dirent.h>
#include <limits>
#include <mutex>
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
#include "services/mqtt_protocol.h"

namespace reef {
namespace {
using mqtt_protocol::Json;
constexpr char kTag[] = "reef_scene", kPath[] = "/reef", kPart[] = "spiffs";
constexpr char kStorage[] = "reef_scene", kStateKey[] = "layout_v1";
constexpr char kTemp[] = "/reef/.incoming";
constexpr size_t kStateBytes = 6144;
constexpr int kRecentResults = 4, kBatchSize = 4, kUrlLength = 384;
constexpr int kTimeoutMs = 8000, kLookupTimeoutMs = 16000, kApplyTimeoutMs = 120000;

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

Layout defaults() {
  Layout layout;
  layout.epoch = uuid();
  layout.background = {"", kDefaultScene};
  layout.objects.push_back({{"", kDefaultObject}, "starter-grass", 122, 204});
  for (const char *key : kDefaultFish) layout.fish.push_back({{"", key}, 1});
  return layout;
}

std::string resourcePath(const std::string &id) {
  return std::string(kPath) + "/" + id + ".rip";
}

bool loadAsset(Kind kind, const Ref &ref, Palette &palette, Image &out) {
  if (ref.artifact.empty()) return loadBuiltin(kind, ref.key, palette, out);
  const std::string path = resourcePath(ref.artifact);
  std::unique_ptr<FILE, decltype(&fclose)> file(fopen(path.c_str(), "rb"), fclose);
  return inspectPackage(file.get(), ref.artifact, nullptr, kind, ref.key, &palette, &out);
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
    for (int n = 0; n < stock.count; ++n) next.fish.push_back(image);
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
  if (!saved || !addLayout(saved.get(), layout)) return false;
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
  if (!doc || !parseLayout(get(doc.get(), "sceneLayout"), layout, true)) return false;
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

// 未提交的临时文件不会出现在本机清单。清除可写 NVS 后重新生成默认布局和资源清单。
void scanResources(bool reset) {
  if (!mounted) return;
  unlink(kTemp);
  std::unique_ptr<DIR, decltype(&closedir)> directory(opendir(kPath), closedir);
  if (!directory) return;
  while (const dirent *entry = readdir(directory.get())) {
    const std::string name = entry->d_name;
    if (name.size() < 5 || name.substr(name.size() - 4) != ".rip") continue;
    const std::string id = name.substr(0, name.size() - 4);
    if (!validArtifact(id)) continue;
    const auto path = resourcePath(id);
    if (reset) {
      if (unlink(path.c_str()) != 0) ESP_LOGW(kTag, "could not clear a cached package");
      else continue;
    }
    struct stat info{};
    if (stat(path.c_str(), &info) != 0 || info.st_size <= 0 || info.st_size > kPackageBytes) continue;
    cacheBytes += info.st_size;
    std::unique_ptr<FILE, decltype(&fclose)> file(fopen(path.c_str(), "rb"), fclose);
    std::vector<Item> assets;
    if (inspectPackage(file.get(), id, &assets, Kind::Scene, {}, nullptr, nullptr) &&
        fitsInventory(catalog, assets))
      catalog.insert(catalog.end(), assets.begin(), assets.end());
  }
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

// 串口只显示主机和对象路径。完整带签名的 URL 只交给 HTTPS 客户端。
const char *download(const std::string &id, const std::string &url, uint64_t deadline,
                     std::vector<Item> &inventory, size_t &used, const std::string &reqId,
                     bool singleScene, const std::string &probeKey) {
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
    else if (used + length > kCacheBytes)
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
        if (used + received > kCacheBytes || fwrite(buffer, 1, count, file) != size_t(count)) {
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
    const auto providerCode = probeKey.empty() ? std::string{} : httpErrorCode(client, status, length);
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
    if (!inspectPackage(file.get(), id, &items, Kind::Scene, {}, nullptr, nullptr))
      error = "RESOURCE_INVALID";
    else if (probeKey.empty() && !fitsInventory(inventory, items))
      error = "INVENTORY_LIMIT";
    if (!error && !probeKey.empty() && !available(items, Kind::Fish, {id, probeKey}))
      error = "RESOURCE_INVALID";
    file.reset();
    if (!error && !probeKey.empty()) {
      // 串口探测经过同一 HTTPS、SPIFFS 暂存及校验链。成功后清理临时包，不改变本机清单。
      if (unlink(kTemp) != 0) error = "STORAGE_INSUFFICIENT";
    } else if (!error) {
      if (rename(kTemp, resourcePath(id).c_str()) != 0) error = "STORAGE_INSUFFICIENT";
      else {
        inventory.insert(inventory.end(), items.begin(), items.end());
        used += received;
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

const char *downloadMissing(const std::vector<std::string> &missing,
                            std::vector<Item> &inventory, size_t &used, const std::string &reqId,
                            bool scene = false, const std::string &probeKey = {}) {
  if (missing.empty()) return nullptr;
  if (!mounted) return "STORAGE_UNAVAILABLE";
  const uint64_t deadline = esp_timer_get_time() / 1000 + kApplyTimeoutMs;
  const bool singleScene = scene && missing.size() == 1;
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
      if (const char *error = download(batch[i], urls[i], deadline, inventory, used, reqId,
                                       singleScene, probeKey))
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
    std::vector<Item> inventory;
    size_t used;
    {
      std::lock_guard<std::mutex> guard(stateMutex);
      inventory = catalog;
      used = cacheBytes;
    }
    Layout resources;
    resources.fish.push_back({job->resource, 1});
    const auto missing = job->probe ? std::vector<std::string>{job->resource.artifact}
                                    : missingFiles(resources, inventory);
    const char *error = downloadMissing(missing, inventory, used, job->id, false,
                                        job->probe ? job->resource.key : "");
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
      if (catalog.size() != inventory.size()) {
        catalog = std::move(inventory);
        cacheBytes = used;
        ++generation.catalog;
      }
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
    std::vector<Item> inventory;
    size_t used;
    {
      std::lock_guard<std::mutex> guard(stateMutex);
      old = current;
      results = recent;
      inventory = catalog;
      used = cacheBytes;
    }
    auto &next = job->requested;
    std::shared_ptr<Frame> picture;
    const char *error = nullptr;
    bool neededDownload = false;
    if (!stateStore) error = "STORAGE_UNAVAILABLE";
    else if (old.epoch != next.epoch || old.revision != next.revision) error = "LAYOUT_CONFLICT";
    else if (old.revision == std::numeric_limits<int>::max()) error = "REVISION_EXHAUSTED";
    else {
      const auto missing = missingFiles(next, inventory);
      neededDownload = !missing.empty();
      if (neededDownload) setProgress(job->id, kDownloading);
      error = downloadMissing(missing, inventory, used, job->id, true);
      if (!error) {
        if (neededDownload) {
          setProgress(job->id, kDownloading, 100);
          setProgress(job->id, "INSTALLING");
        }
        // HTTPS 客户端已经释放。为候选像素、存档序列化及网络任务保留可用堆。
        const size_t background = next.background.artifact.empty() ? 0 : 120 * 120;
        size_t pixels = background;
        for (const auto &prop : next.objects) pixels += prop.resource.artifact.empty() ? 8 * 8 : 32 * 32;
        for (const auto &stock : next.fish) pixels += stock.count * 16 * 16;
        if (heap_caps_get_free_size(MALLOC_CAP_8BIT) < pixels + 20 * 1024)
          error = "INSUFFICIENT_MEMORY";
        else {
          picture = std::make_shared<Frame>();
          error = buildFrame(next, inventory, *picture);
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
      if (catalog.size() != inventory.size()) {
        catalog = std::move(inventory);
        cacheBytes = used;
        ++generation.catalog;
      }
      recent = std::move(results);
      completed = {job->id, error ? error : "DONE"};
    }
    ESP_LOGI(kTag, "scene result=%s heap_min=%u cache_bytes=%u", error ? error : "DONE",
             unsigned(heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT)), unsigned(used));
  }
  vTaskDelete(nullptr);
}
}  // namespace

void prepare() {
  size_t size = 0;
  esp_err_t stateStatus = nvs_open(kStorage, NVS_READWRITE, &stateStore);
  if (stateStatus == ESP_OK) stateStatus = nvs_get_blob(stateStore, kStateKey, nullptr, &size);
  mountResources(true);
  catalog = builtins();
  scanResources(stateStore && stateStatus == ESP_ERR_NVS_NOT_FOUND);
  Layout loaded;
  std::vector<Result> saved;
  auto picture = std::make_shared<Frame>();
  if (stateStatus != ESP_OK || !restore(size, loaded, saved) ||
      buildFrame(loaded, catalog, *picture)) {
    loaded = defaults();
    saved.clear();
    picture = std::make_shared<Frame>();
    if (const char *error = buildFrame(loaded, catalog, *picture)) {
      ESP_LOGE(kTag, "built-in scene unavailable: %s", error);
      return;
    }
    if (!persist(loaded, saved)) ESP_LOGW(kTag, "started with an unpersisted default layout");
  }
  current = std::move(loaded);
  recent = std::move(saved);
  currentFrame = std::move(picture);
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

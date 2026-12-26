// 仅由屏幕主任务在两帧之间调用。上传只能写入空闲编号，电脑不能指定设备路径。
// 官网用压缩的 RZP1 文件，串口上用十六进制块，地址回执防止丢块和重复写入。
#include "reef_local.h"
#include "esp_spiffs.h"
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>

namespace reef::local {
namespace {
constexpr unsigned kMaxAssets = 1 + kFish + kObjects;
constexpr unsigned kSlots = 2 * kMaxAssets;
constexpr char kLayoutKey[] = "usb_layout1";
constexpr size_t kMaxLayout = 2304;

// 固定长度限制在拆字段前检查，数字不接受负号、空白或指数。
bool number(const std::string &text, unsigned max, unsigned &out) {
  if (text.empty() || text.size() > 8 || text.find_first_not_of("0123456789") != std::string::npos) return false;
  out = std::strtoul(text.c_str(), nullptr, 10);
  return out <= max;
}

// 只有 USB 自己的编号会被回收。出厂包始终保留，可以随时恢复默认搭配。
std::string pathFor(unsigned slot) {
  return "/reef/u" + std::to_string(slot) + ".rzp";
}

// 分区余量包含索引和垃圾页。保留周转块，实际写入返回值仍是最终依据。
size_t budget() {
  size_t total = 0, used = 0;
  if (esp_spiffs_info("spiffs", &total, &used) != ESP_OK || used >= total) return 0;
  return total - used > 65536 ? (total - used - 65536) * 95 / 100 : 0;
}
}  // namespace

// 网页端只看素材键，存档在键前另存空闲槽编号。出厂包按编译时表查找。
bool Tank::compose(const std::string &layout, bool restoring, uint64_t now) {
  if (layout.empty() || layout.size() > kMaxLayout || layout.back() == ',') return false;
  auto next = std::make_shared<Frame>();
  auto school = std::make_shared<farm::Visual>();
  std::vector<Slot> keep;
  std::string stored, visible;
  unsigned fish = 0, objects = 0;
  for (size_t pos = 0; pos < layout.size();) {
    const auto end = layout.find(',', pos);
    auto token = layout.substr(pos, end - pos);
    pos = end == std::string::npos ? layout.size() : end + 1;
    unsigned slot = kSlots;
    if (restoring) {
      auto split = token.find('=');
      if (split == std::string::npos || !number(token.substr(0, split), kSlots, slot)) return false;
      token.erase(0, split + 1);
    }
    // 第一项是造景，随后为鱼和带坐标的摆件。设备独立核对范围与实际包类别。
    auto colon = token.find(':');
    auto key = token.substr(0, colon);
    if (visible.empty() && key == "water-only") {
      next->waterOnly = true;
      key = "reef-v2-deep-reef";
    }
    if (!validKey(key) || key.rfind("reef-v2-", 0) != 0) return false;
    unsigned kind = visible.empty() ? 1 : 3, x = 0, y = 0;
    if (colon != std::string::npos) {
      auto second = token.find(':', colon + 1);
      if (visible.empty() || second == std::string::npos || ++objects > kObjects ||
          !number(token.substr(colon + 1, second - colon - 1), 239, x) ||
          !number(token.substr(second + 1), 239, y)) return false;
      kind = 2;
    } else if (kind == 3 && ++fish > kFish) return false;

    if (!restoring) {
      for (const auto &s : active) if (s.key == key) slot = s.id;
      for (const auto &s : pending) if (s.key == key) slot = s.id;
    }
    if (slot != kSlots) {
      if (std::none_of(keep.begin(), keep.end(), [slot](const Slot &s){ return s.id == slot; }))
        keep.push_back({key, slot});
    }
    // loadPlacement 同时校验文件 CRC、包内素材键和实际缩放后的物件边界。
    if (!loadPlacement(slot == kSlots ? "" : pathFor(slot), key, kind, x, y, *next, *school)) return false;
    if (!stored.empty()) { stored += ','; visible += ','; }
    stored += std::to_string(slot) + "=" + token;
    visible += token;
  }
  if (stored.size() > kMaxLayout) return false;
  // 先保存旧鱼龄，再切换唯一一份 NVS 布局记录。遇到断电仍有完整的旧包或新包。
  if (!restoring && (!checkpoint(now) || !writable ||
      nvs_set_blob(storage, kLayoutKey, stored.data(), stored.size()) != ESP_OK ||
      nvs_commit(storage) != ESP_OK)) return false;
  school->atMs = now;
  for (auto &entry : school->batches) restoreAge(entry.batch);
  frame = std::move(next);
  visual = std::move(school);
  current = std::move(visible);
  active = std::move(keep);
  pending.clear();
  return true;
}

// 首刷、重新写入初始素材或存档损坏时保留已验证的默认画面。
void Tank::restoreLayout(uint64_t now) {
  current = frame->backgroundKey;
  for (const auto &f : visual->batches)
    for (int i = 0; i < f.batch.count; ++i) current += "," + f.batch.resource.key;
  for (const auto &o : frame->objects)
    current += "," + o.image.stream->info.key + ":" + std::to_string(o.x) + ":" + std::to_string(o.y);
  if (!writable) return;
  std::string stored(kMaxLayout, '\0');
  size_t length = stored.size();
  auto rc = nvs_get_blob(storage, kLayoutKey, stored.data(), &length);
  if (rc == ESP_ERR_NVS_NOT_FOUND) return;
  if (rc != ESP_OK || !compose(stored.substr(0, length), true, now))
    printf("REEF_LOCAL invalid_usb_layout\n");
}

// 断线时不改变生效布局，超时释放文件句柄。下次编辑仅回收不再使用的 USB 槽。
void Tank::cancelUpload() {
  if (output && fclose(output) != 0) printf("REEF_LOCAL upload_close_failed\n");
  output = nullptr;
  editing = false;
  pending.clear();
}

// 一个请求对应一行响应。只有本地官网构建响应 AQ1，联网版和旧版不会误接收。
std::string Tank::usb(const std::string &cmd, uint64_t now) {
  // 保留原 INFO 文本；新版网页只在提交参数造景前查询加载器版本。
  if (cmd == "LOADER") return "OK " + std::to_string(kLoaderVersion);
  if (cmd == "INFO" || cmd == "BEGIN") {
    cancelUpload();
    if (!writable) return "ERR STORAGE";
    if (cmd == "BEGIN") {
      // 之前布局仍被当前画面引用。中断的文件以及上次已退出的素材可以安全复用。
      for (unsigned i = 0; i < kSlots; ++i) {
        if (std::any_of(active.begin(), active.end(), [i](const Slot &s){return s.id == i;})) continue;
        if (std::remove(pathFor(i).c_str()) && errno != ENOENT) return "ERR CLEAN";
      }
      reefReclaimDeletedBlocks();
      editing = true;
      lastPacket = now;
    }
#if CONFIG_IDF_TARGET_ESP32C3
    const char *chip = "C3";
#else
    const char *chip = "S3";
#endif
    return std::string("OK ") + chip + " " + std::to_string(budget()) + " " + current;
  }
  if (!editing) return "ERR BEGIN";
  lastPacket = now;
  if (!output && cmd.rfind("PUT ", 0) == 0) {
    auto sep = cmd.find(' ', 4);
    uploadKey = cmd.substr(4, sep - 4);
    if (sep == std::string::npos || !validKey(uploadKey) || uploadKey.rfind("reef-v2-", 0) ||
        !number(cmd.substr(sep + 1), kPackageBytes, expected) || expected < 12 ||
        pending.size() >= kMaxAssets) return "ERR PUT";
    if (expected > budget()) return "ERR SPACE";
    // 每个事务至多保留两套搭配，禁止覆盖已显示或已确认的包。
    bool taken[kSlots]{};
    for (const auto *list : {&active, &pending}) for (const auto &s : *list) {
      if (s.key == uploadKey) return "ERR DUPLICATE";
      taken[s.id] = true;
    }
    slotId = 0;
    while (slotId < kSlots && taken[slotId]) ++slotId;
    if (slotId == kSlots) return "ERR SPACE";
    output = fopen(pathFor(slotId).c_str(), "wb");
    received = 0;
    return output ? "OK" : "ERR OPEN";
  }
  if (output && cmd.rfind("DATA ", 0) == 0) {
    unsigned offset = 0;
    auto sep = cmd.find(' ', 5);
    if (sep == std::string::npos || !number(cmd.substr(5, sep - 5), expected, offset) ||
        offset != received) return "ERR OFFSET";
    const auto data = cmd.substr(sep + 1);
    uint8_t bytes[1024];
    const size_t n = data.size() / 2;
    if (!n || n > sizeof bytes || n * 2 != data.size() || n > expected - received ||
        data.find_first_not_of("0123456789abcdef") != std::string::npos) return "ERR DATA";
    auto hex = [](char c){return c <= '9' ? c - '0' : c - 'a' + 10;};
    for (size_t i = 0; i < n; ++i) bytes[i] = (hex(data[2*i]) << 4) | hex(data[2*i+1]);
    if (fwrite(bytes, 1, n, output) != n) { cancelUpload(); return "ERR WRITE"; }
    received += n;
    return "OK " + std::to_string(received);
  }
  if (output && cmd == "END") {
    const bool closed = fclose(output) == 0;
    output = nullptr;
    if (!closed || received != expected) return "ERR LENGTH";
    auto asset = openRaq(pathFor(slotId), true);
    if (!asset || asset->info.key != uploadKey) return "ERR ASSET";
    pending.push_back({uploadKey, slotId});
    return "OK";
  }
  if (!output && cmd.rfind("APPLY ", 0) == 0) {
    const bool applied = compose(cmd.substr(6), false, now);
    cancelUpload();
    return applied ? "OK" : "ERR LAYOUT";
  }
  return "ERR COMMAND";
}
}  // namespace reef::local

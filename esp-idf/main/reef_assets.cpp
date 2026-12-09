#include "reef_assets.h"

#include <algorithm>
#include <array>
#include <climits>
#include <cstring>

#include "reef_coral.h"

namespace reef {
namespace {
constexpr int kPackAssets = 8;
constexpr int kPackColors = 128;

// 内置水草使用 8×8 索引精灵。初始场景把它作为可独立移动的摆件。
constexpr uint8_t kGrass[] = {
    0,0,1,0,0,0,0,0, 0,0,2,0,0,1,0,0, 0,1,2,0,0,2,0,0, 0,2,2,0,1,2,0,0,
    0,0,2,0,2,2,0,0, 0,0,3,0,3,2,0,0, 0,0,0,3,3,0,0,0, 0,0,0,3,0,0,0,0,
};
constexpr uint8_t kGrassColors[] = {0, 0, 0x6b, 0x5e, 0xe7, 0x2b, 0x83, 0x1a};

uint16_t colorAt(const uint8_t *bytes, int i) {
  return uint16_t(bytes[2 * i]) | (uint16_t(bytes[2 * i + 1]) << 8);
}

// 画布、摆件与鱼苗各自有尺寸约束。精灵透明像素的色号始终是 0。
bool dimensions(Kind kind, int w, int h) {
  if (kind == Kind::Scene) return w == reef_coral::kBackgroundSide && h == w;
  if (kind == Kind::Fish) return w == reef_coral::kSpriteSide && h == w;
  return kind == Kind::Object && w >= 1 && w <= 32 && h >= 1 && h <= 32;
}

int itemLimit(Kind kind) {
  if (kind == Kind::Scene) return 1;
  return kind == Kind::Object ? kObjects : kFish;
}

void mapPixels(Kind kind, const uint8_t *colors, int count, Palette &palette, Image &image) {
  // 背景保留原色号，避免在每次切换时为背景生成第二份像素缓冲。
  if (kind == Kind::Scene) {
    std::memcpy(palette.bytes, colors, count * 2);
    palette.colors = count;
    return;
  }
  std::array<uint8_t, kPackColors> indices{};
  for (int i = 1; i < count; ++i) indices[i] = palette.map(colorAt(colors, i));
  for (auto &index : image.pixels) index = indices[index];
}

bool read(FILE *file, void *value, size_t bytes) {
  return fread(value, 1, bytes, file) == bytes;
}
}  // namespace

uint8_t Palette::map(uint16_t color) {
  // 不把不透明的黑色映射到编号 0。满表时找最接近的 RGB565 颜色，不让彩色精灵变透明。
  unsigned closestDistance = UINT_MAX;
  int closest = 1;
  for (int i = 1; i < colors; ++i) {
    const uint16_t entry = colorAt(bytes, i);
    if (entry == color) return i;
    const int r = (color >> 11) - (entry >> 11);
    const int g = ((color >> 5) & 63) - ((entry >> 5) & 63);
    const int b = (color & 31) - (entry & 31);
    const unsigned distance = 4 * r * r + g * g + 4 * b * b;
    if (distance < closestDistance) {
      closestDistance = distance;
      closest = i;
    }
  }
  if (colors >= 252) return closest;
  bytes[2 * colors] = color & 255;
  bytes[2 * colors + 1] = color >> 8;
  return colors++;
}

bool validArtifact(const std::string &value) {
  constexpr char kMax[] = "9223372036854775807";
  return !value.empty() && value[0] != '0' && value.size() <= sizeof(kMax) - 1 &&
         (value.size() < sizeof(kMax) - 1 || value <= kMax) &&
         value.find_first_not_of("0123456789") == std::string::npos;
}

bool validKey(const std::string &value, size_t maxLength) {
  return !value.empty() && value.size() <= maxLength &&
         value.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.") ==
             std::string::npos;
}

std::vector<Item> builtins() {
  std::vector<Item> items = {{Kind::Scene, {"", kDefaultScene}, 1},
                             {Kind::Object, {"", kDefaultObject}, 1}};
  for (const char *key : kDefaultFish) items.push_back({Kind::Fish, {"", key}, 1});
  return items;
}

bool fitsInventory(const std::vector<Item> &saved, const std::vector<Item> &incoming) {
  constexpr std::array<int, 3> limits{kStoredScenes, kStoredObjects, kStoredFish};
  std::array<int, limits.size()> counts{};
  for (const auto *items : {&saved, &incoming}) {
    for (const Item &item : *items) {
      const size_t index = static_cast<uint8_t>(item.kind) - 1;
      counts[index] += item.count;
      if (counts[index] > limits[index]) return false;
    }
  }
  return true;
}

bool loadBuiltin(Kind kind, const std::string &key, Palette &palette, Image &image) {
  using namespace reef_coral;
  if (coralEnd - coralStart != kBytes || std::memcmp(coralStart, "CRF1", 4) != 0) return false;
  if (kind == Kind::Scene && key == kDefaultScene) {
    image.width = image.height = kBackgroundSide;
    mapPixels(kind, coralStart + kPaletteOffset, kColors, palette, image);
    return true;
  }
  if (kind == Kind::Object && key == kDefaultObject) {
    image.width = image.height = 8;
    image.pixels.assign(std::begin(kGrass), std::end(kGrass));
    mapPixels(kind, kGrassColors, sizeof(kGrassColors) / 2, palette, image);
    return true;
  }
  if (kind == Kind::Fish) {
    const auto found = std::find(std::begin(kDefaultFish), std::end(kDefaultFish), key);
    if (found == std::end(kDefaultFish)) return false;
    const auto *start = coralStart + kFishOffset + (found - kDefaultFish) * kSpriteSide * kSpriteSide;
    image.width = image.height = kSpriteSide;
    image.pixels.assign(start, start + kSpriteSide * kSpriteSide);
    mapPixels(kind, coralStart + kPaletteOffset, kColors, palette, image);
    return true;
  }
  return false;
}

bool inspectPackage(FILE *file, const std::string &artifact, std::vector<Item> *items,
                    Kind kind, const std::string &key, Palette *palette, Image *image) {
  // RIP1 固定头后按顺序存储 RGB565 调色板、素材描述和紧随其后的逐行索引。
  uint8_t header[8];
  if (!file || !read(file, header, sizeof header) || std::memcmp(header, "RIP1", 4) != 0 ||
      header[4] < uint8_t(Kind::Scene) || header[4] > uint8_t(Kind::Fish) ||
      header[5] < 1 || header[5] > kPackAssets || header[6] < 2 ||
      header[6] > kPackColors || header[7] != 0) return false;
  const Kind packageKind = Kind(header[4]);
  const int colorCount = header[6];
  if (image && packageKind != kind) return false;
  uint8_t colors[kPackColors * 2];
  if (!read(file, colors, 2 * colorCount)) return false;

  std::vector<Item> found;
  found.reserve(header[5]);
  bool loaded = false;
  size_t bytes = sizeof header + 2 * colorCount;
  for (int i = 0; i < header[5]; ++i) {
    uint8_t entry[4];
    if (!read(file, entry, sizeof entry) || !dimensions(packageKind, entry[1], entry[2]) ||
        entry[0] < 1 || entry[0] > 80 || entry[3] < 1 || entry[3] > itemLimit(packageKind))
      return false;
    const size_t pixels = size_t(entry[1]) * entry[2];
    bytes += sizeof entry + entry[0] + pixels;
    if (bytes > kPackageBytes) return false;
    std::string name(entry[0], '\0');
    if (!read(file, name.data(), name.size()) || !validKey(name) ||
        std::any_of(found.begin(), found.end(), [&](const Item &it) { return it.ref.key == name; }))
      return false;
    found.push_back({packageKind, {artifact, name}, entry[3]});
    const bool selected = image && name == key;
    if (selected) {
      image->width = entry[1];
      image->height = entry[2];
      image->pixels.resize(pixels);
    }

    // 即使调用方只要清单，也检查整个包的索引、边界和文件结束位置。
    uint8_t chunk[256];
    for (size_t offset = 0; offset < pixels;) {
      const size_t length = std::min(sizeof chunk, pixels - offset);
      if (!read(file, chunk, length) ||
          std::any_of(chunk, chunk + length, [&](uint8_t index) { return index >= colorCount; }))
        return false;
      if (selected) std::memcpy(image->pixels.data() + offset, chunk, length);
      offset += length;
    }
    if (selected) {
      mapPixels(kind, colors, colorCount, *palette, *image);
      loaded = true;
    }
  }
  if (fgetc(file) != EOF || ferror(file) || (image && !loaded)) return false;
  if (items) *items = std::move(found);
  return true;
}
}  // namespace reef

#include "reef_assets.h"

#include <algorithm>
#include <array>
#include <climits>
#include <cstring>

namespace reef {
namespace {
constexpr int kPackAssets = 8;
constexpr int kPackColors = 128;

uint16_t colorAt(const uint8_t *bytes, int i) {
  return uint16_t(bytes[2 * i]) | (uint16_t(bytes[2 * i + 1]) << 8);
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

bool fitsInventory(const std::vector<Item> &saved, const std::vector<Item> &incoming) {
  std::array<int, static_cast<size_t>(Kind::Fish)> counts{};
  for (const auto *items : {&saved, &incoming}) {
    for (const Item &item : *items) {
      const size_t index = static_cast<uint8_t>(item.kind) - 1;
      counts[index] += item.count;
      if (counts[index] > storedLimit(item.kind)) return false;
    }
  }
  return true;
}

bool inspectPackage(FILE *file, const std::string &artifact, std::vector<Item> *items,
                    Kind kind, const std::string &key, Palette *palette, Image *image,
                    const uint8_t *flashBytes) {
  Raq info;
  if(!validArtifact(artifact)||!inspectRaq(file,info,true))return false;
  if(items)items->push_back({Kind(info.kind),{artifact,info.key},1});
  return !image || (info.key==key && info.kind==unsigned(kind));
}
}  // namespace reef

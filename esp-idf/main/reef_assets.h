#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace reef {
inline constexpr char kProfile[] = "REEF_INDEXED_V1";
inline constexpr int kLoaderVersion = 1;
inline constexpr int kObjects = 16;
inline constexpr int kFish = 6;
inline constexpr int kPackageBytes = 24 * 1024;
inline constexpr int kCacheBytes = 512 * 1024;
// 本机库存按数量累计，包含随固件内置的初始资源。
inline constexpr int kStoredScenes = 6;
inline constexpr int kStoredObjects = 24;
inline constexpr int kStoredFish = 12;
inline constexpr int kDecodedBytes = 32 * 1024;
inline constexpr int kWidth = 240;
inline constexpr int kHeight = 240;
inline constexpr char kDefaultScene[] = "default-reef";
inline constexpr char kDefaultObject[] = "reef-grass";
inline constexpr const char *kDefaultFish[kFish] = {
    "clownfish", "yellow-tang", "blue-tang", "green-chromis", "boxfish", "butterflyfish"};

enum class Kind : uint8_t { Scene = 1, Object, Fish };

// artifact 为空时 key 指向固件内置素材，否则 key 是已发布包内的素材键。
struct Ref {
  std::string artifact, key;

  bool operator==(const Ref &other) const {
    return artifact == other.artifact && key == other.key;
  }
};

// count 表示本机保存的该素材数量，场景固定为 1。
struct Item {
  Kind kind;
  Ref ref;
  int count;
};

// 同一场景的像素会在加载时统一重映射，绘制每帧时只读取索引。
struct Image {
  uint8_t width = 0, height = 0;
  std::vector<uint8_t> pixels;
};

struct Palette {
  uint8_t bytes[512]{};
  int colors = 0;

  // 保留序号 0 给精灵透明，末尾保留动态气泡颜色的位置。
  uint8_t map(uint16_t color);
};

// 校验路径用十进制 ID 和包内素材键。素材键是 ASCII，不参与文件名拼接。
bool validArtifact(const std::string &value);
bool validKey(const std::string &value, size_t maxLength = 80);

// 返回内置清单。默认造景和六张鱼图来自固件内已有的 CRF1 素材。
std::vector<Item> builtins();

// 检查整包入库后的各类库存数量。重复摆件和鱼苗按 count 累计。
bool fitsInventory(const std::vector<Item> &saved, const std::vector<Item> &incoming);

// 验证资源包，返回清单或加载指定素材。每次只保留一个包的一张索引图在内存里。
bool inspectPackage(FILE *file, const std::string &artifact, std::vector<Item> *items,
                    Kind kind, const std::string &key, Palette *palette, Image *image);
bool loadBuiltin(Kind kind, const std::string &key, Palette &palette, Image &image);
}  // namespace reef

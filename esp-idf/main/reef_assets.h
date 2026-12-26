#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include "reef_raq.h"
#include <string>
#include <vector>

namespace reef {
inline constexpr char kProfile[] = "REEF_RGB565_V1";
inline constexpr int kLoaderVersion = 2;
inline constexpr int kObjects = 16;
inline constexpr int kFish = 6;
inline constexpr int kPackageBytes = 2 * 1024 * 1024;
inline constexpr int kCacheBytes = 0x15e000;
// 本机库存按数量累计，包含随固件内置的初始资源。
inline constexpr int kStoredScenes = 6;
inline constexpr int kStoredObjects = 24;
inline constexpr int kStoredFish = 12;
inline constexpr int kDecodedBytes = 32 * 1024;
inline constexpr int kWidth = 240;
inline constexpr int kHeight = 240;
inline constexpr int kBackgroundSide = 120;
inline constexpr int kSpriteSide = 16;

enum class Kind : uint8_t { Scene = 1, Object, Fish };

// 按包的类别读取库存上限，启动扫描和运行时回收使用同一规则。
constexpr int storedLimit(Kind kind) {
  return kind == Kind::Scene ? kStoredScenes : kind == Kind::Object ? kStoredObjects : kStoredFish;
}

// 已发布素材以产物 ID 和包内键标识。保留空产物 ID 以解析旧版存档的 builtinKey。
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
  std::shared_ptr<const RaqStream> stream;
  uint8_t width = 0, height = 0;
  std::vector<uint8_t> pixels;
  // 随固件闪存映射的背景可以直接绘制，指针在固件生命周期内有效。
  const uint8_t *flashPixels = nullptr;

  const uint8_t *data() const { return flashPixels ? flashPixels : pixels.data(); }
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

// 检查整包入库后的各类库存数量。重复摆件和鱼苗按 count 累计。
bool fitsInventory(const std::vector<Item> &saved, const std::vector<Item> &incoming);

// 校验资源包并读取清单或指定素材。flashBytes 若非空，须指向只读流起点及同一份常驻字节。
bool inspectPackage(FILE *file, const std::string &artifact, std::vector<Item> *items,
                    Kind kind, const std::string &key, Palette *palette, Image *image,
                    const uint8_t *flashBytes = nullptr);
}  // namespace reef

#pragma once

#include <cstdint>
#include <cstdio>
#include <memory>

namespace reef {
// 下载仍是标准 ZIP。本机按固定逻辑块单独编码，LCD 能按原 ZIP 偏移随机访问。
inline constexpr size_t kArchiveBlock = 512;

// 写入流只借用暂存文件。结束时才追加块长表和原长，未完成的暂存不可入库。
class ArchiveWriter {
 public:
  bool begin(FILE *file, size_t expected, size_t budget);
  bool append(const uint8_t *data, size_t size);
  bool finish();
  size_t stored() const { return written; }

 private:
  bool flushBlock();
  bool put(const void *data, size_t size);
  FILE *out = nullptr;
  std::unique_ptr<uint16_t[]> lengths;
  size_t limit = 0, capacity = 0, blocks = 0, written = 0, pending = 0;
  uint8_t raw[kArchiveBlock];
};

// 原包与压缩缓存共用逻辑地址。扫描、安装校验走 FILE，显示走随 SPIFFS 搬移更新的页表。
struct Archive {
  uint32_t stored = 0, size = 0;
  std::unique_ptr<uint32_t[]> offsets;
  bool open(FILE *file);
  bool read(FILE *file, void *pages, uint32_t pos, void *dst, size_t count) const;
};
// 迁移仅操作调用者提供的文件流。校验覆盖 ZIP 的全部原始字节，包括目录及文件头。
bool packOriginal(FILE *raw, FILE *output, size_t bytes);
bool matchesOriginal(FILE *raw, FILE *packed, size_t bytes, size_t &stored);
}  // namespace reef

// 暂存前回收作废的整块，必要时由 SPIFFS 整理混合块并同步已打开文件的映射。
extern "C" void reefReclaimDeletedBlocks();

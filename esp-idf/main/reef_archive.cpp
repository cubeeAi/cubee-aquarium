#include "reef_archive.h"
#include "reef_assets.h"

#include <algorithm>
#include <cstring>
#include <new>

extern "C" bool reefReadPages(void *, size_t, void *, size_t);

namespace reef {
namespace {
// 本机格式仅在 ESP32 上持久化。整数为小端，末尾为每块 uint16 长度和 uint32 原长。
constexpr char kMagic[] = "RZP1";
constexpr size_t kHead = sizeof(kMagic) - 1;
size_t blockCount(size_t bytes) { return (bytes + kArchiveBlock - 1) / kArchiveBlock; }

// 控制字低七位是长度减一，高位区分连续零和原样数据。无收益时整块原样存储。
size_t pack(const uint8_t *src, size_t size, uint8_t *out) {
  size_t at = 0, used = 0;
  while (at < size) {
    const size_t start = at, end = std::min(size, at + 128);
    if (at + 2 < size && !src[at] && !src[at + 1] && !src[at + 2]) {
      while (at < end && !src[at]) ++at;
      if (used + 1 >= size) return size;
      out[used++] = 0x80 | (at - start - 1);
    } else {
      do { ++at; } while (at < end && (at + 2 >= size || src[at] || src[at + 1] || src[at + 2]));
      const size_t n = at - start;
      if (used + 1 + n >= size) return size;
      out[used++] = n - 1;
      memcpy(out + used, src + start, n);
      used += n;
    }
  }
  return used;
}

// 展开时只拷贝所需范围。截断、越过块尾及多余编码均拒绝，避免损坏的索引跨块取色。
bool unpack(const uint8_t *src, size_t len, size_t raw, size_t skip, uint8_t *dst, size_t count) {
  size_t pos = 0, i = 0;
  while (i < len) {
    const uint8_t tag = src[i++];
    const size_t n = (tag & 127) + 1;
    const bool zero = tag & 128;
    if (n > raw - pos || (!zero && n > len - i)) return false;
    const size_t left = std::max(pos, skip), right = std::min(pos + n, skip + count);
    if (left < right) {
      if (zero) memset(dst + (left - skip), 0, right - left);
      else memcpy(dst + (left - skip), src + i + (left - pos), right - left);
    }
    if (!zero) i += n;
    pos += n;
  }
  return pos == raw;
}

bool fetch(FILE *f, void *pages, uint32_t pos, void *dst, size_t n) {
  if (!f) return reefReadPages(pages, pos, dst, n);
  return (ftell(f) == long(pos) || !fseek(f, pos, SEEK_SET)) && fread(dst, 1, n, f) == n;
}
}  // namespace

// Content-Length 未知时按协议上限分配索引，像素始终按块处理。
bool ArchiveWriter::begin(FILE *file, size_t expected, size_t budget) {
  if (!file || expected > kPackageBytes) return false;
  // SPIFFS 每个 256 字节页有 251 字节有效数据。合并小块写入，减少索引页反复更新。
  if (setvbuf(file, nullptr, _IOFBF, 8 * 251) != 0) return false;
  capacity = blockCount(expected ? expected : kPackageBytes);
  lengths.reset(new (std::nothrow) uint16_t[capacity]);
  out = file;
  limit = budget;
  return lengths && put(kMagic, kHead);
}

bool ArchiveWriter::put(const void *data, size_t size) {
  if (size > limit - written || fwrite(data, 1, size, out) != size) return false;
  written += size;
  return true;
}

bool ArchiveWriter::flushBlock() {
  if (blocks >= capacity) return false;
  uint8_t encoded[kArchiveBlock];
  size_t n = pack(raw, pending, encoded);
  if (!put(n == pending ? raw : encoded, n)) return false;
  lengths[blocks++] = n;
  pending = 0;
  return true;
}

// HTTP 短读可停在任意位置，固定块界与网络分片无关。
bool ArchiveWriter::append(const uint8_t *data, size_t size) {
  while (size) {
    const size_t n = std::min(size, kArchiveBlock - pending);
    memcpy(raw + pending, data, n);
    pending += n;
    data += n;
    size -= n;
    if (pending == kArchiveBlock && !flushBlock()) return false;
  }
  return true;
}

bool ArchiveWriter::finish() {
  const uint32_t size = blocks * kArchiveBlock + pending;
  if (!size || (pending && !flushBlock())) return false;
  return put(lengths.get(), blocks * sizeof(uint16_t)) && put(&size, sizeof(size));
}

// 兼容出厂和旧版已安装的原始 ZIP。压缩包一次扫描短索引，后续无需读取前面的块。
bool Archive::open(FILE *file) {
  if (!file || fseek(file, 0, SEEK_END)) return false;
  const long end = ftell(file);
  if (end < 10 || end > kPackageBytes) return false;
  stored = size = end;
  offsets.reset();
  char magic[kHead];
  if (!fetch(file, nullptr, 0, magic, kHead)) return false;
  if (memcmp(magic, kMagic, kHead)) return true;
  if (!fetch(file, nullptr, stored - 4, &size, 4) || !size || size > kPackageBytes) return false;
  const size_t blocks = blockCount(size);
  if (blocks * 2 + kHead + 4 > stored) return false;
  const size_t index = stored - 4 - blocks * 2;
  offsets.reset(new (std::nothrow) uint32_t[blocks + 1]);
  if (!offsets || fseek(file, index, SEEK_SET)) return false;
  offsets[0] = kHead;
  for (size_t i = 0; i < blocks; ++i) {
    uint16_t length;
    if (fread(&length, sizeof(length), 1, file) != 1 || !length ||
        length > std::min<size_t>(kArchiveBlock, size - i * kArchiveBlock)) return false;
    offsets[i + 1] = offsets[i] + length;
  }
  return offsets[blocks] == index;
}

// 原样块直接从映射页取所需字节。稀疏块一次最多读取 512 字节，不常驻整张动画。
bool Archive::read(FILE *file, void *pages, uint32_t pos, void *dst, size_t count) const {
  if (pos > size || count > size - pos) return false;
  if (!offsets) return fetch(file, pages, pos, dst, count);
  auto *out = static_cast<uint8_t *>(dst);
  while (count) {
    const size_t i = pos / kArchiveBlock, skip = pos % kArchiveBlock;
    const size_t raw = std::min<size_t>(kArchiveBlock, size - i * kArchiveBlock);
    const size_t n = std::min(count, raw - skip);
    const size_t start = offsets[i], length = offsets[i + 1] - start;
    if (length == raw) {
      if (!fetch(file, pages, start + skip, out, n)) return false;
    } else {
      uint8_t encoded[kArchiveBlock];
      if (!fetch(file, pages, start, encoded, length) || !unpack(encoded, length, raw, skip, out, n))
        return false;
    }
    out += n;
    pos += n;
    count -= n;
  }
  return true;
}

// 原始鱼包已在清单扫描时校验。每次只复制一个逻辑块，不在内存中展开整套鱼帧。
bool packOriginal(FILE *raw, FILE *output, size_t bytes) {
  ArchiveWriter writer;
  if (!raw || !bytes || fseek(raw, 0, SEEK_SET) || !writer.begin(output, bytes, bytes - 1))
    return false;
  uint8_t block[kArchiveBlock];
  for (size_t at = 0; at < bytes; at += sizeof block) {
    const size_t n = std::min(bytes - at, sizeof block);
    if (fread(block, 1, n, raw) != n || !writer.append(block, n)) return false;
  }
  return writer.finish();
}

// 关闭暂存并从实际文件重新打开后调用。只有完整、可逆且节省空间的副本才能替代旧包。
bool matchesOriginal(FILE *raw, FILE *packed, size_t bytes, size_t &stored) {
  Archive copy;
  if (!raw || fseek(raw, 0, SEEK_END) || ftell(raw) != long(bytes) || fseek(raw, 0, SEEK_SET) ||
      !copy.open(packed) || !copy.offsets || copy.size != bytes || copy.stored >= bytes) return false;
  uint8_t original[kArchiveBlock], restored[kArchiveBlock];
  for (size_t at = 0; at < bytes; at += sizeof original) {
    const size_t n = std::min(bytes - at, sizeof original);
    if (fread(original, 1, n, raw) != n ||
        !copy.read(packed, nullptr, at, restored, n) || memcmp(original, restored, n)) return false;
  }
  stored = copy.stored;
  return true;
}
}  // namespace reef

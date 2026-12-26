#!/usr/bin/env python3
"""验证原始 ZIP、分片下载、本机缓存和 LCD 跨块取色。可追加发布包目录。"""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "esp-idf/main"
# 使用 ZIP 自带的校验值验证分段 CRC32。
CRC = r"""
#pragma once
#include <cstdint>
#include <cstddef>
inline uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *data, size_t n) {
  crc = ~crc;
  while (n--) {
    crc ^= *data++;
    for (int i = 0; i < 8; ++i) crc = (crc >> 1) ^ ((0u - (crc & 1u)) & 0xedb88320u);
  }
  return ~crc;
}
"""
TEST = r"""
#include "reef_assets.h"
#include "reef_fireworks.h"
#include <algorithm>
#include <cassert>
#include <cstring>
#include <cstdlib>
#include <string>

using Bytes = std::vector<uint8_t>;
extern "C" void *reefOpenPages(const char *, size_t) { return nullptr; }
extern "C" void reefClosePages(void *) {}
extern "C" bool reefReadPages(void *p, size_t at, void *out, size_t n) {
  const auto &bytes = *static_cast<const Bytes *>(p);
  assert(at <= bytes.size() && n <= bytes.size() - at);
  memcpy(out, bytes.data() + at, n);
  return true;
}

// 让 HTTP 短读反复跨越逻辑块边界。
bool store(FILE *f, const Bytes &src, size_t limit) {
  reef::ArchiveWriter writer;
  if (!writer.begin(f, src.size(), limit)) return false;
  for (size_t i = 0; i < src.size();) {
    size_t n = std::min(src.size() - i, 1 + i % 1073);
    if (!writer.append(src.data() + i, n)) return false;
    i += n;
  }
  return writer.finish();
}

int main(int argc, char **argv) {
  assert(argc > 1);
  // 出厂造景须压缩整个发布 ZIP。已存在的输出只核对，禁止覆盖。
  if (argc == 4 && std::string(argv[1]) == "--deep-reef") {
    FILE *raw = fopen(argv[2], "rb");
    reef::Raq scene, storedScene;
    assert(raw && reef::inspectRaq(raw, scene, true));
    assert(scene.kind == unsigned(reef::Kind::Scene) && scene.key == "reef-v2-deep-reef");
    FILE *out = fopen(argv[3], "rb");
    if (!out) {
      out = fopen(argv[3], "wb+x");
      assert(out && reef::packOriginal(raw, out, scene.zipSize));
    }
    size_t stored = 0;
    assert(reef::matchesOriginal(raw, out, scene.zipSize, stored));
    assert(reef::inspectRaq(out, storedScene, true) && storedScene.key == scene.key &&
           storedScene.kind == scene.kind && stored < scene.zipSize);
    printf("PASS deep-reef ZIP %u -> RZP1 %zu bytes, lossless\n", scene.zipSize, stored);
    fclose(out);
    fclose(raw);
    return 0;
  }
  size_t before = 0, after = 0;
  for (int i = 1; i < argc; ++i) {
    FILE *raw = fopen(argv[i], "rb");
    reef::Raq original, echo;
    assert(raw && reef::inspectRaq(raw, original, true));
    if (original.key.find("reef-v2-firework-")==0) {
      assert(!original.shows.empty() && original.fireworkGap>=800);
      // 验证换帧时所有消失的火星均会刷新，条带裁剪与全宽绘制结果一致。
      reef::Fireworks player;
      uint16_t prev[240][240]{};
      bool visible=false;
      for (unsigned ms=0; ms<original.fireworkGap*original.shows.size()*3+1000; ms+=127) {
        uint16_t grid[15]{};
        player.prepare(original,ms,grid);
        for(int y=0;y<240;++y){
          uint16_t full[240]{}, strips[240]{};
          player.draw(y,0,240,full);
          for(int x=0;x<240;x+=16)
            if(grid[y/16] & (1u<<(x/16))) player.draw(y,x,x+16,strips+x);
          for(int x=0;x<240;++x){
            if(full[x]!=prev[y][x]) assert(grid[y/16] & (1u<<(x/16)));
            assert(strips[x]==full[x]);
            visible|=full[x]!=0;
          }
          memcpy(prev[y],full,sizeof full);
        }
      }
      assert(visible && original.gain && original.particles[0] && original.particlePeriod);
    }
    // 出厂背景是 RZP1，先按固件逻辑地址取回原始 ZIP，再测试分片写入。
    reef::Archive input;
    Bytes src(original.zipSize);
    assert(input.open(raw) && input.read(raw, nullptr, 0, src.data(), src.size()));
    FILE *f = tmpfile();
    assert(f && store(f, src, reef::kPackageBytes));
    size_t len = ftell(f);
    assert(reef::inspectRaq(f, echo, true) && echo.key == original.key &&
           echo.data == original.data && echo.zipSize == src.size());
    // 迁移路径额外比对 ZIP 全部字节。只损坏测试副本，原始素材保持只读。
    if (original.kind == unsigned(reef::Kind::Fish) && len < src.size()) {
      FILE *copy = tmpfile();
      size_t stored = 0;
      assert(copy && reef::packOriginal(raw, copy, src.size()));
      assert(reef::matchesOriginal(raw, copy, src.size(), stored) && stored == len);
      // 只在指定目录时导出已通过逐字节校验的出厂副本，已有文件不能被覆盖。
      if (const char *dir = getenv("REEF_EXPORT_VERIFIED_FISH")) {
        const std::string path(argv[i]);
        const std::string name = path.substr(path.find_last_of('/') + 1);
        const std::string output = std::string(dir) + "/" + name.substr(0, name.size() - 4) + ".rzp";
        FILE *out = fopen(output.c_str(), "wbx");
        Bytes verified(stored);
        rewind(copy);
        assert(fread(verified.data(), 1, stored, copy) == stored);
        assert(out && fwrite(verified.data(), 1, stored, out) == stored && !fclose(out));
      }
      assert(!fseek(copy, 4, SEEK_SET));
      const int first = fgetc(copy);
      assert(first != EOF && !fseek(copy, 4, SEEK_SET) && fputc(first ^ 1, copy) != EOF);
      assert(!reef::matchesOriginal(raw, copy, src.size(), stored));
      fclose(copy);
    }
    fclose(raw);
    reef::Archive archive;
    assert(archive.open(f) && archive.stored == len);
    Bytes packed(len), decoded(src.size());
    rewind(f);
    assert(fread(packed.data(), 1, len, f) == len);
    // 模拟 LCD 任意起点、跨页和尾块读取，检查整个 ZIP（含目录）逐字节一致。
    for (size_t pos = 0; pos < src.size();) {
      size_t n = std::min(src.size() - pos, 1 + pos % 521);
      assert(archive.read(nullptr, &packed, pos, decoded.data() + pos, n));
      pos += n;
    }
    assert(src == decoded && !archive.read(nullptr, &packed, src.size(), decoded.data(), 1));
    if (original.key == "reef-v2-deep-reef") {
      printf("deep-reef %zu -> %zu bytes\n", src.size(), len);
      assert(len + 950891 + 2 * 20480 < 1310471);
    }
    // 原始长度损坏和空间不足均应拒绝，不能多写。
    assert(!fseek(f, -4, SEEK_END));
    uint32_t bad = 0xffffffff;
    assert(fwrite(&bad, 4, 1, f) == 1 && !reef::inspectRaq(f, echo, true));
    fclose(f);
    f = tmpfile();
    assert(f && !store(f, src, len - 1) && size_t(ftell(f)) <= len - 1);
    fclose(f);
    before += src.size();
    after += len;
  }
  printf("PASS %d archives: %zu -> %zu bytes\n", argc - 1, before, after);
}
"""
if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folders", nargs="*", type=Path)
    parser.add_argument("--export-factory-fish", type=Path, help="向新目录导出已验证的出厂鱼包，供满盘设备维护镜像使用")
    parser.add_argument("--deep-reef", type=Path, metavar="ZIP", help="从发布 ZIP 生成或复核出厂深蓝礁区")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="reef-archive-") as tmp:
        work = Path(tmp)
        (work / "esp_rom_crc.h").write_text(CRC)
        (work / "test.cpp").write_text(TEST)
        subprocess.run(["c++", "-std=c++17", "-O2", "-I", str(work), "-I", str(SRC),
                        "test.cpp", *[str(SRC / ("reef_" + name + ".cpp"))
                                      for name in ("archive", "raq", "assets", "fireworks")], "-o", "check"],
                       cwd=work, check=True)
        factory = ROOT / "esp-idf/factory"
        if args.deep_reef:
            subprocess.run([str(work / "check"), "--deep-reef", str(args.deep_reef),
                            str(factory / "389864960701759489.rzp")], check=True)
        for index, folder in enumerate([factory, *args.folders]):
            env = os.environ.copy()
            env.pop("REEF_EXPORT_VERIFIED_FISH", None)
            if not index and args.export_factory_fish:
                args.export_factory_fish.mkdir()
                env["REEF_EXPORT_VERIFIED_FISH"] = str(args.export_factory_fish)
            subprocess.run([str(work / "check"), *sorted(folder.glob("*.zip")),
                            *sorted(folder.glob("*.rzp"))], env=env, check=True)

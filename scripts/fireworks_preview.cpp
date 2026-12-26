// 主机工具只读取显式指定的原包，固件的闪存页入口在此不可用。
#include "reef_fireworks.h"
#include <cstdlib>
#include <cstdio>
extern "C" void *reefOpenPages(const char *, size_t) { return nullptr; }
extern "C" void reefClosePages(void *) {}
extern "C" bool reefReadPages(void *, size_t, void *, size_t) { return false; }

// 单独绘制烟花底层，不把某位玩家的鱼和摆件固化进商品封面。
int main(int argc, char **argv) {
  if (argc != 3) return 1;
  std::unique_ptr<FILE,decltype(&fclose)> file(fopen(argv[1],"rb"),fclose);
  reef::Raq info;
  if (!file || !reef::inspectRaq(file.get(),info,true) || info.shows.empty()) return 2;
  reef::Fireworks player;
  uint16_t grid[15]{};
  player.prepare(info,std::strtoul(argv[2],nullptr,10),grid);
  for (int y=0;y<240;++y) {
    uint16_t row[240]{};
    player.draw(y,0,240,row);
    for (auto v:row) {
      const uint8_t rgb[]={uint8_t((v>>11)*255/31),uint8_t(((v>>5)&63)*255/63),uint8_t((v&31)*255/31)};
      if (fwrite(rgb,1,3,stdout)!=3) return 3;
    }
  }
  return 0;
}

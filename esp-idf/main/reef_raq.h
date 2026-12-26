#pragma once
#include "reef_archive.h"
#include <array>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>
namespace reef {
// 包内所有偏移都相对于完整 ZIP，保持下载、离线重启和显示的字节来源一致。
struct Seat { uint8_t x,y,scale; int8_t slope; uint16_t tint; uint8_t exposure; };
// 烟花造景只持有已校验的燃放参数。间隔和寿命均以毫秒计，阻力为十分位。
struct FireworkCue {
  uint8_t shape, stars, radius, trail, gravity, drag;
  uint16_t life, outer, inner;
};
struct Raq {
  uint16_t fireworkGap=0;
  std::vector<FireworkCue> shows;
  uint8_t kind=0,width=0,height=0,motion=0,seat=0, gain=0;
  uint16_t period=0, slow=0,lightColor=0,plantPeriod=0, particlePeriod=0;
  uint8_t plant[4]{}, water[3]{},lanes[3][5]{},particles[4]{};
  Seat seats[3]{};
  std::vector<uint8_t> edge,cave;
  std::string key;
  uint32_t data=0,zipSize=0;
};
// 入库和启动清单扫描核实完整 CRC，布局加载只重读已验证的结构并打开只读页索引。
bool inspectRaq(FILE *f,Raq &out,bool checkCrc);
struct RaqStream {
  Raq info;
  Archive archive;
  std::string id;
  void *pages=nullptr;
  ~RaqStream();
  bool read(uint32_t offset,void *dst,size_t size) const;
};
// 联网版在库存扫描时已经校验；本地版直接加载搭配表，首次打开时同时校验 CRC。
std::shared_ptr<const RaqStream> openRaq(const std::string &path, bool checkCrc = false);
}
extern "C" void reefMapVolume();

#include "reef_raq.h"
#include "reef_assets.h"
#include "esp_rom_crc.h"
#include <algorithm>
#include <cstring>
#include <mutex>
namespace reef {
namespace {
unsigned u16(const uint8_t *p){return unsigned(p[0])|(unsigned(p[1])<<8);}
uint32_t u32(const uint8_t *p){return u16(p)|(uint32_t(u16(p+2))<<16);}
// ZIP 内部的定位只使用未压缩偏移，目录和数据走同一个带边界检查的读取入口。
struct Cursor { FILE *file; const Archive &archive; uint32_t pos = 0; };
bool take(Cursor &f, void *buf, size_t n) {
  if (!n) return true;
  if (!f.archive.read(f.file, nullptr, f.pos, buf, n)) return false;
  f.pos += n;
  return true;
}
// 只接受一个未压缩的 reef.bin。中央目录、本地头和目录结束记录必须指向同一段字节。
bool envelope(Cursor &f,uint32_t &data,uint32_t &size,uint32_t &crc,uint32_t &total){
  uint8_t e[22],h[30],c[46],name[8];
  total=f.archive.size;if(total<120||total>kPackageBytes)return false;
  f.pos=total-22;
  if(!take(f,e,sizeof e)||u32(e)!=0x06054b50||u32(e+4)||
     u16(e+8)!=1||u16(e+10)!=1||u16(e+20)!=0)return false;
  uint32_t dir=u32(e+16);if(dir>total-22||u32(e+12)!=total-22-dir)return false;
  f.pos=dir;
  if(!take(f,c,sizeof c)||u32(c)!=0x02014b50||u16(c+28)!=8||u16(c+34)||u32(c+42)||
     54u+u16(c+30)+u16(c+32)!=u32(e+12)||!take(f,name,8)||memcmp(name,"reef.bin",8))return false;
  f.pos=0;
  if(!take(f,h,sizeof h)||u32(h)!=0x04034b50||u16(h+26)!=8||!take(f,name,8)||memcmp(name,"reef.bin",8)||
     u16(h+6)&~0x800u||u16(h+8)||memcmp(h+6,c+8,20)!=0)return false;
  data=38+u16(h+28);size=u32(h+22);crc=u32(h+14);
  return size==u32(h+18)&&data<=dir&&size==dir-data&&size>=12;
}
bool polygon(Cursor &f,std::vector<uint8_t>&points){
  uint8_t n;if(!take(f,&n,1)||(n&&n<3))return false;
  points.resize(size_t(n)*2);
  return take(f,points.data(),points.size())&&std::all_of(points.begin(),points.end(),[](uint8_t v){return v<=240;});
}
}
// 校验每一种资源的数据区域恰好填满条目，畸形包在改动安装记录前被拒绝。
static bool parse(FILE *file, Archive &archive, Raq &r, bool checkCrc) {
  if (!archive.open(file)) return false;
  Cursor f{file,archive};
  uint32_t begin,len,crc;if(!envelope(f,begin,len,crc,r.zipSize))return false;
  if(checkCrc){
    f.pos=begin;
    uint8_t block[kArchiveBlock];uint32_t sum=0;
    for(uint32_t pos=0;pos<len;){size_t n=std::min<uint32_t>(len-pos,sizeof block-f.pos%sizeof block);
      if(!take(f,block,n))return false;
      sum=esp_rom_crc32_le(sum,block,n);pos+=n;}
    if(sum!=crc)return false;
  }
  f.pos=begin;
  uint8_t h[8];if(!take(f,h,8)||memcmp(h,"RAQ1",4)||h[4]<1||h[4]>3||h[5]<9||h[5]>80||u16(h+6))return false;
  r.shows.clear();r.fireworkGap=0;
  r.kind=h[4];r.key.resize(h[5]);if(!take(f,r.key.data(),r.key.size())||!validKey(r.key)||r.key.rfind("reef-v2-",0)!=0)return false;
  uint32_t pixels=0;
  if(r.kind==3){
    if(!take(f,h,4)||!u16(h)||h[2]>2||h[3])return false;
    r.period=u16(h);r.motion=h[2];r.width=r.height=64;pixels=12*10240;
  }else if(r.kind==2){
    if(!take(f,h,4)||!h[0]||h[0]%2||h[0]>96||!h[1]||h[1]>96||h[2]>2||h[3])return false;
    r.width=h[0];r.height=h[1];r.seat=h[2];pixels=r.width*r.height*5/2;
  }else{
    if(!take(f,h,7))return false;
    r.period=u16(h);r.slow=u16(h+2);r.lightColor=u16(h+4);r.gain=h[6];
    if(!r.period||!r.slow||!take(f,r.plant,4)||!take(f,h,2)||!take(f,r.water,3))return false;
    r.plantPeriod=u16(h);auto *p=r.plant;
    if(p[2]&&p[3]){if(p[0]+p[2]>240||p[1]+p[3]>240||p[2]*p[3]%2||!r.plantPeriod)return false;}
    else if(p[0]||p[1]||p[2]||p[3]||r.plantPeriod)return false;
    for(auto &seat:r.seats){if(!take(f,h,7)||!h[2])return false;seat={h[0],h[1],h[2],int8_t(h[3]),uint16_t(u16(h+4)),h[6]};}
    if(!take(f,r.lanes,sizeof r.lanes)||!take(f,r.particles,4)||!take(f,h,2))return false;
    r.particlePeriod=u16(h);if((r.particles[0]&&!r.particlePeriod)||!polygon(f,r.edge)||!polygon(f,r.cave))return false;
    r.width=r.height=240;
    // 普通场景的像素区至少 201600 字节，参数段以独立魔数区分，公共保留位保持为零。
    if(f.pos<begin+len && begin+len-f.pos<201600){
      if(!take(f,h,4)||memcmp(h,"FWK1",4))return false;
      // 复用座位、游道和环境参数，后缀只存燃放编排，不允许越界的植被帧或伪造底图。
      if(p[2]||!take(f,h,4)||h[0]!=1||!h[1]||h[1]>6)return false;
      r.fireworkGap=u16(h+2);
      if(r.fireworkGap<800||r.fireworkGap>5000)return false;
      r.shows.resize(h[1]);
      for(auto &cue:r.shows){
        uint8_t b[12];
        if(!take(f,b,sizeof b)||b[0]<1||b[0]>6||b[1]<12||b[1]>100||
           b[2]<24||b[2]>96||b[3]>6||b[4]>32||b[5]<10||b[5]>50||
           u16(b+6)<600||u16(b+6)>3000||!u16(b+8)||!u16(b+10))return false;
        cue={b[0],b[1],b[2],b[3],b[4],b[5],uint16_t(u16(b+6)),uint16_t(u16(b+8)),uint16_t(u16(b+10))};
      }
    }else pixels=115200+86400+12u*p[2]*p[3]*5/2;
  }
  const uint32_t at=f.pos;if(at>begin+len||pixels!=begin+len-at)return false;
  r.data=at;return true;
}
bool inspectRaq(FILE *file, Raq &r, bool checkCrc) {
  Archive archive;
  return parse(file, archive, r, checkCrc);
}
extern "C" void *reefOpenPages(const char*,size_t);
extern "C" void reefClosePages(void*);
RaqStream::~RaqStream(){if(pages)reefClosePages(pages);}
bool RaqStream::read(uint32_t offset,void *dst,size_t size)const{return archive.read(nullptr,pages,offset,dst,size);}
std::shared_ptr<const RaqStream> openRaq(const std::string &path, bool checkCrc){
  // 当前布局、候选布局和同种鱼共享页表。弱引用随最后一个画面释放。
  static std::mutex lock;static std::vector<std::pair<std::string,std::weak_ptr<const RaqStream>>> entries;
  std::lock_guard<std::mutex> guard(lock);
  for(auto i=entries.begin();i!=entries.end();){auto live=i->second.lock();
    if(!live)i=entries.erase(i);else{if(i->first==path)return live;++i;}}
  auto asset=std::make_shared<RaqStream>();
  std::unique_ptr<FILE,decltype(&fclose)> file(fopen(path.c_str(),"rb"),fclose);
  if(!file||!parse(file.get(),asset->archive,asset->info,checkCrc))return {};
  asset->id=path.substr(6,path.size()-10);
  file.reset();asset->pages=reefOpenPages(path.c_str()+5,asset->archive.stored);
  if(!asset->pages)return {};
  entries.emplace_back(path,asset);return asset;
}
}

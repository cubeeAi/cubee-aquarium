#include "reef_ocean.h"
#include "reef_fireworks.h"
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32C3
#include "reef_shake.h"
#endif
#include "reef_farm.h"
#if REEF_LOCAL
#include "reef_local.h"
#else
#include "esp_wifi.h"
#include "reef_network.h"
#include "reef_http.h"
#endif
#include "driver/gpio.h"
#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#else
#include "driver/uart.h"
#endif
#include "esp_system.h"
#include "esp_random.h"
#include "nvs_flash.h"
#include "nvs.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include "reef_panel.inc"
namespace {
using namespace m2;
#if !REEF_LOCAL
uint32_t nowMs(){return esp_timer_get_time()/1000;}
#endif
#include "reef_local_controls.h"
unsigned le(const uint8_t*p){return p[0]|(unsigned(p[1])<<8);}
uint16_t blend(uint16_t a,uint16_t b,int t,int top){
    auto mix=[&](int k,int mask){return (((a>>k&mask)*(top-t)+(b>>k&mask)*t+top/2)/top)<<k;};
    return mix(11,31)|mix(5,63)|mix(0,31);
}
Prepared transform(Body b,const Crop &f){
   const float x=b.x*.1f,y=b.y*.1f,scale=b.size/640.f;
    const float aspect=b.horizontal*.01f;
    const float angle=b.angle*.001f,c=std::cos(angle),s=std::sin(angle),flip=b.mirror?-1:1;
    float l=999,t=999,r=-999,d=-999;
    for(int i=0;i<4;i++){
        float u=((i&1?f.x+f.w:f.x)-32)*scale*flip*aspect, v=((i&2?f.y+f.h:f.y)-32)*scale;
        float xx=x+c*u-s*v,yy=y+s*u+c*v;
        l=std::min(l,xx);r=std::max(r,xx);t=std::min(t,yy);d=std::max(d,yy);
    }
    auto fx=[](float v){return int(std::lround(v*1024));};
    const float iu=c*flip/(scale*aspect), ju=s*flip/(scale*aspect),iv=-s/scale,jv=c/scale;
    return {b,{std::max(0,int(std::floor(l))-2),std::max(0,int(std::floor(t))-2),
               std::min(240,int(std::ceil(r))+2),std::min(240,int(std::ceil(d))+2)},
            fx(iu),fx(ju),fx(iv),fx(jv),fx(31.5f+(.5f-x)*iu+(.5f-y)*ju),
            fx(31.5f+(.5f-x)*iv+(.5f-y)*jv)};
}
Bounds dotBox(Dot d){int x=int(std::floor(d.x*.1f)),y=int(std::floor(d.y*.1f)),r=d.r/100+4;return {x-r,y-r,x+r+2,y+r+2};}
void mark(uint16_t (&grid)[15],Bounds box){
    int l=std::max(0,box.l)/16,r=(std::min(240,box.r)+15)/16;
    if(r<=l)return;
    unsigned mask=((1u<<r)-1)^((1u<<l)-1);
    for(int i=std::max(0,box.t)/16;i<(std::min(240,box.b)+15)/16;i++)grid[i]|=mask;
}
// 插值使用预乘覆盖率；RGB565 与 A4 使用同一采样位置，透明鳍边不会混入黑底。
void sprite(uint16_t &dst,const uint8_t*buf,const Crop&crop,int u,int v){
    const int sx=(u>>10)-crop.x,sy=(v>>10)-crop.y;
    if(sx<-1||sy<-1||sx>=crop.w||sy>=crop.h)return;
    const unsigned fx=(u>>6)&15,fy=(v>>6)&15;
    const uint8_t*alpha=buf+crop.w*crop.h*2;
    // 身体的大部分采样点全不透明，空水区全透明；边缘仍沿用精确的预乘 A4 插值。
    if(unsigned(sx+1)<crop.w && unsigned(sy+1)<crop.h && sx>=0 && sy>=0){
        const unsigned stride=(crop.w+1)/2;
        const uint8_t *a=alpha+sy*stride+sx/2;
        auto pair=[&](const uint8_t *v){return sx&1?((v[0]&15)<<4 | v[1]>>4):unsigned(v[0]);};
        const unsigned upper=pair(a),lower=pair(a+stride);
        if(!(upper|lower))return;
        if((upper&lower)==255){
            const uint8_t *first=buf+2*(sy*crop.w+sx),*last=first+2*crop.w;
            const unsigned a0=le(first),a1=le(first+2),b0=le(last),b1=le(last+2);
            auto channel=[&](int shift,int mask){
                int l=a0>>shift&mask,r=a1>>shift&mask,t=b0>>shift&mask,b=b1>>shift&mask;
                const int top=l*16+(r-l)*int(fx),bot=t*16+(b-t)*int(fx);
                return ((top*16+(bot-top)*int(fy)+128)>>8)<<shift;
            };
            dst=channel(11,31)|channel(5,63)|channel(0,31);return;
        }
    }
    unsigned total=0,rr=0,gg=0,bb=0;
    for(int j=0;j<2;j++)for(int i=0;i<2;i++){
        const int x=sx+i,y=sy+j;if(unsigned(x)>=crop.w||unsigned(y)>=crop.h)continue;
        unsigned a=alpha[y*((crop.w+1)/2)+x/2];
        a=(x&1?a:a>>4)&15;if(!a)continue;
        unsigned w=a*(i?fx:16-fx)*(j?fy:16-fy),c=le(buf+2*(y*crop.w+x));
        total+=w;rr+=w*(c>>11);gg+=w*(c>>5&63);bb+=w*(c&31);
    }
    if(total){unsigned inv=3840-total;dst=(((rr+(dst>>11)*inv+1920)/3840)<<11)|
          (((gg+((dst>>5)&63)*inv+1920)/3840)<<5)|((bb+(dst&31)*inv+1920)/3840);}
}
using Asset=std::shared_ptr<const reef::RaqStream>;
using FishList=std::array<Asset,fishCount>;
Ocean ocean;
// 仅显示任务访问，旧造景不执行粒子更新。
reef::Fireworks fireworks;
struct PoseCache {int slot=-1,shade=-1;Crop crop{};std::vector<uint8_t> tex;};
PoseCache fishCache[fishCount];
uint8_t alpha[2048];int lightKey[2]={-1,-1};
uint16_t lit[2][15]{};
// 每行保存非凸轮廓的交点；复杂行改存位图，把最坏开销限制在每行 30 字节。
struct Cut {
  uint16_t start[241]{};
  std::vector<uint8_t> rows;
};
Cut front, cave;
std::shared_ptr<const reef::Frame> world;
FishList live{};
int fishN=0;
uint8_t alpha4(const uint8_t *a,int i){return i&1?a[i/2]&15:a[i/2]>>4;}
// 把造景的非凸前景边界投影到各扫描线；切换布局时才计算。
void raster(const std::vector<uint8_t>&poly,Cut &mask){
  std::fill_n(mask.start,241,0);mask.rows.clear();
  const size_t n=poly.size()/2;if(n<3)return;
  for(int y=0;y<240;y++){
    uint8_t edges[256];size_t k=0;
    for(size_t i=0,j=n-1;i<n;j=i++){
      float ay=poly[2*i+1],by=poly[2*j+1];
      if((ay>y+.5f)==(by>y+.5f))continue;
      const float ax=poly[2*i],bx=poly[2*j];
      edges[k++]=std::clamp(int(std::ceil(ax+(y+.5f-ay)*(bx-ax)/(by-ay)-.5f)),0,240);
    }
    std::sort(edges,edges+k);
    if(k<30)mask.rows.insert(mask.rows.end(),edges,edges+k);
    else {
      uint8_t bits[30]{};
      for(size_t i=1;i<k;i+=2)for(int x=edges[i-1];x<edges[i];++x)bits[x/8]|=1u<<(x%8);
      mask.rows.insert(mask.rows.end(),bits,bits+30);
    }
    mask.start[y+1]=mask.rows.size();
  }
}
bool covered(const Cut &mask,int x,int y){
  int first=mask.start[y],end=mask.start[y+1];
  if(end-first==30)return mask.rows[first+x/8]&(1u<<(x%8));
  for(int i=first;i+1<end;i+=2)if(x>=mask.rows[i]&&x<mask.rows[i+1])return true;
  return false;
}
int propSize(int raw,int pct){return std::max(1,(raw*pct+50)/100);}
// 真实批次有自己的成长宽度。退役资源缺少精灵时不伪造替代鱼；展示鱼由已提交布局提供。
// 两种模式都以 Visual 的成长基线驱动体长。仅联网版未开场时从布局读取展示鱼。
// 体长变化不会重建 Ocean，否则每次成长或投喂都会重置游动轨迹。
bool selectWorld(const std::shared_ptr<const reef::Frame>&f,const std::shared_ptr<const reef::farm::Visual>&farm,uint64_t ms){
  FishList list{};float widths[fishCount]{};int n=0;
  if(farm)for(const auto &b:farm->batches){
    if(!b.sprite||!b.sprite->image.stream)continue;
    const float width=b.batch.widthAt(ms>farm->atMs?ms-farm->atMs:0);
    for(int i=0;i<b.batch.count&&n<fishCount;i++,n++){
      list[n]=b.sprite->image.stream;
      widths[n]=width;
    }
  }
  const auto &s=f->background.stream->info;
  if(!farm)for(const auto &fish:f->fish){
    list[n]=fish.image.stream;widths[n]=std::max<int>(12,s.lanes[n%3][4]);++n;
  }
  bool change=f!=world || list!=live;
  if(change){
    if(!world || world->background.stream!=f->background.stream)fireworks.reset(ms);
    world=f;live=list;fishN=n;
    uint8_t styles[fishCount]{};uint16_t periods[fishCount]{};
    for(int i=0;i<n;i++){styles[i]=live[i]->info.motion;periods[i]=live[i]->info.period;}
    // 捞鱼后释放退出画面的纹理容量，留给后续素材下载的 TLS 缓冲。
    for(int i=0;i<fishCount;i++){
      if(i<n)fishCache[i].slot=-1;
      else fishCache[i]=PoseCache{};
    }
    lightKey[0]=lightKey[1]=-1;raster(s.edge,front);raster(s.cave,cave);
    ocean.start(esp_random(),s,n,styles,periods);
    for(const auto &p:f->objects)if(p.image.stream->info.seat==2){
      const int scale=s.seats[2].scale;
      ocean.setCave(p.x+.5f*propSize(p.image.width,scale),p.y+.54f*propSize(p.image.height,scale));break;
    }
  }
  for(int i=0;i<n;i++)ocean.setWidth(i,std::max(1.f,widths[i]));
  return change;
}
// 帧缓存只保留有覆盖率的矩形。先从同一只读 ZIP 读原帧，再按景深上色。
bool prepareFish(const Body &b){
  auto &c=fishCache[b.id];const int shade=(b.depth*64+500)/1000;
  if(c.slot==b.slot&&c.shade==shade)return true;
  const auto &src=*live[b.id];const unsigned frame=src.info.data+10240u*b.slot;
  if(!src.read(frame+8192,alpha,sizeof alpha))return false;
  int l=64,r=0,t=64,d=0;
  for(int y=0;y<64;y++)for(int x=0;x<64;x+=2)if(alpha[y*32+x/2]){
    l=std::min(l,x);r=std::max(r,x+2);t=std::min(t,y);d=std::max(d,y+1);}
  if(r<=l){l=t=0;r=2;d=1;}
  const int w=r-l,h=d-t,n=w*h;c.crop={0,uint16_t(n*5/2),uint8_t(l),uint8_t(t),uint8_t(w),uint8_t(h)};
  c.tex.resize(n*5/2);const auto &water=world->background.stream->info.water;
  uint16_t red[32],green[64],blue[32];
  auto tone=[&](int v,int wc,int cap){return std::min(cap,(v*(167+shade*2)+(wc*cap/255)*(64-shade)*3/4+128)>>8);};
  for(int i=0;i<32;i++){red[i]=tone(i,water[0],31)<<11;blue[i]=tone(i,water[2],31);}
  for(int i=0;i<64;i++)green[i]=tone(i,water[1],63)<<5;
  for(int y=0;y<h;y++){
    uint8_t *row=c.tex.data()+2*y*w;
    if(!src.read(frame+2*((y+t)*64+l),row,2*w))return false;
    for(int x=0;x<w;x++){unsigned v=le(row+2*x);v=red[v>>11]|green[v>>5&63]|blue[v&31];
      c.tex[2*(y*w+x)]=v;c.tex[2*(y*w+x)+1]=v>>8;}
    memcpy(c.tex.data()+2*n+y*w/2,alpha+(y+t)*32+l/2,w/2);
  }
  c.slot=b.slot;c.shade=shade;return true;
}
// 每块屏幕条带对应 8 行半分辨率水光。两个缓冲仅供 LCD 线程复用，
// 同一条带内即使有多段脏区，也只读取一次当前帧和下一帧。
constexpr int lightRow = side / 4, lightRows = band / 2;
uint8_t lights[2][lightRows][lightRow];
bool readLightBand(int key, int j, int page) {
  const auto &s = *world->background.stream;
  return s.read(s.info.data + 115200 + key * 7200 + j * sizeof(lights[page]),
                lights[page], sizeof(lights[page]));
}

bool lightFrame(int key) {
  const int page = key % 2;
  if (lightKey[page] == key) return true;
  lightKey[page] = -1;
  for (int j = 0; j < side / band; ++j) {
    if (!readLightBand(key, j, page)) return false;
    uint16_t mask = 0;
    for (const auto &row : lights[page])
      for (int x = 0; x < lightRow; ++x)
        if (row[x]) mask |= 1u << (x / 4);
    lit[page][j] = mask;
  }
  lightKey[page] = key;
  return true;
}
// 颜色和透明度都从当前帧按行读取；奇数像素起点仍使用原始的高低半字节顺序。
bool spriteLine(const reef::RaqStream &s,uint32_t base,int n,int index,int width,uint8_t *rgb,uint8_t *alpha){
  return s.read(base+2*index,rgb,2*width)&&s.read(base+2*n+index/2,alpha,(width+(index&1)+1)/2);
}
#if !REEF_LOCAL
// 配网页每秒最多刷新一次计时，使用原来的双缓冲和完成信号。
// 屏幕只由主任务持有，整页一次画完再交还给巡游渲染。
void showSetup(esp_lcd_panel_handle_t panel,const SetupScreen &screen,bool timerOnly) {
  const int bottom=timerOnly?48:side;
  for(int y=0;y<bottom;y+=band){
    auto *pixels=strips[(y/band)%2];
    renderSetupBand(screen,y,pixels);
    // LC3 的棱镜反射会左右翻转。按行反转像素，保留上下行序，
    // 局部更新计时和全屏指引的方向一致，不改 LCD 全局状态和鱼缸画面。
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32C3
    for(int row=0;row<band;++row){
      auto *line=pixels+row*side;
      std::reverse(line,line+side);
    }
#endif
    for(int i=0;i<side*band;++i)pixels[i]=__builtin_bswap16(pixels[i]);
    if(y)ESP_ERROR_CHECK(xSemaphoreTake(done,pdMS_TO_TICKS(1000))?ESP_OK:ESP_ERR_TIMEOUT);
    ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel,0,y,side,y+band,pixels));
  }
  ESP_ERROR_CHECK(xSemaphoreTake(done,pdMS_TO_TICKS(1000))?ESP_OK:ESP_ERR_TIMEOUT);
}
#endif
// 扫描线工作区只在合成时存在，避免 -O3 内联后叠加到启动和 Wi-Fi 初始化调用栈。
[[gnu::noinline]] bool renderBand(const Picture &p,int top,int x0,int x1,uint16_t *dst){
  const auto &s=*world->background.stream;const auto &m=s.info;const int w=x1-x0;
  uint8_t rgb[480],aa[121];uint16_t original[240];
  const int phase=p.s.water%waterSteps;
  const int j=top/band;
  const uint16_t cols=(1u<<(x1/band))-(1u<<(x0/band));
  const int page=(p.s.water/waterSteps)%2;
  const bool current=(lit[page][j] & cols) && p.s.lightGain;
  const bool next=phase && (lit[1-page][j] & cols) && p.s.lightGain;
  for(int y=top;y<top+band;y++){
    auto *row=dst+(y-top)*w;
    // 黑底仍叠加水光、气泡和用户摆件，避免前景遮罩让鱼凭空消失。
    if(world->waterOnly)std::fill_n(row,w,0);
    else if(!m.shows.empty()){
      // 烟花在黑底上绘制，鱼、摆件、食物和气泡仍由原合成流程叠加。
      std::fill_n(row,w,0);
      fireworks.draw(y,x0,x1,row);
    }
    else if(!s.read(m.data+2*(y*240+x0),row,w*2))return false;
    memcpy(original,row,w*2);
    const uint8_t *pv=m.plant;
    if(!world->waterOnly&&pv[2]&&y>=pv[1]&&y<pv[1]+pv[3]){
      int l=std::max<int>(pv[0],x0),r=std::min<int>(pv[0]+pv[2],x1);
      if(l<r){const int n=pv[2]*pv[3],idx=(y-pv[1])*pv[2]+l-pv[0];
        if(!spriteLine(s,m.data+201600+p.s.plant*n*5/2,n,idx,r-l,rgb,aa))return false;
        for(int x=l;x<r;x++)row[x-x0]=blend(row[x-x0],le(rgb+2*(x-l)),alpha4(aa,(idx&1)+x-l),15);
      }
    }
    for(int i=0;i<fishN;i++){
      const auto &f=p.fish[i];if(y<f.box.t||y>=f.box.b)continue;
      const int l=std::max(x0,f.box.l),r=std::min(x1,f.box.r);
      int u=f.u0+l*f.ux+y*f.uy,v=f.v0+l*f.vx+y*f.vy;
      const auto &c=fishCache[f.pose.id];
      for(int x=l;x<r;x++,u+=f.ux,v+=f.vx){
        const auto before=row[x-x0];sprite(row[x-x0],c.tex.data(),c.crop,u,v);
        if(!world->waterOnly&&f.pose.depth<675&&row[x-x0]!=before&&covered(front,x,y))
          row[x-x0]=blend(before,row[x-x0],std::clamp((f.pose.depth-410)*64/265,0,64),64);
      }
    }
    for(const auto &prop:world->objects){
      const auto &art=*prop.image.stream;const auto &a=art.info;
      const auto &seat=m.seats[a.seat];int pw=propSize(a.width,seat.scale),ph=propSize(a.height,seat.scale);
      const int dy=y-prop.y,l=std::max(x0,prop.x),r=std::min(x1,prop.x+pw);
      if(l>=r)continue;
      for(int x=l;x<r;x++){int dx=x-prop.x-pw/2,sy=dy-ph+2-dx*seat.slope/100;
        if(std::abs(sy)<2&&std::abs(dx)<pw/3)row[x-x0]=blend(row[x-x0],seat.tint,3-std::abs(sy),12);}
      if(dy<0||dy>=ph)continue;
      const int ix=dy*a.height/ph*a.width;
      if(!spriteLine(art,a.data,a.width*a.height,ix,a.width,rgb,aa))return false;
      const bool atCave=a.seat==2&&std::abs(prop.x+pw/2-seat.x)<4&&std::abs(prop.y+ph-seat.y)<4;
      for(int x=l;x<r;x++){
        int col=(x-prop.x)*a.width/pw,alpha=alpha4(aa,col);if(!alpha)continue;
        uint16_t color=blend(0,le(rgb+2*col),seat.exposure,255);
        color=blend(color,seat.tint,1,9);
        if(atCave&&covered(cave,x,y))color=original[x-x0];
        row[x-x0]=blend(row[x-x0],color,alpha,15);
      }
    }
    auto dots=[&](const Dot *dots,int count,bool bubbles){
      for(int i=0;i<count;i++){const Dot &a=dots[i];const float cx=a.x*.1f,cy=a.y*.1f,rad=a.r*.01f;
        if(std::fabs(y+.5f-cy)>rad+2)continue;
        for(int x=std::max(x0,int(cx-rad-2));x<std::min(x1,int(cx+rad+3));x++){
          const float dx=x+.5f-cx,dy=y+.5f-cy,dist=std::sqrt(dx*dx+dy*dy);
          float cov=bubbles?std::max(0.f,1.f-std::fabs(dist-rad)):std::clamp(2.f-dist,0.f,1.f);
          if(cov>0)row[x-x0]=blend(row[x-x0],bubbles?(dy<0?0xe7ff:0x975e):(dy<0?0xff10:0xcae5),int(cov*a.alpha),255);
        }}
    };
    dots(p.s.food,p.s.nf,false);dots(p.s.bubbles,p.s.nb,true);
    // 条带边界按 16 像素对齐，一对相邻像素共享相同的半分辨率遮罩权重。
    if (current || next) {
      const int line = (y-top)/2;
      for (int x=x0; x<x1; x+=2) {
        const int a = current ? alpha4(lights[0][line],x/2) : 0;
        const int b = next ? alpha4(lights[1][line],x/2) : 0;
        const int k = (a*(waterSteps-phase) + b*phase)*p.s.lightGain;
        if (!k) continue;
        row[x-x0] = blend(row[x-x0],m.lightColor,k,15*waterSteps*64);
        row[x+1-x0] = blend(row[x+1-x0],m.lightColor,k,15*waterSteps*64);
      }
    }
    for(const auto &q:p.s.particles)if(q.alpha&&q.y==y&&q.x>=x0&&q.x<x1)row[q.x-x0]=blend(row[q.x-x0],0xd77e,q.alpha,255);
  }
  return true;
}
// 全帧提交成功后才放行当前布局的属性上报，换景失败时保留此前已确认的遥测状态。
void logDisplay(const reef::farm::Visual *farm,uint64_t ms){
  printf("REEF_VIEW scene=%s key=%s fish=%d objects=%u\n",world->background.stream->id.c_str(),
    world->backgroundKey.c_str(),fishN,unsigned(world->objects.size()));
  for(int i=0;i<fishN;i++)printf("REEF_VIEW_FISH id=%s key=%s\n",live[i]->id.c_str(),live[i]->info.key.c_str());
  // 只在首帧或换景时核对批次体长，避免巡游时逐帧打印。体长未叠加景深。
  if(farm)for(const auto &b:farm->batches){
    if(!b.sprite||!b.sprite->image.stream)continue;
    const auto elapsed=ms>farm->atMs?ms-farm->atMs:0;
    printf("REEF_GROW count=%d growth=%d adult_rule=%d width_x10=%d\n",
           b.batch.count,b.batch.growthAt(elapsed),b.batch.rules.adultWidth,
           int(std::lround(b.batch.widthAt(elapsed)*10)));
  }
  for(const auto &p:world->objects)printf("REEF_VIEW_OBJECT id=%s key=%s x=%d y=%d\n",
    p.image.stream->id.c_str(),p.image.stream->info.key.c_str(),p.x,p.y);
}
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32C3 || REEF_LOCAL
// 只有撒粮成功才给本地幼鱼加速。Cubee 双击只播放动画，正式成长由平台接单。
// 这两个入口共用剩余鱼食检查，避免连发命令覆盖正在下沉的一把鱼食。
void feedFish(const reef::farm::Visual *farm, uint64_t nowMs) {
  if (!farm) {
    printf("REEF_TAP_SKIP reason=display_only\n");
  } else if (!fishN || ocean.foodVisible()) {
    printf("REEF_TAP_SKIP reason=%s\n", fishN ? "food_visible" : "empty");
  } else {
    ocean.feed();
#if REEF_LOCAL
    tank.feed(nowMs);
#endif
    printf("REEF_TAP_FEED fish=%d\n", fishN);
  }
}
#endif
} // namespace
extern "C" void app_main(){
  setvbuf(stdout,nullptr,_IONBF,0);reefMapVolume();
  auto panel=startPanel();
  setupLocalControls();
#if REEF_LOCAL
  // 本地版跳过无线电初始化。素材损坏时保留分区，串口给出出错的包名。
  if(!tank.prepare(esp_timer_get_time()/1000)) {
    printf("REEF_LOCAL startup_failed check_layout_and_spiffs\n");
    return;
  }
#else
  reef::prepare();reef::farm::prepare();reef::recoverStarter();
#endif
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32C3
  initMotion();
#endif
  static Picture previous{},pic{};bool shown=false;
  uint64_t last=esp_timer_get_time(),report=last;
  unsigned frames=0;
#if !REEF_LOCAL
  SetupScreen displayed{};
  uint32_t confirmedAt=0;
  bool opening=false,prepared=false,firstPass=true;
  uint64_t lastFeed=0,lastEpoch=0;
#endif
  for(;;){
    int64_t now=esp_timer_get_time();
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32C3
    // 两版都保留传感器诊断。配网手势和提示仅在联网版消费。
    const Motion motion=takeMotion();
    // 串口按组输出有效冲击的间隔，连续敲击达到五次后不重复刷日志。
    static uint8_t lastCount=0;
    static uint32_t lastTap=0;
    if(motion.streak!=lastCount){
      if(motion.streak)std::printf("REEF_TAP count=%u interval_ms=%lu\n",unsigned(motion.streak),
          static_cast<unsigned long>(motion.streak==1?0:motion.tapAt-lastTap));
      lastCount=motion.streak;
      lastTap=motion.tapAt;
    }
#endif
#if REEF_LOCAL
    tank.tick(now/1000);
    handleUart(now/1000);
    const auto &f=tank.frame;
    const auto &farm=tank.visual;
#else
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32C3
    if(motion.setup&&!reefUpdating()){
      std::printf("REEF_SETUP_GESTURE taps=5 confirmed\n");
      opening=true;
      confirmedAt=now/1000;
      requestSetup();
    }
#endif
    // 第一轮完成 LCD 和素材读取。第二轮先让公共 OTA 处理待确认镜像，再开放任何控制。
    if(!firstPass){
      if(!prepared){reefDevicePrepare(shown);prepared=true;}
      tickLocalControls(now/1000);
    }
    firstPass=false;
    reef::farm::tick(now/1000);
    auto setup=reefProvisioningScreen();
    // 五连敲到 HTTP 就绪间保留提示，避免闪回鱼缸。网络启动异常不锁屏。
    if(setup.hint!=SetupHint::None||uint32_t(now/1000)-confirmedAt>2500)opening=false;
    if(opening)setup.hint=SetupHint::Opening;
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32C3
    // 从第三下才显示还需敲几下。普通双击不切屏，第五下直接交给配网服务。
    if(setup.hint==SetupHint::None){
      if(motion.streak==3)setup.hint=SetupHint::Two;
      if(motion.streak==4)setup.hint=SetupHint::One;
    }
#endif
    if(setup.hint!=SetupHint::None){
      const bool changed=setup.hint!=displayed.hint;
      if(changed||setup.seconds!=displayed.seconds){
        showSetup(panel,setup,!changed);
        if(!shown&&displayed.hint==SetupHint::None)ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel,true));
        if(changed)std::printf("REEF_SETUP_HINT value=%u\n",unsigned(setup.hint));
        displayed=setup;
      }
      // 暂停画面合成，保留主循环的串口、按键与养成计时。退出时强制重绘全缸。
      shown=false;
      last=report=now;
      frames=0;
      vTaskDelay(pdMS_TO_TICKS(32));
      continue;
    }
    if(displayed.hint!=SetupHint::None){
      displayed={};
      std::printf("REEF_SETUP_HINT value=0\n");
    }
    auto f=reef::frame();if(!f){vTaskDelay(pdMS_TO_TICKS(100));continue;}
    auto farm=reef::farm::visual();
#endif
    if(selectWorld(f,farm,now/1000))shown=false;
#if !REEF_LOCAL
    if(farm&&(farm->epoch!=lastEpoch||farm->feeding.id!=lastFeed)){
      lastEpoch=farm->epoch;lastFeed=farm->feeding.id;
      if(lastFeed&&uint64_t(now/1000)>=farm->feeding.atMs&&uint64_t(now/1000)-farm->feeding.atMs<2000)ocean.feed();
    }
#endif
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32C3
    ocean.setShaking(motion.shaking);
    // 只记录画面接收到的状态切换，和采样端的 shake 日志对应。
    static bool lastShake=false;
    if(lastShake!=motion.shaking){
      lastShake=motion.shaking;
      printf("REEF_SHAKE active=%d fish=%d\n",int(lastShake),fishN);
    }
#endif
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32C3 || REEF_LOCAL
    // 经典板通过串口喂食，LC3 还接受双击。同一帧只消费一次。
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32C3
    bool feedRequested = motion.feed;
#else
    bool feedRequested = false;
#endif
#if REEF_LOCAL
    feedRequested = feedRequested || serialFeed;
    serialFeed = false;
#endif
    if (feedRequested) {
#if REEF_WEB
      const bool canFeed = farm && fishN && !ocean.foodVisible();
#endif
      feedFish(farm.get(), now / 1000);
#if REEF_WEB
      if (usbFeed) std::printf("AQ1 OK %s\n", canFeed ? "FED" : "SKIP");
      usbFeed = false;
#endif
    }
#endif
    ocean.advance(std::min(.5f,float(now-last)/1000000.f));last=now;
    pic.s=ocean.scene();
    // 参数包没有水光帧。只冻结当前绘制快照的水光，避免换页触发整屏刷新。
    const bool showFireworks=!f->background.stream->info.shows.empty();
    if(showFireworks){pic.s.water=0;pic.s.lightGain=0;}
    int key=pic.s.water/waterSteps;
    bool ok=showFireworks||(lightFrame(key)&&lightFrame((key+1)%12));
    uint16_t grid[15]{};
    if(!shown)std::fill_n(grid,15,0x7fff);
    else if(previous.s.water!=pic.s.water||previous.s.lightGain!=pic.s.lightGain){
      // 关键帧换页可改变旧高光范围，整屏重绘一次以消除残影。
      if(previous.s.water/waterSteps!=key)std::fill_n(grid,15,0x7fff);
      else for(int j=0;j<15;j++)grid[j]=lit[0][j]|lit[1][j];
    }
    if(showFireworks)
      fireworks.prepare(f->background.stream->info,now/1000,grid);
    for(int i=0;i<fishN&&ok;i++){
      auto b=pic.s.fish[i];ok=prepareFish(b);pic.fish[i]=transform(b,fishCache[b.id].crop);
      mark(grid,pic.fish[i].box);if(shown)mark(grid,previous.fish[i].box);
    }
    for(const auto *s:{&previous.s,&pic.s}){
      for(int i=0;i<s->nf;i++)mark(grid,dotBox(s->food[i]));
      for(int i=0;i<s->nb;i++)mark(grid,dotBox(s->bubbles[i]));
      for(const auto &q:s->particles)if(q.alpha)mark(grid,{q.x,q.y,q.x+1,q.y+1});
    }
    auto *v=f->background.stream->info.plant;
    if(!f->waterOnly&&shown&&previous.s.plant!=pic.s.plant)mark(grid,{v[0],v[1],v[0]+v[2],v[1]+v[3]});
    bool pending=false;int buf=0;
    for(int j=0;j<15&&ok;j++){
      if (!grid[j]) continue;
      if (pic.s.lightGain) {
        if (grid[j] & lit[key%2][j]) ok = readLightBand(key,j,0);
        if (ok && pic.s.water%waterSteps && (grid[j] & lit[1-key%2][j]))
          ok = readLightBand((key+1)%waterKeys,j,1);
      }
      for(int i=0;i<15&&ok;){
        if(!(grid[j]&(1u<<i))){i++;continue;}const int x=i*16;
        while(i<15&&(grid[j]&(1u<<i)))++i;
        const int right=i*16;
        auto *pixels=strips[buf];ok=renderBand(pic,j*16,x,right,pixels);if(!ok)break;
        for(int n=0;n<(right-x)*16;n++)pixels[n]=__builtin_bswap16(pixels[n]);
        if(pending)ESP_ERROR_CHECK(xSemaphoreTake(done,pdMS_TO_TICKS(1000))?ESP_OK:ESP_ERR_TIMEOUT);
        ESP_ERROR_CHECK(esp_lcd_panel_draw_bitmap(panel,x,j*16,right,j*16+16,pixels));
        pending=true;buf^=1;
      }
    }
    if(pending)ESP_ERROR_CHECK(xSemaphoreTake(done,pdMS_TO_TICKS(1000))?ESP_OK:ESP_ERR_TIMEOUT);
    if(ok){
      if(!shown){
        ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel,true));
#if !REEF_LOCAL
        reef::rendered(f);
#endif
        logDisplay(farm.get(),now/1000);
      }
      shown=true;previous=pic;frames++;
    }else{printf("REEF_RENDER_READ_FAILED\n");shown=false;vTaskDelay(pdMS_TO_TICKS(250));}
    if(uint64_t(now)-report>=30000000){
      printf("REEF_RUNTIME frames=%u us=%llu heap=%u stack_min=%u\n",frames,
             (unsigned long long)(now-report),unsigned(esp_get_free_heap_size()),
             unsigned(uxTaskGetStackHighWaterMark(nullptr)));
      report=now;frames=0;
    }
    int64_t spare=33333-(esp_timer_get_time()-now);
    vTaskDelay(std::max<TickType_t>(1,spare>1000?pdMS_TO_TICKS(spare/1000):1));
  }
}

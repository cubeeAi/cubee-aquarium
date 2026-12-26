#include "reef_fireworks.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace reef {
namespace {
// RGB565 饱和加色让不同颜色的光点相交时变亮，不发生通道进位。
uint16_t add(uint16_t a, uint16_t b) {
  return (std::min(31,(a>>11)+(b>>11))<<11) |
         (std::min(63,((a>>5)&63)+((b>>5)&63))<<5) | std::min(31,(a&31)+(b&31));
}
uint16_t dim(uint16_t c, int v) {
  return (((c>>11)*v>>8)<<11) | ((((c>>5)&63)*v>>8)<<5) | ((c&31)*v>>8);
}
// 角度和速度由发次决定，与帧率和鱼群的随机序列无关。
uint32_t mix(uint32_t v) {
  v ^= v >> 16; v *= 0x7feb352du;
  v ^= v >> 15; v *= 0x846ca68bu;
  return v ^ (v >> 16);
}
}

void Fireworks::emit(int x, int y, uint16_t color, int brightness) {
  if (count == capacity || unsigned(x)>=240 || unsigned(y)>=240 || brightness<=0) return;
  const auto c = dim(color,std::min(256,brightness));
  if (!c) return;
  points[count] = {c,head[y],uint8_t(x),uint8_t(y)};
  head[y] = ++count;
}

// 两轮标记覆盖已熄灭的位置。相邻像素的柔光也要参与条带刷新。
void Fireworks::prepare(const Raq &scene, uint64_t now, uint16_t (&grid)[15]) {
  auto mark = [&] {
    for (int i=0;i<count;++i) {
      const auto &p=points[i];
      int l=std::max(0,p.x-1)/16, r=std::min(239,p.x+1)/16;
      for (int j=std::max(0,p.y-1)/16;j<=std::min(239,p.y+1)/16;++j)
        grid[j] |= (1u<<l)|(1u<<r);
    }
  };
  mark();
  count=0;
  std::memset(head,0,sizeof head);
  if (scene.shows.empty()) return;
  // 最小间隔 800 ms，升空和余晖合计最长 3720 ms，最多五发同时存活。
  // 每段燃放有三发，按发射间隔错开。上一轮最后一发可以在下一轮升空时继续下落。
  const uint64_t elapsed=now-start;
  const int gap=scene.fireworkGap;
  const uint64_t shot=elapsed/gap;
  constexpr int lift=720;
  // 十组子弹的轴向恒定，避免在内层为每颗余烬重复计算正弦和余弦。
  static constexpr float axis[]={1,.809017f,.309017f,-.309017f,-.809017f,-1,-.809017f,-.309017f,.309017f,.809017f};
  static constexpr float normal[]={0,.587785f,.951057f,.951057f,.587785f,0,-.587785f,-.951057f,-.951057f,-.587785f};
  for (int pass=0;pass<=6 && count<capacity;++pass) {
    // 先分配全部弹头，再分配近尾至远尾，重叠时不同烟花都可见。
    for (int back=0;back<=4 && uint64_t(back)<=shot;++back) {
      const auto id=shot-back;
      const auto &p=scene.shows[(id/3)%scene.shows.size()];
      if (pass>p.trail) continue;
      const int age=int(elapsed%gap)+back*gap-lift;
      const uint32_t seed=mix(uint32_t(id)+117);
      const int cx=(id%3==0?120:id%3==1?67:173)+int(seed%17)-8;
      const int cy=79+int((seed>>8)%34);
      const int radius=id%3==0?p.radius:p.radius*7/10;
      if (age<0) {
        if (pass) continue;
        // 升空阶段采用减速抛物线，尾焰从发射口开始，最后一段逐渐变暗。
        for (int j=0;j<25;++j) {
          float u=float(-age+j*8)/lift;
          if (u>1) break;
          emit(int(cx+(120-cx)*u),int(cy+(236-cy)*u*(.4f+.6f*u)),j?0xfda6:0xffff,256-j*10);
        }
        continue;
      }
      if (age>=p.life) continue;
      if (!pass && age<140) {
        for (int j=-3;j<=3;++j) for (int k=-3;k<=3;++k)
          if (j*j+k*k<=10) emit(cx+j,cy+k,0xffff,256-age-14*(j*j+k*k));
      }
      // 每束星体共享时间项；方向用一次旋转递推，避免在每个粒子上求三角函数。
      const int ms=age-pass*(p.shape==2?77:32);
      if (ms<0) continue;
      const float t=ms*.001f, d=1.f-std::exp(-p.drag*.1f*t);
      float dx=std::cos(float(seed%628)*.01f),dy=std::sin(float(seed%628)*.01f);
      for (unsigned j=0;j<p.stars && count<capacity;++j) {
        const uint32_t r=mix(seed+j);
        const float old=dx;
        dx=-.737369f*dx-.675490f*dy;
        dy=.675490f*old-.737369f*dy;
        const int remaining=p.life-int(r%unsigned(p.life/4))-age;
        if (remaining<=0) continue;
        int strength=std::min(344,remaining*940/int(p.life));
        strength=strength*(p.trail+1-pass)/(p.trail+1);
        // 球壳中心缩短投影半径；花冠和双色连发各保留一层内芯。
        const float z=float(j)*2/p.stars-1;
        float size=radius*std::sqrt(1-z*z)*(.9f+float(r&63)*.002f);
        uint16_t color=(j%4==0?p.inner:p.outer);
        if (p.shape==1) color=ms>740?p.inner:p.outer;
        if (p.shape==2) {
          // 金柳落丝维持暖色，随高度和时间变化产生断续的余烬。
          color=pass>2?p.inner:p.outer;
          if ((r+age/83)%5==0) strength/=3;
        }
        if (p.shape==3 || p.shape==5) {
          if (j%4==0) size*=.48f;
          if (p.shape==3 && (id&1)) color=j%4?p.inner:p.outer;
          if (p.shape==5 && (r+age/92)%4==0) strength/=4;
        }
        float x=dx*size*d, y=dy*size*d;
        if (p.shape==4) {
          // 十个子弹先聚后散，按组延迟二次绽放。
          const int group=j%10;
          const float distance=group%2?.66f:.48f;
          const float split=std::clamp((ms-390-23*group)/360.f,0.f,1.f);
          const float f=.25f*split*(2-split);
          x=radius*(axis[group]*distance*d+dx*f);
          y=radius*(normal[group]*distance*d+dy*f);
          color=(group%3)?p.outer:p.inner;
        }
        if (p.shape==6 && j%3==0) {
          // 下方喷泉随上层礼花展开，有限屏幕内不占用第二套粒子池。
          x=dx*radius*d*1.28f+120-cx;
          y=232-cy-(80+float(r%58))*d;
          color=p.inner;
        }
        x+=cx+t*t*2;
        y+=cy+p.gravity*t*t;
        if (!pass && ms<240) color=add(color,dim(0xffff,196-ms*3/4));
        emit(int(x),int(y),color,strength);
      }
    }
  }
  mark();
}

// 扫描线链只遍历当前行和上下各一行；不在每个屏幕像素上扫描整个粒子池。
void Fireworks::draw(int y, int left, int right, uint16_t *row) const {
  for (int line=std::max(0,y-1);line<=std::min(239,y+1);++line) {
    for (int n=head[line];n;n=points[n-1].next) {
      const auto &p=points[n-1];
      for (int x=std::max(left,p.x-1);x<std::min(right,p.x+2);++x) {
        const int distance=(x!=p.x)+(y!=line);
        row[x-left]=add(row[x-left],distance?dim(p.color,distance==1?88:34):p.color);
      }
    }
  }
}

// 烟花包没有图片。用十二相位波形生成两束水纹，亮度、水色、时间插值仍由原水光链路控制。
void fireworkLight(int key, int band, uint8_t (&rows)[8][60]) {
  static constexpr int wave[]={0,4,7,8,7,4,0,-4,-7,-8,-7,-4};
  std::memset(rows,0,sizeof rows);
  for (int y=0;y<8;++y) {
    const int h=band*8+y;
    for (int n=0;n<2;++n) {
      const int phase=(key+5*n+h/10)%12;
      const int offset=wave[phase]+(wave[(phase+1)%12]-wave[phase])*(h%10)/10;
      const int cx=22+73*n+offset+(n?-1:1)*h/9;
      for (int x=cx-5;x<=cx+5;++x) {
        const int v=std::max(0,10-std::abs(x-cx)*2-h/10);
        rows[y][x/2] |= uint8_t(v<<(x%2?0:4));
      }
    }
  }
}
}

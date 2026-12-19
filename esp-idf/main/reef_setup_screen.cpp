#include "reef_setup_screen.h"
#include <algorithm>
#include <cstdlib>

extern const uint8_t setupText[] asm("_binary_setup_text_bin_start");
namespace m2 {
namespace {
// 与 generate_setup_text.ps1 的字模顺序一致，2 位透明度足够保留小字号边缘。
enum Label {
    Title, Join, Network, Key, Browser, Address, TwoMore, OneMore, Pause, Opening,
    Connecting, Brief, Success, Back, Retry, Open, Password, Digit, Large = Digit+10
};
constexpr uint16_t rgb(unsigned c) {
    return ((c>>8)&0xf800)|((c>>5)&0x7e0)|((c>>3)&31);
}
constexpr uint16_t snow=rgb(0xf4ffff), foam=rgb(0x52fadc), gold=rgb(0xffce71);
constexpr uint16_t navy=rgb(0x042137), soft=rgb(0xa4d3dd);

uint16_t mix(uint16_t a,uint16_t b,int k,int total) {
    const int j=total-k;
    return (((a>>11)*j+(b>>11)*k)/total<<11) |
           (((a>>5&63)*j+(b>>5&63)*k)/total<<5) |
           ((a&31)*j+(b&31)*k)/total;
}

// 只持有当前扫描行，所有提示共用鱼缸的 16 行 DMA 缓冲。
struct Row {
    uint16_t *line;
    int y;
    void text(int id,int cx,int cy,uint16_t ink) const {
        const auto *g=setupText+setupText[2*id]+256*setupText[2*id+1];
        const int w=g[0],h=g[1],v=y-cy+h/2;
        if(v<0||v>=h)return;
        const auto *src=g+2+v*((w+3)/4);
        for(int i=0;i<w;++i){
            const int a=src[i/4]>>(2*(i%4))&3;
            const int x=cx-w/2+i;
            if(a&&unsigned(x)<240)line[x]=mix(line[x],ink,a,3);
        }
    }
    void box(int x,int top,int w,int h,int r,uint16_t ink) const {
        if(y<top||y>=top+h)return;
        const int d=std::max(0,r-1-std::min(y-top,top+h-1-y));
        int i=0;
        while((r-i)*(r-i)+d*d>r*r)++i;
        std::fill(line+x+i,line+x+w-i,ink);
    }
    void circle(int cx,int cy,int r,uint16_t ink,int stroke=0) const {
        const int dy=y-cy;
        if(std::abs(dy)>r)return;
        for(int x=std::max(0,cx-r);x<=std::min(239,cx+r);++x){
            const int d=(x-cx)*(x-cx)+dy*dy;
            if(d<=r*r&&(!stroke||d>(r-stroke)*(r-stroke)))line[x]=ink;
        }
    }
    // 三段波纹共用圆心，配网各阶段复用同一图标。
    void wifi(int cx,int cy,int scale) const {
        int dy=cy-y;
        circle(cx,cy,2*scale,foam);
        if(dy<=0||dy>16*scale)return;
        for(int x=cx-14*scale;x<=cx+14*scale;++x){
            const int dx=std::abs(x-cx);
            if(dx*3>dy*4)continue;
            const int d=dx*dx+dy*dy;
            for(int r:{7,12,17})if(d<=r*r*scale*scale&&d>(r-3)*(r-3)*scale*scale)line[x]=foam;
        }
    }
    // 倒计时仅在已配过网的手动窗口出现。首次开机不显示虚假的截止时间。
    void header(const SetupScreen &s) const {
        wifi(29,33,1);
        const bool failed=s.hint==SetupHint::Failed;
        text(failed?Retry:Title,failed?82:92,26,failed?gold:snow);
        if(s.hint==SetupHint::Hotspot||failed){
            box(151,12,76,28,14,rgb(0x0d4356));
            if(s.seconds){
                const int m=s.seconds/60, t=s.seconds%60;
                text(Digit+m/10,168,26,gold); text(Digit+m%10,180,26,gold);
                circle(189,23,1,gold);circle(189,29,1,gold);
                text(Digit+t/10,198,26,gold); text(Digit+t%10,210,26,gold);
            }else text(Open,189,26,foam);
        }
    }
    // 两个操作按使用顺序排列。页面只含设备热点的公开参数，不读取家庭网络。
    void instructions() const {
        box(10,51,220,111,16,rgb(0x166275));
        box(11,52,218,109,15,rgb(0x09354a));
        circle(62,73,10,foam);text(Digit+1,62,73,navy);
        text(Join,131,73,foam);
        text(Network,120,106,snow);
        box(28,128,184,25,10,rgb(0x062b3f));
        text(Password,56,140,soft);text(Key,137,140,snow);
        circle(69,183,10,foam);text(Digit+2,69,183,navy);
        text(Browser,132,183,foam);
        text(Address,120,214,snow);
    }
    // 第三、四次敲击分别提示剩余两下、一下。等待停手及网络启动时共用准备页。
    void prompt(SetupHint hint) const {
        int title=Opening,desc=Brief;
        circle(120,106,55,rgb(0x0c4358));
        circle(120,106,49,foam,3);
        if(hint==SetupHint::One||hint==SetupHint::Two){
            title=hint==SetupHint::Two?TwoMore:OneMore;
            desc=Pause;
            text(Large+int(hint)-1,120,106,snow);
        }else if(hint==SetupHint::Saved){
            title=Success;desc=Back;
            for(int x=96;x<=145;++x){
                const int v=x<111?108+x-96:123-(x-111);
                if(std::abs(y-v)<=5)line[x]=foam;
            }
        }else{
            if(hint==SetupHint::Connecting)title=Connecting;
            wifi(120,122,2);
        }
        text(title,120,188,snow);text(desc,120,219,soft);
    }
};
} // namespace

// 页面静止时无需反复刷新。色带、气泡和文字直接在 RGB565 条带合成。
void renderSetupBand(const SetupScreen &screen,int top,uint16_t *pixels){
    for(int y=top;y<top+16;++y){
        Row row{pixels+(y-top)*240,y};
        const auto water=mix(rgb(0x073c51),rgb(0x03162e),y,240);
        std::fill_n(row.line,240,water);
        row.circle(239,65,18,rgb(0x105165),2);
        row.circle(218,99,6,rgb(0x155568),1);
        row.circle(23,167,5,rgb(0x154459),1);
        row.circle(4,194,10,rgb(0x154459),2);
        row.circle(219,205,4,rgb(0x16506a),1);
        row.circle(231,180,7,rgb(0x114962),1);
        row.header(screen);
        if(screen.hint==SetupHint::Hotspot||screen.hint==SetupHint::Failed)row.instructions();
        else row.prompt(screen.hint);
    }
}
} // namespace m2

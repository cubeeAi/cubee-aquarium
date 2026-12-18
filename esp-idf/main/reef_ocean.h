#pragma once
#include <cstdint>
#include <cstdio>
#include "reef_raq.h"
namespace m2 {
constexpr int side=240,band=16,fishCount=6;
struct Body { int16_t x,y,size,angle,depth; uint8_t slot,mirror,id; uint8_t horizontal=100; };
struct Dot {int16_t x,y,r; uint8_t alpha;};
struct Tick {uint16_t food,bubbles;uint8_t nf,nb;};
struct Crop {uint32_t offset; uint16_t bytes;uint8_t x,y,w,h;};
struct Scene {Body fish[fishCount]{};Dot food[12]{}, bubbles[10]{};Dot particles[7]{}; int nf=0,nb=0,plant=0,water=0,lightGain=13;};
// 蓝洞有十二张 120×120 水光关键图，四步插值抑制亮度跳变。
constexpr unsigned waterKeys=12, waterSteps=4, waterPhases=waterKeys*waterSteps;
enum class Effect { Bare,Water,All,Bubbles };
constexpr bool hasWater(Effect fx){return fx==Effect::Water||fx==Effect::All;}
constexpr bool hasBubbles(Effect fx){return fx==Effect::All||fx==Effect::Bubbles;}

struct Fish {
    float x,y,vx,vy,gx,gy,depth,destDepth,phase,wait,turn,turnLength,angle,bite;
    int face,nextFace,turnClip;
    float recentX[4],recentY[4];int cursor,remembered;
    float pace,paceAim,curve,curveAim,decision,legAge,character,bobPhase,bobRate;
    float depthVelocity,depthTimer,depthPace,sideSeconds;
    uint64_t bubbleAt; bool second,pair;
};
struct Pellet { float x,y,vx,vy,depth;bool alive; };
struct Air {float x,y,age,life,speed,phase;bool used;};
class Ocean {
public:
    void start(uint32_t seed,const reef::Raq &water,int count,const uint8_t *styles,const uint16_t *periods);
    void setWidth(int id,float size){widths[id]=size;}
    void setCave(float x,float y){caveX=x;caveY=y;}
    int count()const{return active;}
    void feed();
    // 只改变本地游动状态，同一轮持续摇动不会逐帧重新分配目标。
    void setShaking(bool active);
    // 观感试样按三个独立时长长成，计数只用于观察本次投喂。
    unsigned elapsedMs() const {return unsigned(clockUs/1000);}
    unsigned nearPermille() const {return clockUs?unsigned(1000*nearFishUs/(fishCount*clockUs)):0;}
    static constexpr float nearDepth=.62f;
    unsigned eaten(int id) const {return bites[id];}
    float displayedSize(int id,float depth) const;
    bool foodVisible() const;
    void advance(float seconds);
    Scene scene() const;
private:
    float random(float low,float high);
    int active=0;uint8_t style[fishCount]{};uint16_t period[fishCount]{};
    float widths[fishCount]{},left=24,right=216,top=29,bottom=196,caveX=-1,caveY=-1;
    const reef::Raq *water=nullptr;
    bool shaking=false;
    float alarm=0;
    void flee(int id, bool first);
    void goal(int id);
    void chooseDepth(Fish &f);
    void decide(int id);
    void step(float dt);
    void puff(int id);
    unsigned bites[fishCount]{};
    Fish fish[fishCount]{}; Air air[10]{}; Pellet food[12]{};
    float time=0,feedAge=100;uint64_t clockUs=0,nearFishUs=0;uint32_t rng=1;
};
struct Bounds {int l,t,r,b;};
struct Prepared {Body pose;Bounds box;int ux,uy,vx,vy,u0,v0;};
struct Picture {Prepared fish[fishCount];Scene s;Effect fx;};
}

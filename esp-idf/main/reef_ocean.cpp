#include "reef_ocean.h"
#include <algorithm>
#include <cmath>
namespace m2 {
namespace {
constexpr float tau=6.283185307f;
float limit(float v,float low,float high){return std::clamp(v,low,high);}
float length(float x,float y){return std::sqrt(x*x+y*y);}
int q(float a,float scale){return int(std::lround(a*scale));}
// 颗粒和水光按造景的独立周期推进，喂食和鱼的速度不会改变它们的节奏。
void sceneMotion(Scene &scene,uint64_t us,const reef::Raq &w){
    scene.plant=(w.plantPeriod?int((us/1000%w.plantPeriod)*12/w.plantPeriod):0);
    scene.water=int((us/1000%w.period)*waterPhases/w.period);
    scene.lightGain=q(w.gain/255.f*(.82f+.18f*std::sin((us/1000%w.slow)*(tau/w.slow))),64);
    const float seconds=(us%3600000000ULL)*.000001f;
    auto wrap=[](float x){int v=int(std::floor(x))%240;return v<0?v+240:v;};
    for(int i=0;i<7;++i){
        float phase=std::fmod((us/1000%std::max<int>(1,w.particlePeriod))/float(std::max<int>(1,w.particlePeriod))+i*.613f,1.f),fade=std::sin(phase*tau*.5f);
        scene.particles[i]={int16_t(wrap(241+i*71%239 + int8_t(w.particles[2])*.25f*seconds+2*std::sin(seconds*.41f+i))),
            int16_t(wrap(240+i*37%220-(w.particles[1]*.25f+.12f*i)*seconds)),0,uint8_t((i<w.particles[0]?q(fade*fade,w.particles[3]):0))};
    }
}
}
// 近处恢复体型，远处逐步缩小；真实养成体长由已确认的鱼场批次提供。
float Ocean::displayedSize(int id,float depth) const {return widths[id]*(.8f+.32f*depth);}
bool Ocean::foodVisible() const{
    for(const auto &p:food)if(p.alive)return true;
    return false;
}
float Ocean::random(float a,float b) {
    rng^=rng<<13;rng^=rng>>17;rng^=rng<<5;
    return a+(b-a)*(rng>>8)*(1.f/16777216.f);
}
// 每只鱼记住最近四个落点。遇到边界时从内部可达区采样，避免总在同一条边线上掉头。
void Ocean::goal(int id) {
    auto &f=fish[id];
    // 海藻、岩石前方的可游区域由全群共用，落点沿当前航向选取。

    float best=-1,tx=f.x,ty=f.y;
    for(int attempt=0;attempt<6;attempt++){
        float dir=f.face;
        if(f.x<left+15)dir=1;else if(f.x>right-15)dir=-1;else if(random(0,1)<.33f)dir=-dir;
        const float maxStride=std::max(0.f,std::min(dir>0?right-f.x:f.x-left,style[id]==2?60.f:style[id]==0?100.f:130.f));
        float x=limit(f.x,left,right)+dir*random(std::min(maxStride,style[id]==2?4.f:style[id]==0?27.f:49.f),maxStride);
        float amp=random(19.f,65.f);
        float yc=limit(f.y,top,bottom);float y=random(std::max(top,yc-amp),std::min(bottom,yc+amp));
        float gap=length(x-f.x,y-f.y);
        for(int i=0;i<f.remembered;i++)gap=std::min(gap,length(x-f.recentX[i],y-f.recentY[i]));
        if(gap>best){best=gap;tx=x;ty=y;}
        if(gap>(style[id]==2?9.f:25.f))break;
    }
    if(caveX>=0 && random(0,1)<.09f){tx=caveX;ty=caveY;f.destDepth=random(.10f,.38f);}
    f.recentX[f.cursor]=tx;f.recentY[f.cursor]=ty;f.cursor=(f.cursor+1)%4;
    f.remembered=std::min(4,f.remembered+1);f.gx=tx;f.gy=ty;

    f.wait=style[id]==2?random(.25f,1.45f):(random(0,1)<(style[id]==0?.36f:.18f)?random(.18f,1.45f):0);
}
// 景深独立于平面航段。偶尔停留探游，也会穿越水域；每次重新抽取速度和停留时间。
void Ocean::chooseDepth(Fish &f) {
    float othersNear=0;
    for(int i=0;i<active;i++)if(&fish[i]!=&f)othersNear+=limit((fish[i].depth-.56f)/.12f,0,1);
    // 近景目标约占四分之三。拥挤或已久留时稍作让位，远处久留的鱼也会更乐于靠近。
    const bool alreadyNear=f.depth>=nearDepth;
    const float dwellBias=.12f*std::min(1.f,f.sideSeconds/55.f)*(alreadyNear?-1.f:1.f);
    const float chance=limit(.765f+.075f*(.75f*(active-1)-othersNear)+dwellBias,.52f,.95f);
    const bool near=random(0,1)<chance;
    f.destDepth=near?random(.69f,.97f):random(.045f,.59f);
    f.depthPace=random(.065f,.16f)*f.character;
    f.depthTimer=std::fabs(f.destDepth-f.depth)/f.depthPace+
                 (near?random(5.f,14.f):random(2.f,8.f));
}
// 航段内也可改变速度和弧度。速度先缓变，经过一段巡游后才有机会偏向另一个目标。
void Ocean::decide(int id) {
    auto &f=fish[id]; const float draw=random(0,1);
    f.paceAim=(draw<.26f ? random(.33f,.66f) : draw>.82f ? random(1.17f,1.48f) : random(.76f,1.10f))*f.character;
    f.curveAim=random(-.38f,.38f)*(style[id]==2?.42f:1.f);
    f.decision=style[id]==0?random(.9f,3.8f):style[id]==1?random(2.f,6.4f):random(2.4f,7.2f);
    if(style[id]<2&&f.legAge>2.4f&&f.wait<=0&&f.turn<=0&&random(0,1)<(style[id]==0?.28f:.16f)){
        goal(id);f.legAge=0;
    }
}
void Ocean::start(uint32_t seed,const reef::Raq &w,int count,const uint8_t *styles,const uint16_t *periods) {
    *this=Ocean{};rng=seed?seed:1;water=&w;active=count;
    left=top=239;right=bottom=0;
    for(auto &l:w.lanes){left=std::min(left,float(l[0]-l[2]));right=std::max(right,float(l[0]+l[2]));
        top=std::min(top,float(l[1]-l[3]));bottom=std::max(bottom,float(l[1]+l[3]));}
    left=limit(left,0,239);right=limit(right,left,239);top=limit(top,0,239);bottom=limit(bottom,top,239);
    for(int i=0;i<active;i++){style[i]=styles[i];period[i]=periods[i];widths[i]=w.lanes[i%3][4];}
    for(int id=0;id<active;++id){
        auto &f=fish[id];
        // 启动位置和前后距离独立抽取，避免同种鱼开机就成对重叠。
        for(int pick=0;pick<10;++pick){
            f.x=random(left,right);f.y=random(top,bottom);f.depth=random(0,1)<.75f?random(.68f,.95f):random(.08f,.58f);
            bool space=true;
            for(int j=0;j<id;++j)if(length(f.x-fish[j].x,f.y-fish[j].y)<27)space=false;
            if(space)break;
        }
        f.face=random(0,1)<.5f?-1:1;
        f.phase=random(0,12);f.bubbleAt=720+id*875;
        f.character=random(.88f,1.15f);f.pace=f.paceAim=1;
        chooseDepth(f);f.bobPhase=random(0,tau);f.bobRate=random(.9f,1.65f);decide(id);
        goal(id);f.wait=.16f*id;f.vx=f.face*(12+3*id);

    }
}
// 从当前造景的可游区选取分散落点。首轮避开前面已选的落点，后续各鱼独立换向。
// 靠边的鱼优先沿边或向内逃，避免所有鱼冲向最近的同一个角。
void Ocean::flee(int id, bool first) {
    auto &f=fish[id];
    const float cx=(left+right)*.5f,cy=(top+bottom)*.5f;
    const float rx=(right-left)*.46f,ry=(bottom-top)*.46f;
    const float margin=std::min(48.f,.55f*(rx+ry));
    const float phase=random(0,tau/12);
    float best=-1e6f;
    for(int k=0;k<12;++k){
        const float a=phase+k*tau/12;
        const float x=cx+rx*std::cos(a),y=cy+ry*std::sin(a);
        const float dx=x-f.x,dy=y-f.y,d=length(dx,dy);
        float spacing=95;
        for(int j=0;j<(first?id:active);++j)if(j!=id)
            spacing=std::min(spacing,length(x-fish[j].gx,y-fish[j].gy));
        // 倾向从中心向外游，但贴边时留出冲刺距离，不瞬移或强行改变朝向。
        const float outward=(dx*(f.x-cx)+dy*(f.y-cy))/std::max(1.f,d);
        const float score=spacing+std::min(d,margin)*2.f+.45f*outward+
                          dx*f.face*.09f+random(0,8);
        if(score>best){best=score;f.gx=x;f.gy=y;}
    }
    f.wait=0;
    f.legAge=0;
    f.decision=random(.68f,1.3f);
}

void Ocean::setShaking(bool activeNow) {
    if(activeNow==shaking)return;
    shaking=activeNow;
    if(!shaking)return;
    alarm=1;
    for(int id=0;id<active;++id){
        auto &f=fish[id];
        // 已经转身的鱼缩短剩余动作，保留当前转身帧的进度。
        if(f.turn>0){f.turn*=.2f/f.turnLength;f.turnLength=.2f;}
        flee(id,true);
    }
}

// 只开始展示追食，所有金币、成长和库存结算仍由现有已确认的业务命令处理。
void Ocean::feed(){
    std::fill_n(bites,fishCount,0);feedAge=0;float origin=limit(fish[0].x+fish[0].face*20,47,191);
    for(auto &p:food)p={origin+random(-23,23),random(10,32),random(-1.4f,1.4f),random(10,15),random(.40f,.90f),true};
}
void Ocean::puff(int id){
    const auto &f=fish[id];const float scale=displayedSize(id,f.depth)*1.f;
    const float mx=(.33f)*scale*f.face;
    const float my=(.04f)*scale;
    const float c=std::cos(f.angle),s=std::sin(f.angle);
    for(auto &b:air)if(!b.used){b={f.x+mx*c-my*s,f.y+mx*s+my*c,0,random(1.7f,2.1f),random(21,28),random(0,tau),true};return;}
}
void Ocean::step(float dt){
    const unsigned tickUs=unsigned(std::lround(dt*1000000));
    clockUs+=tickUs;const uint64_t ms=clockUs/1000;
    time+=dt;if(time>=100*tau)time-=100*tau;feedAge=std::min(100.f,feedAge+dt);
    // 停摇后逐渐减速，恢复巡游或接着追食。鱼场存档和投喂结算不参与受惊逻辑。
    if(!shaking && alarm>0){
        alarm=std::max(0.f,alarm-dt/1.35f);
        if(alarm==0)for(int id=0;id<active;++id){goal(id);decide(id);}
    }
    for(auto &b:air)if(b.used){b.age+=dt;b.used=b.age<b.life&&b.y-b.age*b.speed>1;}
    for(auto &p:food)if(p.alive){p.y+=p.vy*dt;p.x+=(p.vx+1.2f*std::sin(.8f*time+p.vy))*dt;if(feedAge>15||p.y>218)p.alive=false;}
    for(int id=0;id<active;++id){
        auto &f=fish[id];f.bite=std::max(0.f,f.bite-dt);float tx=f.gx,ty=f.gy;
        f.legAge+=dt; f.decision-=dt;
        const float mouth=.33f*displayedSize(id,f.depth)*1.f;
        int prey=-1;float best=1e6f;
        if(alarm==0&&feedAge>(.2f+.4f*id)&&feedAge<14){
            for(int n=0;n<12;n++)if(food[n].alive){
                float d=length(food[n].x-(f.x+f.face*mouth),food[n].y-f.y);d+=38.f*std::fabs(f.depth-food[n].depth)+(n%active==id?0.f:9.f);
                if(d<best){best=d;prey=n;}
            }
        }
        if(prey>=0){tx=food[prey].x-f.face*mouth;ty=food[prey].y-1;f.wait=0;}
        else if(alarm>0){
            if(f.decision<=0 || length(tx-f.x,ty-f.y)<12.f)flee(id,false);
            tx=f.gx;ty=f.gy;
        } else {
            if(f.decision<=0)decide(id);
            if(length(f.gx-f.x,f.gy-f.y)<(style[id]==2?2.6f:7.f)&&f.wait<=0){goal(id);f.legAge=0;}
            tx=f.gx;ty=f.gy;
        }
        f.depthTimer-=dt;
        if(f.depthTimer<=0 && prey<0)chooseDepth(f);
        const float targetDepth=prey>=0?food[prey].depth:f.destDepth;
        const float depthSpeed=prey>=0?.18f:f.depthPace;
        const float desired=limit((targetDepth-f.depth)*.84f,-depthSpeed,depthSpeed);
        f.depthVelocity+=(desired-f.depthVelocity)*(1.f-std::exp(-dt*1.8f));
        const bool wasNear=f.depth>=nearDepth;
        f.depth=limit(f.depth+f.depthVelocity*dt,.02f,.98f);
        const bool near=f.depth>=nearDepth;
        f.sideSeconds=(wasNear==near)?std::min(f.sideSeconds+dt,90.f):0.f;
        if(near)nearFishUs+=tickUs;
        f.pace+=(f.paceAim-f.pace)*dt*.9f; f.curve+=(f.curveAim-f.curve)*dt*.72f;
        f.bobPhase=std::fmod(f.bobPhase+dt*f.bobRate,tau);
        f.wait=std::max(0.f,f.wait-dt);
        const float dx=tx-f.x,dy=ty-f.y,dist=std::max(length(dx,dy),1.f);
        const float normal=prey>=0?(style[id]==0?51.f:43.f):(style[id]==2?19.f:style[id]==0?25.f:21.f)*f.pace;
        // 海马仍慢于横游鱼。加快尾鳍、转身和速度响应，保留原有景深和碰撞避让。
        const float sprint=(style[id]==2?86.f:132.f)*f.character;
        const float cruise=normal+(sprint-normal)*alarm;
        const float speed=f.wait>0?.4f:std::min(cruise*(.82f+.25f*f.depth),dist*(prey>=0?2.4f:1.04f+5.f*alarm));
        // 弧线偏移和轻微避让仅改变期望航向，再平滑作用到实际速度。
        const float bend=prey>=0?f.curve*.22f:f.curve*(1-.8f*alarm);
        float vx=speed*(dx-dy*bend)/dist,vy=speed*(dy+dx*bend)/dist;
        for(int j=0;j<active;j++)if(j!=id&&prey<0){
            const float ax=f.x-fish[j].x,ay=f.y-fish[j].y;
            const float sep=length(ax,ay);if(sep>.2f&&sep<25&&std::fabs(f.depth-fish[j].depth)<.30f){
                const float repel=(25-sep)*(.55f+1.45f*alarm);
                vx+=ax/sep*repel;vy+=ay/sep*repel;
            }
        }
        if(prey>=0&&f.bite>.25f){vx*=.22f;vy*=.22f;}
        if(prey>=0){vy+=food[prey].vy;vx+=food[prey].vx;}
        bool changeSide=prey<0 ? vx*f.face<-5 : (food[prey].x-f.x)*f.face<-17;
        if(f.turn<=0 && changeSide){
            f.nextFace=-f.face;f.turnLength=random(.66f,1.06f)*(1-.78f*alarm);f.turn=f.turnLength;
            f.turnClip=(f.destDepth>f.depth?1:2);
        }
        if(f.turn>0){
            f.turn=std::max(0.f,f.turn-dt);vx*=.37f;vy*=.65f;
            if(f.turn<=0)f.face=f.nextFace;
        }
        const float gain=1-std::exp(-dt*((style[id]==2?1.0f:prey>=0?3.1f:1.35f)+10.f*alarm));
        f.vx+=(vx-f.vx)*gain;f.vy+=(vy-f.vy)*gain;
        f.x=limit(f.x+f.vx*dt,4,235);f.y=limit(f.y+f.vy*dt,4,235);
        float tilt=limit(f.vy*f.face/(std::fabs(f.vx)+14),-.42f,.42f);
        f.angle+=(tilt-f.angle)*gain;
        f.phase=std::fmod(f.phase+dt*(12000.f/period[id])*(.65f+.65f*alarm+std::min(1.1f,length(f.vx,f.vy)*.018f)),12.f);
        if(prey>=0 && f.bite<=0 && f.turn<=0 && std::fabs(f.depth-food[prey].depth)<.27f && length(food[prey].x-(f.x+f.face*mouth),food[prey].y-(f.y+1))<9){
            food[prey].alive=false;++bites[id];f.bite=random(.40f,.76f);
        }
        if(ms>=f.bubbleAt){
            bool allow=f.turn<=0 && prey<0;
            if(allow)puff(id);
            if(allow&&!f.second&&f.pair){f.second=true;f.bubbleAt=ms+140;}
            else {f.second=false;f.pair=!f.pair;f.bubbleAt=ms+(style[id]==0?2800:style[id]==1?3400:4200)+int(random(-240,240));}
        }
    }
}
void Ocean::advance(float dt) {
    // 高低帧率共用真实秒数，细分积分避免跳帧时穿过目标或漏掉回转结束。
    while(dt>.034f){step(.03333333f);dt-=.03333333f;}if(dt>0)step(dt);
}
Scene Ocean::scene() const{
    // 造景、鱼群与吐泡使用独立的时间和显示层。
    Scene s{};sceneMotion(s,clockUs,*water);
    for(int id=0;id<active;++id){
        const auto &f=fish[id];
        bool mirrored=f.face>0;
        float horizontal=1.f;
        if(f.turn>0){
            const float t=1-f.turn/f.turnLength;
            horizontal=.48f+.52f*std::fabs(std::cos(t*tau*.5f));
            if(t>=.5f)mirrored=f.nextFace>0;
        }
        const float size=displayedSize(id,f.depth)*1.f;
        float bob=style[id]==2?1.30f*std::sin(f.bobPhase):.48f*std::sin(f.bobPhase);
        s.fish[id]={int16_t(q(f.x,10)),int16_t(q(f.y+bob,10)),int16_t(q(size,10)),int16_t(q(f.angle,1000)),
                    int16_t(q(f.depth,1000)),uint8_t(int(f.phase)),uint8_t(mirrored),uint8_t(id),uint8_t(q(horizontal,100))};
    }
    std::sort(s.fish,s.fish+active,[](const Body&a,const Body&b){return a.depth!=b.depth?a.depth<b.depth:a.id<b.id;});
    for(const auto&p:food)if(p.alive)s.food[s.nf++]={int16_t(q(p.x,10)),int16_t(q(p.y,10)),0,225};
    for(const auto&b:air)if(b.used){float u=b.age/b.life;
        s.bubbles[s.nb++]={int16_t(q(b.x+2.2f*(std::sin(b.phase+3*b.age)-std::sin(b.phase)),10)),
                          int16_t(q(b.y-b.age*b.speed,10)),int16_t(q(1.12f+1.58f*u,100)),uint8_t(q((1-u)*.82f,255))};}
    return s;
}
}

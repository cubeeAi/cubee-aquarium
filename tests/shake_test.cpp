// 主机回归：直接链接生产游动代码，模拟不同方向的传感器读数和显示帧率。
#include "reef_shake.h"
#include "reef_ocean.h"
#include <cassert>
#include <cmath>
#include <cstdio>
#include <limits>

using namespace m2;

// 静止时哪怕只变化一个原始计数也要视为刷新。既测启动就冻结，
// 也测运行后卡死及计时回绕，确保长调度间隔不会被误认为持续冻结。
static void sampleHealth() {
    using Status = MotionWatchdog::Status;
    constexpr uint32_t limit = MotionWatchdog::timeoutMs;
    const uint32_t start = std::numeric_limits<uint32_t>::max() - 200;
    for (int16_t z : {0, 7240}) {
        MotionWatchdog stuck;
        for (uint32_t t=0; t<limit; t+=2)
            assert(stuck.update(start+t,0,0,z)==Status::Waiting);
        assert(stuck.update(start+limit,0,0,z)==Status::Frozen);
    }
    // 正常静置时的重复样本、任一轴轻微变化和恢复后的首批数据。
    for (int axis=0; axis<3; ++axis) {
        MotionWatchdog sensor;
        int16_t v[]={2660,2169,7240};
        for (uint32_t t=0; t<6000; t+=2) {
            if (t%100==0) v[axis]^=1;
            const auto status=sensor.update(t,v[0],v[1],v[2]);
            assert(status==(t<100 ? Status::Waiting : Status::Active));
        }
        // 断采后的第一帧不能直接触发复位，需重新收满连续不变的时间。
        for (uint32_t t=0; t<limit; t+=2)
            assert(sensor.update(start+t,v[0],v[1],v[2])==Status::Active);
        assert(sensor.update(start+limit,v[0],v[1],v[2])==Status::Frozen);
    }
}

// 静止、缓慢翻转和单次撞击均不应受惊。覆盖毫秒计数回绕、断采和停摇复位。
static void detection() {
    for (const uint32_t dt : {33u, 40u, 52u}) {
        ShakeDetector detector;
        uint32_t t=std::numeric_limits<uint32_t>::max()-2150;
        for (int n=0;n<55;n++,t+=dt) {
            const float a=n*.012f;
            assert(!detector.update(t,int16_t(8192*std::sin(a)),0,int16_t(8192*std::cos(a))));
        }
        assert(!detector.update(t,32000,-11000,900));
        for (int n=0;n<30;n++) {
            t+=dt;
            assert(!detector.update(t,0,0,8192));
        }
        for (int axis=0;axis<3;++axis) {
            bool active=false;
            for (unsigned ms=0;ms<2400;ms+=dt) {
                int16_t v[3]={0,0,8192};
                v[axis]+=int16_t((axis==1?1300:4500)*std::sin(ms*.020f));
                t+=dt;
                active=detector.update(t,v[0],v[1],v[2]);
                if(ms<300)assert(!active);
                if(ms>=850)assert(active);
            }
            assert(active && detector.events()==unsigned(axis+1));
            for(int n=0;n<21;n++){t+=dt;active=detector.update(t,0,0,8192);}
            assert(!active);
        }
        t+=600;
        assert(!detector.update(t,0,0,-8192));
    }
}

// 合成两次带回弹的短冲击。覆盖时间窗边界、冷却、断采、计时回绕和转入摇晃。
static void tapping() {
    for (int gap : {0, 80, 100, 220, 500, 502}) {
        TapDetector tap;
        unsigned feeds=0;
        const uint32_t start=std::numeric_limits<uint32_t>::max()-240;
        for (int ms=0; ms<=1500; ms+=2) {
            const int d = ms-60;
            const bool hit = d==0 || d==2 || d==10 || d==gap || d==gap+2 || d==gap+10;
            if (tap.update(start+ms,0,0,8192+(hit ? 1800 : 10),false)==TapAction::Feed) {
                assert(ms==60+gap+24+502);
                ++feeds;
            }
        }
        assert(feeds==unsigned(gap>=100 && gap<=500));
    }
    TapDetector recovering, broken, repeated;
    unsigned feeds=0;
    for (uint32_t ms=0; ms<3200; ms+=2) {
        const bool hit = ms==80 || ms==280 || ms==820 || ms==1020 || ms==2100 || ms==2300;
        if (repeated.update(ms,0,0,8192+(hit ? 2200 : 12),false)==TapAction::Feed) ++feeds;
        assert(recovering.update(ms,0,0,8192+(hit ? 2200 : 12),ms>=420 && ms<=1100)==TapAction::None);
        if (ms<1000 && (ms<110 || ms>180))
            assert(broken.update(ms,0,0,8192+(ms==80 || ms==280 ? 2200 : 12),false)==TapAction::None);
    }
    assert(feeds==2);
    // 摇晃刚开始便伴有两次撞击时，后续的受惊状态必须撤销待决投喂。
    TapDetector tap;
    ShakeDetector shake;
    bool active=false;
    for (uint32_t ms=0; ms<2800; ms+=2) {
        const int x=ms<1700 ? int(5500*std::sin(ms*.025f)) : 0;
        if (ms%32==0) active=shake.update(ms,x,0,8192);
        assert(tap.update(ms,x,0,8192+(ms==60 || ms==240 ? 3000 : 0),active)==TapAction::None);
    }
    assert(shake.events()==1);
}

// 真实敲击可能先有小振动，再出现主峰。普通双击只能喂食一次，连续敲到
// 第五下立即配网，此后再敲也不能取消或重复进入。测试同时跨越毫秒回绕。
static void provisioning() {
    const uint32_t start=std::numeric_limits<uint32_t>::max()-390;
    for(int gap : {100, 200, 350, 500}) {
        for(int count=1;count<=12;++count) {
            TapDetector tap;
            int feeds=0,setups=0;
            for(int t=0;t<=gap*(count-1)+1000;t+=2){
                const int d=t-60;
                const bool inGroup=d>=0 && d/gap<count;
                const int phase=inGroup?d%gap:-1;
                const int pulse=phase==0?420:phase==2?1250:phase==4?1800:phase==12?1200:5;
                const auto action=tap.update(start+t,0,0,8192+pulse,false);
                if(action==TapAction::Setup){
                    assert(d==4*gap+2+24);
                    ++setups;
                }
                if(action==TapAction::Feed)++feeds;
                if(phase==2+24)assert(tap.streak()==(d/gap>=4?5:d/gap+1));
            }
            assert(tap.taps()==unsigned(count) && !tap.streak());
            assert(feeds==(count==2) && setups==(count>=5));
        }
    }
    // 看屏幕时后两次敲击可能更慢。第四下后断采或受惊都不能拼接成配网。
    for(int interrupt : {0,1,2}){
        TapDetector tap;
        unsigned setups=0;
        for(int t=0;t<3400;t+=2){
            if(interrupt==1 && t>=1600 && t<1700)continue;
            const bool hit=t==60||t==280||t==680||t==1380||t==2130;
            const auto action=tap.update(t,0,0,8192+(hit?1900:7),interrupt==2 && t>=1600 && t<1700);
            assert(action!=TapAction::Feed);
            if(action==TapAction::Setup)++setups;
        }
        assert(!tap.streak() && setups==unsigned(!interrupt));
    }
    std::puts("tap setup OK: groups 1..12, rising edge, fifth hit once, wraparound, shake and gaps");
}

// 模拟倾斜安装的 LC3，绕过摇晃保护独立检查敲击。按实机误触的节奏
// 注入侧冲，再模拟滑动时夹杂竖直冲击，最后按正常力度连敲六下。
static void sliding() {
    for (int mode : {0, 1, 2}) {
        TapDetector tap;
        unsigned feeds=0, setups=0;
        for (uint32_t t=0; t<3800; t+=2) {
            const bool impact=t==160 || t==322 || t==432 || t==584 || t==860;
            const bool real=t>=1300 && t<=2800 && (t-1300)%300==0;
            // Y 轴与重力垂直。前两组分别覆盖纯侧冲、持续侧移中的竖直颠簸。
            const int side=mode==0 ? (impact ? 2400 : 0) :
                           mode==1 && t>=90 && t<900 ? (t/100%2 ? 1300 : -1300) : 0;
            const bool vertical=real || (impact && mode==1);
            // 第三组只在第一个候选冲击中途断采，不能留下额外一击。
            if (mode==2 && t>160 && t<200) continue;
            const bool hit=vertical || (mode==2 && t==160);
            const auto a=tap.update(t,2830+(hit?700:0),176+side,7498+(hit?1800:0),false);
            if (t<1300) assert(tap.taps()==0 && !tap.streak());
            if (a==TapAction::Feed) ++feeds;
            if (a==TapAction::Setup) {
                assert(t==2524);
                ++setups;
            }
        }
        assert(tap.taps()==6 && !feeds && setups==1);
        if (mode!=2) assert(tap.rejected()>=5);
    }
}

// 按 15° 托盘实测姿态和五次误触间隔构造回放。摩擦振动在 Z 轴正负
// 交替，均值接近静止且单独不足以过门槛。即使未受惊也不能累计敲击。
static void trayMotion() {
    TapDetector sliding, resting, interrupted;
    unsigned feeds=0, setups=0;
    const uint32_t start=std::numeric_limits<uint32_t>::max()-650;
    for (uint32_t t=0; t<3200; t+=2) {
        const bool bump=t==150 || t==328 || t==638 || t==742 || t==1028;
        const int noise=(t/2)%2 ? 120 : -120;
        const auto moved=sliding.update(start+t,2740,2214,7216+noise+(bump?1200:0),false);
        assert(moved==TapAction::None && !sliding.streak());

        // 相同姿态但托盘静止，先按实测节奏连敲再双击。第三、四击很近，
        // 前一击的回弹不能打断下一击，配网只在第五下确认一次。
        const bool hit=bump || t==2100 || t==2298;
        const auto a=resting.update(start+t,2740,2214,7216+(hit?1200:0),false);
        if (a==TapAction::Setup) {
            assert(t==1052);
            ++setups;
        }
        if (a==TapAction::Feed) ++feeds;

        // 前四次确为敲击。只在第四、五击之间短暂摩擦，且第五击前已恢复
        // 静止，不能把位移前后的动作拼成配网，也不能结算残留的双击。
        const int vibration=(t>=880 && t<956) ? noise : 0;
        const auto split=interrupted.update(start+t,2740,2214,7216+vibration+(bump?1200:0),false);
        assert(split==TapAction::None);
        if (t==766) assert(interrupted.streak()==4);
        if (t==1052) assert(interrupted.streak()==1);
    }
    assert(sliding.taps()==0 && sliding.rejected()==5);
    assert(resting.taps()==7 && feeds==1 && setups==1);
}

// 按鱼的稳定编号追踪位移，不能把景深排序变化算作游速。
static float travel(Ocean &o, int frames) {
    float total=0;
    Scene last=o.scene();
    for(int n=0;n<frames;n++) {
        o.advance(1.f/30);
        const Scene cur=o.scene();
        for(int i=0;i<o.count();i++) {
            const Body &b=cur.fish[i];
            assert(b.x>=40 && b.x<=2350 && b.y>=25 && b.y<=2370 && b.slot<12);
            for(int j=0;j<o.count();j++)if(last.fish[j].id==b.id)
                total+=std::hypot(float(b.x-last.fish[j].x),float(b.y-last.fish[j].y))*.1f;
        }
        last=cur;
    }
    return total*30.f/(frames*o.count());
}

int main(){
    sampleHealth();
    detection();
    tapping();
    provisioning();
    sliding();
    trayMotion();
    reef::Raq w{};
    w.period=3000;w.slow=1800;w.gain=20;
    for(auto &l:w.lanes){l[0]=120;l[1]=112;l[2]=90;l[3]=70;l[4]=32;}
    const uint8_t styles[]={0,1,2,0,1,2};
    const uint16_t periods[]={700,760,820,870,910,940};
    Ocean o;
    o.start(1,w,0,styles,periods);
    o.setShaking(true);o.advance(.5f);o.setShaking(false);
    assert(o.count()==0);
    // 检查投食后颗粒进入实际渲染场景，且至少有一条鱼追上并吞食。
    o.start(1,w,6,styles,periods);
    o.feed();
    assert(o.foodVisible() && o.scene().nf==12);
    travel(o,480);
    unsigned eaten=0;
    for(int i=0;i<6;++i)eaten+=o.eaten(i);
    assert(eaten>0 && !o.foodVisible());
    std::printf("double tap OK, pellets eaten=%u/12\n",eaten);
    float base=0,run=0,rest=0;
    for(unsigned seed=1;seed<=24;++seed){
        o.start(seed,w,6,styles,periods);
        base+=travel(o,120);
        o.feed();
        const auto before=o.scene();
        o.setShaking(true);
        o.setShaking(true);
        o.advance(.42f);
        const auto burst=o.scene();
        int left=0,right=0,up=0,down=0;
        for(const auto &a:before.fish)for(const auto &b:burst.fish)if(a.id==b.id){
            left+=b.x<a.x-35;right+=b.x>a.x+35;up+=b.y<a.y-35;down+=b.y>a.y+35;
        }
        assert((left&&right)||(up&&down));
        run+=travel(o,100);
        for(int id=0;id<6;id++)assert(!o.eaten(id));
        o.setShaking(false);
        travel(o,420);
        rest+=travel(o,150);
    }
    std::printf("mean px/s before=%.1f escape=%.1f recovered=%.1f\n",base/24,run/24,rest/24);
    assert(run>base*2 && run>rest*2);
}

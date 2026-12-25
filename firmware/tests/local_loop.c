// Real policy, supervisor and playout with a fake clock and nine RAM servos.
#define STICK_PAIRED 1
#define STICK_LOCAL_LOOP 1
#define STICK_LAN_MOTION 1
#define main baseline_blocks
#include "motion_blocks.c"
#undef main
#include "../main/motion_supervision.h"

static playout_t queue;
static uint32_t start;

static void begin(void)
{
    prepared();
    queue=(playout_t){.local=true};
    e.playout=&queue;
    assert(torque(true)==0 && e.policy.phase==MOTION_ACTIVE);
    assert(queue.sampled && queue.samples==1);
    start=now;
}

static void point(unsigned tick)
{
    uint8_t full[MOTION_POSE_BYTES]={255,255,253,0,254,0,0,131,116,0,4,0};
    for (unsigned i=0;i<9;++i) {
        full[12+5*i]=10+i;
        put(full+13+5*i,i ? pose[i] : tick,4);
    }
    assert(submit(full,sizeof full)==0);
}

static void poll(unsigned ms)
{
    now=start+ms;
    assert(engine_poll(&e,false,true));
}

static int boundary_preload(int32_t right, int32_t left, unsigned placeholder)
{
    armed();
    queue=(playout_t){.local=true};
    e.playout=&queue;
    uint8_t full[MOTION_POSE_BYTES]={255,255,253,0,254,0,0,131,116,0,4,0};
    for (unsigned i=0;i<9;++i) {
        full[12+5*i]=10+i;
        int32_t actual=i==7 ? right : i==8 ? left : pose[i];
        put(regs[i]+132,actual,4);
        put(regs[i]+116,actual,4);
        put(full+13+5*i,i>=7 && motion_boundary(actual) ? placeholder : pose[i],4);
    }
    return submit(full,sizeof full);
}

static void isolation_tests(void)
{
    // The desktop can disable and re-enable on the same paired socket.
    assert(boundary_preload(4096,pose[8],2048)==0);
    assert(torque(true)==0 && e.policy.passive==1);
    assert(torque(false)==0 && e.off_verified && !e.policy.passive);
    now+=200;
    assert(engine_poll(&e,false,true));
    assert(app_enable(e.policy.sequence+1,now)==0);
    put(regs[7]+132,pose[7],4);
    assert(preload(1,6)==0 && preload(0,1)==0 && preload(7,2)==0);
    assert(torque(true)==0 && regs[7][64] && !e.policy.passive);

    assert(boundary_preload(4096,pose[8],2048)==0);
    put(regs[7]+132,4095,4);
    assert(torque(true)==0 && e.policy.passive==1);
    for(unsigned i=0;i<9;++i) assert(regs[i][64]==(i!=7));
    assert(engine_i32(regs[7]+116)==4096);
    start=now;
    point(2498); poll(5);
    now=start+20; point(2518); poll(25); poll(35);
    assert(queue.steps==1 && engine_i32(regs[0]+116)==2508);
    assert(engine_i32(regs[7]+116)==4096 && !regs[7][64]);
    assert(engine_i32(queue.feedback+7*15+9)==4095);
    poll(45);
    regs[7][64]=1; // Unexpected torque must stop all nine.
    e.monitor=0; now+=15;
    assert(!engine_poll(&e,false,true) && e.fault_latched && !e.off_verified && regs[7][64]);

    assert(boundary_preload(-1,4095,2048)==0);
    assert(torque(true)==0 && e.policy.passive==3 && !regs[7][64] && !regs[8][64]);
    assert(engine_i32(regs[7]+116)==-1 && engine_i32(regs[8]+116)==4095);
    assert(!engine_poll(&e,true,true) && e.off_verified);
    assert(boundary_preload(pose[7],0,2048)==0);
    assert(torque(true)==0 && regs[7][64] && !regs[8][64]);
    now+=150;
    assert(!engine_poll(&e,false,true) && e.fault_latched && !e.off_verified && regs[0][64]);
    assert(boundary_preload(4095,pose[8],4095)<0 && !enabled);
    assert(boundary_preload(4097,pose[8],2048)<0 && !enabled);
    assert(boundary_preload(4095,pose[8],2048)==0);
    regs[7][70]=4;
    assert(torque(true)<0 && !enabled);
    assert(boundary_preload(4096,pose[8],2048)==0);
    put(regs[7]+132,4090,4);
    assert(torque(true)<0 && !enabled);
}

static const uint16_t tucked_pose[9]={2125,1499,2794,1776,2339,1247,2702,1917,2168};
static const uint16_t pollen_sleep[9]={2048,1406,2871,1889,2182,1242,2702,1917,2168};
static const uint16_t partial_tuck[9]={2125,1512,2780,1781,2334,1254,2692,1917,2168};

static int full_pose(const uint16_t *ticks)
{
    uint8_t p[MOTION_POSE_BYTES]={255,255,253,0,254,0,0,131,116,0,4,0};
    for (unsigned i=0;i<9;++i) {
        p[12+5*i]=10+i;
        put(p+13+5*i,ticks[i],4);
    }
    return submit(p,sizeof p);
}

static void sleep_arm(const uint16_t *ticks)
{
    init();
    queue=(playout_t){.local=true};
    e.playout=&queue;
    e.policy.hold_on_gap=true;
    now+=250;
    assert(engine_poll(&e,false,true) && !e.policy.allow_sleep_sample);
    assert(app_enable(1,now)==0 && e.policy.allow_sleep_sample && !writes);
    for (unsigned i=0;i<9;++i) {
        put(regs[i]+132,ticks[i],4);
        put(regs[i]+116,ticks[i],4);
    }
}

static void sleep_tests(void)
{
    const uint16_t *rests[]={tucked_pose,pollen_sleep,partial_tuck};
    for (unsigned ref=0;ref<sizeof rests/sizeof *rests;++ref) {
        const uint16_t *ticks=rests[ref];
        sleep_arm(ticks);
        assert(full_pose(ticks)==0 && !enabled && e.policy.tucked);
        assert(torque(true)==0 && enabled==1 && queue.sampled);
        start=now;
        uint16_t hold[9];
        for (unsigned i=0;i<9;++i)
            hold[i]=motion_tucked(&e.policy,i) ? motion_sleep_edge(&e.policy,i) : ticks[i];
        assert(full_pose(hold)==0);
        for (unsigned ms=5;ms<=200;ms+=5) poll(ms);
        for (unsigned i=0;i<9;++i)
            assert(regs[i][64]==1 && engine_i32(regs[i]+116)==ticks[i]);
        assert(queue.paused);
        assert(full_pose(hold)==0);
        poll(225);
        assert(engine_i32(regs[6]+116)==ticks[6]);
        assert(!engine_poll(&e,true,true) && e.off_verified);
    }
    sleep_arm(tucked_pose);
    put(regs[6]+132,2704,4);
    put(regs[6]+116,2704,4);
    assert(full_pose(tucked_pose)<0 && !writes);
    sleep_arm(tucked_pose);
    e.policy.allow_sleep_sample=false;
    assert(full_pose(tucked_pose)<0 && !writes);
    sleep_arm(tucked_pose);
    put(regs[6]+116,2594,4);
    assert(full_pose(tucked_pose)<0 && !writes);
    assert(e.enable.mismatch_id==16 && e.enable.delta_ticks==-108 &&
           !strcmp(e.enable.check,"preload_goal"));
    for (unsigned side=0;side<2;++side) {
        uint16_t edge[9];
        memcpy(edge,tucked_pose,sizeof edge);
        edge[1]=1501+side;
        edge[6]=2595-side;
        sleep_arm(edge);
        put(regs[1]+132,1502-side,4);
        put(regs[6]+132,2594+side,4);
        assert(full_pose(edge)==0 && torque(true)==0);
        assert(motion_tucked(&e.policy,1) && motion_sleep_edge(&e.policy,1)==1502);
        assert(motion_tucked(&e.policy,6) && motion_sleep_edge(&e.policy,6)==2594);
        assert(!engine_poll(&e,true,true) && e.off_verified);
    }
    sleep_arm(tucked_pose);
    put(regs[6]+132,2703,4);
    put(regs[1]+132,1500,4);
    assert(full_pose(tucked_pose)==0 && torque(true)==0);
    assert(!engine_poll(&e,true,true) && e.off_verified);
    sleep_arm(tucked_pose);
    put(regs[6]+132,2703,4);
    put(regs[6]+116,2701,4);
    assert(full_pose(tucked_pose)<0 && !writes);
    sleep_arm(tucked_pose);
    assert(full_pose(tucked_pose)==0);
    put(regs[6]+132,2704,4);
    assert(torque(true)<0 && !enabled);
    sleep_arm(tucked_pose);
    assert(full_pose(tucked_pose)==0 && torque(true)==0);
    start=now;
    assert(full_pose(pose)==0);
    poll(25);
    put(regs[6]+132,2594,4);
    put(regs[1]+132,1502,4);
    poll(45);
    assert(motion_tucked(&e.policy,6) && motion_tucked(&e.policy,1));
    assert(!motion_observed(&e.policy,6,2596) && !motion_observed(&e.policy,1,1500));
    put(regs[6]+132,2595,4);
    put(regs[1]+132,1501,4);
    poll(65);
    for (unsigned i=0;i<9;++i) put(regs[i]+132,pose[i],4);
    poll(85);
    assert(!e.policy.tucked && engine_i32(regs[6]+116)==pose[6]);
    assert(full_pose(tucked_pose)<0); // never an active target
}

static void rearm_tests(void)
{
    // One authenticated arm per cycle. An in-range joint can differ
    // from the recorded pose without vetoing an otherwise valid tuck.
    uint16_t rest[9];
    memcpy(rest,tucked_pose,sizeof rest);
    rest[3]=1774;
    sleep_arm(rest);
    assert(full_pose(rest)==0 && torque(true)==0 && torque(false)==0);
    assert(!e.policy.tucked && !e.policy.allow_sleep_sample && e.off_verified);
    now+=250; assert(engine_poll(&e,false,true));
    now+=10; assert(engine_poll(&e,true,true));
    now+=1200; assert(engine_poll(&e,false,true));
    assert(e.policy.phase==MOTION_WAIT_PRESS && !e.policy.allow_sleep_sample);
    assert(app_enable(e.policy.sequence+1,now)==0 && e.policy.allow_sleep_sample);
    assert(full_pose(rest)==0 && torque(true)==0 && enabled==2);
    assert(torque(false)==0 && e.off_verified);

    // A one-tick disagreement at either seam must isolate that antenna
    // through every write. The next arm starts with a fresh mask.
    const uint16_t samples[][2]={{2048,1},{1,0},{2048,4094},{4094,4095}};
    for (unsigned j=0;j<sizeof samples/sizeof *samples;++j) {
        armed();
        queue=(playout_t){.local=true};
        e.playout=&queue;
        e.policy.hold_on_gap=true;
        uint16_t target[9];
        memcpy(target,pose,sizeof target);
        target[7]=samples[j][0];
        put(regs[7]+132,samples[j][1],4);
        put(regs[7]+116,samples[j][1],4);
        assert(full_pose(target)==0 && torque(true)==0);
        assert(e.policy.passive==1 && !regs[7][64] && regs[8][64]);
        assert(engine_i32(regs[7]+116)==samples[j][1]);
        assert(torque(false)==0 && !e.policy.passive && e.off_verified);
    }
}

static void edge_tests(void)
{
    for (unsigned high=0;high<2;++high) {
        unsigned i=high ? 6 : 1;
        int edge=motion_limits[i][high], outside=edge+(high ? 1 : -1);
        begin();
        e.policy.hold_on_gap=true;
        e.monitor=6; // position monitor and local feedback share one sample
        put(regs[i]+116,edge,4);
        put(regs[i]+132,outside,4);
        unsigned before=writes;
        poll(20);
        assert(queue.recheck_edge && queue.paused && regs[i][64] && !e.fault_latched);
        assert(full_pose(pose)==MOTION_GOAL_DROPPED && writes==before);
        put(regs[i]+132,edge,4);
        poll(40);
        assert(!queue.recheck_edge && queue.paused && writes==before);
        assert(full_pose(pose)==0);
        poll(65);
        assert(!queue.paused && queue.blending && regs[i][64]);
        put(regs[i]+132,outside,4);
        poll(85);
        now=start+105;
        assert(!engine_poll(&e,false,true) && e.fault_latched && e.monitor_id==10+i);

        begin();
        e.policy.hold_on_gap=true;
        put(regs[i]+132,outside+(high ? 1 : -1),4);
        now=start+20;
        assert(!engine_poll(&e,false,true) && e.fault_latched);
    }
}

static void cleanup_tests(void)
{
    begin();
    e.policy.hold_on_gap=true;
    regs[2][146]=46;
    e.monitor=4;
    now+=20;
    assert(!engine_poll(&e,false,true) && e.fault_latched);
    assert(!engine_emergency_stop(&e) && e.off_verified && e.cleanup_pending);
    assert(!engine_open(&e,2,transact,tick,NULL));
    unsigned before=writes;
    assert(!engine_emergency_stop(&e) && writes==before);
    regs[2][146]=27;
    assert(engine_emergency_stop(&e) && e.off_verified && !e.cleanup_pending);
    for (unsigned i=0;i<9;++i)
        assert(!regs[i][64] && !regs[i][98] && engine_u16(regs[i]+100)==885);
    assert(engine_open(&e,2,transact,tick,NULL) && enabled==1);

    begin();
    regs[2][98]=255;
    assert(torque(false)<0 && !regs[2][64] && regs[2][98]==255 && e.cleanup_pending);
    regs[2][70]=4;
    assert(!engine_emergency_stop(&e) && regs[2][98]==255);
    regs[2][70]=1;
    regs[3][98]=5;
    assert(!engine_emergency_stop(&e) && regs[2][98]==255);
    regs[3][98]=15;
    assert(engine_emergency_stop(&e) && !regs[2][98] && e.off_verified && !e.cleanup_pending);
    assert(!regs[2][64] && enabled==1);
}

static void hold_tests(void)
{
    begin();
    e.policy.hold_on_gap=true;
    point(2498);
    poll(25);
    now=start+130;
    point(2518);
    unsigned prior=writes;
    for (unsigned ms=150;ms<=5150;ms+=5) poll(ms);
    assert(queue.paused && queue.pauses==1 && !queue.count && !queue.have_origin);
    assert(writes==prior && queue.samples>300 && regs[0][64] && enabled==1);
    // A late authenticated target is acknowledged as skipped, never played.
    uint8_t full[MOTION_POSE_BYTES]={255,255,253,0,254,0,0,131,116,0,4,0};
    for(unsigned i=0;i<9;++i) { full[12+5*i]=10+i; put(full+13+5*i,pose[i],4); }
    engine_crc(full,sizeof full);
    motion_stamp_t stale={1,e.policy.sequence+1,start+140};
    assert(engine_process(&e,stale,full,sizeof full,NULL,0)==MOTION_GOAL_DROPPED);
    assert(queue.paused && writes==prior);
    uint8_t sample[23]={255,255,253,0,254,16,0,130,132,0,4,0,10,11,12,13,14,15,16,17,18};
    assert(submit(sample,sizeof sample)==0 && writes==prior);
    put(regs[0]+132,2500,4);
    poll(5170);
    point(2530);
    poll(5175);
    assert(engine_i32(regs[0]+116)==2500 && !queue.paused && queue.blending);
    now=start+5250;
    point(2530);
    poll(5275);
    assert(engine_i32(regs[0]+116)>2500 && engine_i32(regs[0]+116)<2530);
    now=start+5320;
    point(2530);
    poll(5345);
    assert(engine_i32(regs[0]+116)==2530 && !queue.blending && enabled==1);

    motion_link_t bound={1,3,true}, offline={1,4,true}, joined={1,5,true}, swapped={2,5,true};
    now+=20;
    assert(motion_tick(&e,bound,offline,false) && queue.paused);
    assert(motion_usb_allowed(&e,bound,offline,false));
    e.forwarding=true;
    assert(!motion_usb_allowed(&e,bound,offline,false));
    e.forwarding=false;
    assert(!motion_resume(&e,bound,swapped,2,false));
    assert(!motion_resume(&e,bound,joined,2,true));
    assert(motion_resume(&e,bound,joined,2,false));
    assert(enabled==1 && e.policy.sequence==0 && e.policy.session==2);
    assert(!motion_tick(&e,joined,joined,true) && e.off_verified);
    assert(!motion_resume(&e,joined,joined,3,false));

    begin(); e.policy.hold_on_gap=true; poll(200);
    fault_addr=132; corrupt=CRC; now+=20;
    assert(!engine_poll(&e,false,true) && e.fault_latched && !e.off_verified && regs[0][64]);
}

static int transient_voltage(void *ctx, const uint8_t *p, size_t n, uint8_t *out, size_t cap)
{
    int result=transact(ctx,p,n,out,cap);
    if (p[7]==0x82 && p[8]==144) regs[2][144]=75;
    return result;
}

static void fault_commands(void)
{
    begin();
    e.policy.hold_on_gap=true;
    e.monitor=4;
    e.bus=transient_voltage;
    regs[2][144]=77;
    unsigned before=writes;
    poll(20);
    assert(queue.paused && e.online && !e.fault_latched && writes==before);
    point(2518); poll(45);
    assert(!queue.paused && queue.blending && enabled==1 && regs[2][64]);
    assert(!engine_poll(&e,true,true) && e.off_verified && !regs[2][64]);

    for (unsigned group=0;group<7;++group) {
        begin();
        e.policy.hold_on_gap=true;
        e.monitor=group;
        unsigned prior=writes;
        switch(group) {
        case 0: regs[2][64]=0; break;
        case 1: regs[2][98]=255; break;
        case 2: put(regs[2]+100,800,2); break;
        case 3: regs[2][70]=4; break;
        case 4: regs[2][144]=77; break;
        case 5: regs[2][11]=4; break;
        case 6: put(regs[2]+132,4096,4); break;
        }
        now+=20;
        assert(!engine_poll(&e,false,true));
        assert(e.fault_latched && !e.off_verified && !e.online && !queue.count);
        assert(e.monitor_id==12 && writes==prior && regs[0][64]);
        assert(!engine_poll(&e,false,true) && writes==prior);
        assert(!engine_open(&e,2,transact,tick,NULL));
        engine_emergency_stop(&e);
        assert(!regs[0][64] && e.off_verified);
    }
}

int main(void)
{
    rearm_tests();
    edge_tests();
    cleanup_tests();
    sleep_tests();
    fault_commands();
    hold_tests();
    isolation_tests();
    begin();
    point(2498);
    poll(5);
    now=start+20;
    point(2518);
    // Neither interpolation nor sensor sampling requires a network packet.
    poll(25);
    assert(queue.delivered==1 && engine_i32(regs[0]+116)==2498);
    poll(35);
    assert(queue.steps==1 && engine_i32(regs[0]+116)==2508);
    assert(e.policy.refreshed[0]==start);
    poll(45);
    assert(queue.delivered==2 && engine_i32(regs[0]+116)==2518);
    put(regs[0]+132,2503,4);
    for (unsigned ms=50;ms<=145;ms+=5) poll(ms);
    assert(queue.samples>=9 && engine_i32(queue.feedback+9)==2503);
    assert(e.policy.refreshed[0]==start+20 && queue.steps==1);
    assert(queue.delivered==2 && engine_i32(regs[0]+116)==2518);
    // The last actual target still expires 150 ms from original issue.
    poll(169);
    now=start+170;
    assert(!engine_poll(&e,false,true) && e.fault_latched && !e.off_verified && regs[0][64] && !queue.sampled);
    assert(!queue.have_origin && !queue.count);

    begin();
    point(2498); poll(25);
    now=start+30; point(2500);
    now=start+35;
    assert(!engine_poll(&e,true,true) && e.off_verified && !queue.count);

    begin();
    point(2498);
    now=start+15; fault_addr=132; corrupt=CRC;
    assert(!engine_poll(&e,false,true) && !queue.sampled && !queue.delivered && e.fault_latched && !e.off_verified && regs[0][64]);
    begin();
    put(regs[8]+132,4096,4);
    now=start+15;
    assert(!engine_poll(&e,false,true) && e.fault_latched && !e.off_verified && regs[0][64] && !queue.sampled);
    return 0;
}

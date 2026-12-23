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

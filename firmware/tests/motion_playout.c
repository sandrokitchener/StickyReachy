// Simulate the combined firmware, including timestamped frames, stock
// startup checks, and an independent 5 ms supervisor. No robot required.
#define STICK_LOCAL_LOOP 1
#define STICK_LAN_MOTION 1
#define main baseline_blocks
#include "motion_blocks.c"
#undef main
#include "../main/motion_supervision.h"

static playout_t queue;
static uint8_t goal[19]={255,255,253,0,254,0,0,131,116,0,4,0,10};
static uint32_t start;

static void begin(void)
{
    prepared();
    queue=(playout_t){0};
    e.playout=&queue;
    assert(torque(true)==0 && e.policy.phase==MOTION_ACTIVE);
    assert(queue.count==0);
    start=now;
}

static void target(unsigned tick)
{
    put(goal+13,tick,4);
    assert(submit(goal,sizeof(goal))==0);
}

static void poll_at(unsigned ms)
{
    now=start+ms;
    assert(engine_poll(&e,false,true));
}

static int fail_position(void *ctx,const uint8_t *p,size_t n,uint8_t *out,size_t cap)
{
    if (p[7]==131 && p[8]==116) return -1;
    return transact(ctx,p,n,out,cap);
}

int main(void)
{
    begin();
    target(2499);
    now+=10; target(2500);
    now+=10; target(2501);
    poll_at(24);
    assert(queue.count==3 && engine_i32(regs[0]+116)==pose[0]);
    for (unsigned i=0;i<3;++i) {
        poll_at(25+10*i);
        assert(engine_i32(regs[0]+116)==2499+(int)i);
        assert(e.policy.refreshed[1]==start+10*i);
    }
    unsigned prior=writes;
    for (unsigned i=50;i<=115;i+=5) poll_at(i);
    assert(writes==prior && regs[0][64] && queue.delivered==3);
    assert(preload(1,6)==0 && preload(7,2)==0);
    target(2502); poll_at(120); assert(queue.count==1); poll_at(140);
    assert(queue.count==0 && queue.delivered==6 && e.policy.refreshed[1]==start+115);
    poll_at(264);
    now++; assert(!engine_poll(&e,false,true) && e.fault_latched && !e.off_verified && regs[0][64]);

    begin(); now+=145; target(2503);
    assert(!queue.count && queue.delivered==1 && engine_i32(regs[0]+116)==2503);
    begin(); target(2500); now+=10; target(2501); poll_at(40);
    assert(queue.skipped==1 && queue.delivered==1 && engine_i32(regs[0]+116)==2501);
    begin(); target(2500); poll_at(50);
    assert(queue.skipped==1 && !queue.delivered && regs[0][64]);
    begin(); for(unsigned i=0;i<40;++i) target(2500+i);
    assert(queue.count==PLAYOUT_SLOTS); poll_at(25);
    assert(queue.skipped==39 && queue.delivered==1 && engine_i32(regs[0]+116)==2539);

    begin(); target(2500); now+=25;
    assert(!engine_poll(&e,true,true) && !queue.count && !queue.delivered && e.off_verified);
    begin(); target(2500); now+=25;
    assert(!engine_poll(&e,false,false) && !queue.count && !queue.delivered && e.fault_latched && !e.off_verified && regs[0][64]);
    begin(); target(2500);
    assert(torque(false)==0 && !queue.count && e.off_verified);
    begin(); target(2500); now+=25; e.bus=fail_position;
    assert(!engine_poll(&e,false,true) && !queue.count && e.fault_latched && !e.off_verified && regs[0][64]);
    begin(); target(2500); put(goal+13,4096,4);
    assert(submit(goal,sizeof(goal))<0 && !queue.count && e.fault_latched && !e.off_verified && regs[0][64]);
    begin(); target(2500); now+=25;
    put(regs[4]+64,0,1);
    assert(!engine_poll(&e,false,true) && !queue.delivered && !queue.count);
    begin(); now=start=UINT32_MAX-10; e.monitored_ms=e.policy.since=now;
    for(unsigned g=0;g<3;++g) e.policy.refreshed[g]=now;
    target(2500); poll_at(25); assert(queue.delivered==1);
    return 0;
}

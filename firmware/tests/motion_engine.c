/* Host-only exact motion engine callback failure regressions. */
#include <assert.h>
#include "../main/motion_engine.h"
typedef struct { uint32_t now; int writes, off_writes; bool fail_off, bad_off, tripped; uint16_t pwm; uint8_t watchdog; } fake_t;
static uint32_t fake_clock(void *ctx) { return ((fake_t*)ctx)->now; }
static int bus(void *ctx,const uint8_t *p,size_t n,uint8_t *out,size_t cap)
{
    fake_t *f=ctx; (void)n;
    if (p[7]==0x83) {
        ++f->writes;
        if (p[8]==64) { ++f->off_writes; if (f->fail_off) return -1; }
        if (p[8]==98) f->watchdog=p[13];
        if (p[8]==100) f->pwm=(uint16_t)p[13] | ((uint16_t)p[14]<<8);
        return 0;
    }
    if (p[7]!=0x82 || !out) return -1;
    unsigned width=p[10], addr=p[8]; size_t at=0;
    for (unsigned i=0;i<9;++i) {
        int32_t value=0;
        if (addr==64 && f->bad_off && i==8) value=1;
        if (addr==10) value=0x0300;
        if (addr==144) value=(27<<16)|75;
        if (addr==98) value=f->tripped?255:f->watchdog;
        if (addr==100) value=f->pwm;
        size_t len=11+width; assert(at+len<=cap);
        uint8_t *r=out+at; uint8_t header[]={255,255,253,0,10+i,4+width,0,0x55,0};
        memcpy(r,header,sizeof(header));
        for(unsigned j=0;j<width;++j) r[9+j]=(uint32_t)value>>(8*j);
        uint16_t crc=dxl_crc(r,len-2); r[len-2]=crc; r[len-1]=crc>>8; at+=len;
    }
    return (int)at;
}
static motion_engine_t active(fake_t *f)
{
    f->pwm=698; f->watchdog=15; motion_engine_t e={0}; e.bus=bus;e.clock=fake_clock;e.ctx=f;e.online=true;
    e.policy.phase=MOTION_ACTIVE;e.policy.session=11;
    e.enabled_attempted=true;e.pwm_changed=true;e.watchdog_changed=true;
    for(unsigned i=0;i<9;++i) {e.policy.refreshed[i%3]=f->now; e.cap[i]=698;e.saved_pwm[i]=885;}
    return e;
}
int main(void)
{
    fake_t f={.now=100,.fail_off=true}; motion_engine_t e=active(&f);
    assert(!engine_poll(&e,false,false)); assert(e.policy.phase==MOTION_STOPPING);
    assert(!e.off_verified && f.off_writes==1);
    assert(!engine_open(&e,12,bus,fake_clock,&f));
    int writes=f.writes; assert(!engine_poll(&e,false,true) && f.writes==writes);

    f=(fake_t){.now=100,.bad_off=true};e=active(&f);
    assert(!engine_poll(&e,false,false));assert(!e.off_verified);
    assert(e.policy.phase==MOTION_STOPPING && !engine_open(&e,12,bus,fake_clock,&f));

    f=(fake_t){.now=100,.tripped=true};e=active(&f);
    assert(!engine_poll(&e,false,false));assert(e.off_verified);
    assert(e.policy.phase==MOTION_STOPPING && !engine_open(&e,12,bus,fake_clock,&f));
    assert(f.writes==1); /* never clear a tripped watchdog */

    f=(fake_t){.now=100};e=active(&f); f.now+=MOTION_LEASE_MS;
    assert(!engine_poll(&e,false,true)); /* silent expiration triggers cleanup */
    assert(e.off_verified && e.policy.phase==MOTION_IDLE);
    assert(!engine_open(&e,11,bus,fake_clock,&f));
    assert(engine_open(&e,12,bus,fake_clock,&f));
    assert(e.policy.phase==MOTION_WAIT_RELEASE); /* requires new physical arm */
    f.now += 2000; assert(engine_poll(&e,true,true));
    assert(e.policy.phase==MOTION_WAIT_RELEASE); /* held-through-connect cannot arm */
    f.now += 200; assert(engine_poll(&e,false,true));
    assert(e.policy.phase==MOTION_WAIT_PRESS);
    f.now += 20; assert(engine_poll(&e,true,true));
    f.now += 999; assert(engine_poll(&e,false,true));
    assert(e.policy.phase != MOTION_ARMED); /* too-short press */
    // A running body goal takes the single-parse path. A bad CRC must
    // still stop the session before forwarding a second goal.
    f=(fake_t){.now=100}; e=active(&f);
    uint8_t goal[19]={255,255,253,0,254,0,0,131,116,0,4,0,10,0,8};
    engine_crc(goal,sizeof(goal));
    motion_stamp_t stamp={.session=11,.sequence=1,.issued_ms=f.now};
    assert(engine_process(&e,stamp,goal,sizeof(goal),NULL,0)==0 && f.writes==1);
    ++stamp.sequence;
    goal[13]^=1;
    assert(engine_process(&e,stamp,goal,sizeof(goal),NULL,0)==-1);
    assert(e.off_verified && f.off_writes==1 && f.writes==4);
    return 0;
}

// Exercise the actual engine over a register-level, in-memory nine-servo bus.
#include <assert.h>
#include "../main/motion_engine.h"

static const uint16_t pose[9] = {2498,1778,2738,1893,2161,1284,2439,3898,415};
static uint8_t regs[9][147];
static uint32_t now;
static unsigned reads, writes, enabled, enabled_at_read, delay_ms;
static motion_engine_t e;
enum corruption { NONE, CRC, MISSING, EXTRA, ORDER, INSTRUCTION, BAD_WIDTH, STUFFING };
static enum corruption corrupt;
static int fault_addr;
static bool lose_watchdog_write, fail_enable;
static int slip_after_enable, goal_after_enable;
static unsigned missed_torque;

static uint32_t tick(void *ctx) { (void)ctx; return now; }

static void put(uint8_t *p, uint32_t v, unsigned width)
{
    for (unsigned j = 0; j < width; ++j) p[j] = (uint8_t)(v >> (8*j));
}

static int transact(void *ctx, const uint8_t *p, size_t n, uint8_t *out, size_t cap)
{
    (void)ctx;
    assert(relay_frame(p,n));
    unsigned addr=p[8], width=p[10];
    if (p[7] == 0x83) {
        ++writes;
        if (addr == 64 && p[13]) {
            ++enabled;
            enabled_at_read = reads;
            if (fail_enable) return -1;
            if (slip_after_enable) put(regs[8]+132,engine_i32(regs[8]+132)+slip_after_enable,4);
            if (goal_after_enable) put(regs[8]+116,engine_i32(regs[8]+116)+goal_after_enable,4);
        }
        for (unsigned i = 12; i < n-2; i += width+1) {
            unsigned id=p[i];
            assert(id >= 10 && id <= 18);
            if (addr==116) assert(motion_in_range(id-10,engine_i32(p+i+1)));
            if (addr==64 && id==missed_torque && p[i+1]) continue;
            if (!(addr == 98 && lose_watchdog_write))
                memcpy(regs[id-10]+addr,p+i+1,width);
        }
        return 0;
    }
    ++reads;
    now += delay_ms;
    relay_read_t req;
    assert(relay_read_request(p,n,&req) && req.count==9 && p[7]==0x82);
    enum corruption err = fault_addr == (int)addr ? corrupt : NONE;
    size_t used = 0;
    for (unsigned i=0; i<9; ++i) {
        if (i==8 && err==MISSING) return (int)used;
        uint8_t frame[RELAY_STATUS_MAX] = {255,255,253,0,10+i,0,0,85,128};
        unsigned bytes = width;
        if (i==8 && err==ORDER) frame[4]=17;
        if (i==8 && err==INSTRUCTION) { frame[8]=0x82; bytes=0; }
        if (i==8 && err==BAD_WIDTH) --bytes;
        unsigned k=9;
        for (unsigned j=0; j<bytes; ++j) {
            frame[k++]=regs[i][addr+j];
            if (k>=12 && frame[k-3]==255 && frame[k-2]==255 && frame[k-1]==253 &&
                !(i==8 && err==STUFFING)) frame[k++]=253;
        }
        engine_crc(frame,k+2);
        if (i==8 && err==CRC) frame[k]^=1;
        assert(used+k+2<=cap);
        memcpy(out+used,frame,k+2);
        used+=k+2;
    }
    if (err==EXTRA) { assert(used<cap); out[used++]=0; }
    return (int)used;
}

static void init(void)
{
    memset(regs,0,sizeof(regs));
    for (unsigned i=0; i<9; i++) {
        uint8_t *r=regs[i];
        put(r,i<7 ? 1200 : 1190,2);
        r[6]=53; r[7]=10+i; r[11]=3;
        put(r+20,i==0 || i>6 ? 0 : (i&1) ? 1024 : -1024,4);
        put(r+48,motion_limits[i][1],4);
        put(r+52,motion_limits[i][0],4);
        r[63]=52; r[68]=2; r[70]=1;
        r[99]=255; // reserved gap, ignored
        put(r+100,885,2);
        put(r+116,pose[i],4);
        put(r+132,pose[i],4);
        // Two stuffed sequences inside trajectory data before voltage.
        r[136]=r[137]=r[139]=r[140]=255;
        r[138]=r[141]=253;
        r[144]=75; r[146]=27;
    }
    now=100; reads=writes=enabled=enabled_at_read=delay_ms=0;
    corrupt=NONE; fault_addr=-1; lose_watchdog_write=fail_enable=false;
    slip_after_enable=goal_after_enable=missed_torque=0;
    e=(motion_engine_t){0};
    assert(engine_open(&e, 1, transact, tick, NULL));
}

static int submit(uint8_t *frame,size_t n)
{
    engine_crc(frame,n);
    motion_stamp_t stamp={1,e.policy.sequence+1,now};
    return engine_process(&e,stamp,frame,n,NULL,0);
}

static int preload(unsigned first,unsigned count)
{
    uint8_t p[44]={255,255,253,0,254,0,0,131,116,0,4,0};
    unsigned k=12;
    for (unsigned i=first; i<first+count; ++i) {
        p[k++]=10+i;
        put(p+k,pose[i],4);
        k+=4;
    }
    return submit(p,k+2);
}

static int torque(bool on)
{
    uint8_t p[32]={255,255,253,0,254,0,0,131,64,0,1,0};
    for (unsigned i=0; i<9; ++i) { p[12+2*i]=10+i; p[13+2*i]=on; }
    return submit(p,sizeof(p));
}

#if STICK_PAIRED
static int app_enable(unsigned seq, uint32_t issued)
{
    return engine_process(&e,(motion_stamp_t){1,seq,issued},
                          (const uint8_t *)"STICKY-ARM",10,NULL,0);
}
#endif

static void armed(void)
{
    init();
    now+=200; assert(engine_poll(&e,false,true));
#if STICK_PAIRED
    assert(app_enable(1, now)==0);
#else
    now+=10; assert(engine_poll(&e,true,true));
    now+=1200; assert(engine_poll(&e,false,true));
#endif
    assert(e.policy.phase==MOTION_ARMED && reads==6 && !writes);
}

static void before_last(void)
{
    armed();
    assert(preload(1,6)==0 && preload(0,1)==0);
    reads=0;
}

static void prepared(void)
{
    before_last();
    assert(preload(7,2)==0 && reads==8 && !enabled);
    for (unsigned i=0;i<9;++i)
        assert(!regs[i][64] && regs[i][98]==15 && engine_u16(regs[i]+100)==698);
    reads=0;
}

int main(void)
{
#if STICK_PAIRED
    init();
    now+=200; assert(engine_poll(&e,false,true));
    now+=10; assert(engine_poll(&e,true,true));
    now+=1200; assert(engine_poll(&e,false,true));
    assert(e.policy.phase!=MOTION_ARMED && !writes);
    now+=10; assert(engine_poll(&e,true,true));
    assert(app_enable(1, now)<0 && !enabled);
    init(); now+=200; assert(engine_poll(&e,false,true));
    assert(app_enable(1, now-MOTION_FRAME_MS)<0 && !enabled);
    init(); now+=200; assert(engine_poll(&e,false,true));
    assert(app_enable(2, now)<0 && !enabled);
    armed(); assert(app_enable(1, now)<0 && !enabled);
    prepared(); assert(torque(true)==0);
    assert(!engine_poll(&e,true,true) && e.off_verified && !e.online);
    for(unsigned i=0;i<9;++i) assert(!regs[i][64]);
#endif
    prepared();
    assert(torque(true)==0 && enabled==1 && enabled_at_read==5 && reads==8);
    assert(e.policy.phase==MOTION_ACTIVE && torque(false)==0 && e.off_verified);
    for(unsigned i=0;i<9;++i)
        assert(!regs[i][64] && !regs[i][98] && engine_u16(regs[i]+100)==885);

    // An independent change since the last disable invalidates that receipt.
    unsigned prior_writes = writes;
    regs[8][64]=1;
    now+=200; assert(engine_poll(&e,false,true));
#if STICK_PAIRED
    assert(app_enable(e.policy.sequence+1,now)<0);
#else
    now+=10; assert(engine_poll(&e,true,true));
    now+=1200; assert(!engine_poll(&e,false,true));
#endif
    assert(!e.off_verified && !e.online && writes==prior_writes);

    const unsigned config_fields[]={0,1,6,10,11,20,23,48,51,52,55,60,63,64,68,69,70,98,144,145,146};
    for(unsigned j=0;j<sizeof(config_fields)/sizeof(*config_fields);++j) {
        init();
        regs[8][config_fields[j]]^=128;
        assert(!engine_config(&e) && !writes);
    }
    const unsigned fields[]={10,11,64,70,98,100,101,116,119,132,135,144,145,146};
    for(unsigned j=0;j<sizeof(fields)/sizeof(*fields);++j) {
        before_last();
        unsigned a=fields[j];
        // A last group goal is overwritten during preload; perturb ID 11 instead.
        regs[1][a]^=(a==100 || a==101) ? 255 : 128;
        if (a==100 || a==101) put(regs[1]+100,886,2);
        assert(preload(7,2)<0 && !enabled && writes==3);
        prepared();
        regs[8][a]^=128;
        assert(torque(true)<0 && !enabled);
    }

    for(int error=CRC;error<=STUFFING;error++) {
        prepared();
        fault_addr=132; corrupt=(enum corruption)error;
        assert(torque(true)<0 && !enabled);
    }
    before_last(); lose_watchdog_write=true;
    assert(preload(7,2)<0 && !enabled && e.policy.phase==MOTION_STOPPING);
    prepared(); delay_ms=10; // exactly 50 ms for five preflight reads
    assert(torque(true)<0 && !enabled);
    assert(!strcmp(e.enable.check,"enable_age") && e.enable.failed && e.enable.age_ms==50);
    assert(now-e.enable.issued_ms>e.enable.age_ms); // cleanup cost excluded
    prepared(); now=e.policy.since+145; delay_ms=1;
    assert(torque(true)<0 && !enabled); // original preload lease, even with fresh frame
    assert(!strcmp(e.enable.check,"preload_lease") && e.enable.age_ms==5);
    for (int sign=-1;sign<=1;sign+=2) {
        for (unsigned i=0;i<9;++i) {
            armed();
            put(regs[i]+132,pose[i]+sign,4);
            assert(preload(1,6)==0 && preload(0,1)==0 && preload(7,2)==0);
            assert(e.policy.initial[i]==pose[i] && engine_i32(regs[i]+116)==pose[i]);
            assert(!enabled && !e.enable.check);
            // A second tick in the same direction must fail against the
            // original request even if the last measurement is one tick away.
            put(regs[i]+132,pose[i]+2*sign,4);
            assert(torque(true)<0 && !enabled && !strcmp(e.enable.check,"pre_present"));

            armed();
            put(regs[i]+132,pose[i]+2*sign,4);
            assert((preload(1,6)<0 || preload(0,1)<0 || preload(7,2)<0) && !enabled);
            assert(!strcmp(e.enable.check,"preload_request") && e.enable.mismatch_id==i+10 &&
                   e.enable.have_delta && e.enable.delta_ticks==2*sign);

            before_last();
            put(regs[i]+132,pose[i]+2*sign,4);
            delay_ms=3;
            assert(preload(7,2)<0 && !enabled && writes==3 && !e.pwm_changed);
            assert(!strcmp(e.enable.check,"preload_present") && e.enable.mismatch_id==i+10 &&
                   e.enable.delta_ticks==2*sign && e.enable.age_ms==15);

            before_last();
            int edge=motion_limits[i][sign>0];
            assert(!motion_at_goal(i,edge+sign,edge) && !motion_at_goal(i,edge,edge+sign));

            prepared();
            put(regs[i]+132,pose[i]+sign,4);
            assert(torque(true)==0 && enabled==1 && !e.enable.check);
            assert(torque(false)==0 && e.off_verified);
            prepared();
            put(regs[i]+132,pose[i]+2*sign,4);
            assert(torque(true)<0 && !enabled && e.off_verified);
            assert(!strcmp(e.enable.check,"pre_present") && e.enable.mismatch_id==i+10 &&
                   e.enable.have_delta && e.enable.delta_ticks==2*sign);
            prepared();
            put(regs[i]+116,pose[i]+sign,4);
            assert(torque(true)==0 && enabled==1 && e.policy.initial[i]==pose[i]);
            assert(torque(false)==0 && e.off_verified);

            prepared();
            put(regs[i]+116,pose[i]+2*sign,4);
            assert(torque(true)<0 && !enabled && !strcmp(e.enable.check,"pre_goal"));
            assert(e.enable.mismatch_id==i+10 && e.enable.delta_ticks==2*sign);

            prepared();
            put(regs[i]+116,pose[i]+sign,4);
            put(regs[i]+132,pose[i]-sign,4);
            assert(torque(true)<0 && !enabled && !strcmp(e.enable.check,"pre_goal"));

            // A one-tick difference must never permit crossing a calibration limit.
            prepared();
            int bound=motion_limits[i][sign>0];
            e.policy.initial[i]=bound;
            put(regs[i]+116,bound,4);
            put(regs[i]+132,bound+sign,4);
            assert(torque(true)<0 && !enabled && !strcmp(e.enable.check,"pre_present"));
            prepared();
            e.policy.initial[i]=bound;
            put(regs[i]+132,bound,4);
            put(regs[i]+116,bound+sign,4);
            assert(torque(true)<0 && !enabled && !strcmp(e.enable.check,"pre_goal"));
        }
        before_last();
        put(regs[3]+116,pose[3]+sign,4);
        assert(preload(7,2)==0 && !enabled && e.policy.initial[3]==pose[3]);
        assert(torque(true)==0 && enabled==1);
        assert(torque(false)==0 && e.off_verified);

        before_last();
        put(regs[3]+116,pose[3]+2*sign,4);
        assert(preload(7,2)<0 && !enabled && !strcmp(e.enable.check,"preload_goal"));
        assert(e.enable.mismatch_id==13 && e.enable.delta_ticks==2*sign);
        prepared(); slip_after_enable=sign;
        assert(torque(true)==0 && enabled==1);
        assert(torque(false)==0 && e.off_verified);
        prepared(); slip_after_enable=2*sign; delay_ms=2;
        assert(torque(true)<0 && enabled==1 && e.off_verified && !regs[8][64]);
        assert(!strcmp(e.enable.check,"post_present") && e.enable.age_ms==16);
        assert(e.enable.mismatch_id==18 && e.enable.delta_ticks==2*sign);
        prepared(); goal_after_enable=sign;
        assert(torque(true)==0 && enabled==1);
        assert(torque(false)==0 && e.off_verified);
        prepared(); goal_after_enable=2*sign;
        assert(torque(true)<0 && enabled==1 && e.off_verified && !regs[8][64]);
        assert(!strcmp(e.enable.check,"post_goal") && e.enable.delta_ticks==2*sign);
        prepared(); slip_after_enable=sign;
        int edge=motion_limits[8][sign>0];
        e.policy.initial[8]=edge;
        put(regs[8]+116,edge,4);
        put(regs[8]+132,edge,4);
        assert(torque(true)<0 && enabled==1 && e.off_verified);
        assert(!strcmp(e.enable.check,"post_present") && e.enable.delta_ticks==sign);
    }
    prepared(); missed_torque=11;
    assert(torque(true)<0 && enabled==1 && e.off_verified && !strcmp(e.enable.check,"post_torque"));
    assert(e.enable.mismatch_id==11 && !e.enable.have_delta);
    prepared(); fail_enable=true;
    assert(torque(true)<0 && e.off_verified && !strcmp(e.enable.check,"enable_usb"));
    prepared(); regs[0][10]=8;
    assert(torque(true)<0 && !enabled && !strcmp(e.enable.check,"pre_config"));
    prepared(); regs[3][70]=4;
    assert(torque(true)<0 && !enabled && !strcmp(e.enable.check,"pre_health"));
    assert(e.enable.mismatch_id==13 && !e.enable.have_delta);
    prepared(); regs[8][64]=1;
    assert(torque(true)<0 && !enabled && !strcmp(e.enable.check,"pre_torque"));
    prepared(); put(regs[3]+132,INT32_MIN,4);
    assert(torque(true)<0 && !enabled && !e.enable.have_delta);
    return 0;
}

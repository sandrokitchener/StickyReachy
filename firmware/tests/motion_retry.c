// Eero motion only. Test the HMAC callback, sequence consumption, dispatch,
// one-shot retry and independent safety stop against the same fake servos.
#define STICK_LAN_MOTION 1
#define main baseline_wire
#include "motion_wire.c"
#undef main
#define main baseline_blocks
#include "motion_blocks.c"
#undef main
#include "../main/motion_supervision.h"

static motion_wire_t wire;
static const uint8_t nonce[16]={7};
static unsigned forwarded, cross_at_tx, wait_at_tx;
static uint8_t sync_read[]={255,255,253,0,254,9,0,130,132,0,4,0,10,11,0,0};
static uint8_t single[16], envelope[WIRE_MAX], train[RELAY_TRAIN_MAX];

static int client_bus(void *ctx,const uint8_t *p,size_t n,uint8_t *out,size_t capacity)
{
    if (!e.forwarding) return transact(ctx,p,n,out,capacity);
    if (wait_at_tx) {
        now+=wait_at_tx;
        wait_at_tx=0;
        const motion_link_t link={7,5,true};
        if (!motion_usb_allowed(&e,link,link,false)) return -1;
    }
    if (cross_at_tx) {
        now+=cross_at_tx;
        cross_at_tx=0;
        return MOTION_USB_LATE;
    }
    assert(now-e.forward_issued < MOTION_FRAME_MS);
    if (p[7]==0x83) {
        ++forwarded;
        return transact(ctx,p,n,out,capacity);
    }
    assert(p[7]==2 || p[7]==0x82);
    ++forwarded;
    // Stand-in validated bus response, not sent on a skip.
    out[0]=0xff;
    return 1;
}

static void setup(bool active)
{
    if (active) {
        prepared();
        assert(torque(true)==0 && e.policy.phase==MOTION_ACTIVE);
    } else init();
    e.bus=client_bus;
    forwarded=cross_at_tx=wait_at_tx=0;
    wire_begin(&wire,e.policy.session,nonce,now,fake_mac,NULL);
    auth(&wire,nonce,now);
    wire.sequence=e.policy.sequence;
}

static size_t sign_packet(const uint8_t *p,size_t n,uint32_t age,uint32_t sequence)
{
    envelope[0]=n; envelope[1]=0;
    u32le(envelope+2,sequence);
    u32le(envelope+6,now-age);
    memcpy(envelope+WIRE_HEADER,p,n);
    uint8_t signing[16+WIRE_HEADER+WIRE_PACKET];
    memcpy(signing,nonce,16);
    memcpy(signing+16,envelope,WIRE_HEADER+n);
    assert(fake_mac(NULL,signing,16+WIRE_HEADER+n,envelope+WIRE_HEADER+n));
    return WIRE_HEADER+n+WIRE_TAG;
}

static int send_packet(const uint8_t *p,size_t n,uint32_t age,unsigned queue_delay)
{
    size_t size=sign_packet(p,n,age,wire.sequence+1);
    motion_stamp_t stamp;
    assert(wire_verify(&wire,now,envelope,size,&stamp));
    now+=queue_delay;
    return engine_process(&e,stamp,p,n,train,sizeof(train));
}

static void reject_wire(const uint8_t *p,size_t n,uint32_t age,unsigned sequence,bool bad_tag)
{
    setup(false);
    motion_stamp_t stamp;
    size_t size=sign_packet(p,n,age,sequence);
    if (bad_tag) envelope[size-1]^=1;
    assert(!wire_verify(&wire,now,envelope,size,&stamp));
    assert(!wire.authenticated && !forwarded && !e.retry_size);
}

int main(void)
{
    assert(MOTION_NAK==0x15 && MOTION_READ_DROPPED==289);
    assert(MOTION_SKIP==0x16 && MOTION_GOAL_DROPPED==290);
    armed();
    now+=MOTION_ARM_MS;
    assert(engine_poll(&e,false,true) && e.policy.phase==MOTION_WAIT_RELEASE && !writes);
    now+=200; assert(engine_poll(&e,false,true));
    now+=10; assert(engine_poll(&e,true,true));
    now+=1200; assert(engine_poll(&e,false,true) && e.policy.phase==MOTION_ARMED && !writes);
    engine_crc(sync_read,sizeof(sync_read));
    size_t n=dxl_request(single,17,DXL_POSITION);
    setup(false);
    assert(send_packet(single,n,49,0)==1 && forwarded==1);
    for (unsigned age=50;age<=74;age++) {
        setup(false);
        unsigned initial=e.policy.since;
        assert(send_packet(single,n,age,0)==MOTION_READ_DROPPED);
        assert(!forwarded && !reads && !writes && e.retry_size==n);
        assert(e.policy.sequence==1 && wire.sequence==1 && e.policy.since==initial);
        assert(send_packet(single,n,0,0)==1 && forwarded==1 && !e.retry_size);
        assert(e.policy.sequence==2 && wire.sequence==2);
    }
    setup(false);
    uint32_t since = e.policy.since;
    assert(send_packet(sync_read,sizeof(sync_read),110,0)==MOTION_READ_DROPPED);
    assert(!forwarded && !reads && !writes && e.policy.since==since);
    assert(e.policy.phase==MOTION_WAIT_RELEASE && e.policy.sequence==1);
    assert(send_packet(sync_read,sizeof(sync_read),0,0)==1 && forwarded==1 && !e.retry_size);

    reject_wire(single,n,200,1,false);
    reject_wire(single,n,UINT32_MAX,1,false); // future
    reject_wire(single,n,110,1,true); // bad MAC in the disarmed retry window
    reject_wire(single,n,110,2,false); // gap
    single[n-1]^=1;
    reject_wire(single,n,110,1,false); // valid MAC over bad CRC
    single[n-1]^=1;
    uint8_t ping[16];
    reject_wire(ping,dxl_request(ping,11,DXL_PING),50,1,false);
    uint8_t goal[19]={255,255,253,0,254,12,0,131,116,0,4,0,10,194,9,0,0};
    engine_crc(goal,sizeof(goal));
    reject_wire(goal,sizeof(goal),150,1,false);
    reject_wire(goal,sizeof(goal),78,1,true);
    reject_wire(goal,sizeof(goal),78,2,false);
    setup(false);
    assert(send_packet(goal,sizeof(goal),78,0)<0 && !e.online && !forwarded);
    uint8_t enable[32]={255,255,253,0,254,25,0,131,64,0,1,0};
    for(int i=0;i<9;i++) {enable[12+2*i]=10+i; enable[13+2*i]=1;}
    engine_crc(enable,sizeof(enable));
    reject_wire(enable,sizeof(enable),50,1,false);
    setup(false);
    assert(send_packet(goal,sizeof(goal),48,2)<0 && !writes && !forwarded);

    setup(false);
    assert(send_packet(sync_read,sizeof(sync_read),49,1)==MOTION_READ_DROPPED);
    motion_stamp_t stamp;
    assert(!wire_verify(&wire,now,envelope,WIRE_HEADER+sizeof(sync_read)+WIRE_TAG,&stamp));
    assert(!forwarded); // replay of dropped request
    setup(false);
    assert(send_packet(single,n,49,151)<0 && !forwarded);
    setup(false);
    assert(send_packet(single,n,53,0)==MOTION_READ_DROPPED);
    assert(send_packet(single,n,50,0)<0 && !forwarded && !e.online);
    setup(false);
    assert(send_packet(single,n,53,0)==MOTION_READ_DROPPED);
    assert(send_packet(sync_read,sizeof(sync_read),0,0)<0 && !forwarded && !e.online);
    setup(false);
    assert(send_packet(single,n,53,0)==MOTION_READ_DROPPED);
    assert(send_packet(enable,sizeof(enable),0,0)<0 && !forwarded && !writes);
    setup(false);
    cross_at_tx=61; // The request crossed 75 ms while still disarmed.
    assert(send_packet(single,n,49,0)==MOTION_READ_DROPPED && !forwarded);
    cross_at_tx=1;
    assert(send_packet(single,n,49,0)<0 && !forwarded);
    setup(false); now=4; // 32-bit clock wrap
    assert(send_packet(single,n,53,0)==MOTION_READ_DROPPED);
    assert(send_packet(single,n,1,0)==1 && forwarded==1);

    setup(true);
    uint32_t refresh[3];
    memcpy(refresh,e.policy.refreshed,sizeof(refresh));
    unsigned old_reads=reads,old_writes=writes;
    now+=80;
    assert(send_packet(sync_read,sizeof(sync_read),53,0)==MOTION_READ_DROPPED);
    assert(!forwarded && reads==old_reads && writes==old_writes);
    assert(!memcmp(refresh,e.policy.refreshed,sizeof(refresh)) && e.policy.phase==MOTION_ACTIVE);
    assert(send_packet(sync_read,sizeof(sync_read),1,0)==1 && forwarded==1);
    assert(!memcmp(refresh,e.policy.refreshed,sizeof(refresh)));

    setup(true);
    assert(send_packet(single,n,75,0)==MOTION_READ_DROPPED && !forwarded);
    assert(send_packet(single,n,0,0)==1 && forwarded==1);
    setup(true);
    assert(send_packet(sync_read,sizeof(sync_read),110,0)==MOTION_READ_DROPPED && !forwarded);
    assert(send_packet(sync_read,sizeof(sync_read),0,0)==1 && forwarded==1);
    setup(true);
    assert(send_packet(single,n,150,0)<0 && !e.online && !forwarded && e.off_verified);

    uint8_t full[MOTION_POSE_BYTES]={255,255,253,0,254,0,0,131,116,0,4,0};
    for (unsigned i=0;i<9;i++) {
        full[12+5*i]=10+i;
        put(full+13+5*i,pose[i],4);
    }
    engine_crc(full,sizeof(full));
    setup(false);
    now+=200; assert(engine_poll(&e,false,true));
    now+=10; assert(engine_poll(&e,true,true));
    now+=1000; assert(engine_poll(&e,false,true));
    assert(send_packet(full,sizeof(full),0,0)==0 && forwarded==1);
    assert(e.policy.phase==MOTION_PRELOADING && e.policy.preloaded==MOTION_ALL);
    assert(send_packet(enable,sizeof(enable),0,0)==0 && e.policy.phase==MOTION_ACTIVE);
    memcpy(refresh,e.policy.refreshed,sizeof(refresh));
    old_writes=writes;
    now+=90;
    assert(send_packet(full,sizeof(full),78,0)==MOTION_GOAL_DROPPED);
    assert(!memcmp(refresh,e.policy.refreshed,sizeof(refresh)) && writes==old_writes && !e.retry_size);
    assert(!wire_verify(&wire,now,envelope,WIRE_MAX,&stamp)); // dropped frame cannot replay
    setup(true); now+=90;
    assert(send_packet(full,sizeof(full),49,1)==MOTION_GOAL_DROPPED && !forwarded);
    assert(send_packet(full,sizeof(full),1,0)==0 && forwarded==1);
    for (unsigned i=0;i<3;i++) assert(e.policy.refreshed[i]==now-1);
    setup(true); now+=80;
    memcpy(refresh,e.policy.refreshed,sizeof(refresh));
    cross_at_tx=29;
    assert(send_packet(full,sizeof(full),49,0)==MOTION_GOAL_DROPPED && !forwarded);
    assert(!memcmp(refresh,e.policy.refreshed,sizeof(refresh)));
    now+=41;
    assert(!engine_poll(&e,false,true) && e.off_verified);
    setup(true); now+=149; cross_at_tx=1;
    assert(send_packet(full,sizeof(full),49,0)<0 && !e.online && !forwarded && e.off_verified);
    // Even a fresh pose cannot retroactively renew an expired lease.
    setup(true); now+=149; wait_at_tx=1;
    assert(send_packet(full,sizeof(full),1,0)<0 && !e.online && !forwarded && e.off_verified);
    setup(true); now+=148; wait_at_tx=1;
    assert(send_packet(full,sizeof(full),1,0)==0 && forwarded==1);
    for (unsigned i=0;i<3;i++) assert(e.policy.refreshed[i]==now-2);
    // The fresh enable cannot replace its preload lease until dispatch.
    prepared(); e.bus=client_bus; now+=149; wait_at_tx=1;
    assert(torque(true)<0 && !enabled && !e.online && e.off_verified);
    prepared(); e.bus=client_bus; now+=148; wait_at_tx=1;
    assert(torque(true)==0 && enabled==1 && e.policy.phase==MOTION_ACTIVE);
    for (unsigned i=0;i<3;i++) assert(e.policy.refreshed[i]==now-1);
    setup(true); now+=90;
    assert(send_packet(goal,sizeof(goal),78,0)==MOTION_GOAL_DROPPED && !forwarded);
    now+=60;
    assert(send_packet(full,sizeof(full),0,0)<0 && e.off_verified && !forwarded);
    setup(false);
    now+=200; assert(engine_poll(&e,false,true));
    now+=10; assert(engine_poll(&e,true,true));
    now+=1000; assert(engine_poll(&e,false,true) && e.policy.phase==MOTION_ARMED);
    assert(send_packet(single,n,110,0)<0 && !e.online && !forwarded && !writes);

    setup(true); now+=MOTION_LEASE_MS;
    assert(send_packet(single,n,53,0)<0 && !e.online && !forwarded && e.off_verified);
    setup(true); now+=MOTION_LEASE_MS-1;
    assert(send_packet(single,n,53,0)==MOTION_READ_DROPPED);
    now++;
    assert(send_packet(single,n,0,0)<0 && !forwarded && !e.online && e.off_verified);
    setup(true);
    assert(send_packet(single,n,53,0)==MOTION_READ_DROPPED);
    const motion_link_t bound={7,5,true}, lost={7,6,true};
    assert(!motion_tick(&e,bound,lost,false) && !e.online && e.off_verified);
    assert(engine_open(&e,2,client_bus,tick,NULL) && !e.retry_size);
    return 0;
}

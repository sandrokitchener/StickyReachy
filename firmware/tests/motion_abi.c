// In-memory emulator ABI. No device handles, sockets or physical I/O.
#include <stdlib.h>
#include "../main/motion_engine.h"

#ifdef _WIN32
#define EXPORT __declspec(dllexport)
#else
#define EXPORT
#endif
#if STICK_LOCAL_LOOP
typedef struct { motion_engine_t engine; playout_t queue; } local_sim_t;
EXPORT void *relay_new(void) { return calloc(1,sizeof(local_sim_t)); }
EXPORT void relay_local(local_sim_t *sim)
{
    sim->queue=(playout_t){.local=true};
    sim->engine.playout=&sim->queue;
}
EXPORT int relay_sample(local_sim_t *sim, uint8_t *out)
{
    if (!sim->queue.sampled) return 0;
    memcpy(out,&sim->queue.sampled_ms,4);
    memcpy(out+4,sim->queue.feedback,sizeof sim->queue.feedback);
    return 4+sizeof sim->queue.feedback;
}
#else
EXPORT void *relay_new(void) { return calloc(1, sizeof(motion_engine_t)); }
#endif
EXPORT void relay_free(void *ctx) { free(ctx); }
EXPORT int relay_phase(motion_engine_t *e) { return e->policy.phase; }
EXPORT int relay_verified(motion_engine_t *e) { return e->off_verified; }
EXPORT int relay_open(motion_engine_t *e, uint64_t session, motion_bus_fn bus_fn,
                      motion_clock_fn clock_fn, void *ctx)
{
    return engine_open(e, session, bus_fn, clock_fn, ctx);
}
EXPORT int relay_poll(motion_engine_t *e, int key_down, int link_ok)
{
    return engine_poll(e, key_down != 0, link_ok != 0);
}
EXPORT int relay_process(motion_engine_t *e, uint64_t session, uint32_t sequence, uint32_t issued_ms,
                         const uint8_t *frame, size_t n, uint8_t *train, size_t capacity)
{
    return engine_process(e, (motion_stamp_t){session, sequence, issued_ms}, frame, n, train, capacity);
}
#include "../main/lan_state.h"
#include "../main/motion_supervision.h"
#if STICK_LOCAL_LOOP
// Mirrors the local hold negotiation on an already-open test engine.
// The paired STICKY-ARM frame still has to pass the production checks.
EXPORT void relay_hold(local_sim_t *sim)
{
    relay_local(sim);
    sim->engine.policy.hold_on_gap=true;
}
#endif
static lan_state_t sim_lan;
static motion_link_t sim_bound;
EXPORT void relay_lan_reset(void) { sim_lan=(lan_state_t){0}; sim_bound=(motion_link_t){0}; }
EXPORT unsigned relay_lan_event(int event, uint32_t ip) {
    sim_lan=lan_update(sim_lan,(enum lan_change)event,ip); return sim_lan.generation;
}
EXPORT void relay_lan_bind(unsigned usb) {
    sim_bound=(motion_link_t){.usb=usb,.ap=sim_lan.generation,.usb_ready=true};
}
EXPORT int relay_lan_tick(motion_engine_t *e,int key,unsigned usb,int usb_ready) {
    motion_link_t now={.usb=usb,.ap=sim_lan.generation,.usb_ready=usb_ready!=0};
    return motion_tick(e,sim_bound,now,key!=0);
}

#if STICK_LOCAL_LOOP && STICK_PAIRED
// Reuse the register-level bus for the paired controller loopback test.
#define main motion_blocks_suite
#include "motion_blocks.c"
#undef main

EXPORT int relay_memory_open(local_sim_t *sim, motion_clock_fn clock_fn)
{
    init();
    if (!relay_open(&sim->engine,1,transact,clock_fn,NULL)) return 0;
    relay_hold(sim);
    return 1;
}

EXPORT unsigned relay_torque_mask(void)
{
    unsigned mask=0;
    for (unsigned i=0;i<9;++i) mask |= (unsigned)regs[i][64]<<i;
    return mask;
}

EXPORT int relay_set_pose(const int32_t *ticks)
{
    if (relay_torque_mask()) return 0;
    for (unsigned i=0;i<9;++i) {
        put(regs[i]+116,ticks[i],4);
        put(regs[i]+132,ticks[i],4);
    }
    return 1;
}

EXPORT int relay_goal(unsigned i)
{
    assert(i<9);
    return engine_i32(regs[i]+116);
}
#endif

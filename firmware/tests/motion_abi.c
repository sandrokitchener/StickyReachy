// In-memory emulator ABI. No device handles, sockets or physical I/O.
#include <stdlib.h>
#include "../main/motion_engine.h"

#ifdef _WIN32
#define EXPORT __declspec(dllexport)
#else
#define EXPORT
#endif
EXPORT void *relay_new(void) { return calloc(1, sizeof(motion_engine_t)); }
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

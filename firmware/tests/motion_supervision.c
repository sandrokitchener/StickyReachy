/* Offline tests for the production link/epoch/supervisor helpers. */
#define main baseline_engine_main
#include "motion_engine.c"
#undef main
#include "../main/motion_supervision.h"

int main(void)
{
    baseline_engine_main();
    unsigned connected=motion_association(0,true);
    assert(connected & 1u);
    unsigned gone=motion_association(connected,false);
    unsigned rejoined=motion_association(gone,true);
    assert(!(gone & 1u) && (rejoined & 1u) && rejoined!=connected);
    motion_link_t bound={.usb=7,.ap=connected,.usb_ready=true};
    motion_link_t same=bound, wifi=bound, usb=bound, unplug=bound;
    wifi.ap=rejoined; usb.usb++; unplug.usb_ready=false;
    assert(motion_attached(bound,same));
    assert(!motion_attached(bound,wifi));
    assert(!motion_attached(bound,usb));
    assert(!motion_attached(bound,unplug));

    fake_t f={.now=100}; motion_engine_t e=active(&f);
    assert(motion_usb_allowed(&e,bound,same,false));
    assert(!motion_usb_allowed(&e,bound,wifi,false));
    assert(!motion_usb_allowed(&e,bound,usb,false));
    assert(!motion_usb_allowed(&e,bound,unplug,false));
    assert(!motion_tick(&e,bound,wifi,false));
    assert(!e.online && e.off_verified);

    f=(fake_t){.now=100,.fail_off=true}; e=active(&f);
    assert(!motion_tick(&e,bound,wifi,false));
    assert(e.policy.phase == MOTION_STOPPING && !e.online);
    assert(motion_usb_allowed(&e,bound,wifi,false)); /* off remains local */
    assert(!motion_usb_allowed(&e,bound,usb,false)); /* never new device */
    assert(!motion_usb_allowed(&e,bound,unplug,false));

    f=(fake_t){.now=100,.fail_off=true}; e=active(&f);
    assert(!motion_tick(&e,bound,unplug,false));
    assert(!e.online && !e.off_verified && e.policy.phase==MOTION_STOPPING);
    assert(!engine_open(&e,12,bus,fake_clock,&f));

    f=(fake_t){.now=100}; e=active(&f);
    f.now+=MOTION_LEASE_MS;
    assert(!motion_tick(&e,bound,same,false));
    assert(!e.online && e.off_verified);
    return 0;
}

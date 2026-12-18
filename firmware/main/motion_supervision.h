#pragma once
#include "motion_engine.h"

// Generation snapshots are taken under the motor-bus mutex. Only the Wi-Fi
// event loop modifies the AP or station generation and it never waits for that mutex.
typedef struct { unsigned usb, ap; bool usb_ready; } motion_link_t;

static unsigned motion_association(unsigned last, bool joined)
{
    return ((last + 2u) & ~1u) | (unsigned)joined;
}

static bool motion_attached(motion_link_t bound, motion_link_t current)
{
    return bound.usb_ready && current.usb_ready && bound.usb == current.usb &&
           (bound.ap & 1u) && bound.ap == current.ap;
}

// After network loss a verified local stop still counts, but never carry
// that result to another USB device or claim success during partial cleanup.
static bool motion_off_confirmed(const motion_engine_t *e, motion_link_t bound, motion_link_t current)
{
    return e->off_verified && bound.usb_ready && current.usb_ready && bound.usb == current.usb &&
           !e->enabled_attempted && !e->watchdog_changed && !e->pwm_changed &&
           e->policy.phase != MOTION_STOPPING;
}

static bool motion_usb_allowed(motion_engine_t *e, motion_link_t bound, motion_link_t current,
                               bool key_down)
{
    if (!bound.usb_ready || !current.usb_ready || bound.usb != current.usb) return false;
    // Only the local stop path remains available after loss of operator.
    if (!e->online) return e->policy.phase == MOTION_STOPPING;
    return motion_attached(bound, current) && !(e->policy.phase >= MOTION_ARMED && key_down) &&
           motion_poll(&e->policy, engine_now(e), true) != MOTION_REQUIRE_OFF;
}

static bool motion_tick(motion_engine_t *e, motion_link_t bound, motion_link_t current, bool key_down)
{
    return engine_poll(e, key_down, motion_attached(bound, current));
}

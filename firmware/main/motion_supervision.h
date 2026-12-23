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
    // Never issue a trajectory across a station change. Local feedback
    // reads stay available on the same USB generation during a Wi-Fi gap.
    bool holding=false;
#if STICK_LAN_MOTION
    holding=e->policy.hold_on_gap && e->policy.phase==MOTION_ACTIVE && !e->forwarding;
#endif
    return (holding || motion_attached(bound, current)) && !(e->policy.phase >= MOTION_ARMED && key_down) &&
           motion_poll(&e->policy, engine_now(e), true) != MOTION_REQUIRE_OFF;
}

#if STICK_LOCAL_LOOP
// Rebind an already active hold after a fresh authenticated challenge.
// No arm, torque write or USB change is permitted on this path.
static inline bool motion_resume(motion_engine_t *e, motion_link_t bound, motion_link_t current,
                          uint64_t session, bool key_down)
{
    if (!e->online || key_down || !e->policy.hold_on_gap || e->policy.phase!=MOTION_ACTIVE ||
        !e->playout || !e->playout->paused || !e->playout->sampled ||
        !current.usb_ready || !bound.usb_ready || current.usb!=bound.usb ||
        session<=e->policy.session) return false;
    e->policy.session=session;
    e->policy.sequence=0;
    e->policy.since=engine_now(e);
    e->retry_size=0;
    return true;
}

#endif

static bool motion_tick(motion_engine_t *e, motion_link_t bound, motion_link_t current, bool key_down)
{
#if STICK_LOCAL_LOOP
    if (e->policy.hold_on_gap && e->policy.phase==MOTION_ACTIVE &&
        bound.usb_ready && current.usb_ready && bound.usb==current.usb &&
        !motion_attached(bound,current)) {
        engine_pause(e);
        return engine_poll(e,key_down,true);
    }
#endif
    return engine_poll(e, key_down, motion_attached(bound, current));
}

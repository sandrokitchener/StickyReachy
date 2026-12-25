#pragma once
#include "relay_read.h"

// Offline policy only. No GPIO, sockets, USB, or packet transmission.
// Do not connect this to DXL/1: that stream has no authenticated sequence
// number or source timestamp. Decisions require trusted local inputs below.
enum {
    MOTION_TORQUE_BYTES = 32, MOTION_GROUPS = 3, MOTION_ALL = 7, MOTION_KEYS_UP_MS = 200,
    MOTION_ARM_MS = 15000, MOTION_LEASE_MS = 150, MOTION_FRAME_MS = 50,
    MOTION_POSE_BYTES = 14 + 5 * RELAY_IDS,
};
typedef enum { WRITE_INVALID, WRITE_GOAL, WRITE_ENABLE, WRITE_DISABLE } write_kind_t;
typedef struct {
    write_kind_t kind;
    uint8_t group, first, count;
    uint16_t ticks[RELAY_IDS];
} motion_write_t;

// Reachy Mini 1.9.0 assets/config/hardware_config.yaml, in ID order.
// Control-table limits alone cannot establish a mechanically safe trajectory.
static const uint16_t motion_limits[RELAY_IDS][2] = {
    {0,4095}, {1502,2958}, {1138,2844}, {1502,2958}, {1138,2594},
    {1252,2958}, {1138,2594}, {0,4095}, {0,4095}
};
static bool motion_in_range(unsigned index, int32_t ticks)
{
    return index < RELAY_IDS && ticks >= motion_limits[index][0] && ticks <= motion_limits[index][1];
}

// Pollen's Sync Write groups. The only single-ID goal group is body yaw.
// None of the accepted parameter sequences can contain FF FF FD. Reject
// stuffed, signed-negative and excess bytes rather than normalizing a goal.
static motion_write_t motion_parse_write(const uint8_t *p, size_t n, bool sleep_sample)
{
    const motion_write_t invalid = {0};
    if (!p || n < 16 || n > MOTION_POSE_BYTES || p[7] != 0x83 || p[4] != 0xfe ||
        p[9] || p[11] || !relay_frame(p, n)) return invalid;
    if (p[8] == 64 && p[10] == 1 && n == MOTION_TORQUE_BYTES) {
        if (p[13] > 1) return invalid;
        for (unsigned i = 0; i < RELAY_IDS; ++i)
            if (p[12+2*i] != 10+i || p[13+2*i] != p[13]) return invalid;
        return (motion_write_t){.kind = p[13] ? WRITE_ENABLE : WRITE_DISABLE};
    }
    if (p[8] != 116 || p[10] != 4) return invalid;
    motion_write_t w = {.kind = WRITE_GOAL};
    if (n == 44) { w.group = 0; w.first = 1; w.count = 6; }       // 11-16
    else if (n == 19) { w.group = 1; w.first = 0; w.count = 1; }  // 10
    else if (n == 24) { w.group = 2; w.first = 7; w.count = 2; }  // 17, 18
#if STICK_LAN_MOTION
    else if (n == MOTION_POSE_BYTES) { w.group = MOTION_GROUPS; w.count = RELAY_IDS; }
#endif
    else return invalid;
    for (unsigned i = 0; i < w.count; ++i) {
        const uint8_t *v = p + 12 + 5*i;
        if (v[0] != 10 + w.first + i || v[3] || v[4]) return invalid;
        w.ticks[i] = v[1] | (v[2] << 8);
        if (!motion_in_range(w.first + i, w.ticks[i]) &&
            !(sleep_sample && w.count==RELAY_IDS && i>=1 && i<=6)) return invalid;
    }
    return w;
}

static motion_write_t motion_classify(const uint8_t *p, size_t n)
{
    return motion_parse_write(p,n,false);
}

typedef enum {
    MOTION_IDLE, MOTION_WAIT_RELEASE, MOTION_WAIT_PRESS, MOTION_PRESSING,
    MOTION_ARMED, MOTION_PRELOADING, MOTION_ENABLING, MOTION_ACTIVE, MOTION_STOPPING
} motion_phase_t;
typedef enum {
    MOTION_BLOCK, MOTION_READ, MOTION_PRELOAD, MOTION_ENABLE,
    MOTION_POSITION, MOTION_REQUIRE_OFF, MOTION_SKIP_READ, MOTION_SKIP_GOAL
} motion_decision_t;
typedef struct {
    uint64_t session;
    uint32_t sequence, issued_ms;
} motion_stamp_t;
typedef struct {
    // Fresh local motor observations only, never supplied by the client.
    bool verified; // Identity, calibration, drive/mode, protections, health and freshness.
    int32_t present[RELAY_IDS], goal[RELAY_IDS];
    uint8_t torque[RELAY_IDS];
} motion_feedback_t;
typedef struct {
    motion_phase_t phase;
    uint64_t session;
    uint32_t sequence, since, refreshed[MOTION_GROUPS];
    bool hold_on_gap; // Negotiated only for paired local sessions.
    uint8_t preloaded;
    uint8_t passive; // bit 0 = ID 17, bit 1 = ID 18. Fixed for one enable cycle.
#if STICK_LOCAL_LOOP
    bool allow_sleep_sample;
    uint8_t tucked; // neck axes holding a matching, already stored servo goal
    uint8_t at_edge; // reached the limit, allow only one tick of encoder jitter
#endif
    int32_t initial[RELAY_IDS];
} motion_policy_t;

// Keep only a failed preload or enable's guard, bounded mismatch and time before cleanup.
typedef struct {
    const char *check;
    uint32_t issued_ms, age_ms;
    bool failed, have_delta;
    uint8_t mismatch_id;
    int16_t delta_ticks;
} enable_check_t;

static void motion_mismatch(enable_check_t *detail, const char *check, unsigned i,
                            int32_t observed, int32_t expected)
{
    if (!detail) return;
    detail->check = check;
    detail->mismatch_id = 10+i;
    int64_t delta = (int64_t)observed - expected;
    if (delta >= -4095 && delta <= 4095) {
        detail->have_delta = true;
        detail->delta_ticks = (int16_t)delta;
    }
}

static motion_decision_t motion_stop(motion_policy_t *s)
{
    s->phase = MOTION_STOPPING;
    return MOTION_REQUIRE_OFF;
}

// STOPPING is latched even if the socket closes. A stop request is never
// evidence of a stop. Only independent nine-motor off readback releases it.
static bool motion_confirm_off(motion_policy_t *s, const motion_feedback_t *f)
{
    if (s->phase != MOTION_STOPPING || !f || !f->verified) return false;
    for (unsigned i = 0; i < RELAY_IDS; ++i)
        if (f->torque[i]) return false;
    s->phase = MOTION_IDLE;
    return true;
}

static bool motion_open(motion_policy_t *s, uint64_t session, uint32_t now)
{
    if (s->phase != MOTION_IDLE || session <= s->session) return false;
    *s = (motion_policy_t){.session = session, .phase = MOTION_WAIT_RELEASE, .since = now};
    return true;
}

// Run independently of packet arrival. A transport, health, delivery or
// feedback failure invalidates the session immediately. Unsigned times wrap.
static motion_decision_t motion_poll(motion_policy_t *s, uint32_t now, bool healthy)
{
    if (s->phase == MOTION_IDLE) return MOTION_BLOCK;
    if (!healthy || s->phase == MOTION_STOPPING) return motion_stop(s);
    if (s->phase == MOTION_ACTIVE) {
        for (unsigned i = 0; i < MOTION_GROUPS; ++i)
            if (!s->hold_on_gap && now - s->refreshed[i] >= MOTION_LEASE_MS) return motion_stop(s);
    } else if (s->phase >= MOTION_PRELOADING) {
        if (now - s->since >= MOTION_LEASE_MS) return motion_stop(s);
    } else if (s->phase == MOTION_ARMED && now - s->since >= MOTION_ARM_MS) {
        // The unused gesture expires before any preload or motor write.
        // Keep read access and require release followed by a fresh press.
        s->phase = MOTION_WAIT_RELEASE;
        s->since = now;
#if STICK_LOCAL_LOOP
        s->allow_sleep_sample=false;
#endif
    }
    return MOTION_BLOCK;
}

// Only the physical key sampler may call this. A held-at-connect key cannot
// arm, and a fresh press after arming is an emergency cancellation.
static motion_decision_t motion_key(motion_policy_t *s, uint32_t now, bool down)
{
    if (motion_poll(s, now, true) == MOTION_REQUIRE_OFF) return MOTION_REQUIRE_OFF;
    switch (s->phase) {
    case MOTION_WAIT_RELEASE:
        if (down) s->since = now;
        else if (now - s->since >= MOTION_KEYS_UP_MS) s->phase = MOTION_WAIT_PRESS;
        break;
    case MOTION_WAIT_PRESS:
#if STICK_PAIRED
        // On paired Sticks A is stop-only. Holding it inhibits enable.
        if (down) { s->phase = MOTION_WAIT_RELEASE; s->since = now; }
        break;
#else
        if (down) { s->phase = MOTION_PRESSING; s->since = now; }
        break;
    case MOTION_PRESSING:
        if (!down) {
            uint32_t held = now - s->since;
            s->phase = held >= 1000 && held <= 3000 ? MOTION_ARMED : MOTION_WAIT_RELEASE;
            s->since = now;
        }
        break;
#endif
    default:
        if (down && s->phase >= MOTION_ARMED) return motion_stop(s);
    }
    return MOTION_BLOCK;
}

// Passive slots are antenna-only.
static bool motion_passive(const motion_policy_t *s, unsigned i)
{
    return i >= 7 && i < 9 && (s->passive & (1u << (i-7)));
}

static bool motion_boundary(int32_t pos)
{
    return pos == -1 || pos == 0 || pos == 4095 || pos == 4096;
}

#if STICK_LOCAL_LOOP
// Only an axis outside its command limits needs a resting-position check.
// These match the host's sleep_sample bounds and never authorize writes.
static bool motion_rest_reading(unsigned i, int32_t tick)
{
    if (motion_in_range(i,tick)) return true;
    switch (i) {
    case 1: return tick>=1405 && tick<1502;
    case 2: return tick>2844 && tick<=2872;
    case 5: return tick>=1241 && tick<1252;
    case 6: return tick>2594 && tick<=2703;
    default: return false;
    }
}

static bool motion_tucked(const motion_policy_t *s, unsigned i)
{
    return i>=1 && i<=6 && (s->tucked & (1u<<i));
}

static uint16_t motion_sleep_edge(const motion_policy_t *s, unsigned i)
{
    return motion_limits[i][s->initial[i]>=motion_limits[i][1]];
}
#endif

static motion_write_t motion_request(const motion_policy_t *s, const uint8_t *p, size_t n)
{
#if STICK_LOCAL_LOOP
    if (s->phase==MOTION_ARMED && s->hold_on_gap && s->allow_sleep_sample)
        return motion_parse_write(p,n,true);
#else
    (void)s;
#endif
    return motion_classify(p,n);
}

static bool motion_observed(const motion_policy_t *s, unsigned i, int32_t pos)
{
#if STICK_LOCAL_LOOP
    if (motion_tucked(s,i) && !motion_in_range(i,pos)) {
        int32_t anchor=(s->at_edge & (1u<<i)) ? motion_sleep_edge(s,i) : s->initial[i];
        return anchor <= motion_limits[i][0] ? pos>=anchor-1 && pos<motion_limits[i][0] :
                                               pos<=anchor+1 && pos>motion_limits[i][1];
    }
#endif
    if (!motion_passive(s,i)) return motion_in_range(i,pos);
    // An unpowered antenna may settle inward. Never authorize another turn.
    return pos >= -1 && pos <= 4096;
}

static bool motion_at_goal(unsigned i, int32_t measured, int32_t goal)
{
    return motion_in_range(i, goal) && motion_in_range(i, measured) &&
           measured >= goal-1 && measured <= goal+1;
}

typedef enum {
    MOTION_POSE_OK, MOTION_POSE_UNVERIFIED, MOTION_POSE_TORQUE, MOTION_POSE_PRESENT, MOTION_POSE_GOAL
} motion_pose_check_t;

static motion_pose_check_t motion_check_pose(const motion_policy_t *s, const motion_feedback_t *f,
                                             bool enabled, uint8_t *mismatch_id)
{
    if (!f || !f->verified) return MOTION_POSE_UNVERIFIED;
    for (unsigned i = 0; i < RELAY_IDS; ++i) {
        int32_t initial = s->initial[i], present = f->present[i], goal = f->goal[i];
        motion_pose_check_t mismatch;
        // The stored goal can track the encoder while torque is off.
        // Keep all three positions in one one-tick band around the fixed request.
        if (motion_passive(s,i)) {
            if (f->torque[i]) mismatch = MOTION_POSE_TORQUE;
            else if (!motion_observed(s,i,present) || present < initial-1 || present > initial+1) mismatch = MOTION_POSE_PRESENT;
            else if (!motion_observed(s,i,goal) || goal < initial-1 || goal > initial+1) mismatch = MOTION_POSE_GOAL;
            else continue;
        }
        else if (f->torque[i] != enabled) mismatch = MOTION_POSE_TORQUE;
#if STICK_LOCAL_LOOP
        else if (motion_tucked(s,i)) {
            if (present<initial-1 || present>initial+1) mismatch = MOTION_POSE_PRESENT;
            else if (goal<initial-1 || goal>initial+1 || goal<present-1 || goal>present+1)
                mismatch = MOTION_POSE_GOAL;
            else continue;
        }
        else if (i>=7 && (motion_boundary(present) || motion_boundary(goal))) mismatch = MOTION_POSE_PRESENT;
#endif
        else if (!motion_at_goal(i, present, initial)) mismatch = MOTION_POSE_PRESENT;
        else if (!motion_at_goal(i, goal, initial) || !motion_at_goal(i, goal, present))
            mismatch = MOTION_POSE_GOAL;
        else continue;
        if (mismatch_id) *mismatch_id = 10+i;
        return mismatch;
    }
    return MOTION_POSE_OK;
}

// Sync Write has no per-motor ACK. No trajectory is eligible before the
// supervisor has checked actual torque and preload readback across all IDs.
static motion_decision_t motion_confirm_enabled(motion_policy_t *s, uint32_t now,
                                                const motion_feedback_t *f)
{
    if (s->phase != MOTION_ENABLING || motion_poll(s, now, true) == MOTION_REQUIRE_OFF ||
        motion_check_pose(s, f, true, NULL) != MOTION_POSE_OK) return motion_stop(s);
    s->phase = MOTION_ACTIVE;
    for (unsigned i = 0; i < MOTION_GROUPS; ++i) s->refreshed[i] = s->since;
    return MOTION_BLOCK;
}

#if STICK_LAN_MOTION
enum { MOTION_ARMED_READ_RETRY_LIMIT_MS = 75, MOTION_IDLE_READ_RETRY_LIMIT_MS = 200 };

static uint32_t motion_read_retry_limit(motion_phase_t phase)
{
    if (phase == MOTION_ACTIVE) return MOTION_LEASE_MS;
    return phase < MOTION_ARMED ? MOTION_IDLE_READ_RETRY_LIMIT_MS : MOTION_ARMED_READ_RETRY_LIMIT_MS;
}

// This window is for discarding a late, authenticated read, never for USB.
// A read retry never authorizes a write, ping or future timestamp.
static bool motion_skippable(const uint8_t *p, size_t n, uint32_t age, uint32_t limit)
{
    relay_read_t req;
    return age >= MOTION_FRAME_MS && age < limit && p && n >= 10 &&
           (p[7] == 2 || p[7] == 0x82) && relay_read_request(p, n, &req);
}
#endif

// Trusted envelope fields must have been authenticated with the exact packet.
// Timestamps are expressed in the supervisor clock domain. The lease runs
// from issuance, so a delayed command cannot buy extra time.
static motion_decision_t motion_decide_checked(motion_policy_t *s, uint32_t now, motion_stamp_t stamp,
                                      const uint8_t *p, size_t n, const motion_feedback_t *f,
                                      enable_check_t *detail, uint8_t *position_groups)
{
    if (s->phase == MOTION_IDLE) return MOTION_BLOCK;
    if (motion_poll(s, now, true) == MOTION_REQUIRE_OFF ||
        stamp.session != s->session || !stamp.sequence || stamp.sequence != s->sequence + 1 ||
        !p) return motion_stop(s);
    uint32_t age = now - stamp.issued_ms;
    motion_write_t w = motion_request(s, p, n);
    if (age >= MOTION_FRAME_MS) {
#if STICK_LAN_MOTION
        if (motion_skippable(p, n, age, motion_read_retry_limit(s->phase))) {
            s->sequence = stamp.sequence;
            return MOTION_SKIP_READ; // No arm, lease, preload or goal state changes.
        }
        // Only a valid, active setpoint can be consumed without dispatch.
        // The normal authorization, group and ordering checks still apply.
        if (s->phase != MOTION_ACTIVE || age >= (s->hold_on_gap ? (uint32_t)INT32_MAX : MOTION_LEASE_MS) ||
            w.kind != WRITE_GOAL) return motion_stop(s);
#else
        return motion_stop(s);
#endif
    }
    s->sequence = stamp.sequence;
    relay_read_t read;
    if (n >= 10 && p[7] != 0x83 && relay_read_request(p, n, &read)) return MOTION_READ;
    if (w.kind == WRITE_INVALID || w.kind == WRITE_DISABLE) return motion_stop(s);
    if (s->phase >= MOTION_ARMED && age > now - s->since)
        return motion_stop(s); // A queued packet cannot cross a local authorization boundary.
    if (w.kind == WRITE_ENABLE) {
        if (s->phase != MOTION_PRELOADING || s->preloaded != MOTION_ALL ||
            motion_check_pose(s, f, false, NULL) != MOTION_POSE_OK) return motion_stop(s);
        s->phase = MOTION_ENABLING;
        // Keep the preload deadline through the final dispatch check.
        return MOTION_ENABLE;
    }
    uint8_t groups = w.count == RELAY_IDS ? MOTION_ALL : (1u << w.group);
    if (s->phase == MOTION_ACTIVE) {
        for (unsigned g = 0; g < MOTION_GROUPS; ++g)
            if ((groups & (1u << g)) && age > now - s->refreshed[g]) return motion_stop(s);
        if (age >= MOTION_FRAME_MS) return MOTION_SKIP_GOAL;
        *position_groups = groups;
        return MOTION_POSITION;
    }
    if (s->phase == MOTION_ARMED) {
        if (!f || !f->verified) return motion_stop(s);
#if STICK_LOCAL_LOOP
        // Match a neutral host slot to local feedback at the seam, including
        // one tick of drift since the host sampled the adjoining position.
        for (unsigned i=7; i<9; ++i) {
            int32_t pos=f->present[i];
            bool neutral=w.count==RELAY_IDS && w.ticks[i]==2048;
            if (motion_boundary(pos) || (neutral && (pos==1 || pos==2 || pos==4093 || pos==4094)))
                s->passive |= 1u << (i-7);
        }
        if (s->allow_sleep_sample && s->hold_on_gap && w.count==RELAY_IDS) {
            for (unsigned i=1;i<=6;++i) {
                // The joint already holds this goal in RAM. Do not overwrite
                // it, rebase it, or use an in-range substitute to enable.
                int32_t raw=f->present[i], goal=f->goal[i], sample=w.ticks[i];
                // The two observations can straddle the limit by one tick.
                // In that case omit the preload in either direction.
                if (motion_in_range(i,raw) && motion_in_range(i,sample)) continue;
                if (!motion_rest_reading(i,raw) || !motion_rest_reading(i,sample)) {
                    if (detail) {
                        detail->check="initial_range";
                        detail->mismatch_id=10+i;
                    }
                    return motion_stop(s);
                }
                if (sample<raw-1 || sample>raw+1) {
                    motion_mismatch(detail,"preload_request",i,raw,sample);
                    return motion_stop(s);
                }
                if (goal<raw-1 || goal>raw+1 || goal<sample-1 || goal>sample+1) {
                    int32_t expected=(goal<raw-1 || goal>raw+1) ? raw : sample;
                    motion_mismatch(detail,"preload_goal",i,goal,expected);
                    return motion_stop(s);
                }
                s->initial[i]=sample;
                s->tucked |= 1u<<i;
            }
        }
#endif
        for (unsigned i = 0; i < RELAY_IDS; ++i)
            if (f->torque[i] || !motion_observed(s,i,f->present[i])) {
                if (detail) {
                    detail->check = f->torque[i] ? "initial_torque" : "initial_range";
                    detail->mismatch_id = 10+i;
                }
                return motion_stop(s);
            }
        memcpy(s->initial, f->present, sizeof(s->initial));
        s->phase = MOTION_PRELOADING;
        s->since = stamp.issued_ms;
    }
    if (s->phase != MOTION_PRELOADING || (s->preloaded & groups))
        return motion_stop(s);
    for (unsigned i = 0; i < w.count; ++i) {
#if STICK_LOCAL_LOOP
        if (motion_tucked(s,w.first+i)) continue; // already matched all three readings
        // Older hosts send the adjacent tick if the encoder reached the
        // seam between samples. This ID stays unpowered and receives no goal.
        if (motion_passive(s,w.first+i) &&
            ((s->initial[w.first+i]==0 && w.ticks[i]==1) ||
             (s->initial[w.first+i]==4095 && w.ticks[i]==4094))) continue;
#endif
        if (motion_passive(s,w.first+i) ? w.ticks[i] != 2048 :
            !motion_at_goal(w.first+i, s->initial[w.first+i], w.ticks[i])) {
            motion_mismatch(detail, "preload_request", w.first+i, s->initial[w.first+i], w.ticks[i]);
            return motion_stop(s);
        }
    }
    // Each motor is accepted once, together or in groups. Until a group is
    // accepted, its slots hold the original local sample. Freeze the raw
    // requests after validating the entire group. Never rebase on feedback.
    for (unsigned i = 0; i < w.count; ++i)
        if (!motion_passive(s,w.first+i)) s->initial[w.first+i] = w.ticks[i];
    s->preloaded |= groups;
    return MOTION_PRELOAD;
}

// The USB gate must see the old deadlines. Commit only a delivered goal,
// using its original issue time even if transmission took several milliseconds.
static inline void motion_delivered(motion_policy_t *s, uint8_t groups, uint32_t issued_ms)
{
    if (s->phase == MOTION_ENABLING) s->since = issued_ms;
    for (unsigned g = 0; g < MOTION_GROUPS; ++g)
        if (groups & (1u << g)) s->refreshed[g] = issued_ms;
}

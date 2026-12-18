#pragma once
#include "relay_motion_policy.h"

// Execute under one bus lock. No network reads, sends or waits in this layer.
// The adapter owns the physical bus, monotonic clock, and local key sampling.
typedef int (*motion_bus_fn)(void *, const uint8_t *, size_t, uint8_t *, size_t);
typedef uint32_t (*motion_clock_fn)(void *);
typedef struct {
    motion_policy_t policy;
    enable_check_t enable;
    motion_bus_fn bus;
    motion_clock_fn clock;
    void *ctx;
    bool online, enabled_attempted, off_verified, pwm_changed, watchdog_changed;
    uint16_t saved_pwm[RELAY_IDS], cap[RELAY_IDS];
    unsigned monitor;
    uint32_t monitored_ms;
#if STICK_LAN_MOTION
    uint32_t retry_issued, forward_issued;
    uint8_t retry_packet[RELAY_REQUEST_MAX], retry_size;
    bool forwarding;
#endif
} motion_engine_t;

static uint32_t engine_now(motion_engine_t *e) { return e->clock(e->ctx); }

static void engine_crc(uint8_t *p, size_t n)
{
    p[5] = n - 7;
    uint16_t crc = dxl_crc(p, n-2);
    p[n-2] = crc;
    p[n-1] = crc >> 8;
}

// Local observations are not supplied by the PC. Validate all nine actual
// Sync Read responses before using any of them as a safety decision.
typedef uint8_t engine_rows_t[RELAY_IDS][RELAY_READ_WIDTH];
static bool engine_block(motion_engine_t *e, uint8_t address, uint8_t width, engine_rows_t rows)
{
    uint8_t packet[] = {255,255,253,0,254,0,0,130,address,0,width,0,10,11,12,13,14,15,16,17,18,0,0};
    engine_crc(packet, sizeof(packet));
    relay_read_t req;
    if (!relay_read_request(packet, sizeof(packet), &req)) return false;
    uint8_t train[RELAY_TRAIN_MAX];
    int count = e->bus(e->ctx, packet, sizeof(packet), train, sizeof(train));
    if (count <= 0 || count > (int)sizeof(train)) return false;
    size_t at = 0;
    for (unsigned i = 0; i < RELAY_IDS; ++i) {
        if (at + 7 > (size_t)count) return false;
        const uint8_t *p = train+at;
        size_t len = 7u + p[5];
        if (at+len > (size_t)count || !relay_status(p, len, &req, i) || (p[8] & 0x7f)) return false;
        // relay_status validated the complete stuffed frame and logical width.
        // Strip stuffing before indexing any register, including reserved gaps.
        for (unsigned j = 0, k = 9; j < width; ++j, ++k) {
            rows[i][j] = p[k];
            if (k >= 11 && p[k-2] == 255 && p[k-1] == 255 && p[k] == 253) ++k;
        }
        at += len;
    }
    return at == (size_t)count;
}

static uint16_t engine_u16(const uint8_t *p)
{
    return (uint16_t)p[0] | (uint16_t)p[1] << 8;
}

static int32_t engine_i32(const uint8_t *p)
{
    return (int32_t)((uint32_t)engine_u16(p) | (uint32_t)engine_u16(p+2) << 16);
}

static bool engine_read(motion_engine_t *e, uint8_t address, uint8_t width, int32_t values[9])
{
    engine_rows_t rows;
    if (width > 4 || !engine_block(e, address, width, rows)) return false;
    for (unsigned i = 0; i < RELAY_IDS; ++i) {
        uint32_t v = 0;
        for (unsigned j = 0; j < width; ++j) v |= (uint32_t)rows[i][j] << (8*j);
        values[i] = (int32_t)v;
    }
    return true;
}

static bool engine_expect(motion_engine_t *e, uint8_t address, uint8_t width, int32_t expected)
{
    int32_t v[9];
    if (!engine_read(e, address, width, v)) return false;
    for (unsigned i = 0; i < 9; ++i) if (v[i] != expected) return false;
    return true;
}

static bool engine_pwm(motion_engine_t *e, const uint16_t expected[9])
{
    int32_t v[9];
    if (!engine_read(e, 100, 2, v)) return false;
    for (unsigned i = 0; i < 9; ++i) if (v[i] != expected[i]) return false;
    return true;
}

// Local safety writes are limited to off, watchdog and saved/capped RAM PWM.
// No register address, payload or watchdog reset originates from the network.
static bool engine_local_write(motion_engine_t *e, uint8_t address, uint8_t value, const uint16_t *pwm)
{
    uint8_t width = address == 100 ? 2 : 1;
    if (!((address == 64 && !value) || (address == 98 && (!value || value == 15)) ||
          (address == 100 && (pwm == e->cap || pwm == e->saved_pwm)))) return false;
    uint8_t p[41] = {255,255,253,0,254,0,0,131,address,0,width,0};
    size_t n = 12;
    for (unsigned i = 0; i < 9; ++i) {
        p[n++] = 10+i;
        p[n++] = width == 1 ? value : (uint8_t)pwm[i];
        if (width == 2) p[n++] = pwm[i] >> 8;
    }
    engine_crc(p, n+2);
    return e->bus(e->ctx, p, n+2, NULL, 0) == 0;
}

static bool engine_telemetry(motion_engine_t *e, uint8_t address)
{
    int32_t v[9];
    if (!engine_read(e, address, address == 70 ? 1 : 3, v)) return false;
    for (unsigned i = 0; i < 9; ++i) {
        if (address == 70) {
            if (v[i] != 0 && v[i] != 1) return false;
        } else {
            int voltage = v[i] & 65535, temp = v[i] >> 16;
            if (voltage < 68 || voltage > 76 || temp <= 0 || temp > 45) return false;
        }
    }
    return true;
}

static bool engine_config(motion_engine_t *e)
{
    engine_rows_t rows;
    if (!engine_block(e, 0, 12, rows)) return false;
    for (unsigned i = 0; i < RELAY_IDS; ++i)
        if (engine_u16(rows[i]) != (i < 7 ? 1200 : 1190) || rows[i][6] != 53 ||
            engine_u16(rows[i]+10) != 0x0300) return false;
    if (!engine_block(e, 20, 4, rows)) return false;
    for (unsigned i = 0; i < RELAY_IDS; ++i)
        if (engine_i32(rows[i]) != (i == 0 || i > 6 ? 0 : (i & 1) ? 1024 : -1024)) return false;
    if (!engine_block(e, 48, 8, rows)) return false;
    for (unsigned i = 0; i < RELAY_IDS; ++i)
        if (engine_i32(rows[i]) != motion_limits[i][1] ||
            engine_i32(rows[i]+4) != motion_limits[i][0]) return false;
    if (!engine_block(e, 60, 11, rows)) return false;
    for (unsigned i = 0; i < RELAY_IDS; ++i) {
        const uint8_t *p = rows[i];
        // Startup, shutdown, torque, status return level + registered instruction, hardware error.
        if (p[0] || p[3] != 52 || p[4] || engine_u16(p+8) != 2 || p[10] > 1) return false;
    }
    return engine_expect(e, 98, 1, 0) && engine_telemetry(e, 144);
}

static bool engine_feedback(motion_engine_t *e, motion_feedback_t *f)
{
    int32_t v[9];
    if (!engine_read(e, 64, 1, v) || !engine_read(e, 116, 4, f->goal) ||
        !engine_read(e, 132, 4, f->present)) return false;
    for (unsigned i = 0; i < 9; ++i) f->torque[i] = (uint8_t)v[i];
    f->verified = true;
    return true;
}

// A fault before the first requested write must not cause any write.
// Once enable was attempted, never infer torque state from an ACK. If off
// cannot be proved, hold STOPPING and suppress all further bus traffic.
static bool engine_stop(motion_engine_t *e)
{
    if (!e->online) return false;
    if (e->enable.check && !e->enable.failed) {
        e->enable.age_ms = engine_now(e) - e->enable.issued_ms;
        e->enable.failed = true;
    }
    motion_stop(&e->policy);
    e->online = false;
    if (!e->enabled_attempted && !e->pwm_changed && !e->watchdog_changed) {
        e->policy.phase = MOTION_IDLE;
        return true;
    }
    if (e->enabled_attempted && !engine_local_write(e, 64, 0, NULL)) return false;
    if (!engine_expect(e, 64, 1, 0)) return false;
    e->off_verified = true;
    e->enabled_attempted = false;
    if (!engine_expect(e, 10, 2, 0x0300) || !engine_telemetry(e, 70) ||
        !engine_telemetry(e, 144)) return false;
    if (e->watchdog_changed) {
        // Never write zero over a tripped (255) or unknown watchdog.
        if (!engine_expect(e, 64, 1, 0) || !engine_expect(e, 98, 1, 15) ||
            !engine_local_write(e, 98, 0, NULL) || !engine_expect(e, 98, 1, 0)) return false;
        e->watchdog_changed = false;
    }
    if (e->pwm_changed) {
        if (!engine_pwm(e, e->cap) || !engine_expect(e, 64, 1, 0) ||
            !engine_local_write(e, 100, 0, e->saved_pwm) || !engine_pwm(e, e->saved_pwm)) return false;
        e->pwm_changed = false;
    }
    e->off_verified = engine_expect(e, 64, 1, 0);
    motion_feedback_t off = {.verified = e->off_verified};
    return motion_confirm_off(&e->policy, &off);
}

static bool engine_open(motion_engine_t *e, uint64_t session, motion_bus_fn bus_fn,
                        motion_clock_fn clock_fn, void *ctx)
{
    if (e->online || !bus_fn || !clock_fn || !motion_open(&e->policy, session, clock_fn(ctx)))
        return false;
    e->enable = (enable_check_t){0};
    e->bus = bus_fn;
    e->clock = clock_fn;
    e->ctx = ctx;
#if STICK_LAN_MOTION
    e->retry_size = 0;
    e->forwarding = false;
#endif
    e->online = true;
    e->off_verified = false;
    return true;
}

static bool engine_monitor(motion_engine_t *e)
{
    // Spread independent safety observations across supervisor ticks.
    switch (e->monitor++ % 7) {
    case 0: return engine_expect(e, 64, 1, 1);
    case 1: return engine_expect(e, 98, 1, 15);
    case 2: return engine_pwm(e, e->cap);
    case 3: return engine_telemetry(e, 70);
    case 4: return engine_telemetry(e, 144);
    case 5: return engine_expect(e, 10, 2, 0x0300);
    default: {
        int32_t pos[9];
        if (!engine_read(e, 132, 4, pos)) return false;
        for (unsigned i = 0; i < 9; ++i)
            if (!motion_in_range(i, pos[i])) return false;
        return true;
    }
    }
}

static bool engine_poll(motion_engine_t *e, bool key_down, bool link_ok)
{
    if (!e->online) return false;
    uint32_t now = engine_now(e);
    motion_phase_t phase = e->policy.phase;
    if (!link_ok || motion_key(&e->policy, now, key_down) == MOTION_REQUIRE_OFF) goto fail;
    if (phase != MOTION_ARMED && e->policy.phase == MOTION_ARMED) {
        e->off_verified = false;
        if (!engine_config(e)) goto fail;
    }
    if (e->policy.phase == MOTION_ACTIVE && now - e->monitored_ms >= 15) {
        if (!engine_monitor(e)) goto fail;
        e->monitored_ms = now;
    }
    if (motion_poll(&e->policy, engine_now(e), true) != MOTION_REQUIRE_OFF) return true;
fail:
    engine_stop(e);
    return false;
}

// Register 99 is reserved. Check both sides of it on the same response.
static bool engine_settings(motion_engine_t *e, uint8_t watchdog, const uint16_t *expected_pwm)
{
    engine_rows_t rows;
    if (!engine_block(e, 98, 4, rows)) return false;
    for (unsigned i = 0; i < RELAY_IDS; ++i) {
        uint16_t pwm = engine_u16(rows[i]+2);
        if (rows[i][0] != watchdog || pwm < 1 || pwm > 885) return false;
        if (expected_pwm) {
            if (pwm != expected_pwm[i]) return false;
        } else {
            e->saved_pwm[i] = pwm;
            e->cap[i] = pwm < 698 ? pwm : 698;
        }
    }
    return true;
}

static bool engine_enable_pose(motion_engine_t *e, const motion_feedback_t *f, bool enabled, bool preload)
{
    uint8_t id = 0;
    motion_pose_check_t mismatch = motion_check_pose(&e->policy, f, enabled, &id);
    if (mismatch == MOTION_POSE_OK) return true;
    if (!id) return false;
    unsigned i = id-10;
    e->enable.mismatch_id = id;
    if (mismatch == MOTION_POSE_TORQUE) {
        e->enable.check = enabled ? "post_torque" : "pre_torque";
        return false;
    }
    bool goal = mismatch == MOTION_POSE_GOAL;
    const char *check = preload ? (goal ? "preload_goal" : "preload_present") :
                        enabled ? (goal ? "post_goal" : "post_present") :
                                  (goal ? "pre_goal" : "pre_present");
    motion_mismatch(&e->enable, check,
                    i, goal ? f->goal[i] : f->present[i], e->policy.initial[i]);
    return false;
}

// Called after the last requested preload, and again from scratch on the
// subsequent enable frame. No observation crosses a write or mutex boundary.
static bool engine_preflight(motion_engine_t *e, motion_feedback_t *f, bool prepared)
{
    engine_rows_t rows;
    f->verified = false;
    if (!engine_expect(e, 10, 2, 0x0300) ||
        !engine_settings(e, prepared ? 15 : 0, prepared ? e->cap : NULL)) return false;
    e->enable.check = prepared ? "pre_health" : "preload_health";
    if (!engine_block(e, 64, 7, rows)) return false;
    for (unsigned i = 0; i < RELAY_IDS; ++i) {
        f->torque[i] = rows[i][0];
        if (f->torque[i] || rows[i][6] > 1) {
            e->enable.mismatch_id = 10+i;
            if (f->torque[i]) e->enable.check = prepared ? "pre_torque" : "preload_torque";
            return false;
        }
    }
    e->enable.check = prepared ? "pre_feedback" : "preload_feedback";
    if (!engine_read(e, 116, 4, f->goal) || !engine_block(e, 132, 15, rows)) return false;
    for (unsigned i = 0; i < RELAY_IDS; ++i) {
        int voltage = engine_u16(rows[i]+12), temp = rows[i][14];
        if (voltage < 68 || voltage > 76 || temp <= 0 || temp > 45) {
            e->enable.check = prepared ? "pre_health" :
                (voltage < 68 || voltage > 76 ? "preload_voltage" : "preload_temp");
            e->enable.mismatch_id = 10+i;
            return false;
        }
        f->present[i] = engine_i32(rows[i]);
    }
    f->verified = true;
    return engine_enable_pose(e, f, false, !prepared);
}

static bool engine_prepare(motion_engine_t *e)
{
    motion_feedback_t f;
    e->enable.check = "preload_config";
    if (!engine_preflight(e, &f, false)) return false;
    e->enable.check = "preload_pwm";
    e->pwm_changed = true;
    if (!engine_local_write(e, 100, 0, e->cap) ||
        !engine_expect(e, 64, 1, 0) || !engine_settings(e, 0, e->cap)) return false;
    e->enable.check = "preload_watchdog";
    e->watchdog_changed = true;
    return engine_local_write(e, 98, 15, NULL) && engine_expect(e, 98, 1, 15);
}

#if STICK_LAN_MOTION
// The bus may signal that a fresh read crossed the deadline immediately
// before TX. Only a fully revalidated skip may become a one-byte NAK.
enum { MOTION_USB_LATE = -2, MOTION_READ_DROPPED = RELAY_TRAIN_MAX+1,
       MOTION_GOAL_DROPPED = RELAY_TRAIN_MAX+2, MOTION_NAK = 0x15, MOTION_SKIP = 0x16 };

static bool engine_defer_read(motion_engine_t *e, motion_stamp_t stamp, const uint8_t *p, size_t n)
{
    uint32_t now = engine_now(e);
    if (e->retry_size || !motion_skippable(p, n, now - stamp.issued_ms,
                                          motion_read_retry_limit(e->policy.phase)) ||
        motion_poll(&e->policy, now, true) == MOTION_REQUIRE_OFF) return false;
    memcpy(e->retry_packet, p, n);
    e->retry_size = n;
    e->retry_issued = stamp.issued_ms;
    return true;
}
#endif

// Mark only authenticated client traffic for the final TX freshness gate.
// Local watchdog, feedback and emergency-off traffic must remain independent.
static int engine_forward(motion_engine_t *e, motion_stamp_t stamp, const uint8_t *frame,
                          size_t n, uint8_t *train, size_t capacity)
{
#if STICK_LAN_MOTION
    e->forwarding = true;
    e->forward_issued = stamp.issued_ms;
#else
    (void)stamp;
#endif
    int result = e->bus(e->ctx, frame, n, train, capacity);
#if STICK_LAN_MOTION
    e->forwarding = false;
#endif
    return result;
}

static int engine_process(motion_engine_t *e, motion_stamp_t stamp, const uint8_t *frame, size_t n,
                          uint8_t *train, size_t capacity)
{
    if (!e->online) return -1;
#if STICK_LAN_MOTION
    if (e->retry_size) {
        uint32_t elapsed = stamp.issued_ms - e->retry_issued;
        if (!frame || n != e->retry_size || memcmp(frame, e->retry_packet, n) ||
            !elapsed || elapsed > INT32_MAX || engine_now(e)-stamp.issued_ms >= MOTION_FRAME_MS)
            goto fail;
    }
#endif
#if STICK_PAIRED
    // wire_verify already authenticated this non-DXL frame. Consume it
    // locally, never on USB. No torque until the measured preload and
    // normal verified enable sequence complete. The USB guard samples A
    // again before every read and write, including engine_config below.
    if (frame && n == 10 && !memcmp(frame, "STICKY-ARM", 10)) {
        uint32_t now = engine_now(e);
        if (e->policy.phase != MOTION_WAIT_PRESS ||
            stamp.session != e->policy.session || !stamp.sequence ||
            stamp.sequence != e->policy.sequence + 1 ||
            now - stamp.issued_ms >= MOTION_FRAME_MS) goto fail;
        e->policy.sequence = stamp.sequence;
        e->policy.since = now;
        e->policy.phase = MOTION_ARMED;
        e->off_verified = false;
        if (!engine_config(e)) goto fail;
        return 0;
    }
#endif
    motion_feedback_t f;
    f.verified = false;
    motion_phase_t previous = e->policy.phase;
    // Only initial preload and torque frames need advance classification.
    // motion_decide fully validates every command after any local bus reads.
    write_kind_t kind = (previous == MOTION_ARMED || n == MOTION_TORQUE_BYTES)
                        ? motion_classify(frame, n).kind : WRITE_INVALID;
    if (kind == WRITE_ENABLE)
        e->enable = (enable_check_t){.check = "pre_policy", .issued_ms = stamp.issued_ms};
    bool preload = (previous == MOTION_ARMED || previous == MOTION_PRELOADING) &&
                   frame && n >= 10 && frame[7] == 0x83 && frame[8] == 116;
    if (preload)
        e->enable = (enable_check_t){.check = "preload_policy", .issued_ms = stamp.issued_ms};
    uint32_t prior_sequence = e->policy.sequence;
    if (kind == WRITE_GOAL && previous == MOTION_ARMED) {
        e->enable.check = "initial_config";
        if (!engine_expect(e, 10, 2, 0x0300)) goto fail;
        e->enable.check = "initial_feedback";
        if (!engine_feedback(e, &f)) goto fail;
        e->enable.check = "preload_policy";
    } else if (kind == WRITE_ENABLE && previous == MOTION_PRELOADING) {
        e->enable.check = "pre_config";
        if (!e->watchdog_changed || !e->pwm_changed || !engine_preflight(e, &f, true)) goto fail;
        e->enable.check = "pre_policy";
    }
    uint8_t position_groups = 0;
    uint32_t decision_ms = engine_now(e);
    motion_decision_t decision = motion_decide_checked(&e->policy, decision_ms, stamp, frame, n, &f,
                                                       preload ? &e->enable : NULL, &position_groups);
    if (decision == MOTION_REQUIRE_OFF) {
        if (kind == WRITE_ENABLE || preload) {
            if (previous == MOTION_PRELOADING && decision_ms - e->policy.since >= MOTION_LEASE_MS)
                e->enable.check = "preload_lease";
            else if (decision_ms - stamp.issued_ms >= MOTION_FRAME_MS)
                e->enable.check = preload ? "preload_age" : "enable_age";
        }
        bool explicit_off = kind == WRITE_DISABLE && previous == MOTION_ACTIVE &&
                            stamp.sequence && stamp.sequence == prior_sequence + 1 &&
                            e->policy.session == stamp.session && e->policy.sequence == stamp.sequence;
        if (!engine_stop(e) || !explicit_off || !e->off_verified) return -1;
        // Same authenticated socket may keep observing. Consume this arm.
        e->policy.phase = MOTION_WAIT_RELEASE;
        e->policy.since = engine_now(e);
        e->policy.preloaded = 0;
        e->online = true;
        return 0;
    }
#if STICK_LAN_MOTION
    if (decision == MOTION_SKIP_GOAL) return MOTION_GOAL_DROPPED;
    if (decision == MOTION_SKIP_READ) {
        if (!engine_defer_read(e, stamp, frame, n)) goto fail;
        return MOTION_READ_DROPPED;
    }
#endif
    if (decision == MOTION_READ) {
        int result = engine_forward(e, stamp, frame, n, train, capacity);
#if STICK_LAN_MOTION
        if (result == MOTION_USB_LATE && engine_defer_read(e, stamp, frame, n))
            return MOTION_READ_DROPPED;
        e->retry_size = 0;
#endif
        if (result <= 0 || (size_t)result > capacity ||
            motion_poll(&e->policy, engine_now(e), true) == MOTION_REQUIRE_OFF) goto fail;
        return result;
    }
    if (decision == MOTION_ENABLE) {
        // motion_decide checks the preloading lease, frame age, session and
        // pose after the entire fresh preflight. Dispatch has its own age gate.
        if (!engine_enable_pose(e, &f, false, false)) goto fail;
        e->enable.check = "enable_age";
        if (engine_now(e) - stamp.issued_ms >= MOTION_FRAME_MS) goto fail;
        e->enable.check = "enable_usb";
        e->enabled_attempted = true;
        e->off_verified = false;
    } else if (decision != MOTION_PRELOAD && decision != MOTION_POSITION) goto fail;
    if (preload) e->enable.check = "preload_usb";
    int result = engine_forward(e, stamp, frame, n, NULL, 0);
#if STICK_LAN_MOTION
    if (result == MOTION_USB_LATE && decision == MOTION_POSITION) {
        uint32_t now = engine_now(e);
        if (now - stamp.issued_ms >= MOTION_FRAME_MS &&
            now - stamp.issued_ms < MOTION_LEASE_MS &&
            motion_poll(&e->policy, now, true) != MOTION_REQUIRE_OFF)
            return MOTION_GOAL_DROPPED;
    }
#endif
    if (result != 0) goto fail;
    if (decision == MOTION_POSITION || decision == MOTION_ENABLE)
        motion_delivered(&e->policy, position_groups, stamp.issued_ms);
    if (decision == MOTION_PRELOAD && e->policy.preloaded == MOTION_ALL) {
        // Prepare only after all nine requested positions have been accepted
        // and independently read back within the fixed starting pose tolerance.
        if (!engine_prepare(e)) goto fail;
    } else if (decision == MOTION_ENABLE) {
        e->enable.check = "post_feedback";
        if (!engine_feedback(e, &f) || !engine_enable_pose(e, &f, true, false)) goto fail;
        e->enable.check = "post_lease";
        if (motion_confirm_enabled(&e->policy, engine_now(e), &f) == MOTION_REQUIRE_OFF) goto fail;
        e->monitor = 0;
        e->monitored_ms = engine_now(e);
    }
    if (preload) e->enable.check = "preload_lease";
    if (motion_poll(&e->policy, engine_now(e), true) == MOTION_REQUIRE_OFF) goto fail;
    if (decision == MOTION_ENABLE || preload) e->enable = (enable_check_t){0};
    return 0;
fail:
    engine_stop(e);
    return -1;
}

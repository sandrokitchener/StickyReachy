#pragma once
#include "dxl.h"

// All state belongs to the bus mutex. A new serial connection invalidates
// pending authorization, but cannot reset a consumed gesture.
typedef struct {
    bool pending, released, holding, armed, consumed;
    unsigned since, press, ready, up_samples;
    uint8_t id;
    int delta, start, goal;
} gesture_t;
static gesture_t gesture;

#define GESTURE_PROFILE "settled-hold-v1"
enum { GESTURE_HOLD_MS = 1200, GESTURE_HOLD_DEADLINE_MS = 1500 };

static void disarm(void)
{
    gesture = (gesture_t){.consumed = gesture.consumed};
}

static void sample_key(unsigned now, bool down)
{
    if (!gesture.pending) return;
    if (gesture.armed) {
        if (now - gesture.ready >= 15000 || down) disarm();
    } else if (now - gesture.since >= 120000) {
        disarm();
    } else if (!gesture.released) {
        gesture.up_samples = down ? 0 : gesture.up_samples + 1;
        gesture.released = gesture.up_samples >= 8;
    } else if (!gesture.holding && down) {
        gesture.holding = true;
        gesture.press = now;
    } else if (gesture.holding && !down) {
        unsigned duration = now - gesture.press;
        gesture.holding = false;
        if (duration >= 1000 && duration <= 3000) {
            gesture.armed = true;
            gesture.ready = now;
        }
    }
}

static unsigned armed_ms(unsigned now)
{
    unsigned elapsed = now - gesture.ready;
    return gesture.armed && elapsed < 15000 ? 15000 - elapsed : 0;
}

typedef struct {
    dxl_operation_t op;
    const char *stage, *reason;
    int32_t expected, actual;
} issue_t;

typedef struct {
    uint8_t id;
    int32_t model, firmware_version, mode, drive, offset, min, max, shutdown, torque, watchdog;
    int32_t pwm, cap, accel, speed, goal, fault, voltage, temperature;
    int32_t raw, start, target, peak, returned, restore_goal;
    int32_t restored_goal, observed_goal;
    unsigned hold_ms, held_samples, return_hold_ms, return_held_samples;
    issue_t failure, cleanup_failure;
    bool goal_normalized, goal_mirrored, settings_restored;
    bool setup_started, enable_attempted, executed, restored, torque_off;
} antenna_t;

static bool read_antenna(const antenna_t *a, dxl_operation_t op, int32_t *value)
{
    return !query(a->id, op, value);
}

static bool report_issue(issue_t *d, dxl_operation_t op, const char *stage,
                    const char *reason, int32_t expected, int32_t actual)
{
    if (!d->reason) *d = (issue_t){op, stage, reason, expected, actual};
    return false;
}

static bool inspect_register(const antenna_t *a, issue_t *d, dxl_operation_t op, int32_t expected, int32_t *value)
{
    const char *error = query(a->id, op, value);
    return !error || report_issue(d, op, "read", error, expected, 0);
}

static bool matches_register(const antenna_t *a, issue_t *d, dxl_operation_t op, int32_t expected)
{
    int32_t value;
    if (!inspect_register(a, d, op, expected, &value)) return false;
    return value == expected || report_issue(d, op, "compare", "mismatch", expected, value);
}

static bool set_register(const antenna_t *a, issue_t *d, dxl_operation_t op, int32_t value)
{
    const char *error = send_antenna(a->id, op, value);
    if (error) return report_issue(d, op, "write", error, value, 0);
    return matches_register(a, d, op, value);
}

static bool read_health(antenna_t *a, issue_t *d)
{
    int32_t telemetry;
    if (!inspect_register(a, d, DXL_FAULT, 0, &a->fault) || !inspect_register(a, d, DXL_TELEMETRY, 0, &telemetry))
        return false;
    a->voltage = telemetry & 65535;
    a->temperature = telemetry >> 16;
    return true;
}

static bool healthy(antenna_t *a, issue_t *d)
{
    if (!link_present()) return report_issue(d, DXL_ACK, "guard", "link", 0, 0);
    if (!read_health(a, d)) return false;
    if (a->fault != 0 && a->fault != 1)
        return report_issue(d, DXL_FAULT, "guard", "fault", 0, a->fault);
    return (a->voltage >= 68 && a->voltage <= 76 && a->temperature > 0 && a->temperature <= 45)
        || report_issue(d, DXL_TELEMETRY, "guard", "telemetry", 0, 0);
}

static const char *read_settings(antenna_t *a)
{
    int32_t ping, modes;
    if (!read_antenna(a, DXL_PING, &ping)) return "ping";
    a->model = ping & 65535;
    a->firmware_version = (ping >> 16) & 255;
    if (a->model != 1190) return "model";
    if (!read_antenna(a, DXL_MODE, &modes) || !read_antenna(a, DXL_OFFSET, &a->offset) ||
        !read_antenna(a, DXL_MIN, &a->min) || !read_antenna(a, DXL_MAX, &a->max) ||
        !read_antenna(a, DXL_SHUTDOWN, &a->shutdown) || !read_antenna(a, DXL_TORQUE, &a->torque) ||
        !read_antenna(a, DXL_WATCHDOG, &a->watchdog) || !read_antenna(a, DXL_PWM, &a->pwm) ||
        !read_antenna(a, DXL_ACCEL, &a->accel) || !read_antenna(a, DXL_SPEED, &a->speed) ||
        !read_antenna(a, DXL_GOAL, &a->goal) || !read_antenna(a, DXL_POSITION, &a->raw)) return "read";
    a->drive = modes & 255;
    a->mode = modes >> 8;
    a->torque_off = a->torque == 0;
    return NULL;
}

static const char *preflight(antenna_t *a, int delta)
{
    if (a->id != 17 && a->id != 18) return "id";
    if (a->id == 18 ? delta != LEFT_SWEEP_TICKS : (delta != -40 && delta != 40)) return "delta";
    if (!link_present()) return "ping";
    const char *error = read_settings(a);
    if (error) return error;
    if (!a->torque_off || a->watchdog || a->shutdown != 52) return "protection";
    if (a->mode != 3 || a->drive != 0 || a->offset || a->min != 0 || a->max != 4095)
        return "calibration";
    if (a->id == 18) {
        if (a->firmware_version != 53) return "firmware";
        if (a->raw < LEFT_START_MIN || a->raw > LEFT_START_MAX || a->goal != a->raw)
            return "left_start";
        // A tighter saved velocity limit of 1 or 2 cannot complete this leg in 9 s.
        if (a->speed == 1 || a->speed == 2) return "speed";
    }
    // Status return level 2 plus no pending registered instruction (68-69).
    if (!matches_register(a, &a->failure, DXL_REPLY_MODE, 2)) return "reply_mode";
    a->start = (uint32_t)a->raw & 4095;
    // A torque-off RAM goal can mirror the signed encoder reading. Only
    // accept an exact match within the preceding turn under stock calibration.
    // Mode 3 uses single-turn goals, including when restoring with torque off.
    a->goal_normalized = a->goal < 0 && a->goal >= -4096 && a->goal == a->raw;
    int32_t restore = a->goal_normalized ? a->start : a->goal;
    if (restore < a->min || restore > a->max || a->pwm < 1 || a->pwm > 885 ||
        a->accel < 0 || a->accel > 32767 || a->speed < 0 || a->speed > 32767)
        return "saved_settings";
    a->restore_goal = restore;
    if (!healthy(a, &a->failure)) return "health";
    // Floor of 885 * 6.0 / 7.6, never increasing a tighter existing ceiling.
    a->cap = a->pwm < 698 ? a->pwm : 698;
    a->target = a->start + delta;
    if (a->start < 56 || a->start > 4039 || a->target < 56 || a->target > 4039)
        return "limits";
    if (!matches_register(a, &a->failure, DXL_MOVING, 0)) return "moving";
    pause_ms(40);
    int32_t raw;
    if (!read_antenna(a, DXL_POSITION, &raw) || raw < a->raw - (int64_t)2 || raw > a->raw + (int64_t)2)
        return "unstable";
    return NULL;
}

static bool guard_antenna(antenna_t *a)
{
    issue_t *d = &a->failure;
    return healthy(a, d) && matches_register(a, d, DXL_TORQUE, 1) && matches_register(a, d, DXL_WATCHDOG, 15)
        && matches_register(a, d, DXL_PWM, a->cap);
}

static bool travel(antenna_t *a, int goal, int32_t *observed)
{
    if (!guard_antenna(a) || !set_register(a, &a->failure, DXL_GOAL, goal)) return false;
    if (goal == a->target) a->executed = true;
    unsigned started = clock_ms(), settled = 0;
    const unsigned timeout = a->id == 18 ? 9000 : 1800;
    const int low = a->id == 18 ? a->start - 16 : a->start - 56;
    const int high = a->id == 18 ? a->target + 16 : a->start + 56;
    while (clock_ms() - started < timeout) {
        int32_t pos, moving;
        if (!guard_antenna(a) || !read_antenna(a, DXL_POSITION, &pos) || !read_antenna(a, DXL_MOVING, &moving))
            return false;
        *observed = pos;
        if (pos < low || pos > high)
            return report_issue(&a->failure, DXL_POSITION, "travel", "envelope", goal, pos);
        if (clock_ms() - started >= timeout) break;
        if (!moving && pos >= goal - 8 && pos <= goal + 8) {
            if (++settled == 2) return true;
        } else settled = 0;
        pause_ms(25);
    }
    return report_issue(&a->failure, DXL_POSITION, "travel", "deadline", goal, *observed);
}

static bool hold_position(antenna_t *a, bool returning)
{
    const int32_t goal = returning ? a->start : a->target;
    unsigned *samples = returning ? &a->return_held_samples : &a->held_samples;
    unsigned *duration = returning ? &a->return_hold_ms : &a->hold_ms;
    issue_t *d = &a->failure;
    unsigned started = clock_ms(), first_sample = started;
    while (clock_ms() - started < GESTURE_HOLD_DEADLINE_MS) {
        int32_t pos;
        if (!guard_antenna(a) || !matches_register(a, d, DXL_GOAL, goal) ||
            !inspect_register(a, d, DXL_POSITION, goal, &pos) ||
            !matches_register(a, d, DXL_MOVING, 0)) return false;
        if (pos < goal - 8 || pos > goal + 8)
            return report_issue(d, DXL_POSITION, "hold", "drift", goal, pos);

        unsigned sampled = clock_ms();
        if (sampled - started >= GESTURE_HOLD_DEADLINE_MS) break;
        if (!*samples) first_sample = sampled;
        ++*samples;
        *duration = sampled - first_sample;
        if (*duration >= GESTURE_HOLD_MS) return true;
        pause_ms(25);
    }
    return report_issue(d, DXL_POSITION, "hold", "deadline", GESTURE_HOLD_MS, (int32_t)*duration);
}

typedef struct {
    dxl_operation_t op;
    int32_t saved, applied;
} change_t;

// The captured FW53 return reported 3907 under torque, then Goal and
// Present both read 3908 while stationary and off. Treat this as an
// observation only. It must never authorize preload, enable or another move.
static bool off_pose(antenna_t *a, int32_t goal)
{
    issue_t *d = &a->cleanup_failure;
    a->torque_off = matches_register(a, d, DXL_TORQUE, 0);
    return a->torque_off && matches_register(a, d, DXL_MODE, 0x0300) &&
           matches_register(a, d, DXL_MOVING, 0) && matches_register(a, d, DXL_GOAL, goal) &&
           matches_register(a, d, DXL_POSITION, goal);
}

static bool bounded_mirror(antenna_t *a, int32_t goal)
{
    if (!a->executed || !a->enable_attempted || a->firmware_version != 53 ||
        a->goal != a->start || a->raw != a->start ||
        a->peak < a->target - 8 || a->peak > a->target + 8 ||
        a->returned < a->start - 8 || a->returned > a->start + 8 ||
        goal < a->start - 10 || goal > a->start + 10 ||
        goal < a->returned - 2 || goal > a->returned + 2) return false;
    if (!off_pose(a, goal)) return false;
    pause_ms(25);
    return off_pose(a, goal);
}

// Undo only known changes, after re-reading *all* attempted registers. A
// missing ACK does not establish that the motor ignored the write.
static bool restore_settings(antenna_t *a, const change_t changes[5], unsigned touched)
{
    issue_t *d = &a->cleanup_failure;
    a->torque_off = matches_register(a, d, DXL_TORQUE, 0);
    if (!a->torque_off || !healthy(a, d) || !matches_register(a, d, DXL_MODE, 0x0300) ||
        !matches_register(a, d, DXL_OFFSET, 0) || !matches_register(a, d, DXL_MIN, 0) ||
        !matches_register(a, d, DXL_MAX, 4095) || !matches_register(a, d, DXL_SHUTDOWN, 52) ||
        !matches_register(a, d, DXL_REPLY_MODE, 2) || !matches_register(a, d, DXL_MOVING, 0)) return false;
    if (touched < 5 && !matches_register(a, d, DXL_WATCHDOG, 0)) return false;
    int32_t current[5];
    bool mirror = false;
    for (unsigned i = 0; i < touched; ++i) {
        const change_t *c = &changes[i];
        if (!inspect_register(a, d, c->op, c->applied, &current[i])) return false;
        if (current[i] != c->saved && current[i] != c->applied) {
            if (c->op != DXL_GOAL || touched != 5 || !bounded_mirror(a, current[i]))
                return report_issue(d, c->op, "compare", "unexpected", c->applied, current[i]);
            mirror = true;
        }
        if (c->op == DXL_WATCHDOG && a->enable_attempted && current[i] != 15)
            return report_issue(d, c->op, "compare", "unexpected", 15, current[i]);
    }
    // Watchdog first, PWM last. Never replay a negative goal. An unchanged
    // signed goal after an ignored preload needs no corrective write.
    const unsigned order[] = {4, 0, 3, 2, 1};
    for (unsigned n = 0; n < 5; ++n) {
        unsigned i = order[n];
        if (i >= touched || current[i] == changes[i].saved) continue;
        const change_t *c = &changes[i];
        if (mirror && c->op == DXL_GOAL) continue;
        if (mirror && (!healthy(a, d) || !off_pose(a, current[0]))) return false;
        int32_t desired = c->op == DXL_GOAL ? a->restore_goal : c->saved;
        if (current[i] == desired) continue;
        a->torque_off = matches_register(a, d, DXL_TORQUE, 0);
        if (!a->torque_off || !matches_register(a, d, c->op, current[i]) ||
            !set_register(a, d, c->op, desired)) return false;
        current[i] = desired;
    }
    if (mirror) {
        // No goal writes on this path. Require fresh verification of every
        // other temporary register before clearing the pending flag.
        for (unsigned i = 1; i < 5; ++i)
            if (!matches_register(a, d, changes[i].op, changes[i].saved)) return false;
        if (!healthy(a, d) || !off_pose(a, current[0])) return false;
        a->observed_goal = current[0];
        a->returned = current[0];
        a->settings_restored = true;
        a->goal_mirrored = true;
        return true;
    }
    a->restored_goal = current[0];
    a->settings_restored = true;
    a->restored = true;
    return true;
}

// No motion command after a failure. Once enable has been attempted, the
// only emergency command is torque off. The watchdog covers motor bus loss.
static const char *run_gesture(antenna_t *a)
{
    issue_t *d = &a->failure;
    int accel = a->accel > 0 && a->accel < 2 ? a->accel : 2;
    int speed = a->speed > 0 && a->speed < 4 ? a->speed : 4;
    // Drive mode 0 disables torque-on-by-goal-update. Prove that the exact
    // single-turn preload sticks before changing any other RAM setting.
    const change_t changes[5] = {
        {DXL_GOAL, a->goal, a->start}, {DXL_PWM, a->pwm, a->cap},
        {DXL_ACCEL, a->accel, accel}, {DXL_SPEED, a->speed, speed},
        {DXL_WATCHDOG, 0, 15},
    };
    if (!healthy(a, d) || !matches_register(a, d, DXL_MODE, 0x0300) ||
        !matches_register(a, d, DXL_WATCHDOG, 0) || !matches_register(a, d, DXL_GOAL, a->goal)) return "setup";
    a->torque_off = matches_register(a, d, DXL_TORQUE, 0);
    if (!a->torque_off) return "setup";
    a->setup_started = true;
    for (unsigned i = 0; i < 5; ++i) {
        if (!set_register(a, d, changes[i].op, changes[i].applied)) {
            restore_settings(a, changes, i + 1);
            return "setup";
        }
    }
    int32_t pos;
    if (!healthy(a, d) || !matches_register(a, d, DXL_TORQUE, 0) ||
        !matches_register(a, d, DXL_GOAL, a->start) || !matches_register(a, d, DXL_PWM, a->cap) ||
        !matches_register(a, d, DXL_WATCHDOG, 15) || !inspect_register(a, d, DXL_POSITION, a->raw, &pos) ||
        pos < a->raw - (int64_t)2 || pos > a->raw + (int64_t)2) {
        if (!d->reason) report_issue(d, DXL_POSITION, "compare", "unstable", a->raw, pos);
        restore_settings(a, changes, 5);
        return "start_changed";
    }
    a->enable_attempted = true;
    a->torque_off = false;
    const char *failure = "enable";
    if (set_register(a, d, DXL_TORQUE, 1) && guard_antenna(a) && matches_register(a, d, DXL_MODE, 0x0300) &&
        matches_register(a, d, DXL_OFFSET, 0) && matches_register(a, d, DXL_GOAL, a->start) &&
        inspect_register(a, d, DXL_POSITION, a->start, &pos) && pos >= a->start - 3 && pos <= a->start + 3) {
        if (!travel(a, a->target, &a->peak)) failure = "outbound";
        else if (!hold_position(a, false)) failure = "hold";
        else if (!travel(a, a->start, &a->returned)) failure = "return";
        else if (a->id == 18 && !hold_position(a, true)) failure = "return_hold";
        else failure = NULL;
    }
    a->torque_off = set_register(a, &a->cleanup_failure, DXL_TORQUE, 0);
    if (!a->torque_off) {
        pause_ms(500);
        return "torque_off_unverified";
    }
    if (failure) return failure;
    if (!restore_settings(a, changes, 5)) return "restore";
    if (a->goal_mirrored) return "goal_mirrored";
    if (!inspect_register(a, &a->cleanup_failure, DXL_POSITION, a->start, &pos)) return "final_read";
    a->returned = a->id == 18 ? pos : (int32_t)((uint32_t)pos & 4095);
    return a->returned >= a->start - 10 && a->returned <= a->start + 10 ? NULL : "final_position";
}

static const char *request_antenna(antenna_t *a, uint8_t id, int delta, bool live)
{
    *a = (antenna_t){.id = id, .peak = -1, .returned = -1, .restore_goal = -1};
    if (gesture.consumed) return "consumed";
    if (live && (!armed_ms(clock_ms()) || gesture.id != id || gesture.delta != delta)) {
        disarm();
        return "unarmed";
    }
    int approved_start = gesture.start;
    int approved_goal = gesture.goal;
    disarm();
    gesture.consumed = live;
    gesture.id = id;
    const char *error = preflight(a, delta);
    if (error) return error;
    if (!live) {
        gesture.pending = true;
        gesture.delta = delta;
        gesture.start = a->start;
        gesture.goal = a->goal;
        gesture.since = clock_ms();
        return NULL;
    }
    if (a->goal != approved_goal || a->start < approved_start - 3 || a->start > approved_start + 3)
        return "start_changed";
    return run_gesture(a);
}

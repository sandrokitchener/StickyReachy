#include <assert.h>
#include "../main/dxl.h"

static int32_t regs[DXL_ACK];
static unsigned now, writes, fail_write, lose_ack, fail_read, enable_count;
static bool ignore_preload, corrupt_preload, trip_before_cleanup;
static bool lost_link, wrong_start, new_fault, stuck, lose_during_move, watchdog_trip;
static bool captured, stuck_watchdog, drift;
static dxl_operation_t change_on_off;
static int32_t changed_value;
// Recorded ID 17 run: 3908 initial, 3868 command, 3876 outward, 3902 off.
// Count bus activity independently of the receipt's hold counters.
static struct {
    bool active, outward, key_down, timeout, slow, disconnect;
    unsigned reads[DXL_ACK], last_bus, max_gap, first, last, returns, off_attempts;
    dxl_operation_t change;
    int32_t value;
} trace;
static struct {
    int start, leg, timeout_leg, drift_leg, hold_fault_leg, off_shift;
    unsigned began, samples, last_read;
} left;
static int start_ticks(void) { return left.start ? left.start : trace.active ? 3908 : captured ? 3913 : 3909; }
static unsigned clock_ms(void) { return now; }
static void pause_ms(unsigned ms) { now += ms; }
static bool link_present(void)
{
    return !lost_link && !(trace.key_down && trace.reads[DXL_MOVING] >= 5);
}
static const char *query(uint8_t id, dxl_operation_t op, int32_t *value)
{
    assert(id == (left.start ? 18 : 17) && op < DXL_ACK);
    bool holding = trace.outward && trace.reads[DXL_MOVING] >= 2;
    now += holding && trace.slow ? 50 : 3;
    if (left.leg && regs[DXL_TORQUE]) {
        assert(now - left.last_read < 100);
        left.last_read = now;
        // Model a slow 5.6 s traversal, followed by stationary samples.
        if (op == DXL_POSITION) {
            int from = left.leg == 1 ? left.start : left.start + 341;
            unsigned elapsed = now - left.began;
            if (left.leg == left.timeout_leg) elapsed = 0;
            regs[DXL_MOVING] = elapsed < 5600;
            if (regs[DXL_MOVING]) {
                regs[DXL_POSITION] = from + (regs[DXL_GOAL] - from) * (int)elapsed / 5600;
                if (left.leg == left.drift_leg) regs[DXL_POSITION] = left.start + (left.leg == 1 ? 358 : -17);
            } else {
                regs[DXL_POSITION] = regs[DXL_GOAL];
                if (++left.samples == 5 && left.leg == left.hold_fault_leg) regs[DXL_FAULT] = 4;
            }
        }
    }
    if (trace.outward) {
        unsigned gap = now - trace.last_bus;
        if (gap > trace.max_gap) trace.max_gap = gap;
        trace.last_bus = now;
        ++trace.reads[op];
        if (holding && op == DXL_MOVING) {
            if (!trace.first) trace.first = now;
            trace.last = now;
        }
        // Inject only after the two travel samples and three hold samples.
        if (trace.reads[DXL_MOVING] >= 5 && op == DXL_FAULT) {
            if (trace.change != DXL_ACK) regs[trace.change] = trace.value;
            if (trace.timeout) return "timeout";
            if (trace.disconnect) lost_link = true;
        }
    }
    if (lost_link) return "disconnect";
    if (fail_read && writes == fail_read) {
        fail_read = 0;
        if (trip_before_cleanup) regs[DXL_WATCHDOG] = 255;
        return "timeout";
    }
    *value = regs[op];
    return NULL;
}
static const char *send_antenna(uint8_t id, dxl_operation_t op, int32_t value)
{
    uint8_t packet[16];
    assert(dxl_write_antenna(packet, id, op, value) && packet[4] == id);
    assert(id == (left.start ? 18 : 17) && op != DXL_STARTUP);
    if (left.start && regs[DXL_TORQUE]) {
        assert(op == DXL_GOAL || (op == DXL_TORQUE && !value));
        if (op == DXL_GOAL) {
            assert(++left.leg <= 2 && value == left.start + (left.leg == 1 ? 341 : 0));
            left.began = left.last_read = now;
            left.samples = 0;
        } else if (left.off_shift) {
            regs[DXL_GOAL] = regs[DXL_POSITION] = left.start + left.off_shift;
        }
    }
    if (trace.active && op == DXL_TORQUE && !value) {
        ++trace.off_attempts;
        trace.outward = false;
    }
    if (captured && writes >= 9) {
        assert(!regs[DXL_TORQUE] && regs[DXL_MODE] == 0x0300);
        assert(op == DXL_WATCHDOG || op == DXL_SPEED || op == DXL_ACCEL || op == DXL_PWM);
    }
    if (lost_link || ++writes == fail_write) return "tx";
    if (writes == 1) {
        assert(op == DXL_GOAL && value == start_ticks() &&
               !regs[DXL_TORQUE] && regs[DXL_MODE] == 0x0300);
        if (ignore_preload) return NULL;
        if (corrupt_preload) { regs[DXL_GOAL] = 100; return NULL; }
    }
    if (op == DXL_TORQUE && value) {
        ++enable_count;
        assert(regs[DXL_MODE] == 0x0300 && regs[DXL_OFFSET] == 0);
        assert(regs[DXL_WATCHDOG] == 15 && regs[DXL_PWM] <= 698);
        assert(regs[DXL_GOAL] == start_ticks());
        assert(regs[DXL_SPEED] <= 4 && regs[DXL_ACCEL] <= 2);
        regs[DXL_POSITION] = wrong_start ? 100 : regs[DXL_GOAL];
    }
    if (!left.start && regs[DXL_TORQUE] && op == DXL_GOAL) {
        if (trace.active) assert(value == 3908 || value == 3868);
        else if (captured) assert(value == 3913 || value == 3873);
        else assert(value == 3909 || value == 3869 || value == 3949);
        if (new_fault) regs[DXL_FAULT] = 4;
        if (!stuck) regs[DXL_POSITION] = value;
        if (captured) regs[DXL_POSITION] = value == 3873 ? 3880 : 3907;
        if (trace.active) {
            if (value == 3868) {
                assert(!trace.outward && !trace.returns);
                trace.outward = true;
                trace.last_bus = now;
                regs[DXL_POSITION] = 3876;
            } else {
                assert(trace.outward && !trace.returns);
                trace.outward = false;
                ++trace.returns;
                regs[DXL_POSITION] = 3902;
            }
        }
        if (lose_during_move) lost_link = true;
        if (watchdog_trip) regs[DXL_WATCHDOG] = 255;
    }
    if ((op == DXL_PWM && value > 698) || (op == DXL_WATCHDOG && !value))
        assert(regs[DXL_TORQUE] == 0);
    if (!(stuck_watchdog && op == DXL_WATCHDOG && !value)) regs[op] = value;
    if (captured && op == DXL_TORQUE && !value) {
        regs[DXL_GOAL] = regs[DXL_POSITION] = trace.active ? 3902 : 3908;
        if (change_on_off != DXL_ACK) regs[change_on_off] = changed_value;
    }
    if (drift && writes == 10) regs[DXL_POSITION]++;
    return writes == lose_ack ? "timeout" : NULL;
}

#include "../main/antenna.h"

static antenna_t a;
static void reset(void)
{
    memset(regs, 0, sizeof(regs));
    memset(&left, 0, sizeof(left));
    regs[DXL_PING] = 1190 | (53 << 16);
    regs[DXL_MODE] = 0x0300;
    regs[DXL_REPLY_MODE] = 2;
    regs[DXL_MAX] = 4095;
    regs[DXL_SHUTDOWN] = 52;
    regs[DXL_PWM] = 885;
    regs[DXL_GOAL] = 2000;
    regs[DXL_POSITION] = -187;
    regs[DXL_TELEMETRY] = 75 | (30 << 16);
    regs[DXL_FAULT] = 1;
    gesture = (gesture_t){0};
    lost_link = wrong_start = new_fault = stuck = false;
    lose_during_move = watchdog_trip = false;
    now = writes = fail_write = lose_ack = fail_read = enable_count = 0;
    ignore_preload = corrupt_preload = trip_before_cleanup = false;
    captured = drift = stuck_watchdog = false;
    change_on_off = DXL_ACK;
    memset(&trace, 0, sizeof(trace));
    trace.change = DXL_ACK;
}

static void arm(int delta)
{
    assert(!request_antenna(&a, left.start ? 18 : 17, delta, false));
    assert(!writes && a.start == start_ticks() && a.target == a.start + delta);
    for (int i = 0; i < 8; ++i) sample_key(now += 25, false);
    sample_key(now += 25, true);
    sample_key(now += 1500, false);
    assert(armed_ms(now) == 15000);
}

static void arm_captured(void)
{
    reset();
    captured = true;
    regs[DXL_POSITION] = regs[DXL_GOAL] = 3913;
    regs[DXL_TELEMETRY] = 75 | (27 << 16);
    arm(-40);
}

static void check_mirror_cleanup(void)
{
    arm_captured();
    assert(!strcmp(request_antenna(&a, 17, -40, true), "goal_mirrored"));
    assert(a.executed && a.enable_attempted && a.torque_off && gesture.consumed);
    assert(a.peak == 3880 && a.returned == 3908 && a.observed_goal == 3908);
    assert(!a.restored && a.settings_restored && a.goal_mirrored && !a.cleanup_failure.reason);
    assert(writes == 13 && enable_count == 1 && !regs[DXL_TORQUE] && !regs[DXL_WATCHDOG]);
    assert(regs[DXL_PWM] == 885 && !regs[DXL_ACCEL] && !regs[DXL_SPEED]);
    assert(regs[DXL_GOAL] == 3908 && regs[DXL_POSITION] == 3908);
    assert(request_antenna(&a, 17, -40, true) && writes == 13);

    const struct {dxl_operation_t op; int32_t value;} unsafe[] = {
        {DXL_MODE,0x0308}, {DXL_TORQUE,1}, {DXL_SHUTDOWN,0}, {DXL_FAULT,4},
        {DXL_OFFSET,1}, {DXL_MOVING,1}, {DXL_WATCHDOG,255}, {DXL_WATCHDOG,0},
        {DXL_GOAL,99}, {DXL_GOAL,3906}, {DXL_POSITION,3909}, {DXL_PWM,600},
    };
    for (size_t i = 0; i < sizeof(unsafe)/sizeof(*unsafe); ++i) {
        arm_captured();
        change_on_off = unsafe[i].op;
        changed_value = unsafe[i].value;
        assert(request_antenna(&a, 17, -40, true) && writes == 9 && !a.settings_restored);
        assert(!a.goal_mirrored && a.cleanup_failure.reason);
    }
    for (unsigned i = 10; i <= 13; ++i) {
        for (int failure = 0; failure < 3; ++failure) {
            arm_captured();
            if (!failure) fail_write = i;
            if (failure == 1) lose_ack = i;
            if (failure == 2) fail_read = i;
            assert(!strcmp(request_antenna(&a, 17, -40, true), "restore"));
            assert(writes == i && a.torque_off && !a.settings_restored && !a.goal_mirrored);
            assert(a.cleanup_failure.reason && enable_count == 1 && gesture.consumed);
        }
    }
    arm_captured(); stuck_watchdog = true;
    assert(request_antenna(&a, 17, -40, true) && writes == 10 && !a.settings_restored);
    assert(a.cleanup_failure.op == DXL_WATCHDOG && regs[DXL_WATCHDOG] == 15);
    arm_captured(); drift = true;
    assert(request_antenna(&a, 17, -40, true) && writes == 10 && !a.settings_restored);
    assert(a.cleanup_failure.op == DXL_POSITION);
}

static void arm_hold_trace(void)
{
    reset();
    trace.active = captured = true;
    regs[DXL_POSITION] = regs[DXL_GOAL] = 3908;
    regs[DXL_TELEMETRY] = 75 | (26 << 16);
    arm(-40);
    assert(!a.hold_ms && !a.held_samples);
}

static void expect_hold_abort(void)
{
    assert(!strcmp(request_antenna(&a, 17, -40, true), "hold"));
    assert(a.executed && a.peak == 3876 && a.returned == -1 && a.torque_off);
    assert(!a.restored && !a.settings_restored && !a.goal_mirrored && a.failure.reason);
    if (trace.slow) assert(!strcmp(a.failure.reason, "deadline"));
    if (trace.timeout) assert(!strcmp(a.failure.reason, "timeout"));
    if (trace.change != DXL_ACK) assert(a.failure.op == trace.change);
    assert(a.hold_ms < GESTURE_HOLD_MS && a.held_samples >= 3);
    assert(writes == 8 && enable_count == 1 && !trace.returns && trace.off_attempts == 1);
    assert(!regs[DXL_TORQUE] && gesture.consumed);
    assert(!strcmp(request_antenna(&a, 17, -40, true), "consumed") && writes == 8);
}

static void check_monitored_hold(void)
{
    arm_hold_trace();
    assert(!strcmp(request_antenna(&a, 17, -40, true), "goal_mirrored"));
    assert(a.start == 3908 && a.target == 3868 && a.peak == 3876 && a.returned == 3902);
    assert(a.goal_mirrored && a.settings_restored && !a.restored && a.torque_off);
    assert(!regs[DXL_TORQUE] && !regs[DXL_WATCHDOG] && regs[DXL_PWM] == 885);
    assert(!regs[DXL_ACCEL] && !regs[DXL_SPEED] && regs[DXL_GOAL] == 3902);
    assert(GESTURE_HOLD_MS == 1200 && GESTURE_HOLD_DEADLINE_MS == 1500);
    assert(a.hold_ms >= 1200 && a.hold_ms < 1500 && a.hold_ms == trace.last - trace.first);
    assert(a.held_samples >= 10 && a.held_samples == trace.reads[DXL_MOVING] - 2);
    assert(trace.max_gap < 300 && trace.returns == 1 && trace.off_attempts == 1);
    const dxl_operation_t required[] = {
        DXL_FAULT, DXL_TELEMETRY, DXL_TORQUE, DXL_WATCHDOG,
        DXL_PWM, DXL_GOAL, DXL_POSITION, DXL_MOVING,
    };
    for (unsigned i = 0; i < sizeof(required)/sizeof(*required); ++i)
        assert(trace.reads[required[i]] >= a.held_samples);
    assert(writes == 13 && enable_count == 1 && gesture.consumed);
    assert(!strcmp(request_antenna(&a, 17, -40, true), "consumed") && writes == 13);

    const struct { dxl_operation_t op; int32_t value; } unsafe[] = {
        {DXL_FAULT, 4}, {DXL_TELEMETRY, 77 | (26 << 16)}, {DXL_TORQUE, 0},
        {DXL_WATCHDOG, 255}, {DXL_PWM, 885}, {DXL_GOAL, 3867},
        {DXL_MOVING, 1}, {DXL_POSITION, 3877}, {DXL_POSITION, 3859},
    };
    for (unsigned i = 0; i < sizeof(unsafe)/sizeof(*unsafe); ++i) {
        arm_hold_trace();
        trace.change = unsafe[i].op;
        trace.value = unsafe[i].value;
        expect_hold_abort();
        if (trace.change == DXL_WATCHDOG) assert(regs[DXL_WATCHDOG] == 255);
    }
    arm_hold_trace(); trace.timeout = true; expect_hold_abort();
    arm_hold_trace(); trace.key_down = true; expect_hold_abort();
    arm_hold_trace(); trace.slow = true; expect_hold_abort();
    arm_hold_trace(); trace.disconnect = true;
    assert(!strcmp(request_antenna(&a, 17, -40, true), "torque_off_unverified"));
    assert(!a.torque_off && !trace.returns && trace.off_attempts == 1 && writes == 7);
    assert(gesture.consumed && regs[DXL_WATCHDOG] == 15 && regs[DXL_PWM] == 698);
    assert(!strcmp(request_antenna(&a, 17, -40, true), "consumed") && writes == 7);
}

static void left_fixture(int start)
{
    reset();
    left.start = regs[DXL_POSITION] = regs[DXL_GOAL] = start;
}

static void check_left_sweep(void)
{
    for (int start = 56; start <= 100; ++start) {
        left_fixture(start);
        arm(341);
        assert(gesture.id == 18 && a.id == 18 && a.start == start && a.target == start + 341);
        unsigned before = now;
        assert(!request_antenna(&a, 18, 341, true));
        assert(now - before >= 13600 && now - before < 15000);
        assert(left.leg == 2 && a.executed && a.peak == start + 341 && a.returned == start);
        assert(a.hold_ms >= 1200 && a.return_hold_ms >= 1200);
        assert(a.held_samples > 20 && a.return_held_samples > 20);
        assert(a.torque_off && a.settings_restored && a.restored && !a.goal_mirrored);
        assert(!regs[DXL_TORQUE] && !regs[DXL_WATCHDOG] && regs[DXL_GOAL] == start);
        assert(regs[DXL_PWM] == 885 && !regs[DXL_ACCEL] && !regs[DXL_SPEED]);
        assert(enable_count == 1 && writes == 13 && gesture.consumed);
        antenna_t snapshot = {.id = 18};
        assert(!read_settings(&snapshot) && read_health(&snapshot, &snapshot.failure));
        assert(snapshot.raw == start && snapshot.goal == start && snapshot.torque_off);
        assert(request_antenna(&a, 18, 341, true) && writes == 13);
        assert(request_antenna(&a, 17, -40, false) && writes == 13);
    }
    left_fixture(79); arm(341); left.off_shift = 2;
    assert(!strcmp(request_antenna(&a, 18, 341, true), "goal_mirrored"));
    assert(a.returned == 81 && a.goal_mirrored && a.torque_off && a.settings_restored && !a.restored);
    assert(writes == 13 && regs[DXL_GOAL] == 81);
    left_fixture(79); arm(341); left.off_shift = 3;
    assert(!strcmp(request_antenna(&a, 18, 341, true), "restore"));
    assert(writes == 9 && !a.goal_mirrored && !a.settings_restored && a.torque_off);

    for (int leg = 1; leg <= 2; ++leg) {
        for (int failure = 0; failure < 3; ++failure) {
            left_fixture(79); arm(341);
            if (failure == 0) left.timeout_leg = leg;
            if (failure == 1) left.drift_leg = leg;
            if (failure == 2) left.hold_fault_leg = leg;
            const char *error = request_antenna(&a, 18, 341, true);
            assert(!strcmp(error, failure == 2 ? (leg == 1 ? "hold" : "return_hold")
                                               : (leg == 1 ? "outbound" : "return")));
            if (!failure) assert(now - left.began >= 9000 && now - left.began < 9100);
            assert(a.failure.reason && a.torque_off && !a.settings_restored && gesture.consumed);
            assert(left.leg == leg && writes == (unsigned)(7 + leg) && enable_count == 1);
            assert(request_antenna(&a, 18, 341, true) && writes == (unsigned)(7 + leg));
        }
    }
    left_fixture(79);
    assert(request_antenna(&a, 16, 341, false) && !gesture.pending);
    assert(request_antenna(&a, 17, 341, false) && !gesture.pending);
    assert(request_antenna(&a, 18, 40, false) && !gesture.pending);
    assert(request_antenna(&a, 18, -341, false) && !gesture.pending);
    arm(341);
    assert(!strcmp(request_antenna(&a, 17, -40, true), "unarmed") && !writes && !gesture.pending);
    reset(); arm(-40);
    assert(!strcmp(request_antenna(&a, 18, 341, true), "unarmed") && !writes && !gesture.pending);
    const int invalid[] = {55, 101, 4175, -4017};
    for (size_t i = 0; i < sizeof(invalid)/sizeof(*invalid); ++i) {
        left_fixture(invalid[i]);
        assert(request_antenna(&a, 18, 341, false) && !gesture.pending && !writes);
    }
    const struct {dxl_operation_t op; int32_t bad;} hazards[] = {
        {DXL_PING, 1190 | (52 << 16)}, {DXL_GOAL, 78}, {DXL_SPEED, 2},
        {DXL_SPEED, 1}, {DXL_FAULT, 4}, {DXL_MODE, 0x0308}, {DXL_TORQUE, 1},
    };
    for (size_t i = 0; i < sizeof(hazards)/sizeof(*hazards); ++i) {
        left_fixture(79); arm(341);
        regs[hazards[i].op] = hazards[i].bad;
        assert(request_antenna(&a, 18, 341, true) && !writes && gesture.consumed);
    }
}

int main(void)
{
    check_left_sweep();
    check_monitored_hold();
    check_mirror_cleanup();
    (void)dxl_rejection;
    uint8_t packet[16];
    assert(dxl_request(packet, 17, DXL_STARTUP) == 14 && packet[7] == 2 &&
           packet[8] == 60 && packet[10] == 1);
    assert(dxl_request(packet, 18, DXL_STARTUP) == 14 && packet[4] == 18);
    assert(!dxl_request(packet, 16, DXL_STARTUP) && !dxl_write_antenna(packet, 18, DXL_STARTUP, 0));
    reset();
    assert(request_antenna(&a, 17, -40, true) && !writes);
    assert(!request_antenna(&a, 17, -40, false));
    sample_key(now += 100, true); // held at preflight
    sample_key(now += 1500, false);
    assert(!armed_ms(now));
    arm(-40);
    assert(request_antenna(&a, 17, 40, true) && !writes);
    arm(-40);
    now += 15000;
    assert(request_antenna(&a, 17, -40, true) && !writes);

    for (int delta = -40; delta <= 40; delta += 80) {
        reset();
        if (delta > 0) regs[DXL_PWM] = 500;
        arm(delta);
        assert(!request_antenna(&a, 17, delta, true));
        assert(!a.goal_normalized && a.restore_goal == 2000);
        assert(a.executed && a.peak == 3909 + delta && a.returned == 3909);
        assert(a.torque_off && a.restored && gesture.consumed);
        assert(!regs[DXL_TORQUE] && !regs[DXL_WATCHDOG] && regs[DXL_GOAL] == 2000);
        assert(regs[DXL_PWM] == (delta > 0 ? 500 : 885) && !regs[DXL_ACCEL] && !regs[DXL_SPEED]);
        unsigned saved = writes;
        assert(request_antenna(&a, 17, delta, true) && writes == saved);
    }
    // Real ID 17 trace. The controller ACKed 3909 then reported -187 again.
    reset(); regs[DXL_GOAL] = -187; regs[DXL_TELEMETRY] = 75 | (29 << 16);
    arm(-40); ignore_preload = true;
    assert(!strcmp(request_antenna(&a, 17, -40, true), "setup"));
    assert(a.failure.op == DXL_GOAL && !strcmp(a.failure.stage, "compare"));
    assert(a.failure.expected == 3909 && a.failure.actual == -187 && !a.cleanup_failure.reason);
    assert(a.restored && a.restored_goal == -187 && a.torque_off && !a.enable_attempted);
    assert(writes == 1 && !enable_count && !a.executed && gesture.consumed);
    assert(regs[DXL_PWM] == 885 && !regs[DXL_ACCEL] && !regs[DXL_SPEED] && !regs[DXL_WATCHDOG]);
    antenna_t snapshot = {.id = 17};
    assert(!read_settings(&snapshot) && read_health(&snapshot, &snapshot.failure));
    assert(snapshot.firmware_version == 53 && snapshot.goal == -187 && snapshot.torque_off);
    assert(gesture.consumed && writes == 1);
    // A residual tighter cap from an earlier run must never be guessed away.
    reset(); regs[DXL_GOAL] = -187; regs[DXL_PWM] = 698; regs[DXL_ACCEL] = 2; regs[DXL_SPEED] = 4;
    arm(-40); ignore_preload = true;
    assert(request_antenna(&a, 17, -40, true) && writes == 1 && a.restored && !enable_count);
    assert(regs[DXL_PWM] == 698 && regs[DXL_ACCEL] == 2 && regs[DXL_SPEED] == 4);
    reset(); regs[DXL_GOAL] = -187; arm(-40); corrupt_preload = true;
    assert(request_antenna(&a, 17, -40, true) && writes == 1 && !a.restored && !enable_count);
    assert(a.cleanup_failure.op == DXL_GOAL && a.cleanup_failure.actual == 100);
    // A verified canonical readback, unlike the captured mismatch, can pass.
    reset(); regs[DXL_GOAL] = -187;
    arm(-40);
    assert(a.goal == -187 && a.raw == -187 && a.goal_normalized && a.restore_goal == 3909);
    assert(a.cap == 698 && a.target == 3869 && !a.accel && !a.speed);
    assert(!request_antenna(&a, 17, -40, true) && a.torque_off && a.restored && gesture.consumed);
    assert(a.goal == -187 && a.restore_goal == 3909 && a.goal_normalized);
    assert(a.peak == 3869 && a.returned == 3909 && regs[DXL_GOAL] == 3909);
    assert(!regs[DXL_TORQUE] && !regs[DXL_WATCHDOG] && regs[DXL_PWM] == 885);
    reset(); regs[DXL_GOAL] = -187; arm(-40); regs[DXL_GOAL] = 3909;
    assert(request_antenna(&a, 17, -40, true) && !writes);
    reset(); regs[DXL_GOAL] = -188;
    assert(request_antenna(&a, 17, -40, false) && !writes && !gesture.pending);
    reset(); regs[DXL_GOAL] = regs[DXL_POSITION] = -4283;
    assert(request_antenna(&a, 17, -40, false) && !writes && !gesture.pending);
    for (int normalized = 0; normalized <= 1; ++normalized) {
        reset();
        if (normalized) regs[DXL_GOAL] = -187;
        arm(-40);
        assert(!request_antenna(&a, 17, -40, true));
        unsigned steps = writes;
        for (unsigned i = 1; i <= steps; ++i) {
            reset();
            if (normalized) regs[DXL_GOAL] = -187;
            arm(-40);
            fail_write = i;
            assert(request_antenna(&a, 17, -40, true) && gesture.consumed);
            assert(a.failure.reason || a.cleanup_failure.reason);
            if (i <= 5) {
                assert(!enable_count && a.restored && a.torque_off && !regs[DXL_WATCHDOG]);
                assert(regs[DXL_PWM] == 885 && !regs[DXL_ACCEL] && !regs[DXL_SPEED]);
            } else {
                assert(!a.restored && (writes == i || (writes == i+1 && !regs[DXL_TORQUE])));
            }
            reset();
            if (normalized) regs[DXL_GOAL] = -187;
            arm(-40); fail_read = i;
            assert(request_antenna(&a, 17, -40, true) && gesture.consumed);
            assert(a.failure.reason || a.cleanup_failure.reason);
            if (i <= 5) assert(a.restored && !enable_count && a.torque_off);
        }
    }
    for (unsigned i = 1; i <= 5; i++) {
        reset(); arm(-40); lose_ack = i;
        assert(request_antenna(&a, 17, -40, true) && !enable_count && a.restored && a.torque_off);
        assert(!strcmp(a.failure.stage, "write") && !strcmp(a.failure.reason, "timeout"));
        assert(regs[DXL_GOAL] == 2000 && regs[DXL_PWM] == 885 && !regs[DXL_WATCHDOG]);
        assert(!regs[DXL_SPEED] && !regs[DXL_ACCEL]);
    }
    for (unsigned i = 6; i <= 10; ++i) {
        reset(); arm(-40); lose_ack = 5; fail_write = i;
        assert(request_antenna(&a, 17, -40, true) && !enable_count && !a.restored && writes == i);
        assert(!strcmp(a.failure.reason, "timeout") && !strcmp(a.cleanup_failure.reason, "tx"));
    }
    reset(); arm(-40); fail_read = 5; trip_before_cleanup = true;
    assert(request_antenna(&a, 17, -40, true) && !a.restored && !enable_count && writes == 5);
    assert(a.cleanup_failure.op == DXL_WATCHDOG && regs[DXL_WATCHDOG] == 255);
    const struct { dxl_operation_t op; int32_t bad; } hazards[] = {
        {DXL_PING,1200}, {DXL_MODE,0x1000}, {DXL_MODE,0x0308}, {DXL_OFFSET,1},
        {DXL_MIN,100}, {DXL_MAX,4000}, {DXL_SHUTDOWN,0}, {DXL_WATCHDOG,255},
        {DXL_TORQUE,1}, {DXL_REPLY_MODE,1}, {DXL_GOAL,-1}, {DXL_GOAL,4096},
        {DXL_ACCEL,-1}, {DXL_SPEED,32768}, {DXL_POSITION,-2},
        {DXL_POSITION,-100}, {DXL_FAULT,5}, {DXL_TELEMETRY,77|(31<<16)},
        {DXL_TELEMETRY,75|(70<<16)}
    };
    for (size_t i = 0; i < sizeof(hazards)/sizeof(*hazards); ++i) {
        reset();
        arm(-40);
        regs[hazards[i].op] = hazards[i].bad;
        assert(request_antenna(&a, 17, -40, true) && !writes);
    }
    reset(); arm(-40); wrong_start = true;
    assert(request_antenna(&a, 17, -40, true) && !a.executed && a.torque_off);
    reset(); arm(-40); new_fault = true;
    assert(request_antenna(&a, 17, -40, true) && a.torque_off && !a.restored);
    reset(); arm(-40); stuck = true;
    assert(request_antenna(&a, 17, -40, true) && a.torque_off && !a.restored);
    reset(); arm(-40); lost_link = true;
    assert(request_antenna(&a, 17, -40, true) && !writes);
    reset(); arm(-40); lose_during_move = true;
    assert(!strcmp(request_antenna(&a, 17, -40, true), "torque_off_unverified"));
    assert(!a.restored && !a.torque_off && regs[DXL_WATCHDOG] == 15 && regs[DXL_PWM] == 698);
    reset(); arm(-40); watchdog_trip = true;
    assert(request_antenna(&a, 17, -40, true) && a.torque_off && !a.restored && regs[DXL_WATCHDOG] == 255);
    return 0;
}

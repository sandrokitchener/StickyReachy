#include <assert.h>
#include "../main/relay_motion_policy.h"

// Pollen 1.9.0 native controller emulator baseline, in ID order.
static const int32_t pose[9] = {2449,1778,2738,1893,2161,1284,2439,3895,79};
static uint8_t pkt[64];
static uint32_t now;
static motion_feedback_t feedback;
static motion_policy_t policy;

static void seal(size_t n)
{
    pkt[5] = n - 7;
    uint16_t crc = dxl_crc(pkt, n - 2);
    pkt[n - 2] = crc;
    pkt[n - 1] = crc >> 8;
}

static size_t sync_write(unsigned first, unsigned count, bool torque, uint8_t value)
{
    const uint8_t header[] = {255,255,253,0,254,0,0,131,torque ? 64 : 116,0,torque ? 1 : 4,0};
    memcpy(pkt, header, sizeof(header));
    size_t n = sizeof(header);
    for (unsigned i = first; i < first + count; ++i) {
        pkt[n++] = i;
        if (torque) pkt[n++] = value;
        else {
            int32_t ticks = pose[i-10];
            memcpy(pkt+n, &ticks, 4);
            n += 4;
        }
    }
    seal(n + 2);
    return n + 2;
}

static size_t goals(int group)
{
    static const int id[] = {11,10,17,10}, count[] = {6,1,2,9};
    return sync_write(id[group], count[group], false, 0);
}

static size_t torque(uint8_t value) { return sync_write(10, 9, true, value); }

static void classify(void)
{
    for (unsigned first = 10; first <= 18; ++first) {
        for (unsigned count = 1; count <= 19-first; ++count) {
            size_t n = sync_write(first, count, false, 0);
            bool allowed = (first == 10 && count == 1) || (first == 11 && count == 6) ||
                           (first == 17 && count == 2);
#if STICK_LAN_MOTION
            allowed |= first == 10 && count == 9;
#endif
            assert((motion_classify(pkt, n).kind == WRITE_GOAL) == allowed);
            n = sync_write(first, count, true, 1);
            assert((motion_classify(pkt, n).kind == WRITE_ENABLE) == (count == 9));
        }
    }
    static const int32_t lo[] = {0,1502,1138,1502,1138,1252,1138,0,0};
    static const int32_t hi[] = {4095,2958,2844,2958,2594,2958,2594,4095,4095};
    int groups = 3;
#if STICK_LAN_MOTION
    ++groups;
#endif
    for (int group = 0; group < groups; ++group) {
        size_t n = goals(group);
        assert(motion_classify(pkt, n).group == group);
        for (size_t j = 12; j < n - 2; j += 5) {
            unsigned idx = pkt[j] - 10;
            const int32_t bounds[] = {lo[idx],hi[idx],lo[idx]-1,hi[idx]+1,-1,INT32_MIN,INT32_MAX};
            for (size_t i = 0; i < sizeof(bounds)/sizeof(*bounds); ++i) {
                memcpy(pkt + j + 1, &bounds[i], 4);
                seal(n);
                assert((motion_classify(pkt, n).kind == WRITE_GOAL) == (i < 2));
            }
            goals(group);
            ++pkt[j]; // Wrong, missing, duplicated or out-of-group ID.
            seal(n);
            assert(motion_classify(pkt, n).kind == WRITE_INVALID);
            goals(group);
        }
        for (unsigned i = 0; i < 256; ++i) {
            pkt[8] = 116;
            pkt[7] = i;
            seal(n);
            assert((motion_classify(pkt, n).kind == WRITE_GOAL) == (i == 0x83));
            pkt[7] = 0x83;
            pkt[8] = i;
            seal(n);
            assert((motion_classify(pkt, n).kind == WRITE_GOAL) == (i == 116));
        }
        goals(group);
        pkt[n-1] ^= 1;
        assert(motion_classify(pkt, n).kind == WRITE_INVALID);
        for (size_t i = 0; i < n; ++i) assert(motion_classify(pkt, i).kind == WRITE_INVALID);
    }
    for (unsigned i = 0; i < 256; ++i) {
        size_t n = torque(i);
        assert(motion_classify(pkt, n).kind == (i == 0 ? WRITE_DISABLE :
                                                i == 1 ? WRITE_ENABLE : WRITE_INVALID));
    }
    const unsigned changes[] = {0,3,4,5,6,7,8,9,10,11,12,13,28,29};
    for (unsigned i = 0; i < sizeof(changes)/sizeof(*changes); ++i) {
        size_t n = torque(1);
        pkt[changes[i]] ^= 1;
        if (changes[i] != 5) seal(n);
        assert(motion_classify(pkt, n).kind == WRITE_INVALID);
    }
    size_t n = dxl_write_antenna(pkt, 18, DXL_GOAL, 420);
    assert(!motion_classify(pkt, n).kind); // No unicast or raw write exception.
}

// Policy-only fixtures assume successful, immediate delivery.
static motion_decision_t motion_decide(motion_policy_t *s, uint32_t at, motion_stamp_t stamp,
                                       const uint8_t *p, size_t n, const motion_feedback_t *f)
{
    uint8_t groups = 0;
    motion_decision_t d = motion_decide_checked(s, at, stamp, p, n, f, NULL, &groups);
    if (d == MOTION_POSITION || d == MOTION_ENABLE) motion_delivered(s, groups, stamp.issued_ms);
    return d;
}

static motion_decision_t issue(size_t n)
{
    motion_stamp_t stamp = {policy.session, policy.sequence + 1, now};
    return motion_decide(&policy, now, stamp, pkt, n, &feedback);
}

static void reset(uint32_t start)
{
    now = start;
    policy = (motion_policy_t){0};
    feedback = (motion_feedback_t){.verified = true};
    memcpy(feedback.present, pose, sizeof(pose));
    memcpy(feedback.goal, pose, sizeof(pose));
    assert(motion_open(&policy, 100, now));
}

static void arm(uint32_t start)
{
    reset(start);
    motion_key(&policy, now += 200, false);
    motion_key(&policy, now += 20, true);
    motion_key(&policy, now += 1500, false);
    assert(policy.phase == MOTION_ARMED);
}

static void preload(void)
{
    for (int group = 0; group < 3; ++group) {
        now += 2;
        assert(issue(goals(group)) == MOTION_PRELOAD);
    }
    assert(policy.preloaded == 7 && policy.phase == MOTION_PRELOADING);
}

static void active(uint32_t start)
{
    arm(start);
    preload();
    assert(issue(torque(1)) == MOTION_ENABLE);
    memset(feedback.torque, 1, sizeof(feedback.torque));
    motion_confirm_enabled(&policy, now, &feedback);
    assert(policy.phase == MOTION_ACTIVE);
}

static void check_guards(void)
{
    reset(0);
    motion_key(&policy, now += 500, true);
    motion_key(&policy, now += 1500, false);
    assert(policy.phase != MOTION_ARMED && issue(goals(0)) == MOTION_REQUIRE_OFF);
    reset(0);
    motion_key(&policy, now += 200, false);
    motion_key(&policy, now += 20, true);
    motion_key(&policy, now += 999, false);
    assert(policy.phase != MOTION_ARMED);
    arm(0);
    now += MOTION_ARM_MS;
    assert(motion_poll(&policy, now, true) == MOTION_BLOCK && policy.phase == MOTION_WAIT_RELEASE);
    assert(issue(dxl_request(pkt, 10, DXL_POSITION)) == MOTION_READ);
    assert(issue(goals(0)) == MOTION_REQUIRE_OFF); // No stale authorization.
    arm(0);
    motion_key(&policy, now += MOTION_ARM_MS, true);
    motion_key(&policy, now += 1300, false);
    assert(policy.phase != MOTION_ARMED);
    motion_key(&policy, now += 250, false);
    motion_key(&policy, now += 30, true);
    motion_key(&policy, now += 1300, false);
    assert(policy.phase == MOTION_ARMED && issue(goals(0)) == MOTION_PRELOAD);
    arm(0);
    assert(issue(torque(1)) == MOTION_REQUIRE_OFF);
    arm(0);
    assert(issue(goals(0)) == MOTION_PRELOAD && issue(torque(1)) == MOTION_REQUIRE_OFF);
    arm(0);
    size_t n = goals(0);
    pkt[13]+=2; seal(n);
    assert(issue(n) == MOTION_REQUIRE_OFF);
    arm(0);
    feedback.torque[8] = 1;
    assert(issue(goals(1)) == MOTION_REQUIRE_OFF);
    arm(0);
    feedback.present[3] = -187;
    assert(issue(goals(0)) == MOTION_REQUIRE_OFF);
    arm(0);
    assert(issue(goals(1)) == MOTION_PRELOAD && issue(goals(1)) == MOTION_REQUIRE_OFF);
    arm(0); preload(); feedback.goal[8] += 2;
    assert(issue(torque(1)) == MOTION_REQUIRE_OFF);
    arm(0); preload(); feedback.verified = false;
    assert(issue(torque(1)) == MOTION_REQUIRE_OFF);
    arm(0); preload(); now += MOTION_LEASE_MS;
    assert(issue(torque(1)) == MOTION_REQUIRE_OFF);
    arm(0); preload();
    assert(issue(torque(1)) == MOTION_ENABLE && issue(goals(1)) == MOTION_REQUIRE_OFF);
    arm(0); preload();
    assert(issue(torque(1)) == MOTION_ENABLE);
    assert(motion_confirm_enabled(&policy, now, &feedback) == MOTION_REQUIRE_OFF);
    active(0);
    assert(issue(torque(1)) == MOTION_REQUIRE_OFF);
    active(0);
    assert(motion_key(&policy, now, true) == MOTION_REQUIRE_OFF);
    active(0);
    assert(motion_poll(&policy, now, false) == MOTION_REQUIRE_OFF);
    active(0);
    assert(issue(torque(0)) == MOTION_REQUIRE_OFF);
    assert(!motion_confirm_off(&policy, &feedback) && !motion_open(&policy, 101, now));
    memset(feedback.torque, 0, sizeof(feedback.torque));
    feedback.verified = false;
    assert(!motion_confirm_off(&policy, &feedback));
    feedback.verified = true;
    assert(motion_confirm_off(&policy, &feedback));
    assert(!motion_open(&policy, 100, now) && motion_open(&policy, 101, now));
    assert(issue(goals(1)) == MOTION_REQUIRE_OFF); // Fresh physical arm required.
}

static void check_lease(void)
{
#if STICK_LAN_MOTION
    arm(0);
    assert(issue(goals(3)) == MOTION_PRELOAD && policy.preloaded == MOTION_ALL);
    assert(issue(torque(1)) == MOTION_ENABLE);
    arm(0);
    assert(issue(goals(1)) == MOTION_PRELOAD && issue(goals(3)) == MOTION_REQUIRE_OFF);
    arm(0);
    assert(issue(goals(3)) == MOTION_PRELOAD && issue(goals(1)) == MOTION_REQUIRE_OFF);
    arm(0);
    size_t full = goals(3);
    pkt[53] += 2; seal(full);
    assert(issue(full) == MOTION_REQUIRE_OFF);
#endif
    active(UINT32_MAX-1800); // Wrap during the stream.
    for (int tick = 0; tick < 100; ++tick) {
        now += 20;
        for (int group = 0; group < 3; ++group) {
            size_t n = goals(group);
            pkt[13] += tick % 5;
            seal(n);
            assert(issue(n) == MOTION_POSITION);
        }
    }
    for (int i = 0; i < 149; ++i) {
        ++now;
        assert(issue(dxl_request(pkt, 10, DXL_POSITION)) == MOTION_READ);
    }
    assert(motion_poll(&policy, ++now, true) == MOTION_REQUIRE_OFF);
    assert(issue(goals(1)) == MOTION_REQUIRE_OFF);
    active(0);
    now += 149;
    assert(issue(goals(0)) == MOTION_POSITION && issue(goals(1)) == MOTION_POSITION);
    assert(issue(goals(0)) == MOTION_POSITION);
    assert(motion_poll(&policy, ++now, true) == MOTION_REQUIRE_OFF); // Antennas stale.
    active(0);
    now += 35;
    const motion_stamp_t bad[] = {
        {99,5,now}, {101,5,now}, {100,4,now}, {100,6,now}, {100,0,now},
        {100,5,now-50}, {100,5,now+1}, {100,5,now-36},
    };
    for (unsigned i = 0; i < sizeof(bad)/sizeof(*bad); ++i) {
        active(0); now += 35;
        size_t n = goals(0);
        assert(motion_decide(&policy, now, bad[i], pkt, n, &feedback) == MOTION_REQUIRE_OFF);
    }
    active(0);
    size_t n = goals(0);
    motion_stamp_t valid = {100,5,now};
    assert(motion_decide(&policy, now, valid, pkt, n, &feedback) == MOTION_POSITION);
    assert(motion_decide(&policy, now, valid, pkt, n, &feedback) == MOTION_REQUIRE_OFF);
}

int main(void)
{
    (void)dxl_rejection;
    (void)relay_status;
    (void)relay_receive;
    (void)relay_auth;
    classify();
    check_guards();
    check_lease();
    return 0;
}

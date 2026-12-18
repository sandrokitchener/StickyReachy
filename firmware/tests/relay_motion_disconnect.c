/* Host-only regressions for the exact firmware policy; no hardware access. */
#define main baseline_policy_main
#include "relay_motion_policy.c"
#undef main

static void disconnect_latches_off(void)
{
    for (int stage = 0; stage < 4; ++stage) {
        arm(0);
        if (stage >= 1) preload();
        if (stage >= 2) assert(issue(torque(1)) == MOTION_ENABLE);
        if (stage == 3) {
            memset(feedback.torque, 1, sizeof(feedback.torque));
            assert(motion_confirm_enabled(&policy, now, &feedback) == MOTION_BLOCK);
            assert(policy.phase == MOTION_ACTIVE);
        }
        assert(motion_poll(&policy, now + 1, false) == MOTION_REQUIRE_OFF);
        assert(!motion_open(&policy, 101, now + 2));
        feedback.verified = false;
        assert(!motion_confirm_off(&policy, &feedback));
        feedback.verified = true;
        feedback.torque[8] = 1;
        assert(!motion_confirm_off(&policy, &feedback));
        memset(feedback.torque, 0, sizeof(feedback.torque));
        assert(motion_confirm_off(&policy, &feedback));
        assert(!motion_open(&policy, 100, now + 3));
        assert(motion_open(&policy, 101, now + 3));
        assert(policy.phase == MOTION_WAIT_RELEASE);
    }
}

static void stale_session_and_replay_fail_closed(void)
{
    active(0);
    size_t n = goals(0);
    motion_stamp_t old = {policy.session, policy.sequence + 1, now};
    assert(motion_poll(&policy, now + 1, false) == MOTION_REQUIRE_OFF);
    memset(feedback.torque, 0, sizeof(feedback.torque));
    assert(motion_confirm_off(&policy, &feedback));
    assert(motion_open(&policy, 101, now + 2));
    assert(motion_decide(&policy, now + 3, old, pkt, n, &feedback) == MOTION_REQUIRE_OFF);
    assert(!motion_open(&policy, 102, now + 4));

    active(0);
    n = goals(0);
    motion_stamp_t fresh = {policy.session, policy.sequence + 1, now};
    assert(motion_decide(&policy, now, fresh, pkt, n, &feedback) == MOTION_POSITION);
    assert(motion_decide(&policy, now, fresh, pkt, n, &feedback) == MOTION_REQUIRE_OFF);
}

int main(void)
{
    baseline_policy_main();
    disconnect_latches_off();
    stale_session_and_replay_fail_closed();
    return 0;
}

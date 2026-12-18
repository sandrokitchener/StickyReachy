// Exercise STA generation events through the supervisor and the same dispatch
// gate as motion_usb. No real Wi-Fi, time source, USB or servo is involved.
#define main baseline_engine_main
#include "motion_engine.c"
#undef main
#include "../main/lan_state.h"
#include "../main/motion_supervision.h"

static motion_engine_t e;
static motion_link_t bound, current;
static lan_state_t link;
static fake_t servo;
static unsigned commands, feedback_reads;
static bool unplug_after_off;

static int dispatch(void *ctx, const uint8_t *packet, size_t n, uint8_t *out, size_t cap)
{
    if (!motion_usb_allowed(&e, bound, current, false)) return -1;
    assert(!e.online && e.policy.phase == MOTION_STOPPING);
    if (packet[7] == 0x83) {
        assert(packet[8] == 64 || packet[8] == 98 || packet[8] == 100);
        if (packet[8] == 64) {
            assert(!commands && n == 32);
            for (int i = 0; i < 9; ++i) {
                assert(packet[12+2*i] == 10+i && !packet[13+2*i]);
            }
            if (unplug_after_off) current.usb++;
        }
        ++commands;
    } else if (packet[8] == 64) ++feedback_reads;
    return bus(ctx, packet, n, out, cap);
}

static void update(enum lan_change event, uint32_t ip)
{
    link = lan_update(link, event, ip);
    current.ap = link.generation;
}

static void start(void)
{
    servo = (fake_t){.now = 500};
    e = active(&servo);
    e.bus = dispatch;
    commands = feedback_reads = 0;
    unplug_after_off = false;
    current = (motion_link_t){.usb = 7, .usb_ready = true};
    update(LAN_JOIN, 0);
    update(LAN_GOT_IP, 123);
    bound = current;
    assert(motion_usb_allowed(&e, bound, current, false));
    assert(!motion_off_confirmed(&e, bound, current));
}

static void stopped(void)
{
    assert(!motion_tick(&e, bound, current, false));
    assert(!e.online && e.policy.phase == MOTION_IDLE);
    assert(servo.off_writes == 1 && commands == 3 && feedback_reads >= 2);
    assert(!servo.watchdog && servo.pwm == 885);
    assert(motion_off_confirmed(&e, bound, current));
    assert(!motion_tick(&e, bound, current, false) && commands == 3);
    assert(!engine_open(&e, 11, dispatch, fake_clock, &servo)); // replay
    assert(engine_open(&e, 12, dispatch, fake_clock, &servo));
    assert(e.policy.phase == MOTION_WAIT_RELEASE && !motion_off_confirmed(&e, bound, current));
}

static void latched(void)
{
    assert(!motion_tick(&e, bound, current, false));
    assert(!e.online && e.policy.phase == MOTION_STOPPING);
    assert(!motion_off_confirmed(&e, bound, current));
    assert(!engine_open(&e, 12, dispatch, fake_clock, &servo));
    unsigned before = commands;
    assert(!motion_tick(&e, bound, current, false) && commands == before);
}

int main(void)
{
    start(); update(LAN_LEAVE, 0); stopped();
    start(); update(LAN_LOST_IP, 0); stopped();
    start(); update(LAN_GOT_IP, 456); stopped();
    start(); update(LAN_GOT_IP, 123); stopped(); // duplicate DHCP lease
    start(); update(LAN_LEAVE, 0); update(LAN_JOIN, 0); update(LAN_GOT_IP, 123);
    assert(!motion_usb_allowed(&e, bound, current, false));
    stopped(); // even if reassociation completed before supervisor tick
    start(); servo.now += MOTION_LEASE_MS; stopped(); // PC drops, Stick stays on LAN
    start(); update(LAN_LEAVE, 0); current.usb++; latched(); assert(!commands);
    start(); update(LAN_LEAVE, 0); current.usb_ready = false; latched(); assert(!commands);
    start(); update(LAN_LEAVE, 0); unplug_after_off = true; latched(); assert(commands == 1);
    start(); update(LAN_LEAVE, 0); servo.fail_off = true; latched(); assert(!feedback_reads);
    start(); update(LAN_LEAVE, 0); servo.bad_off = true; latched(); assert(commands == 1);
    start(); update(LAN_LEAVE, 0); servo.tripped = true; latched();
    assert(commands == 1 && e.off_verified); // partial cleanup must not report success
    return 0;
}

#pragma once
#include "esp_event.h"
#include "esp_random.h"
#include "mbedtls/md.h"
#if STICK_PAIRED
// Loaded from the dedicated configuration partition before networking starts.
#elif STICK_LAN && STICK_LAN_CHECK
#define STICK_MOTION_TOKEN "compile-only-motion-00000000000000000000000000000000"
#else
#include "../.pio/motion_credential.h"
#endif
#include "motion_wire.h"
#include "motion_supervision.h"

_Static_assert(sizeof(STICK_MOTION_TOKEN) >= 33 && sizeof(STICK_MOTION_TOKEN) <= 129,
               "A separate private motion key is required");

// All engine state is serialized by bus. Only the Wi-Fi event loop updates
// association. Odd means connected. Any leave/rejoin changes the generation.
#if STICK_LOCAL_LOOP
static playout_t playout;
static motion_engine_t engine = {.playout = &playout};
#else
static motion_engine_t engine;
#endif
static motion_link_t bound_link;
#if STICK_LAN_MOTION
static atomic_uint motion_late_reads, motion_late_goals;
#endif

#if !STICK_LAN
static atomic_uint association;

static void motion_ap_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == WIFI_EVENT_AP_STACONNECTED || id == WIFI_EVENT_AP_STADISCONNECTED ||
        id == WIFI_EVENT_AP_STOP) {
        association = motion_association(association, id == WIFI_EVENT_AP_STACONNECTED);
    }
}

#endif

static bool motion_mac(void *ctx, const uint8_t *data, size_t n, uint8_t out[32])
{
    // One context per TCP worker session. Reset the keyed hash for each
    // independent tag, including the challenge. Never reuse packet data.
    return !mbedtls_md_hmac_reset(ctx) &&
           !mbedtls_md_hmac_update(ctx, data, n) &&
           !mbedtls_md_hmac_finish(ctx, out);
}

static uint32_t motion_time(void *ctx) { return clock_ms(); }

static motion_link_t current_link(void)
{
#if STICK_LAN
    return (motion_link_t){serial_epoch, lan_snapshot().generation, serial && !disconnected};
#else
    return (motion_link_t){serial_epoch, association, serial && !disconnected};
#endif
}

// Retain the first cause in an authenticated session, even if local cleanup
// or a later socket read also fails. Only the bus owner accesses this record.
// Never store frame payloads, challenge bytes, MACs or credential material.
typedef struct {
    const char *stage; // internal fixed ASCII literals only
    uint32_t at_ms, sequence, elapsed_ms;
    int opcode, address, response_index;
    enable_check_t enable;
} motion_failure_t;
static motion_failure_t motion_failure;
static bool failure_recorded;
static uint32_t command_sequence;

static int motion_failed(const char *stage, uint32_t seq, const uint8_t *p, size_t n,
                         int index, uint32_t elapsed)
{
#if STICK_LOCAL_LOOP
    if (playout.dispatch_sequence) seq = playout.dispatch_sequence;
#endif
    if (!failure_recorded) {
        int op = p && n >= 10 ? (int)p[7] : -1;
        motion_failure = (motion_failure_t){
            .stage = stage, .at_ms = clock_ms(), .sequence = seq, .elapsed_ms = elapsed,
            .opcode = op, .address = (op == 2 || op == 0x82 || op == 0x83) && n >= 14 ? p[8] : -1,
            .response_index = index, .enable = engine.enable,
        };
        if (engine.enable.check && !engine.enable.failed)
            motion_failure.enable.age_ms = motion_failure.at_ms - engine.enable.issued_ms;
        failure_recorded = true;
    }
    return -1;
}

enum { MOTION_FAILURE_SIZE = 320 };
static void motion_failure_json(char out[MOTION_FAILURE_SIZE], const motion_failure_t *f)
{
    if (!f->stage) {
        strcpy(out, "null");
        return;
    }
    char detail[136] = "";
    if (f->enable.check) {
        char id[12] = "null", delta[12] = "null";
        if (f->enable.mismatch_id) snprintf(id, sizeof(id), "%u", (unsigned)f->enable.mismatch_id);
        if (f->enable.have_delta) snprintf(delta, sizeof(delta), "%d", (int)f->enable.delta_ticks);
        int n = snprintf(detail, sizeof(detail),
                         ",\"enable_check\":\"%.20s\",\"enable_age_ms\":%u,"
                         "\"mismatch_id\":%s,\"delta_ticks\":%s",
                         f->enable.check, (unsigned)f->enable.age_ms, id, delta);
        if (n < 0 || (size_t)n >= sizeof(detail)) detail[0] = 0;
    }
    int count = snprintf(out, MOTION_FAILURE_SIZE,
        "{\"stage\":\"%.24s\",\"at_ms\":%u,\"sequence\":%u,\"opcode\":%d,"
        "\"address\":%d,\"response_index\":%d,\"elapsed_ms\":%u%s}",
        f->stage, (unsigned)f->at_ms, (unsigned)f->sequence, f->opcode, f->address,
        f->response_index, (unsigned)f->elapsed_ms, detail);
    if (count < 0 || count >= MOTION_FAILURE_SIZE) strcpy(out, "null");
}

// Classify only after wire_verify has rejected the frame. It clears its
// state on rejection, so the next expected sequence is supplied separately.
static const char *wire_rejection(uint32_t expected, uint32_t received, uint32_t age)
{
    if (!received || received != expected) return "wire_sequence";
    if (age >= MOTION_FRAME_MS) return age > INT32_MAX ? "wire_future" : "wire_expired";
    return "wire_auth";
}

typedef struct { TickType_t start; bool timed_out; } motion_rx_t;

static bool motion_rx(void *ctx, uint8_t *dst, size_t n)
{
    motion_rx_t *wait = ctx;
    while (n--) {
        TickType_t elapsed = xTaskGetTickCount() - wait->start;
        if (disconnected || elapsed >= pdMS_TO_TICKS(15) ||
            !xQueueReceive(rx, dst++, pdMS_TO_TICKS(15) - elapsed)) {
            wait->timed_out = true;
            return false;
        }
    }
    return !disconnected;
}

// Called only by the engine under the bus lock. During a stop, local off
// and verified scalar rollback can still use the same USB handle after the
// client leaves. Never send a queued command to a newly enumerated device.
static int motion_usb(void *ctx, const uint8_t *packet, size_t n, uint8_t *train, size_t capacity)
{
    relay_read_t req;
    bool read = relay_read_request(packet, n, &req);
    if (!read && (n < 16 || n > MOTION_POSE_BYTES || packet[4] != 254 || packet[7] != 0x83 ||
                  !relay_frame(packet, n)))
        return motion_failed("usb_packet", command_sequence, packet, n, -1, 0);
    if (read && (!train || capacity < req.count * RELAY_STATUS_MAX))
        return motion_failed("usb_capacity", command_sequence, packet, n, -1, 0);
    xQueueReset(rx);
    motion_link_t link=current_link();
#if STICK_LOCAL_LOOP
    // If Wi-Fi changes during dispatch, skip the write. USB and key
    // failures still take the normal stop path.
    if (!read && packet[8]==116 && engine.policy.hold_on_gap &&
        engine.policy.phase==MOTION_ACTIVE && gpio_get_level(GPIO_NUM_11) &&
        link.usb_ready && link.usb==bound_link.usb && !motion_attached(bound_link,link))
        return MOTION_USB_LATE;
#endif
    if (!motion_usb_allowed(&engine, bound_link, link, !gpio_get_level(GPIO_NUM_11)))
        return motion_failed("usb_guard", command_sequence, packet, n, -1, 0);
    // Last check at the physical dispatch boundary, after preparation and
    // feedback. The lease clock alone is too permissive for an enable.
    uint32_t sent = clock_ms();
    if (!read && packet[8] == 64 && packet[13] &&
        (!engine.online || engine.policy.phase != MOTION_ENABLING ||
         sent - engine.enable.issued_ms >= MOTION_FRAME_MS))
        return motion_failed("enable_guard", command_sequence, packet, n, -1, sent - engine.enable.issued_ms);
#if STICK_LAN_MOTION
    if (engine.forwarding && sent - engine.forward_issued >= MOTION_FRAME_MS) {
        if (!read && engine.policy.phase == MOTION_ACTIVE && packet[8] == 116)
            return MOTION_USB_LATE;
        if (read && motion_skippable(packet, n, sent - engine.forward_issued,
                                     motion_read_retry_limit(engine.policy.phase)))
            return MOTION_USB_LATE;
        return motion_failed("dispatch_expired", command_sequence, packet, n, -1,
                             sent - engine.forward_issued);
    }
#endif
    esp_err_t result = cdc_acm_host_data_tx_blocking(serial, packet, n, 12);
    if (result != ESP_OK || disconnected)
        return motion_failed(disconnected ? "usb_disconnect" :
                             result == ESP_ERR_TIMEOUT ? "usb_tx_timeout" : "usb_tx_error",
                             command_sequence, packet, n, -1, clock_ms() - sent);
    if (!read) return 0;
    motion_rx_t wait = {.start = xTaskGetTickCount()};
    size_t used = 0;
    for (unsigned i = 0; i < req.count; ++i) {
        size_t len = relay_receive(motion_rx, &wait, train + used, RELAY_STATUS_MAX);
        if (!relay_status(train + used, len, &req, i))
            return motion_failed(disconnected ? "usb_disconnect" :
                                 wait.timed_out ? "usb_rx_timeout" : "usb_rx_malformed",
                                 command_sequence, packet, n, (int)i,
                                 (xTaskGetTickCount() - wait.start) * portTICK_PERIOD_MS);
        used += len;
    }
    if (disconnected)
        return motion_failed("usb_disconnect", command_sequence, packet, n, -1, clock_ms() - sent);
    return (int)used;
}

// Higher priority than the TCP worker. No network operation holds this lock.
// A stalled reader, partial TCP frame or blocked send cannot renew the lease.
static void motion_supervisor(void *arg)
{
    bool cleanup_pressed=false;
    for (;;) {
        xSemaphoreTake(bus, portMAX_DELAY);
        bool down = !gpio_get_level(GPIO_NUM_11);
        if (down && (engine.fault_latched || (engine.cleanup_pending && !cleanup_pressed))) {
            engine_emergency_stop(&engine);
        } else if (engine.online) {
            motion_link_t current = current_link();
            if (!motion_tick(&engine, bound_link, current, down)) {
                motion_failed(!motion_attached(bound_link, current) ? "link" :
                              down ? "key" : "supervisor", engine.policy.sequence, NULL, 0, -1, 0);
            }
        }
        cleanup_pressed=down;
        xSemaphoreGive(bus);
        pause_ms(5);
    }
}

#if STICK_LAN
static void motion_run(int fd, mbedtls_md_context_t *mac, lan_state_t link)
#else
static void motion_run(int fd, mbedtls_md_context_t *mac)
#endif
{
    static uint64_t generation;
    const int yes = 1;
    const struct timeval timeout = {.tv_sec = 2};
    uint8_t hello[sizeof(MOTION_HELLO)-1], nonce[16], auth[WIRE_TAG];
#if STICK_LAN
    // Bind before reading even the hello, so a queued or stalled TCP
    // handshake cannot survive a reassociation or USB reconnection.
    if (!lan_client(fd, link) || !xSemaphoreTake(bus, pdMS_TO_TICKS(250))) return;
    const motion_link_t accepted = current_link();
    xSemaphoreGive(bus);
    if (accepted.ap != link.generation || !accepted.usb_ready) return;
#endif
    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes)) ||
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) ||
        !relay_socket_read(&fd, hello, sizeof(hello))) return;
    bool local=false;
#if STICK_LOCAL_LOOP
    static uint8_t owner[16];
    bool resume=!memcmp(hello,RESUME_HELLO,sizeof hello);
    bool hold=resume || !memcmp(hello,HOLD_HELLO,sizeof hello);
#endif
#if STICK_LOCAL_LOOP
    local = hold || !memcmp(hello,LOCAL_HELLO,sizeof hello);
#endif
    if (!local && memcmp(hello,MOTION_HELLO,sizeof hello)) return;
#if STICK_LAN
    const unsigned ap = link.generation;
    if (lan_snapshot().generation != ap) return;
#else
    const unsigned ap = atomic_load(&association);
#endif
    if (!(ap & 1u) || generation == UINT64_MAX) return;
    esp_fill_random(nonce, sizeof(nonce)); // Wi-Fi is running and a station is associated.
    motion_wire_t wire;
    wire_begin(&wire, ++generation, nonce, clock_ms(), motion_mac, mac);
    wire.local=local;
#if STICK_LOCAL_LOOP
    wire.hold=hold;
    if (resume) wire.resume_owner=owner;
#endif
    if (!relay_socket_send(fd, wire.challenge, sizeof(wire.challenge)) ||
        !relay_socket_read(&fd, auth, sizeof(auth)) || !wire_auth(&wire, auth)) return;
    xSemaphoreTake(bus, portMAX_DELAY);
    motion_link_t current = current_link();
#if STICK_LAN
    bool ok = motion_attached(accepted, current) &&
#else
    bool ok = current.ap == ap && current.usb_ready &&
#endif
#if STICK_LOCAL_LOOP
              (resume ? motion_resume(&engine,bound_link,current,generation,!gpio_get_level(GPIO_NUM_11)) :
                       engine_open(&engine,generation,motion_usb,motion_time,NULL));
#else
              engine_open(&engine, generation, motion_usb, motion_time, NULL);
#endif
    if (ok) {
        bound_link = current;
#if STICK_LOCAL_LOOP
        playout.local=local;
        engine.policy.hold_on_gap=hold;
        if (hold && !resume) memcpy(owner,nonce,sizeof owner);
        if (resume) engine.policy.since=wire_u32(wire.challenge+16);
#endif
        motion_failure = (motion_failure_t){0};
        failure_recorded = false;
        command_sequence = 0;
    }
    xSemaphoreGive(bus);
    if (!ok) {
#if STICK_LOCAL_LOOP
        if (resume) relay_socket_send(fd,"OFF",3);
#endif
        return;
    }

    uint8_t frame[WIRE_MAX], reply[1+RELAY_TRAIN_MAX] = {6};
    const char *stage = "wire_send";
    uint32_t started = clock_ms(), seq = 0;
    ok = relay_socket_send(fd, "OK\n", 3);
    while (ok) {
        stage = "wire_header";
        started = clock_ms();
        seq = wire.sequence + 1;
        if (!relay_socket_read(&fd, frame, WIRE_HEADER)) break;
        stage = "wire_size";
        if (frame[1] || frame[0] < 10 || frame[0] > WIRE_PACKET) break;
        size_t n = WIRE_HEADER + frame[0] + WIRE_TAG;
        stage = "wire_payload";
        started = clock_ms();
        if (!relay_socket_read(&fd, frame+WIRE_HEADER, n-WIRE_HEADER)) break;
        motion_stamp_t stamp;
        uint32_t checked = clock_ms();
        if (!wire_verify(&wire, checked, frame, n, &stamp)) {
            started = wire_u32(frame+6);
            stage = wire_rejection(seq, wire_u32(frame+2), checked - started);
            break;
        }
        xSemaphoreTake(bus, portMAX_DELAY);
        int count = -1;
        reply[0] = 0x06;
        stage = "link";
        started = stamp.issued_ms;
#if STICK_LOCAL_LOOP
        if (hold && engine.online && engine.policy.phase==MOTION_ACTIVE &&
            !motion_attached(bound_link,current_link())) {
            xSemaphoreGive(bus);
            break;
        }
#endif
        if (engine.online && motion_attached(bound_link, current_link())) {
            command_sequence = stamp.sequence;
            uint32_t dispatch = clock_ms();
            stage = dispatch - started >= MOTION_FRAME_MS ? "dispatch_expired" : "policy";
            count = engine_process(&engine, stamp, frame + WIRE_HEADER, frame[0],
                                   reply + 1, RELAY_TRAIN_MAX);
        }
#if STICK_LAN_MOTION
        if (count == MOTION_READ_DROPPED || count == MOTION_GOAL_DROPPED) {
            // Nothing was transmitted. Recheck USB, station, key and all
            // leases before reporting a discarded command.
            if (!motion_usb_allowed(&engine, bound_link, current_link(), !gpio_get_level(GPIO_NUM_11))) {
                stage = "usb_guard";
                count = -1;
            } else {
                reply[0] = count == MOTION_READ_DROPPED ? MOTION_NAK : MOTION_SKIP;
                count = 0;
            }
        }
#endif
#if STICK_LAN
        if (count >= 0 && !motion_attached(bound_link, current_link())) {
#if STICK_LOCAL_LOOP
            if (hold && engine.online && engine.policy.phase==MOTION_ACTIVE) {
                xSemaphoreGive(bus);
                break;
            }
#endif
            stage = "link";
            count = -1;
        }
#endif
#if STICK_LOCAL_LOOP
        // Enable, active setpoints and V4 refresh carry a snapshot. Copy it while
        // locked, but authenticate and transmit after releasing the USB bus.
        bool feedback = local && count==0 && engine.policy.phase==MOTION_ACTIVE &&
                        (frame[WIRE_HEADER+7]==0x83 ||
                         (hold && frame[WIRE_HEADER+7]==0x82 && reply[0]==6));
        if (feedback) {
            if (hold && (!playout.sampled || clock_ms()-playout.sampled_ms>=MOTION_FRAME_MS)) {
                engine_rows_t rows;
                if (!engine_block(&engine,132,4,rows)) playout.sampled=false;
            }
            if (!playout.sampled || clock_ms()-playout.sampled_ms>=MOTION_FRAME_MS) {
                stage="feedback_stale";
                count=-1;
            } else {
                memcpy(reply+1,&stamp.sequence,4);
                memcpy(reply+5,&playout.sampled_ms,4);
                memcpy(reply+9,playout.feedback,sizeof playout.feedback);
                count=8+sizeof playout.feedback;
            }
        }
#endif
        if (count < 0) {
            motion_failed(stage, seq, frame+WIRE_HEADER, frame[0], -1, clock_ms()-started);
            if (engine.online) engine_stop(&engine);
        }
        xSemaphoreGive(bus);
        if (count < 0) break;
        stage = "wire_send";
        started = clock_ms();
#if STICK_LOCAL_LOOP
        if (feedback) {
            uint8_t data[3+16+9+sizeof playout.feedback]={'F','B','3'};
            memcpy(data+3,nonce,16);
            memcpy(data+19,reply,1u+count);
            if (!motion_mac(mac,data,sizeof data,reply+1+count)) break;
            count+=WIRE_TAG;
        }
#endif
        ok = relay_socket_send(fd, reply, 1u + count);
#if STICK_LAN_MOTION
        if (ok && reply[0] == MOTION_NAK) ++motion_late_reads;
        if (ok && reply[0] == MOTION_SKIP) ++motion_late_goals;
#endif
    }
    uint32_t elapsed = clock_ms() - started;
    wire_close(&wire);
    xSemaphoreTake(bus, portMAX_DELAY);
#if STICK_LOCAL_LOOP
    if (hold && engine.online && engine.policy.phase==MOTION_ACTIVE &&
        !failure_recorded && gpio_get_level(GPIO_NUM_11) &&
        (!strcmp(stage,"wire_header") || !strcmp(stage,"wire_payload") ||
         !strcmp(stage,"wire_send") || !strcmp(stage,"link"))) {
        engine_pause(&engine);
        xSemaphoreGive(bus);
        return;
    }
#endif
    motion_failed(stage, seq, NULL, 0, -1, elapsed);
    if (engine.online) engine_stop(&engine);
    xSemaphoreGive(bus);
}

#if STICK_LAN
static void lan_session(int fd, lan_state_t link)
#else
static void relay_session(int fd)
#endif
{
    mbedtls_md_context_t mac;
    mbedtls_md_init(&mac);
    const mbedtls_md_info_t *sha = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (sha && !mbedtls_md_setup(&mac, sha, 1) &&
        !mbedtls_md_hmac_starts(&mac, (const uint8_t *)STICK_MOTION_TOKEN,
                                sizeof(STICK_MOTION_TOKEN) - 1)) {
#if STICK_LAN
        motion_run(fd, &mac, link);
#else
        motion_run(fd, &mac);
#endif
    }
    mbedtls_md_free(&mac);
}

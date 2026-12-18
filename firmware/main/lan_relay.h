#pragma once
#include "esp_random.h"

#if STICK_DXL_READ_RELAY
// DXL/2 framing and anti-replay, with the same read-only instruction parser
// as the bench relay. A signed write still fails before USB transmission.
static void lan_session(int fd, lan_state_t link)
{
    const int yes = 1;
    const struct timeval timeout = {.tv_sec = 2};
    uint8_t hello[sizeof(MOTION_HELLO)-1], nonce[16], auth[WIRE_TAG];
    if (!lan_client(fd, link) ||
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes)) ||
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) ||
        !relay_socket_read(&fd, hello, sizeof(hello)) ||
        memcmp(hello, MOTION_HELLO, sizeof(hello))) return;
    if (!xSemaphoreTake(bus, pdMS_TO_TICKS(250))) return;
    const unsigned epoch = serial_epoch;
    bool ready = serial && !disconnected;
    xSemaphoreGive(bus);
    if (!ready || lan_snapshot().generation != link.generation) return;
    esp_fill_random(nonce, sizeof(nonce));
    motion_wire_t wire;
    wire_begin(&wire, link.generation, nonce, clock_ms(), lan_mac, NULL);
    if (!relay_socket_send(fd, wire.challenge, sizeof(wire.challenge)) ||
        !relay_socket_read(&fd, auth, sizeof(auth)) || !wire_auth(&wire, auth) ||
        lan_snapshot().generation != link.generation || !relay_socket_send(fd, "OK\n", 3)) return;
    uint8_t frame[WIRE_MAX], reply[1+RELAY_TRAIN_MAX] = {6};
    while (relay_socket_read(&fd, frame, WIRE_HEADER)) {
        if (frame[1] || frame[0] < 10 || frame[0] > RELAY_REQUEST_MAX) break;
        size_t n = WIRE_HEADER + frame[0] + WIRE_TAG;
        if (!relay_socket_read(&fd, frame+WIRE_HEADER, n-WIRE_HEADER)) break;
        motion_stamp_t stamp;
        if (!wire_verify(&wire, clock_ms(), frame, n, &stamp)) break;
        size_t count = relay_transaction(epoch, frame+WIRE_HEADER, frame[0], reply+1,
                                         link.generation, stamp.issued_ms);
        if (!count || lan_snapshot().generation != link.generation ||
            !relay_socket_send(fd, reply, count+1)) break;
    }
    wire_close(&wire);
}

#endif

// The two LAN variants share only the station-bound listener. The build
// selects exactly one lan_session implementation and authentication key.
static void relay_server(void *arg)
{
    for (;;) {
        lan_state_t link = lan_snapshot();
        if (link.address) {
            const struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(8081),
                                             .sin_addr.s_addr = link.address};
            int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (fd >= 0) {
                const int yes = 1;
                setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
                if (!bind(fd, (const struct sockaddr *)&addr, sizeof(addr)) && !listen(fd, 1)) {
                    while (lan_snapshot().generation == link.generation) {
                        struct timeval timeout = {.tv_usec = 500000};
                        fd_set pending;
                        FD_ZERO(&pending);
                        FD_SET(fd, &pending);
                        int count = select(fd+1, &pending, NULL, NULL, &timeout);
                        if (count < 0) break;
                        if (!count) continue;
                        int client = accept(fd, NULL, NULL);
                        if (client < 0) break;
                        lan_session(client, link);
                        close(client);
                    }
                }
                close(fd);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

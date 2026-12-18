#pragma once
#include "lwip/sockets.h"
#include "relay_read.h"
#if STICK_LAN
#include "motion_wire.h"
#endif

// The opt-in relay builds share socket helpers, never authentication.
_Static_assert(sizeof(STICK_TOKEN) <= 129, "Relay expects at most 128 token bytes");
static unsigned serial_epoch; // Updated and sampled under bus.

static bool relay_socket_read(void *ctx, uint8_t *dst, size_t n)
{
    const int fd = *(int *)ctx;
    unsigned start = clock_ms();
    while (n) {
        int got = recv(fd, dst, n, 0);
        if (got <= 0 || clock_ms() - start >= 2000) return false;
        dst += got;
        n -= got;
    }
    return true;
}

static bool relay_socket_send(int fd, const void *data, size_t n)
{
    const uint8_t *src = data;
    while (n) {
        int sent = send(fd, src, n, 0);
        if (sent <= 0) return false;
        src += sent;
        n -= sent;
    }
    return true;
}

#if STICK_DXL_MOTION_RELAY
#include "motion_tcp.h"
#else
static bool relay_usb_read(void *ctx, uint8_t *dst, size_t n)
{
    const TickType_t start = *(TickType_t *)ctx;
    while (n--) {
        TickType_t elapsed = xTaskGetTickCount() - start;
        if (disconnected || elapsed >= pdMS_TO_TICKS(60) ||
            !xQueueReceive(rx, dst++, pdMS_TO_TICKS(60) - elapsed)) return false;
    }
    return !disconnected;
}

// Serialise complete transactions with HTTP diagnostics. Neither network I/O
// nor an idle client can hold the bus. Never carry a session across USB opens.
static size_t relay_transaction(unsigned epoch, const uint8_t *packet, size_t n, uint8_t *train
#if STICK_LAN
                                , unsigned generation, uint32_t issued
#endif
                                )
{
    relay_read_t request;
    if (!relay_read_request(packet, n, &request) || !xSemaphoreTake(bus, pdMS_TO_TICKS(250)))
        return 0;
    size_t used = 0;
    bool ready = serial && !disconnected && epoch == serial_epoch;
#if STICK_LAN
    ready = ready && generation == lan_snapshot().generation && clock_ms() - issued < MOTION_FRAME_MS;
#endif
    if (ready) {
        xQueueReset(rx);
        if (cdc_acm_host_data_tx_blocking(serial, packet, n, 75) == ESP_OK) {
            TickType_t start = xTaskGetTickCount();
            for (unsigned i = 0; i < request.count; ++i) {
                size_t len = relay_receive(relay_usb_read, &start, train + used, RELAY_STATUS_MAX);
                if (!relay_status(train + used, len, &request, i)) {
                    used = 0;
                    break;
                }
                used += len;
            }
        }
        if (disconnected) used = 0;
        if (!used) ++failures;
    }
    xSemaphoreGive(bus);
    return used;
}

#if !STICK_LAN
static void relay_session(int fd)
{
    const int yes = 1;
    const struct timeval timeout = {.tv_sec = 2};
    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes)) ||
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) ||
        !relay_auth(relay_socket_read, &fd, STICK_TOKEN)) return;
    if (!xSemaphoreTake(bus, pdMS_TO_TICKS(250))) return;
    const bool ready = serial && !disconnected;
    const unsigned epoch = serial_epoch;
    xSemaphoreGive(bus);
    if (!ready || !relay_socket_send(fd, "OK\n", 3)) return;
    uint8_t packet[RELAY_REQUEST_MAX], train[RELAY_TRAIN_MAX];
    for (;;) {
        size_t n = relay_receive(relay_socket_read, &fd, packet, sizeof(packet));
        if (!n) return;
        size_t len = relay_transaction(epoch, packet, n, train);
        if (!len || !relay_socket_send(fd, train, len)) return;
    }
}

#endif
#endif

#if STICK_LAN
#include "lan_relay.h"
#else
static void relay_server(void *arg)
{
    // Bind only the fixed bench AP address. Failure leaves HTTP intact.
    const struct sockaddr_in address = {
        .sin_family = AF_INET, .sin_port = htons(8081),
        .sin_addr.s_addr = htonl(0xc0a80401u),
    };
    int listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener >= 0) {
        if (!bind(listener, (const struct sockaddr *)&address, sizeof(address)) &&
            !listen(listener, 1)) {
            for (;;) {
                int fd = accept(listener, NULL, NULL);
                if (fd < 0) break;
                relay_session(fd);
                close(fd);
            }
        }
        close(listener);
    }
    vTaskDelete(NULL);
}
#endif

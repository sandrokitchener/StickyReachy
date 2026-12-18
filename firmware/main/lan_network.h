#pragma once
#include "esp_event.h"
#include "esp_netif.h"
#include "lwip/sockets.h"
#include "mbedtls/md.h"
#include "lan_state.h"
#include "lan_discovery.h"

_Static_assert(sizeof(STICK_LAN_DXL_TOKEN) >= 33 && sizeof(STICK_LAN_DXL_TOKEN) <= 129,
               "Invalid LAN DXL token length");

static esp_netif_t *station;
static char station_mac[18];
static portMUX_TYPE lan_mux = portMUX_INITIALIZER_UNLOCKED;
static lan_state_t lan;
static atomic_bool lan_retry;

static lan_state_t lan_snapshot(void)
{
    portENTER_CRITICAL(&lan_mux);
    lan_state_t copy = lan;
    portEXIT_CRITICAL(&lan_mux);
    return copy;
}

bool lan_ready(void) { return lan_snapshot().address != 0; }

static void lan_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    enum lan_change change;
    uint32_t ip = 0;
    if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_START: lan_retry = true; return;
        case WIFI_EVENT_STA_CONNECTED: change = LAN_JOIN; lan_retry = false; break;
        case WIFI_EVENT_STA_DISCONNECTED: change = LAN_LEAVE; lan_retry = true; break;
        case WIFI_EVENT_STA_STOP: change = LAN_LEAVE; lan_retry = false; break;
        default: return;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = data;
        if (!event || event->esp_netif != station) return;
        change = LAN_GOT_IP;
        ip = event->ip_info.ip.addr;
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        change = LAN_LOST_IP;
    } else return;

    portENTER_CRITICAL(&lan_mux);
    lan = lan_update(lan, change, ip);
    portEXIT_CRITICAL(&lan_mux);
}

static bool lan_peer(lan_state_t link, const struct sockaddr_in *peer)
{
    esp_netif_ip_info_t info;
    return link.address && peer->sin_family == AF_INET &&
           esp_netif_get_ip_info(station, &info) == ESP_OK && info.netmask.addr &&
           info.ip.addr == link.address &&
           !((peer->sin_addr.s_addr ^ link.address) & info.netmask.addr) &&
           link.generation == lan_snapshot().generation;
}

// HTTPD may use a dual-stack socket. Accept only native or mapped IPv4.
static bool lan_endpoint(int fd, bool peer, struct sockaddr_in *out)
{
    union {
        struct sockaddr sa;
        struct sockaddr_in v4;
#if CONFIG_LWIP_IPV6
        struct sockaddr_in6 v6;
#endif
    } addr = {0};
    socklen_t len = sizeof(addr);
    if (peer ? getpeername(fd, &addr.sa, &len) : getsockname(fd, &addr.sa, &len)) return false;
    if (addr.sa.sa_family == AF_INET) {
        *out = addr.v4;
        return true;
    }
#if CONFIG_LWIP_IPV6
    const uint8_t mapped[12] = {[10]=255, [11]=255};
    if (addr.sa.sa_family == AF_INET6 && !memcmp(&addr.v6.sin6_addr, mapped, 12)) {
        out->sin_family = AF_INET;
        memcpy(&out->sin_addr.s_addr, addr.v6.sin6_addr.s6_addr+12, 4);
        return true;
    }
#endif
    return false;
}

static bool lan_client(int fd, lan_state_t link)
{
    struct sockaddr_in local, peer;
    return lan_endpoint(fd, false, &local) && local.sin_addr.s_addr == link.address &&
           lan_endpoint(fd, true, &peer) && lan_peer(link, &peer);
}

static bool lan_mac(void *ctx, const uint8_t *data, size_t n, uint8_t out[32])
{
    const mbedtls_md_info_t *sha = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    return sha && !mbedtls_md_hmac(sha, (const uint8_t *)STICK_LAN_DXL_TOKEN,
                                  sizeof(STICK_LAN_DXL_TOKEN)-1, data, n, out);
}

// Wildcard is needed here to receive subnet broadcasts. Reply by unicast
// only to local peers while DHCP and the station generation still agree.
static void lan_service(void *arg)
{
    const struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(8082)};
    const struct timeval timeout = {.tv_sec = 1};
    int fd = -1;
    for (;;) {
#if !STICK_LAN_CHECK
        if (atomic_exchange(&lan_retry, false)) {
            if (esp_wifi_connect() != ESP_OK) lan_retry = true;
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
#endif
        if (!lan_ready()) {
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        if (fd < 0) {
            fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (fd < 0 || bind(fd, (const struct sockaddr *)&addr, sizeof(addr)) ||
                setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout))) {
                if (fd >= 0) close(fd);
                fd = -1;
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
        }
        char query[64], reply[224], ip[16];
        struct sockaddr_in peer;
        socklen_t len = sizeof(peer);
        int n = recvfrom(fd, query, sizeof(query), 0, (struct sockaddr *)&peer, &len);
        lan_state_t link = lan_snapshot();
        if (n <= 0 || !lan_peer(link, &peer) ||
            !inet_ntop(AF_INET, &link.address, ip, sizeof(ip))) continue;
        size_t count = lan_discover(query, n, ip, station_mac, lan_mac, reply, sizeof(reply));
        if (count && link.generation == lan_snapshot().generation)
            sendto(fd, reply, count, 0, (struct sockaddr *)&peer, len);
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

static void lan_start(void)
{
    if (!strcmp(STICK_LAN_HTTP_TOKEN, STICK_LAN_DXL_TOKEN)) abort();
    station = esp_netif_create_default_wifi_sta();
    if (!station) abort();
    ESP_ERROR_CHECK(esp_netif_set_hostname(station, "sticky-reachy"));
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    wifi_config_t cfg = {.sta = {
        .threshold.authmode = WIFI_AUTH_WPA2_PSK, .sae_pwe_h2e = WPA3_SAE_PWE_BOTH}};
    memcpy(cfg.sta.ssid, STICK_LAN_SSID, strlen(STICK_LAN_SSID));
    memcpy(cfg.sta.password, STICK_LAN_PASSWORD, strlen(STICK_LAN_PASSWORD));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_wifi_get_mac(WIFI_IF_STA, mac));
    snprintf(station_mac, sizeof(station_mac), "%02x:%02x:%02x:%02x:%02x:%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, lan_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, lan_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, lan_event, NULL));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    if (!xTaskCreate(lan_service, "lan", 4608, NULL, 3, NULL)) abort();
}

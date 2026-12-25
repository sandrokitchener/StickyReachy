#pragma once
#include "mbedtls/ssl.h"
#include "esp_random.h"
#include "errno.h"
#include "mbedtls/platform_util.h"
static int camera_random(void *arg, unsigned char *buf, size_t n)
{
    esp_fill_random(buf, n);
    return 0;
}

static int tls_send(void *fd, const unsigned char *p, size_t n)
{
    return send(*(int *)fd, p, n, 0);
}

static int tls_recv(void *fd, unsigned char *p, size_t n)
{
    return recv(*(int *)fd, p, n, 0);
}

static bool camera_io(mbedtls_ssl_context *ssl, void *data, size_t n, bool writing)
{
    unsigned char *p = data;
    while (n) {
        int count = writing ? mbedtls_ssl_write(ssl, p, n) : mbedtls_ssl_read(ssl, p, n);
        if (count <= 0) return false;
        p += count;
        n -= count;
    }
    return true;
}

static void camera_session(mbedtls_ssl_context *ssl, lan_state_t link, int fd);

static void serve_camera(void)
{
    static const char identity[] = "reachy-video-v1";
    static const uint8_t purpose[] = "sticky-camera-v1";
    // Derive a separate camera key without changing the existing pairing partition.
    unsigned char key[32];
    const mbedtls_md_info_t *sha = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
    if (!sha || mbedtls_md_hmac(sha, (const unsigned char *)STICK_MOTION_TOKEN,
            sizeof(STICK_MOTION_TOKEN)-1, purpose, sizeof(purpose)-1, key)) return;
    static const int suites[] = {MBEDTLS_TLS_PSK_WITH_AES_128_GCM_SHA256, 0};
    mbedtls_ssl_config cfg;
    mbedtls_ssl_config_init(&cfg);
    if (mbedtls_ssl_config_defaults(&cfg, MBEDTLS_SSL_IS_SERVER,
        MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT)) goto cleanup;
    mbedtls_ssl_conf_max_tls_version(&cfg, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_min_tls_version(&cfg, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_rng(&cfg, camera_random, NULL);
    mbedtls_ssl_conf_ciphersuites(&cfg, suites);
    if (mbedtls_ssl_conf_psk(&cfg, key, sizeof(key),
                             (const unsigned char *)identity, sizeof(identity)-1)) goto cleanup;
    const struct sockaddr_in address = {.sin_family=AF_INET, .sin_port=htons(8095)};
    const struct timeval timeout = {.tv_sec=4};
    int server = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (server < 0 || bind(server,(const struct sockaddr *)&address,sizeof(address)) ||
        listen(server, 1)) {
        if (server >= 0) close(server);
        goto cleanup;
    }
    for (;;) {
        int fd = accept(server,NULL,NULL);
        if (fd < 0) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        lan_state_t link = lan_snapshot();
        if (lan_client(fd,link) &&
            !setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout)) &&
            !setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout))) {
            mbedtls_ssl_context ssl;
            mbedtls_ssl_init(&ssl);
            if (!mbedtls_ssl_setup(&ssl,&cfg)) {
                mbedtls_ssl_set_bio(&ssl,&fd,tls_send,tls_recv,NULL);
                if (!mbedtls_ssl_handshake(&ssl) && lan_client(fd,link)) {
                    camera_session(&ssl,link,fd);
                    mbedtls_ssl_close_notify(&ssl);
                }
            }
            mbedtls_ssl_free(&ssl);
        }
        close(fd);
    }
cleanup:
    mbedtls_platform_zeroize(key, sizeof(key));
    mbedtls_ssl_config_free(&cfg);
}

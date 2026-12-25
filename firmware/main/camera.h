#pragma once
#include "usb/uvc_host.h"
#include "esp_heap_caps.h"
#include "camera_probe.h"
#include "camera_tls.h"

#if !CONFIG_USB_HOST_HW_BUFFER_BIAS_IN || !CONFIG_SPIRAM_MODE_OCT || CONFIG_LWIP_MAX_SOCKETS < 12 || CONFIG_USB_HOST_CONTROL_TRANSFER_MAX_SIZE < 2048
#error "Regenerate sdkconfig.relay-paired from cmake/camera.defaults"
#endif

enum { JPEG_LIMIT = 128 * 1024 };
camera_probe_info_t camera_probe = {
    .stage = "idle", .length_source = "none", .received = -1, .status = -1,
};
static atomic_uint camera_address, camera_width, camera_height;
static _Atomic(const char *) camera_state = "absent";
static atomic_int camera_error;
static atomic_bool camera_enabled;
static atomic_bool camera_failed;
static QueueHandle_t camera_ready;
static SemaphoreHandle_t camera_free;
static uint8_t *camera_jpeg;

static void camera_event(const uvc_host_stream_event_data_t *event, void *arg)
{
    if (event->type == UVC_HOST_DEVICE_DISCONNECTED) camera_failed = true;
}

// Never hold a driver frame or block the USB callback on Wi-Fi.
static bool camera_frame(const uvc_host_frame_t *frame, void *arg)
{
    size_t n = frame->data_len;
    const uint8_t *p = frame->data;
    if (n < 4 || n > JPEG_LIMIT || p[0] != 0xff || p[1] != 0xd8 ||
        p[n-2] != 0xff || p[n-1] != 0xd9 || !xSemaphoreTake(camera_free, 0))
        return true;
    memcpy(camera_jpeg, p, n);
    if (!xQueueSend(camera_ready, &n, 0)) xSemaphoreGive(camera_free);
    return true;
}

// Choose the advertised MJPEG mode closest to QVGA. Keep the USB bus
// available for CDC by preferring a slow advertised frame rate.
static bool camera_format(uint8_t address, uvc_host_stream_format_t *format, uint32_t *ticks)
{
    size_t count = 0;
    if (!address || uvc_host_get_frame_list(address, 0, NULL, &count) != ESP_OK ||
        !count || count > 128) return false;
    uvc_host_frame_info_t (*modes)[] = calloc(count, sizeof(uvc_host_frame_info_t));
    if (!modes) return false;
    unsigned best = UINT_MAX;
    if (uvc_host_get_frame_list(address, 0, modes, &count) == ESP_OK) {
        for (size_t i = 0; i < count; ++i) {
            const uvc_host_frame_info_t *m = &(*modes)[i];
            if (m->format != UVC_VS_FORMAT_MJPEG || !m->h_res || !m->v_res ||
                m->h_res > 1280 || m->v_res > 720) continue;
            unsigned score = abs((int)m->h_res - 320) + abs((int)m->v_res - 240);
            if (score >= best) continue;
            best = score;
            uint32_t interval = m->default_interval;
            for (unsigned j = 0; j < m->interval_type && j < CONFIG_UVC_INTERVAL_ARRAY_SIZE; ++j)
                if (m->interval[j] > interval && m->interval[j] <= 2000000)
                    interval = m->interval[j];
            // Carry the exact 100 ns descriptor interval through PROBE, without
            // truncating a round trip through floating point frames per second.
            if (ticks) *ticks = interval;
            *format = (uvc_host_stream_format_t){
                .format = m->format, .h_res = m->h_res, .v_res = m->v_res,
                .fps = interval ? 10000000.0f / interval : 0,
            };
        }
    }
    free(modes);
    return best != UINT_MAX;
}

// Query from the UVC driver's own event after its initial device open/close.
// No VS claim or capture until CAM1.
static void camera_attached(const uvc_host_driver_event_data_t *event, void *arg)
{
    if (event->type != UVC_HOST_DRIVER_EVENT_DEVICE_CONNECTED ||
        event->device_connected.uvc_stream_index != 0) return;
    uint8_t address = event->device_connected.dev_addr;
    uvc_host_stream_format_t format;
    if (!camera_format(address, &format, NULL)) {
        camera_state = "no_mjpeg";
        return;
    }
    camera_width = format.h_res;
    camera_height = format.v_res;
    camera_address = address;
    camera_state = "ready";
}

static void camera_session(mbedtls_ssl_context *ssl, lan_state_t link, int fd)
{
    char hello[4];
    if (!camera_io(ssl, hello, sizeof(hello), false) || memcmp(hello, "CAM1", 4)) return;
    reset_camera_probe();
    uvc_host_stream_config_t cfg = {
        .user_ctx = &camera_probe,
        .event_cb = camera_event, .frame_cb = camera_frame,
        .usb = {.dev_addr = camera_address, .vid = CAMERA_VID, .pid = CAMERA_PID},
        .advanced = {.number_of_frame_buffers = 2, .frame_size = JPEG_LIMIT,
                     .frame_heap_caps = MALLOC_CAP_SPIRAM, .number_of_urbs = 3},
    };
    uvc_host_stream_hdl_t stream = NULL;
    const char *result = "open_failed";
    camera_failed = false;
    xQueueReset(camera_ready);
    xSemaphoreGive(camera_free);
    if (cfg.usb.dev_addr) camera_state = "opening";
    uint32_t ticks = 0;
    if (camera_format(cfg.usb.dev_addr, &cfg.vs_format, &ticks)) {
        camera_probe.interval = ticks;
        camera_probe.stage = "open";
        camera_error = uvc_host_stream_open(&cfg, 300, &stream);
    } else {
        camera_error = ESP_ERR_NOT_FOUND;
    }
    if (camera_error == ESP_OK) {
        result = "start_failed";
        camera_error = uvc_host_stream_start(stream);
        if (camera_error == ESP_OK) {
            result = "timeout";
            size_t n;
            while (!camera_failed && xQueueReceive(camera_ready, &n, pdMS_TO_TICKS(1800))) {
                if (camera_failed) break;
                camera_state = "streaming";
                uint32_t length = htonl(n);
                if (link.generation != lan_snapshot().generation || !lan_client(fd, link) ||
                    !camera_io(ssl, &length, sizeof(length), true) ||
                    !camera_io(ssl, camera_jpeg, n, true)) {
                    result = NULL;
                    break;
                }
                xSemaphoreGive(camera_free);
            }
        }
        uvc_host_stream_close(stream);
    }
    if (cfg.usb.dev_addr && cfg.usb.dev_addr == camera_address)
        camera_state = result ? result : "ready";
    if (!result) return;
    uint32_t end = 0;
    camera_io(ssl, &end, sizeof(end), true);
}

// Keep a device handle even when preview is closed. The UVC driver only
// reports stream disconnects when a stream is already open.
static usb_host_client_handle_t camera_client;
static usb_device_handle_t watched_camera;

static void camera_device_event(const usb_host_client_event_msg_t *event, void *arg)
{
    if (event->event == USB_HOST_CLIENT_EVENT_DEV_GONE) {
        if (watched_camera && event->dev_gone.dev_hdl == watched_camera) {
            camera_failed = true;
            camera_address = camera_width = camera_height = 0;
            camera_error = ESP_OK;
            camera_state = "absent";
            usb_host_device_close(camera_client, watched_camera);
            watched_camera = NULL;
        }
        return;
    }
    usb_device_handle_t dev;
    if (watched_camera || event->event != USB_HOST_CLIENT_EVENT_NEW_DEV ||
        usb_host_device_open(camera_client, event->new_dev.address, &dev) != ESP_OK) return;
    const usb_device_desc_t *desc;
    if (usb_host_get_device_descriptor(dev, &desc) == ESP_OK &&
        desc->idVendor == CAMERA_VID && desc->idProduct == CAMERA_PID) {
        watched_camera = dev;
    } else {
        usb_host_device_close(camera_client, dev);
    }
}

static bool install_camera(void)
{
    const uvc_host_driver_config_t driver = {
        .create_background_task = true, .driver_task_priority = 4,
        .driver_task_stack_size = 5120, .xCoreID = 1, .event_cb = camera_attached,
    };
    const usb_host_client_config_t watcher = {
        .max_num_event_msg = 12, .async = {.client_event_callback = camera_device_event},
    };
    if (usb_host_client_register(&watcher, &camera_client) != ESP_OK) return false;
    camera_jpeg = heap_caps_malloc(JPEG_LIMIT, MALLOC_CAP_SPIRAM);
    camera_free = xSemaphoreCreateBinary();
    camera_ready = xQueueCreate(1, sizeof(size_t));
    camera_enabled = camera_ready && camera_free && camera_jpeg && uvc_host_install(&driver) == ESP_OK;
    return camera_enabled;
}

static void camera_listener(void *arg)
{
    serve_camera();
    camera_enabled = false;
    camera_state = "unavailable";
    vTaskDelete(NULL);
}

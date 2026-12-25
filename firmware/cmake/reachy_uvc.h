#pragma once
// Compiled inside the paired build's local copy of usb_host_uvc 2.6.1.
// One camera listener owns this context from stream_open through stream_close.
#include "../main/camera_probe.h"
#include "usb_types_uvc.h"
#include <string.h>

static esp_err_t camera_control(uvc_host_stream_hdl_t stream, uint8_t type, uint8_t request,
                                uint16_t value, uint16_t index, uint16_t length, uint8_t *data,
                                camera_probe_info_t *receipt);

static bool camera_valid_length(int n)
{
    return n == 26 || n == 34 || n == 48;
}

static esp_err_t camera_request(uvc_host_stream_hdl_t stream, const char *stage,
                                uint8_t request, uint8_t selector, uint16_t len, void *data)
{
    camera_probe.stage = stage;
    camera_probe.requested = len;
    camera_probe.received = camera_probe.status = -1;
    // Class, interface recipient. The request code's high bit gives direction.
    return camera_control(stream, 0x21 | (request & 0x80), request, selector << 8,
                          stream->constant.bInterfaceNumber, len, data, &camera_probe);
}

static uvc_vs_ctrl_t accepted_probe;
static uint16_t accepted_length;

static esp_err_t camera_negotiate(uvc_host_stream_hdl_t stream, uint8_t format, uint8_t frame,
                                  uint32_t interval, uvc_vs_ctrl_t *result)
{
    accepted_length = 0;
    if (!format || !frame || !interval) return ESP_ERR_INVALID_ARG;
    uint16_t version = stream->constant.bcdUVC;
    camera_probe.version = version;
    camera_probe.interval = interval;
    uint16_t length = 0;
    // UVC 1.5 Table 4-75. GET_LEN is optional on older implementations.
    esp_err_t err = camera_request(stream, "get_len", UVC_GET_LEN, UVC_VS_PROBE_CONTROL,
                                   sizeof(length), &length);
    if (err == ESP_OK && camera_valid_length(length)) {
        camera_probe.length_source = "get_len";
    } else {
        if (err != ESP_OK && err != ESP_ERR_NOT_SUPPORTED && err != ESP_ERR_INVALID_RESPONSE)
            return err;
        length = version < UVC_VERSION_1_1 ? 26 : version < UVC_VERSION_1_5 ? 34 : 48;
        camera_probe.length_source = "version";
    }

    for (int attempt = 0; attempt < 2; ++attempt) {
        // GET_CUR before the first SET_CUR can be undefined. Start with a
        // clean block, fixing the advertised interval with bmHint bit zero.
        uvc_vs_ctrl_t proposal = {
            .bmHint = 1, .bFormatIndex = format, .bFrameIndex = frame,
            .dwFrameInterval = interval,
        };
        err = camera_request(stream, "set_probe", UVC_SET_CUR, UVC_VS_PROBE_CONTROL,
                             length, &proposal);
        if (err != ESP_OK) return err;
        uvc_vs_ctrl_t reply = {0};
        err = camera_request(stream, "get_probe", UVC_GET_CUR, UVC_VS_PROBE_CONTROL,
                             length, &reply);
        int actual = camera_probe.received;
        if (attempt == 0 && err == ESP_ERR_INVALID_RESPONSE &&
            camera_probe.status == USB_TRANSFER_STATUS_COMPLETED &&
            actual < length && camera_valid_length(actual)) {
            // Never parse a short reply. Redo both requests at the observed
            // standard size and require an exact, successful second read.
            length = actual;
            camera_probe.length_source = "short";
            continue;
        }
        if (err != ESP_OK) return err;
        camera_probe.stage = "validate";
        if (reply.bFormatIndex != format || reply.bFrameIndex != frame ||
            !reply.dwFrameInterval) return ESP_ERR_INVALID_RESPONSE;
        camera_probe.interval = reply.dwFrameInterval;
        accepted_probe = *result = reply;
        accepted_length = length;
        camera_probe.stage = "probed";
        return ESP_OK;
    }
    return ESP_ERR_INVALID_RESPONSE;
}

static esp_err_t camera_commit(uvc_host_stream_hdl_t stream)
{
    // COMMIT must contain the exact block from the successful PROBE GET_CUR.
    if (!accepted_length) return ESP_ERR_INVALID_STATE;
    esp_err_t err = camera_request(stream, "commit", UVC_SET_CUR, UVC_VS_COMMIT_CONTROL,
                                   accepted_length, &accepted_probe);
    if (err == ESP_OK) camera_probe.stage = "committed";
    return err;
}

#ifdef ESP_PLATFORM
static esp_err_t camera_probe_stream(uvc_host_stream_hdl_t stream, uvc_host_stream_format_t *requested,
                                     uvc_vs_ctrl_t *result)
{
    const usb_config_desc_t *cfg;
    const uvc_format_desc_t *format;
    const uvc_frame_desc_t *frame;
    const usb_device_desc_t *dev;
    esp_err_t err = usb_host_get_device_descriptor(stream->constant.dev_hdl, &dev);
    if (err != ESP_OK) return err;
    if (dev->idVendor != CAMERA_VID || dev->idProduct != CAMERA_PID ||
        requested->format != UVC_VS_FORMAT_MJPEG) return ESP_ERR_NOT_SUPPORTED;
    err = usb_host_get_active_config_descriptor(stream->constant.dev_hdl, &cfg);
    if (err != ESP_OK) return err;
    err = uvc_desc_get_frame_format_by_format(cfg, stream->constant.bInterfaceNumber,
                                               requested, &format, &frame);
    if (err != ESP_OK) return err;
    if (!format || !frame) return ESP_ERR_NOT_FOUND;
    err = camera_negotiate(stream, format->bFormatIndex, frame->bFrameIndex,
                           camera_probe.interval, result);
    if (err == ESP_OK) requested->fps = UVC_DESC_DWFRAMEINTERVAL_TO_FPS(result->dwFrameInterval);
    return err;
}
#endif

// Host-side UVC exchanges. Uses the real ESP-IDF status codes and packed UVC
// control layout, with a scripted control endpoint. No USB hardware involved.
#include <assert.h>
#include <stdio.h>
#include "esp_err.h"
#include "usb/usb_types_stack.h"

struct mock_stream {
    struct { uint16_t bcdUVC; uint8_t bInterfaceNumber; } constant;
};
typedef struct mock_stream *uvc_host_stream_hdl_t;
#include "../cmake/reachy_uvc.h"

camera_probe_info_t camera_probe;
static struct mock_stream device;
static uvc_vs_ctrl_t answer;
static unsigned step, set_count, read_count, commits;
static uint16_t reported, shortened;
static int set_error, read_error, commit_error;
static int transfer_status;
static unsigned expected_length;

static void setup(uint16_t version, uint16_t get_len, unsigned expected)
{
    reset_camera_probe();
    device.constant.bcdUVC = version;
    device.constant.bInterfaceNumber = 3;
    answer = (uvc_vs_ctrl_t){
        .bmHint = 1, .bFormatIndex = 2, .bFrameIndex = 4,
        .dwFrameInterval = 666667, .wCompQuality = 731,
        .dwMaxPayloadTransferSize = 512, .dwMaxVideoFrameSize = 32768,
        .dwClockFrequency = 48000000, .bUsage = 7,
    };
    step = set_count = read_count = commits = 0;
    reported = get_len;
    expected_length = expected;
    shortened = 0;
    set_error = read_error = commit_error = ESP_OK;
    transfer_status = USB_TRANSFER_STATUS_COMPLETED;
}

static esp_err_t camera_control(uvc_host_stream_hdl_t stream, uint8_t type, uint8_t request,
                                uint16_t value, uint16_t index, uint16_t length, uint8_t *data,
                                camera_probe_info_t *receipt)
{
    assert(stream == &device && index == 3 && receipt == &camera_probe);
    assert(receipt->requested == length);
    receipt->status = USB_TRANSFER_STATUS_COMPLETED;
    receipt->received = length;
    if (!step++) {
        assert(type == 0xa1 && request == 0x85 && value == 0x0100 && length == 2);
        if (!reported) return ESP_ERR_NOT_SUPPORTED;
        memcpy(data, &reported, 2);
        return ESP_OK;
    }
    assert(length == expected_length);
    if (value == 0x0200) {
        assert(type == 0x21 && request == 1 && read_count);
        assert(!memcmp(data, &answer, length));
        commits++;
        return commit_error;
    }
    assert(value == 0x0100);
    if (request == 1) {
        assert(type == 0x21 && set_count == read_count);
        const uvc_vs_ctrl_t clean = {
            .bmHint = 1, .bFormatIndex = 2, .bFrameIndex = 4, .dwFrameInterval = 666667,
        };
        assert(!memcmp(data, &clean, length));
        ++set_count;
        return set_error;
    }
    assert(type == 0xa1 && request == 0x81 && set_count == read_count + 1);
    ++read_count;
    receipt->status = transfer_status;
    if (shortened) {
        receipt->received = shortened;
        expected_length = shortened;
        shortened = 0;
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (read_error) return read_error;
    memcpy(data, &answer, length);
    return ESP_OK;
}

static int probe(void)
{
    uvc_vs_ctrl_t result;
    return camera_negotiate(&device, 2, 4, 666667, &result);
}

static void success(const char *source, unsigned attempts)
{
    assert(probe() == ESP_OK);
    assert(set_count == attempts && read_count == attempts && !commits);
    assert(!strcmp(camera_probe.length_source, source));
    assert(camera_commit(&device) == ESP_OK && commits == 1);
    assert(camera_probe.requested == expected_length);
}

static void rejected(const char *stage)
{
    assert(probe() == ESP_ERR_INVALID_RESPONSE);
    assert(!strcmp(camera_probe.stage, stage));
    assert(camera_commit(&device) == ESP_ERR_INVALID_STATE && !commits);
}

int main(void)
{
    setup(0x0100, 0, 26); success("version", 1);
    setup(0x0110, 0, 34); success("version", 1);
    setup(0x0150, 255, 48); success("version", 1);
    setup(0x0150, 26, 26); success("get_len", 1);
    setup(0x0100, 34, 34); success("get_len", 1);
    setup(0x0110, 34, 34); shortened = 26; success("short", 2);
    setup(0x0150, 48, 48); shortened = 34; success("short", 2);
    setup(0x0110, 34, 34); shortened = 25; rejected("get_probe");
    setup(0x0110, 34, 34); shortened = 26; transfer_status = USB_TRANSFER_STATUS_ERROR;
    rejected("get_probe"); assert(read_count == 1);
    setup(0x0110, 34, 34); set_error = ESP_ERR_INVALID_RESPONSE;
    rejected("set_probe"); assert(!read_count);
    setup(0x0110, 34, 34); read_error = ESP_ERR_INVALID_RESPONSE; rejected("get_probe");
    setup(0x0110, 34, 34); answer.bFrameIndex = 1; rejected("validate");
    setup(0x0110, 34, 34); answer.bFormatIndex = 1; rejected("validate");
    setup(0x0110, 34, 34); answer.dwFrameInterval = 0; rejected("validate");
    setup(0x0110, 34, 34); commit_error = ESP_ERR_NOT_SUPPORTED;
    assert(probe() == ESP_OK && camera_commit(&device) == ESP_ERR_NOT_SUPPORTED);
    assert(!strcmp(camera_probe.stage, "commit"));
    puts("Camera negotiation checks passed");
}

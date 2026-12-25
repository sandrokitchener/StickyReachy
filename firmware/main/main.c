#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include "usb/usb_host.h"
#include "usb/cdc_acm_host.h"
#include "esp_http_server.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "cJSON.h"
#if STICK_LAN
#if STICK_LAN_MOTION
#if !STICK_DXL_MOTION_RELAY || STICK_DXL_READ_RELAY
#error "Station motion requires the dedicated authenticated motion transport"
#endif
#elif !STICK_DXL_READ_RELAY || STICK_DXL_MOTION_RELAY
#error "Station diagnostics require the read-only transport"
#endif
#if STICK_PAIRED
#include "paired.h"
#elif STICK_LAN_CHECK
// The compile-only target never calls esp_wifi_connect.
#define STICK_LAN_SSID "compile-only"
#define STICK_LAN_PASSWORD "compile-only"
#define STICK_LAN_HTTP_TOKEN "compile-only-http-00000000000000000000000000000000"
#define STICK_LAN_DXL_TOKEN "compile-only-dxl-00000000000000000000000000000000"
#else
#include "../.pio/lan_credential.h"
#endif
#define STICK_TOKEN STICK_LAN_HTTP_TOKEN
#define STICK_PASSWORD STICK_LAN_PASSWORD
#include "lan_network.h"
#if STICK_PAIRED
#include "camera.h"
#endif
#else
#include "credentials.h"
#endif
#include "dxl.h"
#include "display.h"
#include "driver/i2c_master.h"
#include "driver/gpio.h"

#if !CONFIG_USB_HOST_ENABLE_ENUM_FILTER_CALLBACK || !CONFIG_USB_HOST_HUB_MULTI_LEVEL
#error "Motor diagnostics require USB enumeration filtering and multilevel hubs"
#endif

_Static_assert(sizeof(STICK_TOKEN) >= 33, "Use at least 32 token characters");
_Static_assert(sizeof(STICK_PASSWORD) >= 9 && sizeof(STICK_PASSWORD) <= 64, "Invalid password");
#if STICK_LAN
_Static_assert(sizeof(STICK_LAN_SSID) > 1 && sizeof(STICK_LAN_SSID) <= 33, "Invalid SSID");
#else
_Static_assert(sizeof(STICK_SSID) > 1 && sizeof(STICK_SSID) <= 32, "Invalid SSID");
#endif

static QueueHandle_t rx;
static SemaphoreHandle_t bus;
static cdc_acm_dev_hdl_t serial;
static atomic_bool disconnected = true;
static atomic_uint seen, last_device, rx_bytes, failures;
static atomic_int usb_error = ESP_ERR_NOT_FOUND;
static i2c_master_dev_handle_t pmic;

enum { MOTOR_VID = 0x1a86, MOTOR_PID = 0x55d3, HISTORY_SIZE = 24, SERIAL_SETTLE_MS = 500 };
static atomic_uint target_address, last_enum_tick;
typedef struct {
    unsigned ms;
    const char *action;
    unsigned value;
    bool is_device;
} usb_record_t;

static portMUX_TYPE history_lock = portMUX_INITIALIZER_UNLOCKED;
static usb_record_t history[HISTORY_SIZE];
static unsigned next_record, record_count;

// Accessed only with the bus mutex held. Keep one bounded attempt per motor.
typedef struct {
    uint8_t raw[16];
    size_t size;
    unsigned ms;
    dxl_operation_t op;
    bool alert;
    const char *result;
} dxl_attempt_t;
static dxl_attempt_t attempts[9];

static void alert_ids(char out[32])
{
    size_t used = 0;
    for (int i = 0; i < 9; ++i) {
        if (attempts[i].alert)
            used += snprintf(out + used, 32 - used, "%s%d", used ? "," : "", i + 10);
    }
    out[used] = 0;
}

// USB host, CDC and serial tasks write fixed-size records. Format only in HTTP.
static void record_usb(const char *action, int value, const usb_device_desc_t *desc)
{
    const unsigned data = desc ? ((unsigned)desc->idVendor << 16) | desc->idProduct : (unsigned)value;
    taskENTER_CRITICAL(&history_lock);
    history[next_record] = (usb_record_t){
        xTaskGetTickCount() * portTICK_PERIOD_MS, action, data, desc != NULL,
    };
    next_record = (next_record + 1) % HISTORY_SIZE;
    if (record_count < HISTORY_SIZE) ++record_count;
    taskEXIT_CRITICAL(&history_lock);
}

static bool motor_filter(const usb_device_desc_t *desc, uint8_t *config)
{
    last_enum_tick = xTaskGetTickCount();
    // This dock's 0608 is on a sibling port. Reachy is under 0610 -> 0101.
    const bool spare_hub = desc->idVendor == 0x05e3 && desc->idProduct == 0x0608;
    const bool allow = (desc->bDeviceClass == USB_CLASS_HUB && !spare_hub) ||
#if STICK_PAIRED
                       (camera_enabled && desc->idVendor == CAMERA_VID && desc->idProduct == CAMERA_PID) ||
#endif
                       (desc->idVendor == MOTOR_VID && desc->idProduct == MOTOR_PID);
    *config = 1;
    record_usb(allow ? "allow" : "skip", 0, desc);
    return allow;
}

static int configured_devices(uint8_t target)
{
    // CDC discovery misses hubs. Count every configured USB address (1-127).
    uint8_t addresses[127];
    int count;
    if (usb_host_device_addr_list_fill(sizeof(addresses), addresses, &count) != ESP_OK)
        return -1;
    if (target && !memchr(addresses, target, count)) return -1;
    return count;
}

static bool append_history(char *reply, size_t capacity)
{
    usb_record_t snapshot[HISTORY_SIZE];
    taskENTER_CRITICAL(&history_lock);
    const unsigned size = record_count;
    const unsigned first = (next_record + HISTORY_SIZE - size) % HISTORY_SIZE;
    memcpy(snapshot, history, sizeof(snapshot));
    taskEXIT_CRITICAL(&history_lock);

    size_t used = strlen(reply);
    for (unsigned i = 0; i < size; i++) {
        const usb_record_t *r = &snapshot[(first + i) % HISTORY_SIZE];
        char value[16];
        if (r->is_device)
            snprintf(value, sizeof(value), "\"%04x:%04x\"", r->value >> 16, r->value & 65535);
        else
            snprintf(value, sizeof(value), "%d", (int)r->value);
        int len = snprintf(reply + used, capacity - used, "%s[%u,\"%s\",%s]",
                           i ? "," : "", r->ms, r->action, value);
        if (len < 0 || (size_t)len >= capacity - used) return false;
        used += len;
    }
    char alerts[32];
    alert_ids(alerts);
    int len = snprintf(reply + used, capacity - used, "],\"alert_ids\":[%s],\"dxl_replies\":[", alerts);
    if (len < 0 || (size_t)len >= capacity - used) return false;
    used += len;
    bool first_reply = true;
    for (int i = 0; i < 9; ++i) {
        const dxl_attempt_t *a = &attempts[i];
        if (!a->result) continue;
        char hex[2 * sizeof(a->raw) + 1] = "";
        for (size_t j = 0; j < a->size; ++j)
            snprintf(hex + 2*j, 3, "%02x", a->raw[j]);
        len = snprintf(reply + used, capacity - used, "%s[%d,\"%s\",\"%s\",%u,\"%s\"]",
                       first_reply ? "" : ",", i + 10, dxl_ops[a->op].name,
                       a->result, a->ms, hex);
        if (len < 0 || (size_t)len >= capacity - used) return false;
        used += len;
        first_reply = false;
    }
    if (capacity - used < 3) return false;
    memcpy(reply + used, "]}", 3);
    return true;
}

static void init_pmic_monitor(void)
{
    // StickS3 internal I2C pins and M5PM1 address from the K150 pin map.
    const i2c_master_bus_config_t bus_config = {
        .i2c_port = I2C_NUM_0,
        .sda_io_num = GPIO_NUM_47,
        .scl_io_num = GPIO_NUM_48,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    const i2c_device_config_t device_config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = 0x6e,
        .scl_speed_hz = 100000,
    };
    i2c_master_bus_handle_t i2c;
    if (i2c_new_master_bus(&bus_config, &i2c) == ESP_OK &&
        i2c_master_bus_add_device(i2c, &device_config, &pmic) != ESP_OK)
        i2c_del_master_bus(i2c);
}

static bool pmic_read(uint8_t reg, uint8_t *out, size_t size)
{
    return pmic && i2c_master_transmit_receive(pmic, &reg, 1, out, size, 50) == ESP_OK;
}

static int pmic_voltage_mv(uint8_t reg)
{
    uint8_t reading[2];
    if (!pmic_read(reg, reading, sizeof(reading))) return -1;
    return reading[0] | ((int)reading[1] << 8);
}

#if STICK_PAIRED
#include "usb_recovery.h"
extern esp_err_t stick_retry_empty_port(void);
extern bool stick_root_connected(void);
static bool usb_recovery_idle(void);
static atomic_uint usb_retries;
#endif

static void usb_events(void *arg)
{
#if STICK_PAIRED
    usb_recovery_t recovery = {0};
#endif
    int previous = -2;
    for (;;) {
        const int count = configured_devices(0);
        if (count != previous) {
            last_enum_tick = xTaskGetTickCount();
            record_usb("count", count, NULL);
        }
        previous = count;
        uint32_t flags;
#if STICK_PAIRED
        if (count > 0) recovery = (usb_recovery_t){0};
        esp_err_t result = usb_host_lib_handle_events(count == 0 ? pdMS_TO_TICKS(150) : portMAX_DELAY, &flags);
        if (result == ESP_ERR_TIMEOUT && count == 0) {
            usb_host_lib_info_t info;
            bool empty = usb_host_lib_info(&info) == ESP_OK && !info.num_devices;
            int mv = empty ? pmic_voltage_mv(0x24) : -1;
            if (usb_retry_due(&recovery, xTaskGetTickCount() * portTICK_PERIOD_MS,
                              mv, empty && usb_recovery_idle())) {
                esp_err_t err = stick_retry_empty_port();
                if (err == ESP_OK) usb_retries++;
                record_usb("rescan", err, NULL);
            }
        } else {
            // Failed attaches may recur faster than the retry delay. Preserve
            // elapsed time across events, but retry only on a quiet, empty bus.
            ESP_ERROR_CHECK(result);
        }
#else
        ESP_ERROR_CHECK(usb_host_lib_handle_events(portMAX_DELAY, &flags));
#endif
    }
}

static void detected(usb_device_handle_t dev)
{
    const usb_device_desc_t *desc;
    if (usb_host_get_device_descriptor(dev, &desc) == ESP_OK) {
        last_device = ((unsigned)desc->idVendor << 16) | desc->idProduct;
        seen++;
        usb_device_info_t info;
        if (desc->idVendor == MOTOR_VID && desc->idProduct == MOTOR_PID &&
            usb_host_device_info(dev, &info) == ESP_OK) {
            last_enum_tick = xTaskGetTickCount();
            target_address = info.dev_addr;
            record_usb("target", info.dev_addr, NULL);
        }
    }
}

static void event(const cdc_acm_host_dev_event_data_t *e, void *arg)
{
    if (e->type == CDC_ACM_HOST_DEVICE_DISCONNECTED || e->type == CDC_ACM_HOST_ERROR) {
        if (e->type == CDC_ACM_HOST_ERROR) record_usb("cdc_error", e->data.error, NULL);
        else {
            target_address = 0;
            record_usb("disconnect", 0, NULL);
        }
        disconnected = true;
    }
}

static bool receive(const uint8_t *data, size_t n, void *arg)
{
    rx_bytes += n;
    for (size_t i = 0; i < n; ++i) {
        if (!xQueueSend(rx, data + i, 0)) {
            disconnected = true;
            break;
        }
    }
    return true;
}

// Even a device the filter will reject needs EP0 while reading its descriptor.
// Wait for those transient channels to be released before claiming all three
// CH343 endpoints. Recheck the address and VID/PID on every retry.
static uint8_t settled_target(void)
{
    const uint8_t address = target_address;
    const TickType_t last = last_enum_tick;
    if (!address || xTaskGetTickCount() - last < pdMS_TO_TICKS(SERIAL_SETTLE_MS))
        return 0;
    const int configured = configured_devices(address);
    usb_host_lib_info_t info;
    if (configured < 1 || usb_host_lib_info(&info) != ESP_OK ||
        info.num_devices != configured || last != last_enum_tick || address != target_address)
        return 0;
    return address;
}

static unsigned clock_ms(void) { return xTaskGetTickCount() * portTICK_PERIOD_MS; }
static void pause_ms(unsigned ms) { vTaskDelay(pdMS_TO_TICKS(ms)); }
static bool link_present(void)
{
    wifi_sta_list_t stations;
    return serial && !disconnected && gpio_get_level(GPIO_NUM_11) &&
           esp_wifi_ap_get_sta_list(&stations) == ESP_OK && stations.num == 1;
}
static const char *query(uint8_t id, dxl_operation_t op, int32_t *value);
static const char *send_antenna(uint8_t id, dxl_operation_t op, int32_t value);
#include "antenna.h"
#include "joints.h"

#ifndef STICK_DXL_READ_RELAY
#define STICK_DXL_READ_RELAY 0
#endif
#ifndef STICK_DXL_MOTION_RELAY
#define STICK_DXL_MOTION_RELAY 0
#endif
#if STICK_DXL_READ_RELAY && STICK_DXL_MOTION_RELAY
#error "The read and motion transports must never share a listener"
#endif
#if STICK_DXL_READ_RELAY || STICK_DXL_MOTION_RELAY
#include "relay_tcp.h"
#endif

#if STICK_PAIRED
static bool usb_recovery_idle(void)
{
    if (!xSemaphoreTake(bus, 0)) return false;
    bool idle = !serial && !target_address && !engine.online && engine.policy.phase == MOTION_IDLE;
    xSemaphoreGive(bus);
    return idle;
}
#endif

#if STICK_LAN_MOTION
// Only the low priority display task calls this. Never wait for the bus or
// format text while holding it. All stage names point to static literals.
static const char *screen_failure(const char *stage, const char *check)
{
    if (!stage || !strcmp(stage, "wire_header")) return NULL;
    if (!strcmp(stage, "policy") && check) {
        if (strstr(check, "present") || strstr(check, "request")) return "POSE";
        if (strstr(check, "goal")) return "GOAL";
        if (strstr(check, "range")) return "LIMIT";
        if (strstr(check, "torque")) return "TORQUE";
        if (strstr(check, "voltage")) return "VOLTAGE";
        if (strstr(check, "temp")) return "TEMP";
        if (strstr(check, "health")) return "HEALTH";
        if (strstr(check, "config")) return "CONFIG";
        if (strstr(check, "watchdog")) return "WATCHDOG";
        if (strstr(check, "pwm")) return "PWM";
        if (strstr(check, "feedback")) return "READ";
        if (strstr(check, "usb")) return "USB";
        if (strstr(check, "_age") || strstr(check, "lease")) return "TIMEOUT";
        return "PRECHECK";
    }
    if (!strcmp(stage, "key")) return "A CANCEL";
    if (!strcmp(stage, "link")) return "LINK LOST";
    if (strstr(stage, "expired") || strstr(stage, "timeout")) return "TIMEOUT";
    if (!strncmp(stage, "usb_", 4)) return "USB";
    if (!strncmp(stage, "wire_", 5)) return "NETWORK";
    return "GUARD";
}

bool display_snapshot(lcd_relay_t *out)
{
    if (!xSemaphoreTake(bus, 0)) return false;
    const motion_link_t current = current_link();
    const bool online = engine.online && motion_attached(bound_link, current);
    const bool off = motion_off_confirmed(&engine, bound_link, current);
    const motion_phase_t phase = engine.policy.phase;
    const bool recent = failure_recorded && bound_link.usb == current.usb &&
                        clock_ms() - motion_failure.at_ms < 30000u;
    const motion_failure_t last = motion_failure;
    xSemaphoreGive(bus);

    *out = (lcd_relay_t){.ip = lan_snapshot().address, .state = "NO SESSION"};
    if (phase == MOTION_STOPPING) out->state = "STOPPING";
    else if (online) {
        switch (phase) {
        case MOTION_PRESSING: out->state = "A HELD"; break;
        case MOTION_ARMED: out->state = "ARMED"; break;
        case MOTION_PRELOADING: out->state = "PRELOAD"; break;
        case MOTION_ENABLING: out->state = "ENABLING"; break;
        case MOTION_ACTIVE: out->state = "TORQUE ON"; break;
        default: out->state = off ? "TORQUE OFF" : "CONNECTED"; break;
        }
    } else if (current.usb_ready) {
        if (recent) {
            out->failure = screen_failure(last.stage, last.enable.check);
            out->motor = last.enable.mismatch_id;
        }
        if (off) out->state = "TORQUE OFF";
        else if (recent) out->state = "ENDED";
    }
    return true;
}
#endif

static void connect_serial(void *arg)
{
    esp_err_t previous_open = ESP_OK;
    cdc_acm_host_open_config_t cfg = {
        .vid = MOTOR_VID, .pid = MOTOR_PID, .interface_idx = 0,
        .connection_timeout_ms = 50, .out_buffer_size = 64, .in_buffer_size = 64,
        .event_cb = event, .data_cb = receive,
    };
    for (;;) {
        cfg.dev_addr = settled_target();
        if (!cfg.dev_addr) {
            vTaskDelay(pdMS_TO_TICKS(25));
            continue;
        }
        cdc_acm_dev_hdl_t dev = NULL;
        disconnected = false;
        esp_err_t err = cdc_acm_host_open_v2(&cfg, &dev);
        if (err != previous_open || err == ESP_OK) record_usb("open", err, NULL);
        previous_open = err;
        if (err == ESP_OK) {
            cdc_acm_line_coding_t line = {.dwDTERate = 1000000, .bDataBits = 8};
            err = cdc_acm_host_line_coding_set(dev, &line);
            record_usb("line", err, NULL);
            if (err == ESP_OK) {
                err = cdc_acm_host_set_control_line_state(dev, true, true);
                record_usb("control", err, NULL);
            }
        }
        usb_error = err;
        if (err == ESP_OK) {
            xSemaphoreTake(bus, portMAX_DELAY);
            serial = dev;
#if STICK_DXL_READ_RELAY || STICK_DXL_MOTION_RELAY
            ++serial_epoch;
#endif
            display_usb(!disconnected);
            xSemaphoreGive(bus);
            while (!disconnected) {
#if !STICK_DXL_MOTION_RELAY
                if (xSemaphoreTake(bus, 0)) {
                    sample_key(clock_ms(), !gpio_get_level(GPIO_NUM_11));
                    xSemaphoreGive(bus);
                }
#endif
                pause_ms(25);
            }
            display_usb(false);
            xSemaphoreTake(bus, portMAX_DELAY);
            disarm();
            serial = NULL;
            xSemaphoreGive(bus);
            usb_error = ESP_ERR_INVALID_STATE;
        }
        if (dev) cdc_acm_host_close(dev);
        vTaskDelay(pdMS_TO_TICKS(300));
    }
}

static const char *exchange(uint8_t id, int32_t *value, dxl_attempt_t *a,
                            const uint8_t *packet, size_t len)
{
    if (!len || !serial || disconnected) return "disconnected";
    xQueueReset(rx);
    if (cdc_acm_host_data_tx_blocking(serial, packet, len, 75) != ESP_OK) return "tx";
    size_t expected = 7;
    TickType_t start = xTaskGetTickCount();
    while (a->size < expected) {
        TickType_t elapsed = xTaskGetTickCount() - start;
        if (elapsed >= pdMS_TO_TICKS(60) ||
            !xQueueReceive(rx, a->raw + a->size, pdMS_TO_TICKS(60)-elapsed))
            return disconnected ? "disconnected" : "timeout";
        if (++a->size == 7) {
            expected += a->raw[5];
            if (expected > sizeof(a->raw) || a->raw[6]) return "length";
        }
    }
    if (disconnected) return "disconnected";
    return dxl_rejection(a->raw, a->size, id, a->op, value, &a->alert);
}

static const char *send_antenna(uint8_t id, dxl_operation_t op, int32_t value)
{
    if (!gesture.consumed || gesture.id != id ||
        (!(op == DXL_TORQUE && value == 0) && !link_present()))
        return "link";
    uint8_t packet[16];
    size_t len = dxl_write_antenna(packet, id, op, value);
    dxl_attempt_t ack = {.op = DXL_ACK};
    const char *error = exchange(id, NULL, &ack, packet, len);
    if (error) failures++;
    return error;
}

// Called under bus lock. The CDC task never takes that lock.
static const char *query(uint8_t id, dxl_operation_t op, int32_t *value)
{
    if (id < 10 || id > 18) return "id";
    if ((unsigned)op >= sizeof(dxl_ops)/sizeof(*dxl_ops)) return "operation";
    dxl_attempt_t *a = &attempts[id - 10];
    a->op = op;
    a->size = 0;
    TickType_t start = xTaskGetTickCount();
    uint8_t packet[16];
    size_t len = dxl_request(packet, id, op);
    const char *failure = exchange(id, value, a, packet, len);
    a->ms = (xTaskGetTickCount() - start) * portTICK_PERIOD_MS;
    a->result = failure ? failure : (a->alert ? "alert" : "ok");
    if (failure) failures++;
    return failure;
}

// The two replies are independent. A failed read has no value or alert bit.
static bool fault_report(char *out, size_t capacity)
{
    size_t used = 0;
    for (int id = 10; id <= 18; ++id) {
        int32_t status, telemetry;
        char hardware[12] = "null", voltage[12] = "null", temperature[12] = "null";
        const char *error = query(id, DXL_FAULT, &status);
        const char *alert = error ? "null" : (attempts[id - 10].alert ? "true" : "false");
        if (!error) snprintf(hardware, sizeof(hardware), "%d", (int)status);
        const char *aux_error = query(id, DXL_TELEMETRY, &telemetry);
        const char *aux_alert = aux_error ? "null" : (attempts[id - 10].alert ? "true" : "false");
        if (!aux_error) {
            snprintf(voltage, sizeof(voltage), "%u", (unsigned)telemetry & 0xffff);
            snprintf(temperature, sizeof(temperature), "%u", (unsigned)telemetry >> 16);
        }
        int len = snprintf(out + used, capacity - used,
            "%s{\"id\":%d,\"hardware_error_status\":%s,\"alert\":%s,\"error\":%s%s%s,"
            "\"input_voltage_decivolts\":%s,\"temperature_c\":%s,\"telemetry_alert\":%s,"
            "\"telemetry_error\":%s%s%s}",
            id == 10 ? "{\"faults\":[" : ",", id, hardware, alert,
            error ? "\"" : "", error ? error : "null", error ? "\"" : "",
            voltage, temperature, aux_alert,
            aux_error ? "\"" : "", aux_error ? aux_error : "null", aux_error ? "\"" : "");
        if (len < 0 || (size_t)len >= capacity - used) return false;
        used += len;
    }
    if (capacity - used < 3) return false;
    memcpy(out + used, "]}", 3);
    return true;
}

static esp_err_t reject(httpd_req_t *req, const char *status, const char *message)
{
    char body[128];
    snprintf(body, sizeof(body), "{\"ok\":false,\"message\":\"%s\"}", message);
    httpd_resp_set_status(req, status);
    httpd_resp_sendstr(req, body);
    return ESP_FAIL; // close connection, including any unread request body
}

static const char *boolean(bool flag) { return flag ? "true" : "false"; }

static int charger_state(void)
{
    uint8_t direction, function, inputs;
    if (pmic_read(0x10, &direction, 1) && !(direction & 1) &&
        pmic_read(0x16, &function, 1) && !(function & 3) &&
        pmic_read(0x12, &inputs, 1)) {
        return !(inputs & 1);
    }
    return -1;
}

#if STICK_LAN_MOTION
lcd_power_t display_power(void)
{
    int mv = pmic_voltage_mv(0x22);
    if (mv <= 0 || mv >= 9995) return (lcd_power_t){0};
    return (lcd_power_t){.centivolts = (mv + 5) / 10, .charging = charger_state() == 1};
}
#endif

static esp_err_t power_report(httpd_req_t *req)
{
    // M5PM1 battery voltage and USB VIN in mV. K150 charge status is PYG0,
    // open drain with a board pull-up. Trust it only when PYG0 is an input.
    char usb[12] = "null", battery[12] = "null";
    int vin_mv = pmic_voltage_mv(0x24), battery_mv = pmic_voltage_mv(0x22);
    if (vin_mv >= 0) snprintf(usb, sizeof(usb), "%d", vin_mv);
    if (battery_mv > 0) snprintf(battery, sizeof(battery), "%d", battery_mv);
    int charging = charger_state();
    const char *charger_active = charging < 0 ? "null" : boolean(charging);
    char reply[96];
    snprintf(reply, sizeof(reply),
             "{\"usb_input_mv\":%s,\"battery_mv\":%s,\"charger_active\":%s}",
             usb, battery, charger_active);
    return httpd_resp_sendstr(req, reply);
}

static bool antenna_snapshot(uint8_t id, char *reply, size_t size)
{
    antenna_t a = {.id = id};
    if (read_settings(&a) || !read_health(&a, &a.failure)) return false;
    char startup[12] = "null";
    if (a.firmware_version >= 46) {
        int32_t bits;
        if (!read_antenna(&a, DXL_STARTUP, &bits)) return false;
        snprintf(startup, sizeof(startup), "%d", (int)bits);
    }
    int len = snprintf(reply, size,
        "{\"id\":%u,\"model\":%d,\"firmware_version\":%d,\"startup_configuration\":%s,"
        "\"mode\":%d,\"drive\":%d,\"offset\":%d,\"min\":%d,\"max\":%d,"
        "\"torque\":%d,\"watchdog\":%d,\"shutdown\":%d,\"pwm\":%d,\"accel\":%d,"
        "\"speed\":%d,\"goal\":%d,\"initial_raw\":%d,\"hardware_error_status\":%d,"
        "\"input_voltage_decivolts\":%d,\"temperature_c\":%d}",
        (unsigned)a.id, (int)a.model, (int)a.firmware_version, startup, (int)a.mode, (int)a.drive,
        (int)a.offset, (int)a.min, (int)a.max, (int)a.torque, (int)a.watchdog,
        (int)a.shutdown, (int)a.pwm, (int)a.accel, (int)a.speed, (int)a.goal, (int)a.raw,
        (int)a.fault, (int)a.voltage, (int)a.temperature);
    return len >= 0 && (size_t)len < size;
}

static void issue_json(char out[192], const issue_t *d)
{
    if (!d->reason) { strcpy(out, "null"); return; }
    char actual[12] = "null";
    if (!strcmp(d->stage, "compare")) snprintf(actual, sizeof(actual), "%d", (int)d->actual);
    snprintf(out, 192,
        "{\"register\":\"%s\",\"address\":%u,\"stage\":\"%s\",\"reason\":\"%s\","
        "\"expected\":%d,\"actual\":%s}", dxl_ops[d->op].name,
        (unsigned)dxl_ops[d->op].address, d->stage, d->reason, (int)d->expected, actual);
}

static esp_err_t wiggle(httpd_req_t *req)
{
    char body[128];
    if (!req->content_len || req->content_len >= sizeof(body))
        return reject(req, "400 Bad Request", "Invalid body length");
    size_t n = 0;
    while (n < req->content_len) {
        int got = httpd_req_recv(req, body+n, req->content_len-n);
        if (got <= 0) return ESP_FAIL;
        n += got;
    }
    body[n] = 0;
    cJSON *obj = cJSON_ParseWithOpts(body, NULL, true);
    cJSON *delta = cJSON_GetObjectItemCaseSensitive(obj, "delta_ticks");
    cJSON *dry = cJSON_GetObjectItemCaseSensitive(obj, "dry_run");
    cJSON *selected = cJSON_GetObjectItemCaseSensitive(obj, "id");
    uint8_t id = selected ? 18 : 17;
    bool valid = strlen(body) == n && cJSON_IsObject(obj) && cJSON_IsNumber(delta) &&
        cJSON_IsBool(dry) && (selected
            ? cJSON_GetArraySize(obj) == 3 && cJSON_IsNumber(selected) &&
              selected->valuedouble == 18 && delta->valuedouble == LEFT_SWEEP_TICKS
            : cJSON_GetArraySize(obj) == 2 && (delta->valuedouble == -40 || delta->valuedouble == 40));
    bool live = cJSON_IsFalse(dry);
    int ticks = valid ? delta->valueint : 0;
    cJSON_Delete(obj);
    if (!valid) return reject(req, "400 Bad Request", "Invalid wiggle");
    antenna_t a;
    char receipt[1408], failure[192], cleanup[192], restored_goal[12] = "null";
    char observed_goal[12] = "null";
    xSemaphoreTake(bus, portMAX_DELAY);
    const char *error = request_antenna(&a, id, ticks, live);
    issue_json(failure, &a.failure);
    issue_json(cleanup, &a.cleanup_failure);
    if (a.restored) snprintf(restored_goal, sizeof(restored_goal), "%d", (int)a.restored_goal);
    if (a.goal_mirrored) snprintf(observed_goal, sizeof(observed_goal), "%d", (int)a.observed_goal);
    int nbytes = snprintf(receipt, sizeof(receipt),
        "{\"ok\":%s,\"reason\":\"%s\",\"id\":%u,\"delta_ticks\":%d,\"dry_run\":%s,"
        "\"enable_attempted\":%s,\"restore_pending\":%s,"
        "\"failure\":%s,\"cleanup_failure\":%s,\"restored_goal\":%s,"
        "\"settings_restored\":%s,\"goal_mirrored\":%s,\"observed_goal\":%s,"
        "\"executed\":%s,\"torque_off\":%s,\"restored\":%s,\"consumed\":%s,"
        "\"armable\":%s,\"armed\":false,\"initial_raw\":%d,\"start\":%d,\"target\":%d,"
        "\"peak\":%d,\"returned\":%d,\"model\":%d,\"drive\":%d,\"mode\":%d,"
        "\"hold_required_ms\":%u,\"hold_ms\":%u,\"held_samples\":%u,"
        "\"return_hold_ms\":%u,\"return_held_samples\":%u,"
        "\"offset\":%d,\"min\":%d,\"max\":%d,\"torque\":%d,\"shutdown\":%d,\"watchdog\":%d,"
        "\"pwm\":%d,\"cap\":%d,\"accel\":%d,\"speed\":%d,\"goal\":%d,"
        "\"restore_goal\":%d,\"goal_normalized\":%s,\"hardware_error_status\":%d,"
        "\"input_voltage_decivolts\":%d,\"temperature_c\":%d}",
        boolean(!error), error ? error : "ok", (unsigned)a.id, ticks, boolean(!live),
        boolean(a.enable_attempted), boolean(a.setup_started && !a.settings_restored),
        failure, cleanup, restored_goal,
        boolean(a.settings_restored), boolean(a.goal_mirrored), observed_goal,
        boolean(a.executed), boolean(a.torque_off), boolean(a.restored), boolean(gesture.consumed),
        boolean(gesture.pending), (int)a.raw, (int)a.start, (int)a.target,
        (int)a.peak, (int)a.returned, (int)a.model, (int)a.drive, (int)a.mode,
        (unsigned)GESTURE_HOLD_MS, a.hold_ms, a.held_samples, a.return_hold_ms, a.return_held_samples,
        (int)a.offset, (int)a.min, (int)a.max, (int)a.torque, (int)a.shutdown, (int)a.watchdog,
        (int)a.pwm, (int)a.cap, (int)a.accel, (int)a.speed, (int)a.goal,
        (int)a.restore_goal, boolean(a.goal_normalized), (int)a.fault, (int)a.voltage, (int)a.temperature);
    xSemaphoreGive(bus);
    if (nbytes < 0 || nbytes >= sizeof(receipt))
        return reject(req, "500 Internal Server Error", "Receipt too large");
    return httpd_resp_sendstr(req, receipt);
}

static esp_err_t handle(httpd_req_t *req)
{
#if STICK_PAIRED
    char expected[7 + sizeof(STICK_TOKEN)] = "Bearer ";
    memcpy(expected + 7, STICK_TOKEN, sizeof(STICK_TOKEN));
#else
    const char expected[] = "Bearer " STICK_TOKEN;
#endif
    char auth[sizeof(expected)];
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
#if STICK_LAN
    lan_state_t link = lan_snapshot();
    char station_ip[16];
    if (!lan_client(httpd_req_to_sockfd(req), link) ||
        !inet_ntop(AF_INET, &link.address, station_ip, sizeof(station_ip)))
        return reject(req, "403 Forbidden", "Local station clients only");
#endif
    if (httpd_req_get_hdr_value_str(req, "Authorization", auth, sizeof(auth)) != ESP_OK ||
        strcmp(auth, expected))
        return reject(req, "401 Unauthorized", "Unauthorized");
    if (req->method == HTTP_POST) {
        if (STICK_DXL_READ_RELAY || STICK_DXL_MOTION_RELAY)
            return reject(req, "403 Forbidden", "Read-only HTTP relay");
        return wiggle(req);
    }
    if (!strcmp(req->uri, "/power")) return power_report(req);

    uint8_t snapshot_id = 0;
    if (!strcmp(req->uri, "/antenna") || !strcmp(req->uri, "/antenna?id=17")) snapshot_id = 17;
    else if (!strcmp(req->uri, "/antenna?id=18")) snapshot_id = 18;
    else if (!strncmp(req->uri, "/antenna?", 9))
        return reject(req, "400 Bad Request", "Expected id=17 or id=18");

    char reply[4096];
    xSemaphoreTake(bus, portMAX_DELAY);
    bool ready = serial && !disconnected;
#if STICK_DXL_MOTION_RELAY
    if (strcmp(req->uri, "/status") && (engine.online || engine.policy.phase == MOTION_STOPPING)) {
        xSemaphoreGive(bus);
        return reject(req, "409 Conflict", "Motor bus reserved");
    }
#endif
    if (!strcmp(req->uri, "/status")) {
        const unsigned snapshot_ms = clock_ms();
#if STICK_DXL_MOTION_RELAY
        // Snapshot the protected state, then let the supervisor and USB
        // worker run throughout enumeration, formatting and HTTP output.
        const bool online = engine.online;
        const bool diagnostics = !online;
        const motion_phase_t phase = engine.policy.phase;
#if STICK_LOCAL_LOOP
        const unsigned queued = playout.count, delivered = playout.delivered, skipped = playout.skipped;
        const unsigned samples=playout.samples, steps=playout.steps;
        const bool local_loop=online && playout.local;
        const unsigned passive=online ? engine.policy.passive : 0;
        const bool hold_session=online && engine.policy.hold_on_gap;
        const bool holding=hold_session && engine.policy.phase==MOTION_ACTIVE && playout.paused;
        const unsigned pauses=playout.pauses;
        const bool latched=engine.fault_latched;
        const bool cleanup=engine.cleanup_pending && engine.off_verified && ready &&
                           bound_link.usb==serial_epoch;
        const unsigned fault_register=latched ? engine.monitor_address : 0;
        const unsigned fault_id=latched ? engine.monitor_id : 0;
        const int fault_value=latched ? engine.monitor_value : 0;
#endif
        const motion_failure_t failure_snapshot = motion_failure;
#if STICK_LAN
        const bool off = motion_off_confirmed(&engine, bound_link, current_link());
#else
        const bool off = ready && bound_link.usb == serial_epoch && engine.off_verified;
#endif
        const int vin_mv = online ? -1 : pmic_voltage_mv(0x24);
        xSemaphoreGive(bus);
#else
        const bool diagnostics = true;
#endif
        unsigned last = last_device;
        const int count = diagnostics ? configured_devices(0) : -1;
        char configured[12] = "null";
        if (count >= 0) snprintf(configured, sizeof(configured), "%d", count);
        usb_host_lib_info_t info;
        char objects[12] = "null";
        if (diagnostics && usb_host_lib_info(&info) == ESP_OK)
            snprintf(objects, sizeof(objects), "%d", info.num_devices);
        char voltage[12] = "null";
#if !STICK_DXL_MOTION_RELAY
        const int vin_mv = pmic_voltage_mv(0x24);
#endif
        if (vin_mv >= 0) snprintf(voltage, sizeof(voltage), "%d", vin_mv);
#if STICK_DXL_MOTION_RELAY
        char failure[MOTION_FAILURE_SIZE];
        motion_failure_json(failure, &failure_snapshot);
        snprintf(reply, sizeof(reply), "{\"usb_connected\":%s,\"dxl_tcp_motion\":true,"
                 "\"motion_failure\":%s,"
#if STICK_LAN_MOTION
#if STICK_LOCAL_LOOP
                 "\"motion_protocol\":3,\"local_loop\":%s,\"position_samples\":%u,\"local_steps\":%u,"
                 "\"queued\":%u,\"delivered\":%u,\"skipped\":%u,\"fault_latched\":%s,"
                 "\"last_register\":%u,\"fault_motor\":%u,\"fault_value\":%d,"
                 "\"motion_hold\":true,\"hold_session\":%s,\"motion_paused\":%s,\"motion_pauses\":%u,"
                 "\"antenna_isolation\":1,\"passive_antennas\":%u,"
                 "\"sleep_hold\":1,\"antenna_jitter\":1,\"cleanup_pending\":%s,"
#endif
                 "\"motion_late_reads\":%u,\"motion_late_goals\":%u,\"motion_arm_pending\":%s,"
#endif
                 "\"read_only\":false,\"wiggle_once\":false,\"left_sweep\":false,"
                 "\"motion_session\":%s,\"motion_armed\":%s,\"motion_active\":%s,"
                 "\"motion_stop_pending\":%s,\"torque_off_verified\":%s,"
#if STICK_LAN
                 "\"network_mode\":\"station\",\"station_ip\":\"%s\",\"station_mac\":\"%s\","
                 "\"dxl_tcp_read_only\":false,\"dxl_tcp_authenticated_read\":false,\"torque_read\":true,"
                 "\"fault_register_read\":true,\"antenna_readiness\":true,\"joints_read\":true,"
#endif
#else
        unsigned remaining = ready ? armed_ms(clock_ms()) : 0;
        snprintf(reply, sizeof(reply), "{\"usb_connected\":%s,\"armed\":%s,"
#if STICK_DXL_READ_RELAY
                 "\"wiggle_once\":false,\"armable\":%s,\"consumed\":%s,\"arm_remaining_ms\":%u,"
                 "\"read_only\":true,\"fault_register_read\":true,\"antenna_readiness\":true,\"joints_read\":true,"
#if STICK_LAN
                 "\"left_sweep\":false,\"network_mode\":\"station\",\"station_ip\":\"%s\","
                 "\"station_mac\":\"%s\",\"dxl_tcp_motion\":false,\"dxl_tcp_authenticated_read\":true,"
                 "\"dxl_tcp_read_only\":false,"
#else
                 "\"left_sweep\":false,\"dxl_tcp_read_only\":true,"
#endif
#else
                 "\"wiggle_once\":true,\"armable\":%s,\"consumed\":%s,\"arm_remaining_ms\":%u,"
                 "\"read_only\":false,\"fault_register_read\":true,\"antenna_readiness\":true,\"joints_read\":true,"
                 "\"left_sweep\":true,\"gesture_profile\":\"" GESTURE_PROFILE "\","
#endif
#endif
                 "\"devices_seen\":%u,\"last_device\":\"%04x:%04x\","
                 "\"usb_error\":\"%s\",\"rx_bytes\":%u,\"failed_queries\":%u,\"lcd_status\":\"%s\","
#if STICK_PAIRED
                 "\"camera_state\":\"%s\",\"camera_width\":%u,\"camera_height\":%u,\"camera_error\":%d,"
                 "\"usb_retries\":%u,\"root_connected\":%s,"
#endif
                 "\"usb_input_mv\":%s,\"configured_devices\":%s,\"motor_only\":true,"
                 "\"usb_device_objects\":%s,\"serial_settle_ms\":%u,\"uptime_ms\":%u,\"usb_events\":[",
#if STICK_DXL_MOTION_RELAY
                 boolean(ready), failure,
#if STICK_LAN_MOTION
#if STICK_LOCAL_LOOP
                 boolean(local_loop), samples, steps, queued, delivered, skipped, boolean(latched),
                 fault_register, fault_id, fault_value, boolean(hold_session), boolean(holding), pauses, passive, boolean(cleanup),
#endif
                 atomic_load(&motion_late_reads), atomic_load(&motion_late_goals),
                 boolean(phase == MOTION_PRESSING || phase == MOTION_PRELOADING || phase == MOTION_ENABLING),
#endif
                 boolean(online), boolean(phase == MOTION_ARMED),
                 boolean(phase == MOTION_ACTIVE), boolean(phase == MOTION_STOPPING),
                 boolean(off),
#if STICK_LAN
                 station_ip, station_mac,
#endif
#else
                 boolean(ready), boolean(remaining != 0), boolean(ready && gesture.pending && !gesture.armed),
                 boolean(gesture.consumed), remaining,
#if STICK_LAN
                 station_ip, station_mac,
#endif
#endif
                 atomic_load(&seen), last >> 16, last & 65535,
                 esp_err_to_name(usb_error), atomic_load(&rx_bytes), atomic_load(&failures), display_status(),
#if STICK_PAIRED
                 atomic_load(&camera_state), (unsigned)camera_width, (unsigned)camera_height, (int)camera_error,
                 (unsigned)usb_retries, boolean(stick_root_connected()),
#endif
                 voltage, configured, objects, (unsigned)SERIAL_SETTLE_MS,
                 snapshot_ms);
#if !STICK_DXL_MOTION_RELAY
        xSemaphoreGive(bus);
#endif
        // Keep live polls small. Long offline histories must never suppress
        // the current link state or the supervisor's first failure report.
        const size_t prefix = strlen(reply);
        if (!diagnostics || !append_history(reply, sizeof(reply))) {
            static const char omitted[] = "],\"diagnostics_omitted\":true}";
            if (prefix + sizeof(omitted) > sizeof(reply))
                return reject(req, "500 Internal Server Error", "Status too large");
            memcpy(reply + prefix, omitted, sizeof(omitted));
        }
        return httpd_resp_sendstr(req, reply);
    } else if (!ready) {
        if (snapshot_id == 17) display_read(LCD_ERROR);
        xSemaphoreGive(bus);
        return reject(req, "503 Service Unavailable", "USB serial unavailable");
#if STICK_LAN_MOTION
    } else if (!strcmp(req->uri, "/torque")) {
        if (!torque_report(reply, sizeof(reply)) || disconnected) {
            xSemaphoreGive(bus);
            return reject(req, "502 Bad Gateway", "Incomplete torque batch");
        }
#endif
    } else if (!strcmp(req->uri, "/joints")) {
        if (!joint_report(reply, sizeof(reply)) || disconnected) {
            xSemaphoreGive(bus);
            return reject(req, "502 Bad Gateway", "Incomplete joint position batch");
        }
    } else if (snapshot_id) {
        if (snapshot_id == 17) display_read(LCD_READING);
        bool ok = antenna_snapshot(snapshot_id, reply, sizeof(reply));
        if (snapshot_id == 17) display_read(ok ? LCD_OK : LCD_ERROR);
        if (!ok) {
            xSemaphoreGive(bus);
            return reject(req, "502 Bad Gateway", "Antenna snapshot unavailable");
        }
    } else if (!strcmp(req->uri, "/faults")) {
        if (!fault_report(reply, sizeof(reply))) {
            xSemaphoreGive(bus);
            return reject(req, "500 Internal Server Error", "Fault report too large");
        }
    } else if (!strcmp(req->uri, "/scan")) {
        strcpy(reply, "{\"ids\":[");
        bool first = true;
        for (int id = 10; id <= 18; id++) {
            if (query(id, DXL_PING, NULL)) continue;
            snprintf(reply+strlen(reply), 5, "%s%d", first ? "" : ",", id);
            first = false;
        }
        char alerts[32];
        alert_ids(alerts);
        snprintf(reply + strlen(reply), sizeof(reply) - strlen(reply),
                 "],\"alert_ids\":[%s]}", alerts);
    } else {
        char q[6];
        if (strncmp(req->uri, "/read?", 6) ||
            httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
            strncmp(q, "id=1", 4) || q[4] < '0' || q[4] > '8') {
            xSemaphoreGive(bus);
            return reject(req, "400 Bad Request", "Expected id=10 through id=18");
        }
        int id = 10 + q[4] - '0';
        int32_t ticks;
        if (query(id, DXL_POSITION, &ticks)) {
            xSemaphoreGive(bus);
            return reject(req, "502 Bad Gateway", "No valid position reply");
        }
        snprintf(reply, sizeof(reply), "{\"id\":%d,\"position_ticks\":%d,\"alert\":%s}",
                 id, (int)ticks, attempts[id - 10].alert ? "true" : "false");
    }
    xSemaphoreGive(bus);
    return httpd_resp_sendstr(req, reply);
}

void app_main(void)
{
#if STICK_PAIRED
    if (!load_pair_config()) return;
#endif
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
#if STICK_LAN
#if STICK_DXL_MOTION_RELAY
    if (!strcmp(STICK_MOTION_TOKEN, STICK_LAN_DXL_TOKEN) ||
        !strcmp(STICK_MOTION_TOKEN, STICK_LAN_HTTP_TOKEN)) abort();
#endif
    lan_start();
#else
    esp_netif_create_default_wifi_ap();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    wifi_config_t ap = {.ap = {.ssid = STICK_SSID, .password = STICK_PASSWORD,
        .channel = 6, .authmode = WIFI_AUTH_WPA2_PSK, .max_connection = 1}};
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
#if STICK_DXL_MOTION_RELAY
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, motion_ap_event, NULL));
#endif
    ESP_ERROR_CHECK(esp_wifi_start());
#endif
    init_pmic_monitor();
    const gpio_config_t key = {
        .pin_bit_mask = 1ULL << GPIO_NUM_11, .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE, .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&key));

    bus = xSemaphoreCreateMutex();
#if STICK_DXL_READ_RELAY || STICK_DXL_MOTION_RELAY
    rx = xQueueCreate(RELAY_RX_QUEUE, 1);
#else
    rx = xQueueCreate(128, 1);
#endif
    if (!bus || !rx) abort();
    const usb_host_config_t usb = {
        .intr_flags = ESP_INTR_FLAG_LEVEL1, .enum_filter_cb = motor_filter,
    };
    ESP_ERROR_CHECK(usb_host_install(&usb));
#if STICK_PAIRED
    const bool camera_installed = install_camera();
#endif
    if (!xTaskCreate(usb_events, "usb", 4096, NULL, 5, NULL)) abort();
    const cdc_acm_host_driver_config_t driver = {
        .driver_task_stack_size = 4096, .driver_task_priority = 6,
        .xCoreID = 0, .new_dev_cb = detected,
    };
    ESP_ERROR_CHECK(cdc_acm_host_install(&driver));
    if (!xTaskCreate(connect_serial, "serial", 4096, NULL, 4, NULL)) abort();

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 8080;
    config.stack_size = 11264;
    config.lru_purge_enable = true;
#if STICK_LAN
    config.max_open_sockets = 4; // Paired config reserves a further two sockets for video.
#endif
    const char *paths[] = {
        "/status", "/scan", "/read", "/faults", "/wiggle", "/antenna", "/power", "/joints",
#if STICK_LAN_MOTION
        "/torque",
#endif
    };
    config.max_uri_handlers = sizeof(paths) / sizeof(*paths);
    httpd_handle_t server;
    ESP_ERROR_CHECK(httpd_start(&server, &config));
    for (size_t i = 0; i < sizeof(paths)/sizeof(*paths); i++) {
        httpd_uri_t route = {.uri = paths[i], .method = !strcmp(paths[i], "/wiggle") ? HTTP_POST : HTTP_GET,
                             .handler = handle};
        ESP_ERROR_CHECK(httpd_register_uri_handler(server, &route));
    }
    display_start(pmic);
#if STICK_LAN && STICK_DXL_READ_RELAY
    if (!xTaskCreate(relay_server, "lan-read", 6144, NULL, 4, NULL)) abort();
#elif STICK_DXL_READ_RELAY
    xTaskCreate(relay_server, "dxl-read", 4096, NULL, 4, NULL);
#elif STICK_DXL_MOTION_RELAY
    if (!xTaskCreate(motion_supervisor, "dxl-watch", 5120, NULL, 5, NULL)) abort();
    if (!xTaskCreate(relay_server, "dxl-motion", 7168, NULL, 4, NULL)) abort();
#endif
#if STICK_PAIRED
    if (!camera_installed || !xTaskCreate(camera_listener, "camera-tls", 8192, NULL, 2, NULL)) {
        camera_enabled = false;
        camera_state = "unavailable";
    }
    while (camera_client) ESP_ERROR_CHECK(usb_host_client_handle_events(camera_client, portMAX_DELAY));
#endif
}

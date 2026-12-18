#include <stdatomic.h>
#include "display_view.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/spi_master.h"
#include "soc/soc_caps.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

// M5Stack K150. These are LCD pins only. GPIO19/20 remain USB.
enum { DC = 45, RST = 21, BL = 38, CS = 41, MOSI = 39, SCK = 40 };
static spi_device_handle_t lcd;
static atomic_bool usb_ready;
static atomic_int read_state, status;

void display_usb(bool ready) { usb_ready = ready; }
void display_read(lcd_read_t result) { read_state = result; }
const char *display_status(void)
{
    static const char *const names[] = {"starting", "running", "failed"};
    return names[atomic_load(&status)];
}

static bool power_lcd(i2c_master_dev_handle_t pmic)
{
    // M5GFX sticks3_power_on: only GPIO2 (L3B_EN) of the 0x2050 M5PM1.
    // Keep the existing 100 kHz I2C/sleep config and all other rails intact.
    uint8_t id_reg = 0, id[2];
    if (!pmic || i2c_master_transmit_receive(pmic, &id_reg, 1, id, 2, 50) != ESP_OK ||
        id[0] != 0x50 || id[1] != 0x20) return false;
    const uint8_t fields[][3] = {
        {0x16, 0x30, 0}, {0x10, 4, 4}, {0x13, 4, 0}, {0x11, 4, 4}
    };
    for (unsigned i = 0; i < 4; ++i) {
        const uint8_t *f = fields[i];
        uint8_t before, after;
        if (i2c_master_transmit_receive(pmic, f, 1, &before, 1, 50) != ESP_OK) return false;
        uint8_t data[] = {f[0], (before & ~f[1]) | f[2]};
        if (before == data[1]) continue;
        if (i2c_master_transmit(pmic, data, 2, 50) != ESP_OK ||
            i2c_master_transmit_receive(pmic, f, 1, &after, 1, 50) != ESP_OK ||
            (after & f[1]) != f[2]) return false;
    }
    return true;
}

// One owner. Keep the transaction and payload alive even if SPI times out.
// A timeout ends this task permanently, so its buffers cannot be reused.
static bool transfer(int dc, const void *src, size_t length)
{
    static spi_transaction_t tx;
    static uint8_t payload[60];
    _Static_assert(sizeof(payload) <= SOC_SPI_MAXIMUM_BUFFER_SIZE, "SPI FIFO capacity");
    const uint8_t *bytes = src;
    if (gpio_set_level(DC, dc) != ESP_OK) return false;
    while (length) {
        size_t n = length < sizeof(payload) ? length : sizeof(payload);
        memcpy(payload, bytes, n);
        tx = (spi_transaction_t){.length = n * 8, .tx_buffer = payload};
        spi_transaction_t *done = NULL;
        if (spi_device_queue_trans(lcd, &tx, pdMS_TO_TICKS(50)) != ESP_OK ||
            spi_device_get_trans_result(lcd, &done, pdMS_TO_TICKS(50)) != ESP_OK ||
            done != &tx) return false;
        bytes += n;
        length -= n;
    }
    return true;
}

static bool cmd(uint8_t code) { return transfer(0, &code, 1); }

static bool render(int top, int height, const lcd_card_t *card, face_frame_t frame)
{
    uint16_t line[LCD_WIDTH];
    unsigned first = top + 40, end = first + height - 1;
    uint8_t col[] = {0, 52, 0, 52 + LCD_WIDTH - 1};
    uint8_t row[] = {first >> 8, first, end >> 8, end};
    // Dedicated SPI3 bus. Keep CS asserted through RAMWR and every pixel.
    if (gpio_set_level(CS, 0) != ESP_OK ||
        !cmd(0x2a) || !transfer(1, col, 4) || !cmd(0x2b) ||
        !transfer(1, row, 4) || !cmd(0x2c)) return false;
    for (int y = 0; y < height; ++y) {
        draw_row(line, card ? y : top+y, card, frame);
        if (!transfer(1, line, sizeof(line))) return false;
    }
    return gpio_set_level(CS, 1) == ESP_OK;
}

static bool start_panel(void)
{
    spi_bus_config_t pins = {
        .sclk_io_num = SCK, .mosi_io_num = MOSI, .miso_io_num = -1,
        .quadwp_io_num = -1, .quadhd_io_num = -1,
    };
    spi_device_interface_config_t dev = {
        .clock_speed_hz = 20000000, .spics_io_num = -1, .queue_size = 1,
    };
    if (spi_bus_initialize(SPI3_HOST, &pins, SPI_DMA_DISABLED) != ESP_OK ||
        spi_bus_add_device(SPI3_HOST, &dev, &lcd) != ESP_OK) return false;
    if (gpio_set_level(RST, 0) != ESP_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(20));
    if (gpio_set_level(RST, 1) != ESP_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(130));
    if (gpio_set_level(CS, 0) != ESP_OK || !cmd(0x11) ||
        gpio_set_level(CS, 1) != ESP_OK) return false; // sleep out
    vTaskDelay(pdMS_TO_TICKS(130));
    const uint8_t rgb565 = 0x55, bgr = 0x08;
    return gpio_set_level(CS, 0) == ESP_OK && cmd(0x3a) && transfer(1, &rgb565, 1)
        && cmd(0x36) && transfer(1, &bgr, 1)
        && cmd(0x21) && cmd(0x13) && render(0, LCD_TOP, NULL, idle_frame(FACE_WAIT, 0));
}

static void dashboard(void *pmic)
{
    gpio_config_t pins = {
        .pin_bit_mask = (1ULL << RST) | (1ULL << DC) | (1ULL << BL) | (1ULL << CS),
        .mode = GPIO_MODE_OUTPUT,
    };
    bool configured = power_lcd(pmic) && gpio_config(&pins) == ESP_OK;
    if (!configured || gpio_set_level(CS, 1) != ESP_OK ||
        gpio_set_level(BL, 0) != ESP_OK || !start_panel()) goto failed;
#if STICK_LAN_MOTION
    lcd_relay_t previous = {0};
    bool previous_usb = false;
#else
    int previous[] = {-1, -1, -1};
#endif
    face_frame_t shown = idle_frame(FACE_WAIT, 0);
    unsigned tick = 0;
#if STICK_LAN_MOTION
    lcd_power_t power = {0};
    unsigned refresh_power = 0;
#endif
    for (;;) {
#if STICK_LAN_MOTION
        lcd_relay_t next;
        if (!display_snapshot(&next)) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        bool usb = atomic_load(&usb_ready);
        face_t face = relay_face(&next, usb);
        unsigned changed = relay_changes(&previous, &next, previous_usb, usb);
        for (int i = 0; i < 3; ++i) {
            if (!(changed & (1u << i))) continue;
            char text[16];
            lcd_card_t card = relay_card(i, &next, usb, text);
            if (!render(LCD_TOP + LCD_CARD * i, LCD_CARD, &card, shown)) goto failed;
        }
        previous = next;
        previous_usb = usb;
#else
#if STICK_LAN
        extern bool lan_ready(void);
        bool joined = lan_ready();
#else
        wifi_sta_list_t clients;
        bool joined = esp_wifi_ap_get_sta_list(&clients) == ESP_OK && clients.num != 0;
#endif
        int state[] = {joined, atomic_load(&usb_ready), atomic_load(&read_state)};
        face_t face = state[2] == LCD_ERROR ? FACE_FAULT :
                      !joined || !state[1] ? FACE_WAIT :
                      state[2] == LCD_READING ? FACE_LOOK : FACE_READY;
        for (int i = 0; i < 3; ++i) {
            if (previous[i] == state[i]) continue;
            lcd_card_t card = card_for(i, state[0], state[1], state[2]);
            if (!render(LCD_TOP + LCD_CARD * i, LCD_CARD, &card, shown)) goto failed;
            previous[i] = state[i];
        }
#endif
        if (face != shown.face) tick = 0;
        face_frame_t frame = idle_frame(face, tick++);
#if STICK_LAN_MOTION
        // Local PMIC only, outside the motor bus lock. Hide the gauge during
        // motion and faults so an old charge reading never looks current.
        if (face == FACE_WAIT || face == FACE_LOOK || face == FACE_READY) {
            if (!refresh_power) {
                power = display_power();
                refresh_power = 100;
            }
            --refresh_power;
            frame.centivolts = power.centivolts;
            frame.charging = power.charging;
        } else refresh_power = 0;
#endif
        if (face != shown.face) {
            if (!render(0, LCD_TOP, NULL, frame)) goto failed;
        } else {
            if (shown.left != frame.left || shown.right != frame.right ||
                shown.centivolts != frame.centivolts || shown.charging != frame.charging)
                if (!render(0, 31, NULL, frame)) goto failed;
            if (shown.gaze != frame.gaze || shown.blink != frame.blink)
                if (!render(44, 21, NULL, frame)) goto failed;
        }
        shown = frame;
        if (!status) {
            if (gpio_set_level(CS, 0) != ESP_OK || !cmd(0x29) ||
                gpio_set_level(CS, 1) != ESP_OK || gpio_set_level(BL, 1) != ESP_OK) goto failed;
            status = 1;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
failed:
    if (configured) {
        gpio_set_level(CS, 1);
        gpio_set_level(BL, 0);
    }
    status = 2;
    vTaskDelete(NULL);
}

void display_start(void *pmic)
{
    if (xTaskCreate(dashboard, "dashboard", 4096, pmic, 1, NULL) != pdPASS) status = 2;
}
